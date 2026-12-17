"""Programs without a database: the shared vectors, compiling node configs, hold times,
checking documents, time zones for the device, and the set path for program outputs."""
import asyncio
import datetime as dt
import json
from zoneinfo import ZoneInfo

import pytest
from conftest import CONTRACTS

from ulserver import contracts, programs as pg
from ulserver.control import Control, OutputInfo
from ulserver.feeders import feeder_events

UTC = dt.timezone.utc
AQUARIUM = json.loads((CONTRACTS / "examples/config/aquarium.json").read_text())
SKY_DOC = json.loads((CONTRACTS / "examples/program/aquarium-sky.json").read_text())
CO2_DOC = json.loads((CONTRACTS / "examples/program/co2-with-lights.json").read_text())


def test_vectors_match_the_reference():
    r = pg.ref()
    for c in json.loads((CONTRACTS / "examples/vectors/program-eval.json").read_text())["cases"]:
        assert r.compute(c) == c["expect"], c


def test_compose_lays_programs_over_the_map():
    outs = [o for o in AQUARIUM["outputs"]]
    base = [{k: v for k, v in o.items() if k != "program"} for o in outs]
    docs = {3: SKY_DOC, 4: CO2_DOC}
    got, used, tz = pg.compose(base, docs, {3: True, 4: True}, "ul-1a2b3c", "PST8PDT,M3.2.0,M11.1.0")
    by = {o["key"]: o for o in got}
    assert by["tank"]["program"] == {"id": "p3"}
    assert by["tank_rgb"]["program"] == {"id": "p3", "gain": 0.6}
    assert by["co2"]["program"] == {"id": "p4"}
    assert "program" not in by["pump"]
    # The timer's times are resolved against the curve: rise 07:30 - 60 min, fade 18:00 + 120 min.
    assert used[1] == {"id": "p4", "window": [["06:30", "20:00"]]}
    assert used[0]["daylight"] == SKY_DOC["daylight"]
    assert tz == "PST8PDT,M3.2.0,M11.1.0"
    cfg = pg.build_config(7, got, used, tz)
    assert contracts.check_config(json.loads((CONTRACTS / "examples/board/fish-tank.json").read_text()), cfg) == []
    # A disabled program drops its references; another node gets nothing; tz only when needed.
    got, used, tz = pg.compose(base, docs, {3: False, 4: True}, "ul-1a2b3c", "UTC0")
    assert [p["id"] for p in used] == ["p4"] and "program" not in {o["key"]: o for o in got}["tank"]
    got, used, tz = pg.compose([b for b in base if b["kind"] != "feeder"], docs, {}, "ul-ffffff", "UTC0")
    assert used == [] and tz is None
    # A feeder with feed times needs the time zone even without programs.
    _, _, tz = pg.compose(base, {}, {}, "ul-1a2b3c", "UTC0")
    assert tz == "UTC0"


def test_hold_until_the_next_corner_at_most_3h():
    p = AQUARIUM["programs"][0]  # rise 07:30, full 10:00, fade 18:00, off 21:00
    z = ZoneInfo("America/Vancouver")
    at = lambda h, m: dt.datetime(2026, 7, 1, h, m, tzinfo=z)  # noqa: E731
    assert pg.hold_until(p, z, at(8, 0)) == int(at(10, 0).timestamp())       # next corner: full
    assert pg.hold_until(p, z, at(12, 0)) == int(at(15, 0).timestamp())      # fade is 6 h away: 3 h
    assert pg.hold_until(p, z, at(20, 30)) == int(at(21, 0).timestamp())     # off
    assert pg.hold_until(p, z, at(23, 0)) == int(at(23, 0).timestamp()) + 3 * 3600  # night: 3 h
    assert pg.hold_until(p, z, at(12, 0), minutes=30) == int(at(12, 30).timestamp())


def test_check_documents():
    outs = {("ul-1a2b3c", "tank"): pg.OutRef("cct", 1), ("ul-1a2b3c", "tank_rgb"): pg.OutRef("argb", 1),
            ("ul-1a2b3c", "co2"): pg.OutRef("relay", 1), ("ul-1a2b3c", "pump"): pg.OutRef("relay", 1),
            ("ul-0d0e0f", "bed"): pg.OutRef("white", 2)}
    assert pg.check(SKY_DOC, None, 1, outs, {}, {}) == []
    assert pg.check(CO2_DOC, None, 1, outs, {3: SKY_DOC}, {3: True}) == []
    errs = pg.check(CO2_DOC, None, 1, outs, {}, {})
    assert any("not a daylight curve" in e for e in errs)
    bad = json.loads(json.dumps(SKY_DOC))
    bad["daylight"]["times"]["full"] = "07:30"  # zero-length rise
    assert any("order round the clock" in e for e in pg.check(bad, None, 1, outs, {}, {}))
    bad = json.loads(json.dumps(SKY_DOC))
    bad["daylight"]["rise"] = list(reversed(bad["daylight"]["rise"]))
    assert any("increasing order" in e for e in pg.check(bad, None, 1, outs, {}, {}))
    relay_on_curve = {**SKY_DOC, "targets": [{"dev": "ul-1a2b3c", "out": "co2"}]}
    assert any("drives a light" in e for e in pg.check(relay_on_curve, None, 1, outs, {}, {}))
    other_home = {**SKY_DOC, "targets": [{"dev": "ul-0d0e0f", "out": "bed"}]}
    assert any("not an output of this home" in e for e in pg.check(other_home, None, 1, outs, {}, {}))
    # An output follows one enabled program.
    assert any("already follows" in e for e in pg.check(SKY_DOC, None, 1, outs, {9: SKY_DOC}, {9: True}))
    assert pg.check(SKY_DOC, None, 1, outs, {9: SKY_DOC}, {9: False}) == []
    overlap = {"v": 1, "name": "x", "targets": [{"dev": "ul-1a2b3c", "out": "pump"}],
               "window": {"windows": [{"on": "08:00", "off": "12:00"}, {"on": "11:00", "off": "13:00"}]}}
    assert any("overlap" in e for e in pg.check(overlap, None, 1, outs, {}, {}))
    gain_on_timer = {**CO2_DOC, "targets": [{"dev": "ul-1a2b3c", "out": "co2", "gain": 0.5}]}
    assert any("gain" in e for e in pg.check(gain_on_timer, None, 1, outs, {3: SKY_DOC}, {3: True}))


def test_posix_tz():
    assert pg.posix_tz("America/Los_Angeles") == "PST8PDT,M3.2.0,M11.1.0"
    assert pg.posix_tz("UTC") == "UTC0"
    assert pg.posix_tz("Asia/Kolkata") == "IST-5:30"
    assert pg.posix_tz("Mars/Olympus") is None
    assert pg.posix_tz(None) is None


def test_feeder_events():
    idle = {"on": False, "feeder": {"left": 9, "today": 0, "max_today": 1}, "seq": 0}
    fed = {"on": False, "feeder": {"left": 8, "today": 1, "max_today": 1, "last": 1763600000}, "seq": 0}
    assert feeder_events(idle, fed) == [("feeder_fed", {"at": 1763600000, "today": 1, "left": 8})]
    assert feeder_events(fed, fed) == []
    skipped = {**fed, "feeder": {**fed["feeder"], "skip": "day_cap"}}
    assert feeder_events(fed, skipped) == [("feeder_skipped", {"why": "day_cap", "today": 1})]
    fault = {**fed, "feeder": {**fed["feeder"], "fault": "switch_stuck"}}
    assert feeder_events(None, fault)[-1] == ("feeder_fault", {"fault": "switch_stuck"})


def test_set_on_a_program_output():
    sent = []

    async def publish(topic, payload, schema=None, qos=0, retain=False):
        contracts.validate(schema, payload)
        sent.append(payload)

    c = Control(publish)
    key = ("ul-1a2b3c", "tank")
    c.outputs[key] = OutputInfo(node_id=1, home_id=1, kind="cct", caps=["onoff", "level", "cct"],
                                meta={"cct_range": [2700, 6500]}, dev=key[0])
    c.outputs[("ul-1a2b3c", "feeder")] = OutputInfo(node_id=1, home_id=1, kind="feeder", caps=["feed"], meta={}, dev=key[0])
    pg.INDEX.follow[key] = pg.Follow(3, AQUARIUM["programs"][0], "America/Vancouver")
    try:
        noon = dt.datetime(2026, 7, 1, 12, 0, tzinfo=ZoneInfo("America/Vancouver"))
        p = asyncio.run(c.set(*key, {"on": False}, "ui:1", now=noon))
        assert p["auto"] is True and p["manual_until"] == int(noon.timestamp()) + 3 * 3600 and p["on"] is False
        p = asyncio.run(c.set(*key, {"auto": True}, "ui:1", now=noon))
        assert p["auto"] is True and "manual_until" not in p
        p = asyncio.run(c.set(*key, {"level": 0.2, "hold_min": 45}, "ui:1", now=noon))
        assert p["manual_until"] == int(noon.timestamp()) + 45 * 60
        p = asyncio.run(c.set(*key, {"auto": False, "on": True}, "ui:1", now=noon))
        assert p["auto"] is False and "manual_until" not in p
        assert c.outputs[key].desired["auto"] is False
    finally:
        pg.INDEX.follow.pop(key, None)
    # Not following anything: auto is dropped.
    p = asyncio.run(c.set(*key, {"on": True, "auto": True}, "ui:1"))
    assert "auto" not in p
    # A feeder is never set.
    with pytest.raises(Exception) as e:
        asyncio.run(c.set("ul-1a2b3c", "feeder", {"on": True}, "ui:1"))
    assert getattr(e.value, "code", "") == "not_settable"


def test_default_timezone_is_los_angeles(monkeypatch):
    from ulserver.config import Settings
    monkeypatch.delenv("UL_DEFAULT_TIMEZONE", raising=False)
    zone = Settings().default_timezone
    assert zone == "America/Los_Angeles" and pg.posix_tz(zone) == "PST8PDT,M3.2.0,M11.1.0"
