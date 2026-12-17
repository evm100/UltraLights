#!/usr/bin/env python3
"""Reference evaluation of programs (contracts/schemas/program.schema.json): what a daylight
curve or a timer asks of an output at a given local time of day.

The firmware (ul_program), the server (previews, hold times) and the web (the curve editor)
implement the same math; examples/vectors/program-eval.json pins it down and every side
tests against it. Regenerate the vectors after a deliberate change:

    python3 contracts/tools/program.py --write-vectors
"""
import json
import math
import sys
from pathlib import Path

DAY_S = 86400
ANCHORS = ("rise", "full", "fade", "off")


def hhmm(s: str) -> int:
    """'07:30' -> minutes after midnight."""
    return int(s[:2]) * 60 + int(s[3:5])


def round_half_up(v: float) -> int:
    return int(math.floor(v + 0.5))


def kelvin_rgb(k: float) -> list[int]:
    """sRGB of a blackbody at k kelvin, Tanner Helland's fit (as web/src/lib/color.js)."""
    t = k / 100
    if t <= 66:
        r = 255.0
        g = 99.4708025861 * math.log(t) - 161.1195681661
        b = 0.0 if t <= 19 else 138.5177312231 * math.log(t - 10) - 305.0447927307
    else:
        r = 329.698727446 * math.pow(t - 60, -0.1332047592)
        g = 288.1221695283 * math.pow(t - 60, -0.0755148492)
        b = 255.0
    return [max(0, min(255, round_half_up(v))) for v in (r, g, b)]


def mono(xs: list[float], ys: list[float], x: float) -> float:
    """Monotone cubic (Fritsch-Carlson) through the points, with flat ends."""
    n = len(xs)
    if n == 1:
        return ys[0]
    d = [(ys[i + 1] - ys[i]) / (xs[i + 1] - xs[i]) for i in range(n - 1)]
    m = [0.0] * n
    for i in range(1, n - 1):
        m[i] = 0.0 if d[i - 1] * d[i] <= 0 else (d[i - 1] + d[i]) / 2
    for i in range(n - 1):
        if d[i] == 0:
            m[i] = m[i + 1] = 0.0
            continue
        a, b = m[i] / d[i], m[i + 1] / d[i]
        s = a * a + b * b
        if s > 9:
            t = 3 / math.sqrt(s)
            m[i], m[i + 1] = t * a * d[i], t * b * d[i]
    i = 0
    while i < n - 2 and x > xs[i + 1]:
        i += 1
    h = xs[i + 1] - xs[i]
    t = min(max((x - xs[i]) / h, 0.0), 1.0)
    t2, t3 = t * t, t * t * t
    return ((2 * t3 - 3 * t2 + 1) * ys[i] + (t3 - 2 * t2 + t) * h * m[i]
            + (-2 * t3 + 3 * t2) * ys[i + 1] + (t3 - t2) * h * m[i + 1])


def _rgb(look: dict) -> list[int]:
    return list(look["color"]) if "color" in look else kelvin_rgb(look["k"])


def spans(times: dict) -> tuple[int, int, int] | None:
    """(rise ramp, day, set ramp) in minutes, or None if the times are not a valid day:
    ramps at least 1 minute, the day may be 0, rise to off less than 24 h."""
    m = [hhmm(times[a]) for a in ANCHORS]
    r, p, s = (m[1] - m[0]) % 1440, (m[2] - m[1]) % 1440, (m[3] - m[2]) % 1440
    if r < 1 or s < 1 or r + p + s > 1439:
        return None
    return r, p, s


def stops_ok(stops: list[dict]) -> bool:
    ats = [s["at"] for s in stops]
    return all(0 < a < 1 for a in ats) and all(b > a for a, b in zip(ats, ats[1:]))


def _track(points: list[tuple[float, dict]], f: float) -> tuple[float, int, list[int]]:
    xs = [p[0] for p in points]
    level = mono(xs, [p[1]["level"] for p in points], f)
    mired = mono(xs, [1e6 / p[1]["k"] for p in points], f)
    rgbs = [_rgb(p[1]) for p in points]
    rgb = [max(0, min(255, round_half_up(mono(xs, [c[i] for c in rgbs], f)))) for i in range(3)]
    return min(max(level, 0.0), 1.0), round_half_up(1e6 / mired), rgb


def daylight(d: dict, sec: float) -> dict:
    """The look at sec seconds after local midnight: phase, level (after scale), k, rgb."""
    sp = spans(d["times"])
    if sp is None:
        raise ValueError("invalid times")
    scale = d.get("scale", 1.0)
    day = d["day"]
    rise, set_ = d.get("rise", []), d.get("set", [])
    first = rise[0] if rise else day
    last = set_[-1] if set_ else day
    start = {"level": 0.0, "k": first["k"], **({"color": first["color"]} if "color" in first else {})}
    end = {"level": 0.0, "k": last["k"], **({"color": last["color"]} if "color" in last else {})}
    rs, ps, ss = (v * 60 for v in sp)
    t = (sec - hhmm(d["times"]["rise"]) * 60) % DAY_S
    if t < rs:
        phase, (level, k, rgb) = "rise", _track([(0.0, start)] + [(s["at"], s) for s in rise] + [(1.0, day)], t / rs)
    elif t < rs + ps:
        phase, level, k, rgb = "day", day["level"], day["k"], _rgb(day)
    elif t < rs + ps + ss:
        phase, (level, k, rgb) = "set", _track([(0.0, day)] + [(s["at"], s) for s in set_] + [(1.0, end)], (t - rs - ps) / ss)
    else:
        phase, level, k, rgb = "night", 0.0, end["k"], _rgb(end)
    return {"phase": phase, "level": level * scale, "k": k, "rgb": rgb}


def window_on(windows: list[list[str]], sec: float) -> bool:
    for on, off in windows:
        a, b = hhmm(on) * 60, hhmm(off) * 60
        if (sec - a) % DAY_S < (b - a) % DAY_S:
            return True
    return False


def windows_ok(windows: list[list[str]]) -> str | None:
    """None, or why the windows can't be run: empty, zero length or overlapping."""
    if not windows:
        return "no windows"
    marks = []
    for on, off in windows:
        a, b = hhmm(on), hhmm(off)
        if a == b:
            return f"{on} to {off} is empty"
        marks.append((a, (b - a) % 1440))
    for i, (a, la) in enumerate(marks):
        for b, lb in marks[i + 1:]:
            if (b - a) % 1440 < la or (a - b) % 1440 < lb:
                return "windows overlap"
    return None


def anchors(p: dict) -> list[int]:
    """Minutes of the day at which a device program changes on its own (its corners)."""
    if "daylight" in p:
        return sorted({hhmm(p["daylight"]["times"][a]) for a in ANCHORS})
    return sorted({hhmm(t) for w in p["window"] for t in w})


def next_change(p: dict, sec: float) -> float:
    """Seconds from sec until the program's next corner (always > 0)."""
    best = DAY_S
    for m in anchors(p):
        dt = (m * 60 - sec) % DAY_S
        best = min(best, dt if dt > 0 else DAY_S)
    return best


def render(kind: str, p: dict, sec: float, gain: float = 1.0, cct_range=(2700, 6500)) -> dict:
    """What an output of this kind is told (set fields) by a device program at sec."""
    if "window" in p:
        return {"on": window_on(p["window"], sec)}
    look = daylight(p["daylight"], sec)
    level = look["level"] * gain
    out: dict = {"on": level > 0, "level": round(level, 4)}
    if kind in ("cct", "rgbcct"):
        out["cct"] = min(max(look["k"], cct_range[0]), cct_range[1])
    if kind in ("rgb", "argb", "rgbcct"):
        out["color"] = look["rgb"]
    if kind == "rgbw":
        w = min(look["rgb"])
        out["color"] = [c - w for c in look["rgb"]]
        out["white"] = round(w / 255, 4)
    return out


# ---------------------------------------------------------------- vectors
VECTORS = Path(__file__).resolve().parent.parent / "examples" / "vectors" / "program-eval.json"


def _cases() -> list[dict]:
    cfg = json.loads((VECTORS.parent.parent / "config" / "aquarium.json").read_text())
    sky, co2 = cfg["programs"][0], cfg["programs"][1]
    late = {"id": "late", "daylight": {"times": {"rise": "20:00", "full": "21:00", "fade": "01:00", "off": "02:30"},
                                       "day": {"level": 0.7, "k": 3000}}}
    flat = {"id": "flat", "daylight": {"times": {"rise": "08:00", "full": "09:00", "fade": "09:00", "off": "10:00"},
                                       "scale": 0.5, "day": {"level": 1, "k": 6500, "color": [200, 220, 255]}}}
    night = {"id": "night", "window": [["22:00", "06:00"], ["12:00", "12:30"]]}
    times = ["00:00:00", "07:29:59", "07:30:00", "07:45:00", "08:07:30", "08:30:00", "09:00:00", "09:59:00",
             "10:00:00", "13:00:00", "18:00:00", "18:30:00", "19:03:00", "19:45:00", "20:42:00", "20:59:30",
             "21:00:00", "23:59:59"]
    cases = [{"program": sky, "at": t} for t in times]
    cases += [{"program": late, "at": t} for t in ["19:59:00", "20:30:00", "23:00:00", "01:45:00", "02:30:00", "03:00:00"]]
    cases += [{"program": flat, "at": t} for t in ["08:30:00", "09:00:00", "09:30:00", "10:00:00"]]
    cases += [{"program": co2, "at": t} for t in ["06:29:59", "06:30:00", "19:59:59", "20:00:00"]]
    cases += [{"program": night, "at": t} for t in ["21:59:59", "22:00:00", "03:00:00", "06:00:00", "12:15:00", "12:30:00"]]
    renders = [("cct", sky, "08:30:00", 1.0), ("argb", sky, "08:30:00", 0.6), ("rgbw", sky, "19:45:00", 1.0),
               ("white", sky, "13:00:00", 1.0), ("rgbcct", sky, "20:42:00", 1.0), ("relay", co2, "12:00:00", 1.0)]
    for kind, p, at, gain in renders:
        cases.append({"program": p, "at": at, "kind": kind, "gain": gain})
    return cases


def _sec(at: str) -> int:
    h, m, s = map(int, at.split(":"))
    return h * 3600 + m * 60 + s


def compute(case: dict) -> dict:
    p, sec = case["program"], _sec(case["at"])
    exp: dict = {"next_change_s": int(next_change(p, sec))}
    if "kind" in case:
        exp["render"] = render(case["kind"], p, sec, case.get("gain", 1.0))
    elif "window" in p:
        exp["on"] = window_on(p["window"], sec)
    else:
        look = daylight(p["daylight"], sec)
        exp.update(phase=look["phase"], level=round(look["level"], 4), k=look["k"], rgb=look["rgb"])
    return exp


def vectors() -> dict:
    return {"_about": "Generated by contracts/tools/program.py --write-vectors. Tolerances: level 0.002, k 3, rgb 1.",
            "cases": [{**c, "expect": compute(c)} for c in _cases()]}


if __name__ == "__main__":
    if "--write-vectors" in sys.argv:
        VECTORS.write_text(json.dumps(vectors(), indent=1) + "\n")
        print(f"wrote {VECTORS}")
