"""Programs (contracts/schemas/program): daylight curves and timers that nodes run themselves.

The home's programs live here; each node gets the ones its outputs follow compiled into its
config (programs, output.program, tz), and the node runs them on its own clock. This module
checks program documents, compiles node configs, works out how long a manual change holds,
and keeps a small in-memory index of who follows what (for views and Control.set).

The math is the reference in contracts/tools/program.py, shared with the firmware and web.
"""
import copy
import datetime as dt
import logging
import zoneinfo
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any
from zoneinfo import ZoneInfo

from . import contracts

log = logging.getLogger("ul.programs")
UTC = dt.timezone.utc

DAYLIGHT_KINDS = frozenset({"white", "cct", "rgb", "rgbw", "rgbcct", "argb"})
WINDOW_KINDS = frozenset({"relay"})
MAX_PER_NODE = 4  # config.programs maxItems
MAX_HOLD_S = 3 * 3600  # a manual change on a program output holds at most this long by default


def ref():
    """contracts/tools/program.py."""
    return contracts.program_tool()


def device_key(pid: int) -> str:
    return f"p{pid}"


# ---------------------------------------------------------------- time zones
def posix_tz(name: str | None) -> str | None:
    """The POSIX TZ string for an IANA zone (the footer of its TZif file), for the device."""
    if not name:
        return None
    data = None
    for base in zoneinfo.TZPATH:
        p = Path(base) / name
        if p.is_file():
            data = p.read_bytes()
            break
    if data is None:
        try:
            import importlib.resources as res
            data = res.files("tzdata.zoneinfo").joinpath(*name.split("/")).read_bytes()
        except (ModuleNotFoundError, FileNotFoundError, OSError):
            return None
    if not data.startswith(b"TZif") or data[4:5] < b"2":
        return None
    footer = data.rstrip(b"\n").rsplit(b"\n", 1)[-1].decode("ascii", "replace")
    return footer if contracts.is_valid_tz(footer) else None


# ---------------------------------------------------------------- checking
def _hm(m: int) -> str:
    m %= 1440
    return f"{m // 60:02d}:{m % 60:02d}"


def resolve_when(w: Any, daylights: dict[int, dict[str, Any]]) -> str | None:
    """HH:MM for a timer's on/off: itself, or relative to a daylight curve (None if gone)."""
    if isinstance(w, str):
        return w
    d = daylights.get(w["program"])
    if d is None:
        return None
    return _hm(ref().hhmm(d["times"][w["at"]]) + w.get("offset_min", 0))


def device_program(pid: int, doc: dict[str, Any], daylights: dict[int, dict[str, Any]]) -> dict[str, Any] | None:
    """The program as the node runs it (config programs[]), or None if a reference is gone."""
    if "daylight" in doc:
        return {"id": device_key(pid), "daylight": copy.deepcopy(doc["daylight"])}
    wins = []
    for w in doc["window"]["windows"]:
        on, off = resolve_when(w["on"], daylights), resolve_when(w["off"], daylights)
        if on is None or off is None:
            return None
        wins.append([on, off])
    return {"id": device_key(pid), "window": wins}


@dataclass
class OutRef:
    """What checking needs to know about a target output."""
    kind: str
    home_id: int | None


def check(doc: Any, pid: int | None, home_id: int, outputs: dict[tuple[str, str], OutRef],
          others: dict[int, dict[str, Any]], others_enabled: dict[int, bool]) -> list[str]:
    """Errors for a program document (empty = fine). others: the home's other programs by id
    (their docs), for references and for "an output follows one program"."""
    try:
        contracts.validate("program", doc)
    except contracts.ContractError as e:
        return [e.message + (f" at {e.path}" if e.path else "")]
    r = ref()
    errors: list[str] = []
    if "daylight" in doc:
        d = doc["daylight"]
        if r.spans(d["times"]) is None:
            errors.append("times: rise, full, fade and off must come in that order round the clock, "
                          "each ramp at least a minute and the whole day under 24 hours")
        for part in ("rise", "set"):
            if not r.stops_ok(d.get(part, [])):
                errors.append(f"{part}: stops must be in increasing order, strictly between 0 and 1")
    else:
        daylights = {i: o["daylight"] for i, o in others.items() if "daylight" in o}
        wins = []
        for i, w in enumerate(doc["window"]["windows"]):
            for edge in ("on", "off"):
                v = w[edge]
                if isinstance(v, dict) and v["program"] not in daylights:
                    errors.append(f"windows[{i}].{edge}: program {v['program']} is not a daylight curve of this home")
            on, off = resolve_when(w["on"], daylights), resolve_when(w["off"], daylights)
            if on and off:
                wins.append([on, off])
        if not errors:
            why = r.windows_ok(wins)
            if why:
                errors.append(f"windows: {why}")
    taken: dict[tuple[str, str], int] = {}
    for oid, o in others.items():
        if oid != pid and others_enabled.get(oid, True):
            for t in o.get("targets", []):
                taken[(t["dev"], t["out"])] = oid
    seen: set[tuple[str, str]] = set()
    kinds = DAYLIGHT_KINDS if "daylight" in doc else WINDOW_KINDS
    what = "a light" if "daylight" in doc else "a relay"
    for i, t in enumerate(doc["targets"]):
        k = (t["dev"], t["out"])
        if k in seen:
            errors.append(f"targets[{i}]: {k[0]}/{k[1]} appears twice")
        seen.add(k)
        o = outputs.get(k)
        if o is None or o.home_id != home_id:
            errors.append(f"targets[{i}]: {k[0]}/{k[1]} is not an output of this home")
        elif o.kind not in kinds:
            errors.append(f"targets[{i}]: {k[0]}/{k[1]} is a {o.kind}; this program drives {what}")
        if "gain" in t and "window" in doc:
            errors.append(f"targets[{i}]: gain is for daylight curves")
        if doc.get("enabled", True) and k in taken:
            errors.append(f"targets[{i}]: {k[0]}/{k[1]} already follows another program ({taken[k]})")
    return errors


def refs_to(pid: int, docs: dict[int, dict[str, Any]]) -> list[int]:
    """Timers whose times are relative to daylight curve pid."""
    out = []
    for oid, d in docs.items():
        for w in d.get("window", {}).get("windows", []):
            if any(isinstance(w[e], dict) and w[e]["program"] == pid for e in ("on", "off")):
                out.append(oid)
                break
    return out


# ---------------------------------------------------------------- compiling
def compose(outputs: list[dict[str, Any]], programs: dict[int, dict[str, Any]], enabled: dict[int, bool],
            dev: str, tz: str | None) -> tuple[list[dict[str, Any]], list[dict[str, Any]], str | None]:
    """A node's outputs with program references, its device programs and tz.

    outputs: the node's output mapping; programs: the home's program docs by id. Outputs not
    in an enabled program lose their reference. tz is included when something on the node
    keeps time (programs or feeder feed times)."""
    outs = copy.deepcopy(outputs)
    for o in outs:
        o.pop("program", None)
    by_key = {o["key"]: o for o in outs}
    daylights = {i: d["daylight"] for i, d in programs.items() if "daylight" in d}
    used: list[dict[str, Any]] = []
    for pid in sorted(programs):
        if not enabled.get(pid, True):
            continue
        doc = programs[pid]
        mine = [t for t in doc.get("targets", []) if t["dev"] == dev and t["out"] in by_key]
        if not mine:
            continue
        dp = device_program(pid, doc, daylights)
        if dp is None or len(used) >= MAX_PER_NODE:
            log.warning("program %s not compiled for %s (%s)", pid, dev, "reference gone" if dp is None else "too many")
            continue
        used.append(dp)
        for t in mine:
            ref_ = {"id": dp["id"]}
            if "daylight" in doc and t.get("gain", 1) != 1:
                ref_["gain"] = t["gain"]
            by_key[t["out"]]["program"] = ref_
    needs_tz = bool(used) or any(o.get("kind") == "feeder" and o.get("feed_times") for o in outs)
    return outs, used, (tz if needs_tz else None)


def build_config(rev: int, outputs: list[dict[str, Any]], programs: list[dict[str, Any]], tz: str | None) -> dict[str, Any]:
    cfg: dict[str, Any] = {"v": 1, "rev": rev, "outputs": outputs}
    if tz:
        cfg["tz"] = tz
    if programs:
        cfg["programs"] = programs
    return cfg


def same_config(a: dict[str, Any] | None, b: dict[str, Any] | None) -> bool:
    strip = lambda c: None if c is None else {k: v for k, v in c.items() if k != "rev"}  # noqa: E731
    return strip(a) == strip(b)


# ---------------------------------------------------------------- holding
def hold_until(p: dict[str, Any], zone: ZoneInfo, now: dt.datetime, minutes: int | None = None) -> int:
    """Unix time until which a manual change on an output following device program p holds:
    minutes if given, else the program's next corner, at most MAX_HOLD_S."""
    if minutes:
        return int(now.timestamp()) + minutes * 60
    local = now.astimezone(zone)
    sec = local.hour * 3600 + local.minute * 60 + local.second
    return int(now.timestamp() + min(ref().next_change(p, sec), MAX_HOLD_S))


def now_look(p: dict[str, Any], zone: ZoneInfo, now: dt.datetime) -> dict[str, Any]:
    """What the program asks for right now (for the panel's preview of a node that's away)."""
    local = now.astimezone(zone)
    sec = local.hour * 3600 + local.minute * 60 + local.second
    if "window" in p:
        return {"on": ref().window_on(p["window"], sec), "next_change_s": int(ref().next_change(p, sec))}
    look = ref().daylight(p["daylight"], sec)
    return {**look, "level": round(look["level"], 4), "next_change_s": int(ref().next_change(p, sec))}


# ---------------------------------------------------------------- index
@dataclass
class Follow:
    program_id: int
    device_program: dict[str, Any]
    zone: str | None


@dataclass
class Index:
    """Who follows which program and which outputs are in a system, for every home. Rebuilt by
    sync (api side) and at start-up; read by views and Control.set."""
    follow: dict[tuple[str, str], Follow] = field(default_factory=dict)
    system: dict[tuple[str, str], int] = field(default_factory=dict)

    def zone(self, key: tuple[str, str]) -> ZoneInfo | None:
        f = self.follow.get(key)
        try:
            return ZoneInfo(f.zone) if f and f.zone else None
        except zoneinfo.ZoneInfoNotFoundError:
            return None


INDEX = Index()
