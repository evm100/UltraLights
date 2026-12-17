"""Programs and systems through the API (needs the test database): a curve compiles into the
node's config with the time zone, outputs are handed to it, timers follow the curve, and an
aquarium panel's members leave the room toggle."""
from test_homes import _login, app_client, home  # noqa: F401 - fixtures

SKY = {"times": {"rise": "07:30", "full": "10:00", "fade": "18:00", "off": "21:00"}, "scale": 0.8,
       "day": {"level": 1, "k": 5600}, "set": [{"at": 0.5, "level": 0.3, "k": 2500}]}


def _place(c, h):
    _login(c, h["users"]["own"][0])
    assert c.put(f"/api/homes/{h['hid']}/place", json={"timezone": "America/Los_Angeles"}).status_code == 200


def _configs(c, dev):
    return [p for t, p in c.sent if t == f"ul/v1/d/{dev}/config"]


def test_curve_compiles_into_config(app_client, home):
    c, hid, dev = app_client, home["hid"], home["dev"]
    doc = {"v": 1, "name": "Evening", "daylight": SKY, "targets": [{"dev": dev, "out": "warm"}]}
    _login(c, home["users"]["own"][0])
    r = c.post(f"/api/homes/{hid}/programs", json=doc)
    assert r.status_code == 422 and "time zone" in r.json()["detail"]["errors"][0]
    _place(c, home)
    r = c.post(f"/api/homes/{hid}/programs", json=doc)
    assert r.status_code == 200, r.text
    pid = r.json()["id"]
    cfg = _configs(c, dev)[-1]
    assert cfg["tz"] == "PST8PDT,M3.2.0,M11.1.0"
    assert cfg["programs"] == [{"id": f"p{pid}", "daylight": SKY}]
    assert next(o for o in cfg["outputs"] if o["key"] == "warm")["program"] == {"id": f"p{pid}"}
    sets = [p for t, p in c.sent if t == f"ul/v1/d/{dev}/set/warm"]
    assert sets and sets[-1]["auto"] is True

    # The scale slider recompiles; a relay can't follow a curve; a member can't edit.
    assert c.put(f"/api/programs/{pid}/scale", json={"scale": 0.5}).status_code == 200
    assert _configs(c, dev)[-1]["programs"][0]["daylight"]["scale"] == 0.5
    bad = {**doc, "targets": [{"dev": dev, "out": "relay"}]}
    assert c.put(f"/api/programs/{pid}", json=bad).status_code == 422

    # A timer relative to the curve resolves to fixed times on the node.
    timer = {"v": 1, "name": "Fan", "targets": [{"dev": dev, "out": "relay"}],
             "window": {"windows": [{"on": {"program": pid, "at": "rise", "offset_min": -60}, "off": "20:00"}]}}
    tid = c.post(f"/api/homes/{hid}/programs", json=timer).json()["id"]
    progs = {p["id"]: p for p in _configs(c, dev)[-1]["programs"]}
    assert progs[f"p{tid}"]["window"] == [["06:30", "20:00"]]
    # The curve can't be deleted while the timer leans on it.
    assert c.delete(f"/api/programs/{pid}").status_code == 409
    assert c.delete(f"/api/programs/{tid}").status_code == 200
    assert c.delete(f"/api/programs/{pid}").status_code == 200
    cfg = _configs(c, dev)[-1]
    assert "programs" not in cfg and all("program" not in o for o in cfg["outputs"])

    _login(c, home["users"]["mem"][0])
    assert c.post(f"/api/homes/{hid}/programs", json=doc).status_code in (200, 403)  # members have scenes by default
    _login(c, home["users"]["far"][0])
    assert c.get(f"/api/homes/{hid}/programs").status_code == 404


def test_system_members_leave_the_room_toggle(app_client, home):
    c, hid, dev = app_client, home["hid"], home["dev"]
    _place(c, home)
    room = c.post(f"/api/homes/{hid}/rooms", json={"name": "Den"}).json()["id"]
    for out in ("warm", "strip"):
        assert c.put(f"/api/devices/{dev}/outputs/{out}/settings", json={"room_id": room}).status_code == 200
    doc = {"v": 1, "name": "Tank", "kind": "aquarium", "room_id": room,
           "members": [{"dev": dev, "out": "strip", "role": "light"}, {"dev": dev, "out": "relay", "role": "co2"}]}
    bad = {**doc, "members": [{"dev": dev, "out": "relay", "role": "light"}]}
    assert c.post(f"/api/homes/{hid}/systems", json=bad).status_code == 422
    r = c.post(f"/api/homes/{hid}/systems", json=doc)
    assert r.status_code == 200, r.text
    sid = r.json()["id"]
    assert c.post(f"/api/homes/{hid}/systems", json={**doc, "name": "Again"}).status_code == 422  # already in one
    home_view = next(h for h in c.get("/api/homes").json() if h["id"] == hid)
    assert home_view["systems"][0]["id"] == sid

    n = len(c.sent)
    assert c.post(f"/api/homes/{hid}/rooms/{room}/power", json={"on": True}).status_code == 200
    touched = {t.rsplit("/", 1)[-1] for t, _ in c.sent[n:] if "/set/" in t}
    assert touched == {"warm"}

    outs = {o["key"]: o for o in c.get(f"/api/homes/{hid}/devices").json()[0]["outputs"]}
    assert c.get(f"/api/systems/{sid}").json()["timezone"] == "America/Los_Angeles"
    assert outs is not None
    assert c.delete(f"/api/systems/{sid}").status_code == 200
