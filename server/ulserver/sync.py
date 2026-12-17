"""Keeping nodes in step with the home's programs and systems.

Every change that affects what a node should run (a program saved or deleted, the home's time
zone, the output map, a feeder schedule, a node moving home) ends in sync_home: it recompiles
each node's config (programs.compose), publishes the ones that changed, hands newly assigned
outputs to their program (set auto: true) and takes removed ones off (auto: false), and
refreshes the index views and Control.set read.
"""
import logging
from typing import Any

from sqlalchemy import select
from sqlalchemy.ext.asyncio import AsyncSession

from . import contracts, programs as pg
from .bridge import NotConnected
from .control import Control, ControlError
from .hub import Hub
from .manage import mapping, push_device
from .models import AuditLog, Home, Node, Program, System

log = logging.getLogger("ul.sync")


async def _home_programs(db: AsyncSession, home_id: int | None) -> tuple[dict[int, dict[str, Any]], dict[int, bool]]:
    if home_id is None:
        return {}, {}
    rows = (await db.execute(select(Program).where(Program.home_id == home_id))).scalars().all()
    return {p.id: p.doc for p in rows}, {p.id: p.enabled for p in rows}


async def compiled(db: AsyncSession, node: Node, outputs: list[dict[str, Any]] | None = None,
                   rev: int | None = None) -> dict[str, Any] | None:
    """The config node should run: its output map (outputs, else the current one) with the
    home's programs and time zone laid over it. None = the default mapping, nothing to add."""
    home = await db.get(Home, node.home_id) if node.home_id is not None else None
    docs, enabled = await _home_programs(db, node.home_id)
    base = outputs if outputs is not None else mapping(node)
    outs, used, tz = pg.compose(base, docs, enabled, node.device_id, pg.posix_tz(home.timezone) if home else None)
    if outputs is None and node.config is None and not used and not tz:
        return None
    return pg.build_config(rev if rev is not None else node.config_rev + 1, outs, used, tz)


def _index_node(node: Node, zone: str | None) -> dict[tuple[str, str], pg.Follow]:
    cfg = node.config or {}
    progs = {p["id"]: p for p in cfg.get("programs", [])}
    out: dict[tuple[str, str], pg.Follow] = {}
    for o in cfg.get("outputs", []):
        ref = o.get("program")
        if ref and ref["id"] in progs:
            out[(node.device_id, o["key"])] = pg.Follow(int(ref["id"][1:]), progs[ref["id"]], zone)
    return out


async def load_index(db: AsyncSession) -> None:
    """Rebuild the whole index from the database (start-up)."""
    homes = {h.id: h for h in (await db.execute(select(Home))).scalars()}
    pg.INDEX.follow.clear()
    pg.INDEX.system.clear()
    for n in (await db.execute(select(Node).where(Node.kind == "node"))).scalars():
        h = homes.get(n.home_id)
        pg.INDEX.follow.update(_index_node(n, h.timezone if h else None))
    for s in (await db.execute(select(System))).scalars():
        for m in s.doc.get("members", []):
            pg.INDEX.system[(m["dev"], m["out"])] = s.id


async def reindex_systems(db: AsyncSession) -> None:
    pg.INDEX.system.clear()
    for s in (await db.execute(select(System))).scalars():
        for m in s.doc.get("members", []):
            pg.INDEX.system[(m["dev"], m["out"])] = s.id


async def sync_home(db: AsyncSession, control: Control, hub: Hub, home_id: int | None, src: str,
                    nodes: list[Node] | None = None) -> dict[str, Any]:
    """Recompile and publish the configs of the home's nodes (or the given ones), then move
    outputs on or off their programs. Returns {"changed": [dev, ...], "unpublished": [...]}."""
    home = await db.get(Home, home_id) if home_id is not None else None
    if nodes is None:
        nodes = list((await db.execute(select(Node).where(Node.home_id == home_id, Node.kind == "node"))).scalars()) \
            if home_id is not None else []
    devs = {n.device_id for n in nodes}
    before = {k: f for k, f in pg.INDEX.follow.items() if k[0] in devs}
    changed: list[Node] = []
    for n in nodes:
        if n.kind != "node":
            continue
        cfg = await compiled(db, n)
        if pg.same_config(n.config, cfg):
            continue
        errs = contracts.check_config(n.board or {}, cfg) if cfg else []
        if errs:
            log.warning("compiled config for %s rejected: %s", n.device_id, errs)
            continue
        n.config = cfg
        n.config_rev = cfg["rev"] if cfg else n.config_rev + 1
        db.add(AuditLog(src=src, action="config_compiled", target=n.device_id,
                        detail={"rev": n.config_rev, "programs": [p["id"] for p in (cfg or {}).get("programs", [])]}))
        changed.append(n)
    await db.commit()
    unpublished = []
    for n in changed:
        try:
            await control.push_config(n)
        except NotConnected:
            unpublished.append(n.device_id)
    for k in before:
        pg.INDEX.follow.pop(k, None)
    zone = home.timezone if home else None
    for n in nodes:
        pg.INDEX.follow.update(_index_node(n, zone))
    after = {k: f for k, f in pg.INDEX.follow.items() if k[0] in devs}
    for k, f in after.items():
        if k not in before or before[k].program_id != f.program_id:
            await _set(control, k, {"auto": True}, src)
    for k in before:
        if k not in after:
            await _set(control, k, {"auto": False}, src)
    for n in nodes:
        await push_device(db, hub, n)
    return {"changed": [n.device_id for n in changed], "unpublished": unpublished}


async def _set(control: Control, key: tuple[str, str], fields: dict[str, Any], src: str) -> None:
    if key not in control.outputs:
        return  # not reported by the device yet; its first set comes from the UI or the next sync
    try:
        await control.set(key[0], key[1], fields, src)
    except (ControlError, NotConnected) as e:
        log.info("program hand-over for %s/%s not sent: %s", key[0], key[1], e)
