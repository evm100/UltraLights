"""Access to the shared contracts/ folder: schema validators and the reference tools.

Every JSON payload the server sends to a device, or accepts from one, goes through
validate() so the server can't drift from the contract.
"""
import importlib.util
import json
from functools import lru_cache
from pathlib import Path
from types import ModuleType
from typing import Any

from jsonschema import Draft202012Validator, FormatChecker
from jsonschema.exceptions import best_match
from referencing import Registry, Resource

from .config import get_settings


class ContractError(ValueError):
    def __init__(self, schema: str, message: str, path: str = ""):
        super().__init__(f"{schema}: {message}" + (f" at {path}" if path else ""))
        self.schema = schema
        self.message = message
        self.path = path


def _dir() -> Path:
    return get_settings().contracts_dir


@lru_cache
def _registry() -> tuple[dict[str, dict], Registry]:
    schemas = {
        p.name.removesuffix(".schema.json"): json.loads(p.read_text())
        for p in (_dir() / "schemas").glob("*.schema.json")
    }
    reg = Registry().with_resources((s["$id"], Resource.from_contents(s)) for s in schemas.values())
    return schemas, reg


@lru_cache
def validator(name: str) -> Draft202012Validator:
    schemas, reg = _registry()
    return Draft202012Validator(schemas[name], registry=reg, format_checker=FormatChecker())


def validate(name: str, doc: Any) -> Any:
    """Raise ContractError if doc doesn't match contracts/schemas/<name>.schema.json."""
    err = best_match(validator(name).iter_errors(doc))
    if err is not None:
        raise ContractError(name, err.message, "/".join(str(p) for p in err.absolute_path))
    return doc


def is_valid(name: str, doc: Any) -> bool:
    return validator(name).is_valid(doc)


def _load_tool(name: str) -> ModuleType:
    path = _dir() / "tools" / f"{name}.py"
    spec = importlib.util.spec_from_file_location(f"ul_contracts_{name}", path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@lru_cache
def pins() -> ModuleType:
    """contracts/tools/pins.py: reference pin-rule check (check_board)."""
    return _load_tool("pins")


@lru_cache
def ulboard() -> ModuleType:
    """contracts/tools/ulboard.py: ul_board partition blob encoder."""
    return _load_tool("ulboard")


@lru_cache
def program_tool() -> ModuleType:
    """contracts/tools/program.py: reference program evaluation (daylight curves, timers)."""
    return _load_tool("program")


def is_valid_tz(tz: str) -> bool:
    """A POSIX TZ string the config schema accepts."""
    return is_valid("config", {"v": 1, "rev": 1, "outputs": [], "tz": tz})


@lru_cache
def chips() -> dict:
    return json.loads((_dir() / "chips.json").read_text())


def check_board(board: dict) -> dict:
    """Schema check, then pin rules. Returns {"errors": [...], "warnings": [...]}."""
    errs = [f"schema:{e.message}" for e in validator("board").iter_errors(board)]
    if errs:
        return {"errors": errs[:5], "warnings": []}
    return pins().check_board(board)


ROLES_BY_KIND: dict[str, set[str]] = {
    "white": {"w"},
    "cct": {"warm", "cool"},
    "rgb": {"r", "g", "b"},
    "rgbw": {"r", "g", "b", "w"},
    "rgbcct": {"r", "g", "b", "warm", "cool"},
    "argb": {"data"},
    "relay": {"coil"},
    "solenoid": {"coil"},
    "motion": {"in"},
    "cycle": {"press"},
    "feeder": {"motor"},
}

CHANNEL_TYPE_FOR_ROLE = {
    "w": "pwm", "warm": "pwm", "cool": "pwm", "r": "pwm", "g": "pwm", "b": "pwm",
    "data": "argb", "coil": "switch", "in": "motion", "press": "servo",
    "motor": "feeder",
}

CAPS_BY_KIND: dict[str, list[str]] = {
    "white": ["onoff", "level"],
    "cct": ["onoff", "level", "cct"],
    "rgb": ["onoff", "level", "color"],
    "rgbw": ["onoff", "level", "color", "white"],
    "rgbcct": ["onoff", "level", "color", "cct"],
    "argb": ["onoff", "level", "color"],
    "relay": ["onoff"],
    "solenoid": ["pulse"],
    "motion": ["motion"],
    "cycle": ["onoff", "mode"],
    "feeder": ["feed"],  # never set: the node feeds on its own schedule
}

DEFAULT_KIND_FOR_TYPE = {"pwm": "white", "argb": "argb", "switch": "relay", "motion": "motion", "servo": "cycle", "feeder": "feeder"}
DEFAULT_ROLE_FOR_TYPE = {"pwm": "w", "argb": "data", "switch": "coil", "motion": "in", "servo": "press", "feeder": "motor"}
DEFAULT_MODES = ["on"]  # board.schema.json servo channel default


def cycle_modes(meta: dict) -> list[str]:
    """A cycle output's modes in button order (from the device's info), without "off"."""
    return list(meta.get("modes") or DEFAULT_MODES)


def check_config(board: dict, config: dict) -> list[str]:
    """Schema plus cross-checks against the board: roles fit the kind, channels exist,
    have the right type, and are used once. Returns error strings (empty = ok)."""
    try:
        validate("config", config)
    except ContractError as e:
        return [str(e)]
    errors: list[str] = []
    channels = {c["id"]: c for c in board.get("channels", [])}
    used: dict[str, str] = {}
    keys: set[str] = set()
    for o in config["outputs"]:
        k = o["key"]
        if k in keys:
            errors.append(f"output {k}: duplicate key")
        keys.add(k)
        want = ROLES_BY_KIND[o["kind"]]
        if set(o["channels"]) != want:
            errors.append(f"output {k}: kind {o['kind']} needs roles {sorted(want)}")
        for role, ch in o["channels"].items():
            c = channels.get(ch)
            if c is None:
                errors.append(f"output {k}: channel {ch} not on board")
                continue
            if c["type"] != CHANNEL_TYPE_FOR_ROLE.get(role):
                errors.append(f"output {k}: role {role} needs a {CHANNEL_TYPE_FOR_ROLE.get(role)} channel, {ch} is {c['type']}")
            if ch in used:
                errors.append(f"output {k}: channel {ch} already used by {used[ch]}")
            used[ch] = k
        if "pixels" in o:
            c = channels.get(o["channels"].get("data", ""))
            if c and o["pixels"] > c.get("pixels", 0):
                errors.append(f"output {k}: pixels {o['pixels']} > channel's {c.get('pixels')}")
        errors += _feeder_errors(o)
    errors += _program_errors(config)
    return errors


PROGRAM_KINDS = {"daylight": {"white", "cct", "rgb", "rgbw", "rgbcct", "argb"}, "window": {"relay"}}


def _program_errors(config: dict) -> list[str]:
    """The firmware's program checks: ids unique, valid times and stops, outputs follow a
    program of the config that fits their kind."""
    r = program_tool()
    errors: list[str] = []
    progs: dict[str, str] = {}
    for p in config.get("programs", []):
        if p["id"] in progs:
            errors.append(f"program {p['id']}: duplicate id")
        typ = "daylight" if "daylight" in p else "window"
        progs[p["id"]] = typ
        if typ == "daylight":
            d = p["daylight"]
            if r.spans(d["times"]) is None:
                errors.append(f"program {p['id']}: times out of order")
            if not r.stops_ok(d.get("rise", [])) or not r.stops_ok(d.get("set", [])):
                errors.append(f"program {p['id']}: stops out of order")
        else:
            why = r.windows_ok(p["window"])
            if why:
                errors.append(f"program {p['id']}: {why}")
    for o in config["outputs"]:
        ref = o.get("program")
        if not ref:
            continue
        typ = progs.get(ref["id"])
        if typ is None:
            errors.append(f"output {o['key']}: program {ref['id']} is not in the config")
        elif o["kind"] not in PROGRAM_KINDS[typ]:
            errors.append(f"output {o['key']}: a {o['kind']} can't follow a {typ} program")
    return errors


FEED_MIN_GAP_MIN = 240  # as ul_core_logic.c: feed times at least 4 h apart, round midnight too


def _feeder_errors(o: dict) -> list[str]:
    """The firmware's feeder checks (ul_core_logic.c), so a config it would refuse never goes out."""
    k, times = o["key"], o.get("feed_times", [])
    if o["kind"] != "feeder":
        return [f"output {k}: feed_times only on a feeder"] if times else []
    errors = []
    if len(times) > o.get("max_per_day", 1):
        errors.append(f"output {k}: {len(times)} feed times but max_per_day {o.get('max_per_day', 1)}")
    mins = sorted(int(t[:2]) * 60 + int(t[3:]) for t in times)
    for i, a in enumerate(mins):
        for b in mins[i + 1:]:
            if min(b - a, 1440 - (b - a)) < FEED_MIN_GAP_MIN:
                errors.append(f"output {k}: feed times less than {FEED_MIN_GAP_MIN // 60} h apart")
                return errors
    return errors


def default_outputs(board: dict) -> list[dict]:
    """The device's default mapping (contracts/README.md): one output per channel."""
    out = []
    for c in board.get("channels", []):
        kind = DEFAULT_KIND_FOR_TYPE[c["type"]]
        o = {"key": c["id"], "kind": kind, "channels": {DEFAULT_ROLE_FOR_TYPE[c["type"]]: c["id"]}}
        if c.get("name"):
            o["name"] = c["name"]
        if kind == "argb":
            o["pixels"] = c["pixels"]
        out.append(o)
    return out
