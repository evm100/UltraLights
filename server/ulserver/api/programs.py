"""Daylight curves and timers (programs), systems (aquarium panels) and feeder controls.

Programs belong to the people in a home who make scenes and schedules (owners and members);
systems and a feeder's schedule to those who manage the home (owners). Every change ends in
sync.sync_home, which recompiles and publishes the nodes' configs.
"""
import datetime as dt
from typing import Any

from fastapi import APIRouter, Depends, HTTPException, Request
from pydantic import BaseModel, Field
from sqlalchemy import select
from sqlalchemy.ext.asyncio import AsyncSession

from .. import contracts, programs as pg
from ..access import CONTROL, MANAGE, SCENES, VIEW, AccessDenied
from ..actions import home_zone
from ..bridge import NotConnected
from ..control import Control, ControlError
from ..db import get_db
from ..manage import mapping
from ..models import AuditLog, Home, Node, Output, Program, System
from ..security import Auth, require_auth, src_for
from ..sync import compiled, reindex_systems, sync_home

router = APIRouter(prefix="/api")
UTC = dt.timezone.utc
FEED_LOG_DAYS = 14


def _require(auth: Auth, hid: int, ability: str) -> None:
    try:
        auth.access.require_home(hid, ability)
    except AccessDenied as e:
        raise HTTPException(403 if e.code == "forbidden" else 404, {"error": e.code, "detail": e.detail}) from None


def _sees(auth: Auth, hid: int) -> None:
    if not auth.access.sees_home(hid):
        raise HTTPException(404, {"error": "no_such_home"})


async def _home(db: AsyncSession, hid: int) -> Home:
    h = await db.get(Home, hid)
    if h is None:
        raise HTTPException(404, {"error": "no_such_home"})
    return h


async def _outrefs(db: AsyncSession, hid: int) -> dict[tuple[str, str], pg.OutRef]:
    rows = (await db.execute(select(Node.device_id, Output.key, Output.kind, Node.home_id)
                             .join(Output, Output.node_id == Node.id).where(Node.home_id == hid))).all()
    return {(d, k): pg.OutRef(kind, h) for d, k, kind, h in rows}


async def _programs(db: AsyncSession, hid: int) -> list[Program]:
    return list((await db.execute(select(Program).where(Program.home_id == hid).order_by(Program.name))).scalars())


def _program_view(p: Program, home: Home, all_docs: dict[int, dict[str, Any]]) -> dict[str, Any]:
    zone = home_zone(home)
    now = None
    daylights = {i: d["daylight"] for i, d in all_docs.items() if "daylight" in d}
    dp = pg.device_program(p.id, p.doc, daylights)
    if zone is not None and dp is not None:
        now = pg.now_look(dp, zone, dt.datetime.now(UTC))
    return {"id": p.id, "home_id": p.home_id, "name": p.name, "enabled": p.enabled, "doc": p.doc,
            "compiled": dp, "now": now, "used_by": pg.refs_to(p.id, all_docs) if "daylight" in p.doc else []}


async def _sync(db: AsyncSession, request: Request, hid: int, src: str) -> dict[str, Any]:
    return await sync_home(db, request.app.state.control, request.app.state.hub, hid, src)


# ---------------------------------------------------------------- programs
@router.get("/homes/{hid}/programs")
async def list_programs(hid: int, auth: Auth = Depends(require_auth), db: AsyncSession = Depends(get_db)) -> list[dict]:
    _sees(auth, hid)
    if auth.access.role(hid) == "guest" and not auth.access.admin:
        return []
    home = await _home(db, hid)
    rows = await _programs(db, hid)
    docs = {p.id: p.doc for p in rows}
    return [_program_view(p, home, docs) for p in rows]


async def _check(db: AsyncSession, home: Home, doc: Any, pid: int | None) -> None:
    rows = await _programs(db, home.id)
    others = {p.id: p.doc for p in rows if p.id != pid}
    enabled = {p.id: p.enabled for p in rows}
    errors = pg.check(doc, pid, home.id, await _outrefs(db, home.id), others, enabled)
    if not errors and home_zone(home) is None:
        errors.append("set the home's time zone in settings first: the nodes run programs by the local clock")
    if not errors:
        # Each node runs at most four programs: count what this one would add.
        per_node: dict[str, set[int]] = {}
        entries = [(oid, d, enabled.get(oid, True)) for oid, d in others.items()] + [(pid or -1, doc, doc.get("enabled", True))]
        for oid, d, on in entries:
            if on:
                for t in d.get("targets", []):
                    per_node.setdefault(t["dev"], set()).add(oid)
        full = [dev for dev, ids in per_node.items() if len(ids) > pg.MAX_PER_NODE]
        if full:
            errors.append(f"{', '.join(full)}: a node runs at most {pg.MAX_PER_NODE} programs")
    if errors:
        raise HTTPException(422, {"error": "program_invalid", "errors": errors})


def _store(p: Program, doc: dict[str, Any]) -> None:
    p.doc, p.name, p.enabled = doc, doc["name"], doc.get("enabled", True)
    p.updated_at = dt.datetime.now(UTC)


@router.post("/homes/{hid}/programs")
async def create_program(hid: int, doc: dict[str, Any], request: Request, auth: Auth = Depends(require_auth),
                         db: AsyncSession = Depends(get_db)) -> dict:
    _require(auth, hid, SCENES)
    home = await _home(db, hid)
    await _check(db, home, doc, None)
    p = Program(home_id=hid, created_by=auth.user.id, name="", doc={})
    _store(p, doc)
    db.add(p)
    db.add(AuditLog(src=src_for(auth), action="program_created", target=f"home:{hid}", detail={"name": p.name}))
    await db.commit()
    res = await _sync(db, request, hid, src_for(auth))
    rows = await _programs(db, hid)
    return {**_program_view(p, home, {r.id: r.doc for r in rows}), "sync": res}


async def _program(db: AsyncSession, auth: Auth, pid: int, ability: str) -> Program:
    p = await db.get(Program, pid)
    if p is None or not auth.access.sees_home(p.home_id):
        raise HTTPException(404, {"error": "no_such_program"})
    _require(auth, p.home_id, ability)
    return p


@router.put("/programs/{pid}")
async def put_program(pid: int, doc: dict[str, Any], request: Request, auth: Auth = Depends(require_auth),
                      db: AsyncSession = Depends(get_db)) -> dict:
    p = await _program(db, auth, pid, SCENES)
    home = await _home(db, p.home_id)
    await _check(db, home, doc, pid)
    rows = await _programs(db, p.home_id)
    docs = {r.id: r.doc for r in rows}
    if "daylight" in p.doc and "window" in doc and pg.refs_to(pid, docs):
        raise HTTPException(409, {"error": "in_use", "detail": "timers are timed from this curve; change them first"})
    _store(p, doc)
    db.add(AuditLog(src=src_for(auth), action="program_changed", target=f"program:{pid}", detail={"name": p.name}))
    await db.commit()
    res = await _sync(db, request, p.home_id, src_for(auth))
    docs[pid] = p.doc
    return {**_program_view(p, home, docs), "sync": res}


class ScaleIn(BaseModel):
    scale: float = Field(ge=0, le=1)


@router.put("/programs/{pid}/scale")
async def put_scale(pid: int, body: ScaleIn, request: Request, auth: Auth = Depends(require_auth),
                    db: AsyncSession = Depends(get_db)) -> dict:
    """Just the daylight curve's scale: the panel's one slider for the whole day's light."""
    p = await _program(db, auth, pid, SCENES)
    if "daylight" not in p.doc:
        raise HTTPException(422, {"error": "not_a_curve"})
    doc = {**p.doc, "daylight": {**p.doc["daylight"], "scale": round(body.scale, 3)}}
    _store(p, doc)
    await db.commit()
    res = await _sync(db, request, p.home_id, src_for(auth))
    return {"ok": True, "scale": doc["daylight"]["scale"], "sync": res}


@router.delete("/programs/{pid}")
async def delete_program(pid: int, request: Request, auth: Auth = Depends(require_auth),
                         db: AsyncSession = Depends(get_db)) -> dict:
    p = await _program(db, auth, pid, SCENES)
    hid = p.home_id
    docs = {r.id: r.doc for r in await _programs(db, hid)}
    users = pg.refs_to(pid, docs)
    if users:
        raise HTTPException(409, {"error": "in_use", "detail": "timers are timed from this curve: "
                                  + ", ".join(str(u) for u in users)})
    await db.delete(p)
    db.add(AuditLog(src=src_for(auth), action="program_deleted", target=f"program:{pid}", detail={"name": p.name}))
    await db.commit()
    res = await _sync(db, request, hid, src_for(auth))
    return {"ok": True, "sync": res}


@router.post("/programs/preview")
async def preview(body: dict[str, Any], auth: Auth = Depends(require_auth)) -> dict:
    """Evaluate a daylight curve over a day without saving it (the editor draws its own; this is
    for tools and tests). body: {"daylight": {...}, "step_min": 10}."""
    d = body.get("daylight")
    try:
        contracts.validate("program", {"v": 1, "name": "x", "daylight": d, "targets": []})
    except contracts.ContractError as e:
        raise HTTPException(422, {"error": "invalid", "detail": e.message}) from None
    r = pg.ref()
    if r.spans(d["times"]) is None:
        raise HTTPException(422, {"error": "invalid", "detail": "times out of order"})
    step = max(1, min(int(body.get("step_min", 10)), 120))
    return {"points": [{"min": m, **r.daylight(d, m * 60)} for m in range(0, 1440, step)]}


# ---------------------------------------------------------------- systems
async def _systems(db: AsyncSession, hid: int) -> list[System]:
    return list((await db.execute(select(System).where(System.home_id == hid).order_by(System.name))).scalars())


def _system_view(s: System) -> dict[str, Any]:
    return {"id": s.id, "home_id": s.home_id, "room_id": s.room_id, "name": s.name, "kind": s.kind, "doc": s.doc}


async def _check_system(db: AsyncSession, hid: int, doc: Any, sid: int | None) -> None:
    try:
        contracts.validate("system", doc)
    except contracts.ContractError as e:
        raise HTTPException(422, {"error": "system_invalid", "errors": [e.message]}) from None
    errors: list[str] = []
    outs = await _outrefs(db, hid)
    taken = {(m["dev"], m["out"]): s.id for s in await _systems(db, hid) if s.id != sid for m in s.doc["members"]}
    seen = set()
    for i, m in enumerate(doc["members"]):
        k = (m["dev"], m["out"])
        o = outs.get(k)
        if k in seen:
            errors.append(f"members[{i}]: {k[0]}/{k[1]} appears twice")
        seen.add(k)
        if o is None:
            errors.append(f"members[{i}]: {k[0]}/{k[1]} is not an output of this home")
            continue
        if k in taken:
            errors.append(f"members[{i}]: {k[0]}/{k[1]} is already in another system")
        if m["role"] == "feeder" and o.kind != "feeder":
            errors.append(f"members[{i}]: only a feeder output can be the feeder")
        if m["role"] == "light" and o.kind not in pg.DAYLIGHT_KINDS | {"cycle"}:
            errors.append(f"members[{i}]: a {o.kind} isn't a light")
        if m["role"] not in ("light", "feeder") and o.kind not in ("relay", "solenoid"):
            errors.append(f"members[{i}]: a {m['role']} is a relay or valve, {k[0]}/{k[1]} is a {o.kind}")
    if doc.get("room_id") is not None:
        from ..models import Room
        r = await db.get(Room, doc["room_id"])
        if r is None or r.home_id != hid:
            errors.append("room_id: not a room of this home")
    if errors:
        raise HTTPException(422, {"error": "system_invalid", "errors": errors})


async def _after_system(db: AsyncSession, request: Request, hid: int) -> None:
    await reindex_systems(db)
    from ..manage import push_device
    for n in (await db.execute(select(Node).where(Node.home_id == hid))).scalars():
        await push_device(db, request.app.state.hub, n)


@router.get("/homes/{hid}/systems")
async def list_systems(hid: int, auth: Auth = Depends(require_auth), db: AsyncSession = Depends(get_db)) -> list[dict]:
    _sees(auth, hid)
    return [_system_view(s) for s in await _systems(db, hid)]


@router.get("/systems/{sid}")
async def get_system(sid: int, auth: Auth = Depends(require_auth), db: AsyncSession = Depends(get_db)) -> dict:
    s = await db.get(System, sid)
    a = auth.access
    if s is None or not a.sees_home(s.home_id) or (a.role(s.home_id) == "guest" and not a.admin):
        raise HTTPException(404, {"error": "no_such_system"})
    home = await _home(db, s.home_id)
    rows = await _programs(db, s.home_id)
    docs = {p.id: p.doc for p in rows}
    members = {(m["dev"], m["out"]) for m in s.doc["members"]}
    mine = [p for p in rows if any((t["dev"], t["out"]) in members for t in p.doc.get("targets", []))]
    return {**_system_view(s), "programs": [_program_view(p, home, docs) for p in mine],
            "timezone": home.timezone, "can": sorted(auth.access.home_can(s.home_id))}


@router.post("/homes/{hid}/systems")
async def create_system(hid: int, doc: dict[str, Any], request: Request, auth: Auth = Depends(require_auth),
                        db: AsyncSession = Depends(get_db)) -> dict:
    _require(auth, hid, MANAGE)
    await _home(db, hid)
    await _check_system(db, hid, doc, None)
    s = System(home_id=hid, name=doc["name"], kind=doc["kind"], room_id=doc.get("room_id"), doc=doc)
    db.add(s)
    db.add(AuditLog(src=src_for(auth), action="system_created", target=f"home:{hid}", detail={"name": s.name}))
    await db.commit()
    await _after_system(db, request, hid)
    return _system_view(s)


@router.put("/systems/{sid}")
async def put_system(sid: int, doc: dict[str, Any], request: Request, auth: Auth = Depends(require_auth),
                     db: AsyncSession = Depends(get_db)) -> dict:
    s = await db.get(System, sid)
    if s is None or not auth.access.sees_home(s.home_id):
        raise HTTPException(404, {"error": "no_such_system"})
    _require(auth, s.home_id, MANAGE)
    await _check_system(db, s.home_id, doc, sid)
    s.doc, s.name, s.kind, s.room_id = doc, doc["name"], doc["kind"], doc.get("room_id")
    s.updated_at = dt.datetime.now(UTC)
    db.add(AuditLog(src=src_for(auth), action="system_changed", target=f"system:{sid}", detail={"name": s.name}))
    await db.commit()
    await _after_system(db, request, s.home_id)
    return _system_view(s)


@router.delete("/systems/{sid}")
async def delete_system(sid: int, request: Request, auth: Auth = Depends(require_auth),
                        db: AsyncSession = Depends(get_db)) -> dict:
    s = await db.get(System, sid)
    if s is None or not auth.access.sees_home(s.home_id):
        raise HTTPException(404, {"error": "no_such_system"})
    _require(auth, s.home_id, MANAGE)
    hid = s.home_id
    await db.delete(s)
    db.add(AuditLog(src=src_for(auth), action="system_deleted", target=f"system:{sid}", detail={"name": s.name}))
    await db.commit()
    await _after_system(db, request, hid)
    return {"ok": True}


# ---------------------------------------------------------------- feeders
async def _feeder(db: AsyncSession, request: Request, auth: Auth, dev: str, out: str, needed: set[str]) -> tuple[Node, Output]:
    control: Control = request.app.state.control
    try:
        info = control.get(dev, out)
        auth.access.require(info, needed)
    except (AccessDenied, ControlError) as e:
        code = getattr(e, "code", "no_such_output")
        raise HTTPException(403 if code == "forbidden" else 404, {"error": code}) from None
    if info.kind != "feeder":
        raise HTTPException(422, {"error": "not_a_feeder"})
    n = (await db.execute(select(Node).where(Node.device_id == dev))).scalar_one()
    o = (await db.execute(select(Output).where(Output.node_id == n.id, Output.key == out))).scalar_one()
    return n, o


class FeedingIn(BaseModel):
    feed_times: list[str] = Field(max_length=4)
    max_per_day: int = Field(ge=1, le=4)


@router.get("/devices/{dev}/outputs/{out}/feeding")
async def get_feeding(dev: str, out: str, request: Request, auth: Auth = Depends(require_auth),
                      db: AsyncSession = Depends(get_db)) -> dict:
    n, o = await _feeder(db, request, auth, dev, out, {VIEW})
    entry = next((e for e in mapping(n) if e["key"] == out), {})
    since = dt.datetime.now(UTC) - dt.timedelta(days=FEED_LOG_DAYS)
    rows = (await db.execute(select(AuditLog).where(AuditLog.target == f"{dev}/{out}", AuditLog.at >= since,
                                                    AuditLog.action.in_(("feeder_fed", "feeder_skipped", "feeder_fault",
                                                                         "feeder_loaded", "feeding_changed")))
                             .order_by(AuditLog.at.desc()).limit(200))).scalars().all()
    home = await db.get(Home, n.home_id) if n.home_id else None
    motor = next((c for c in (n.board or {}).get("channels", [])
                  if c.get("id") == (entry.get("channels") or {}).get("motor")), {})
    return {"feed_times": entry.get("feed_times", []), "max_per_day": entry.get("max_per_day", 1),
            "slots": motor.get("slots", 9),
            "timezone": home.timezone if home else None,
            "can_edit": MANAGE in auth.access.home_can(n.home_id),
            "log": [{"at": r.at.isoformat(), "action": r.action, "src": r.src, "detail": r.detail} for r in rows]}


@router.put("/devices/{dev}/outputs/{out}/feeding")
async def put_feeding(dev: str, out: str, body: FeedingIn, request: Request, auth: Auth = Depends(require_auth),
                      db: AsyncSession = Depends(get_db)) -> dict:
    """A feeder's schedule. Owners only: overfeeding can kill a tank. The node still applies its
    own limits (a daily count kept in flash, firmware caps) whatever this says."""
    n, o = await _feeder(db, request, auth, dev, out, {VIEW})
    _require(auth, n.home_id, MANAGE)
    home = await db.get(Home, n.home_id) if n.home_id else None
    if body.feed_times and (home is None or home_zone(home) is None):
        raise HTTPException(422, {"error": "needs_timezone", "detail": "set the home's time zone in settings first"})
    times = sorted(set(body.feed_times))
    outputs = mapping(n)
    entry = next((e for e in outputs if e["key"] == out), None)
    if entry is None:
        raise HTTPException(409, {"error": "not_in_mapping"})
    entry["feed_times"], entry["max_per_day"] = times, body.max_per_day
    if not times:
        entry.pop("feed_times")
    cfg = await compiled(db, n, outputs)
    errs = contracts.check_config(n.board or {}, cfg)
    if errs:
        raise HTTPException(422, {"error": "config_invalid", "errors": errs})
    n.config, n.config_rev = cfg, cfg["rev"]
    db.add(AuditLog(src=src_for(auth), action="feeding_changed", target=f"{dev}/{out}",
                    detail={"feed_times": times, "max_per_day": body.max_per_day, "rev": cfg["rev"]}))
    await db.commit()
    control: Control = request.app.state.control
    try:
        await control.push_config(n)
        published = True
    except NotConnected:
        published = False
    return {"ok": True, "rev": cfg["rev"], "published": published, "feed_times": times, "max_per_day": body.max_per_day}


async def _feeder_cmd(db: AsyncSession, request: Request, auth: Auth, dev: str, out: str, op: str) -> dict:
    n, o = await _feeder(db, request, auth, dev, out, {CONTROL})
    control: Control = request.app.state.control
    try:
        r = await control.cmd(dev, op, {"out": out}, src_for(auth), wait=10)
    except NotConnected as e:
        raise HTTPException(503, {"error": "broker_offline", "detail": str(e)}) from None
    except ControlError as e:
        raise HTTPException(422, {"error": e.code, "detail": e.detail}) from None
    res = r.get("result")
    if res and res.get("ok") and op == "load":
        db.add(AuditLog(src=src_for(auth), action="feeder_loaded", target=f"{dev}/{out}"))
        await db.commit()
    return r


@router.post("/devices/{dev}/outputs/{out}/load")
async def feeder_load(dev: str, out: str, request: Request, auth: Auth = Depends(require_auth),
                      db: AsyncSession = Depends(get_db)) -> dict:
    """The rotor was refilled: every slot is full again. The node refuses unless it is at PARK."""
    return await _feeder_cmd(db, request, auth, dev, out, "load")


@router.post("/devices/{dev}/outputs/{out}/clear_fault")
async def feeder_clear(dev: str, out: str, request: Request, auth: Auth = Depends(require_auth),
                       db: AsyncSession = Depends(get_db)) -> dict:
    """Someone looked at the feeder: clear its latched fault. It then finds PARK (never feeding)."""
    return await _feeder_cmd(db, request, auth, dev, out, "clear_fault")


