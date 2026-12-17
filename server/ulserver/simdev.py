"""A simulated node that speaks the device contract: enrolls with a ul_board blob's token,
connects over mutual TLS, applies config/set/live, answers commands.

It is the server track's stand-in for the firmware and doubles as a reference for
how a node is expected to behave (contracts/README.md "Connection sequence").
"""
import asyncio
import datetime as dt
import hashlib
import http.client
import json
import logging
import random
import socket
import ssl
import struct
import urllib.parse
from collections.abc import Awaitable, Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import aiomqtt
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID

from . import contracts

log = logging.getLogger("ul.sim")

DEFAULT_KIND = contracts.DEFAULT_KIND_FOR_TYPE
CAPS = contracts.CAPS_BY_KIND


def make_csr(device_id: str) -> tuple[bytes, str]:
    key = ec.generate_private_key(ec.SECP256R1())
    csr = (x509.CertificateSigningRequestBuilder()
           .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, device_id)]))
           .sign(key, hashes.SHA256()))
    kp = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    return kp, csr.public_bytes(serialization.Encoding.PEM).decode()


def _ctx(server_ca: str | None, check_hostname: bool = True) -> ssl.SSLContext:
    ctx = ssl.create_default_context(cadata=server_ca) if server_ca else ssl.create_default_context()
    ctx.check_hostname = check_hostname
    return ctx


class _HTTPS(http.client.HTTPSConnection):
    """HTTPS to a fixed IP while checking the certificate against the real host name."""

    def __init__(self, server: str, connect_ip: str | None, port: int, context: ssl.SSLContext):
        super().__init__(server, port, context=context, timeout=15)
        self._server, self._ip = server, connect_ip

    def connect(self) -> None:
        sock = socket.create_connection((self._ip or self._server, self.port), self.timeout)
        self.sock = self._context.wrap_socket(sock, server_hostname=self._server)


def app_version(image: bytes) -> str | None:
    """The version in an ESP-IDF app image's esp_app_desc_t (after the 24-byte image header and
    the first 8-byte segment header), or None if it isn't one."""
    if len(image) < 80 or image[0] != 0xE9 or struct.unpack_from("<I", image, 32)[0] != 0xABCD5432:
        return None
    return image[48:80].split(b"\0", 1)[0].decode(errors="replace")


def enroll(payload: dict, mac: str, connect_ip: str | None = None, https_port: int = 443) -> dict:
    prov, board = payload["provision"], payload["board"]
    key, csr = make_csr(prov["device_id"])
    req = {"device_id": prov["device_id"], "token": prov["token"], "csr": csr, "chip": board["chip"], "mac": mac,
           "fw": "0.0.1", "profile": f"{board['chip'].removeprefix('esp32')}-sim",
           "board_crc": contracts.ulboard().crc_hex(payload)}
    conn = _HTTPS(prov["server"], connect_ip, https_port, _ctx(prov.get("server_ca")))
    conn.request("POST", "/api/v1/enroll", json.dumps(req), {"Content-Type": "application/json"})
    r = conn.getresponse()
    body = json.loads(r.read())
    if r.status != 200:
        raise RuntimeError(f"enrollment failed: {r.status} {body}")
    return {"key": key.decode(), "cert": body["cert"], "chain": body["ca_chain"], "mqtt": body["mqtt"]}


@dataclass
class SimDevice:
    device_id: str
    board: dict[str, Any]
    cert_file: Path
    key_file: Path
    host: str
    port: int = 8883
    server_ca: str | None = None
    connect_ip: str | None = None
    board_crc: str = "00000000"
    mac: str = "02:00:00:00:00:01"
    outputs: list[dict] = field(default_factory=list)
    state: dict[str, dict] = field(default_factory=dict)
    last_seq: dict[str, int] = field(default_factory=dict)
    config_rev: int = 0
    config_error: str | None = None
    received: list[tuple[str, dict]] = field(default_factory=list)
    client: aiomqtt.Client | None = None
    connected: asyncio.Event = field(default_factory=asyncio.Event)
    fw: str = "0.0.1"
    profile: str | None = None  # default <chip>-sim; give a real one (c3-lights) to take real OTA images
    https_port: int = 443
    fetch: Callable[[str], Awaitable[bytes]] | None = None  # OTA download; default HTTPS like the firmware
    _ota_task: asyncio.Task | None = None
    _valve_tasks: dict[str, asyncio.Task] = field(default_factory=dict)
    _cycle_tasks: dict[str, asyncio.Task] = field(default_factory=dict)
    press_scale: float = 1.0  # tests shrink the servo's hold + release time
    programs: dict[str, dict] = field(default_factory=dict)  # config programs by id
    program_tick: float = 2.0  # seconds between program evaluations (as ul_program)
    clock: Callable[[], dt.datetime] | None = None  # local wall clock; default the host's local time
    _published: dict[str, tuple[float, dict]] = field(default_factory=dict)  # program-driven: last publish
    _fed: set[tuple[str, int, int]] = field(default_factory=set)  # feeder: (out, day, minute) already tried

    def __post_init__(self) -> None:
        self._apply_outputs(contracts.default_outputs(self.board))

    def t(self, kind: str, out: str | None = None) -> str:
        return f"ul/v1/d/{self.device_id}/{kind}" + (f"/{out}" if out else "")

    def _press_channel(self, out: dict) -> dict:
        return next(c for c in self.board["channels"] if c["id"] == out["channels"]["press"])

    def _apply_outputs(self, outs: list[dict]) -> None:
        self.outputs = [{**o, "caps": CAPS[o["kind"]]} for o in outs]
        for o in self.outputs:
            o.pop("modes", None)
            if o["kind"] == "cycle":  # as ul_info_encode: the press channel's modes
                o["modes"] = list(self._press_channel(o).get("modes", contracts.DEFAULT_MODES))
        keep = {o["key"] for o in self.outputs}
        self.state = {k: v for k, v in self.state.items() if k in keep}
        for o in self.outputs:
            self.state.setdefault(o["key"], {"on": False, **({"level": 1.0} if "level" in o["caps"] else {})})
            if o["kind"] == "solenoid":
                self.state[o["key"]].pop("level", None)
            if o["kind"] == "feeder":
                st = self.state[o["key"]]
                st.pop("level", None)
                slots = next((c.get("slots", 9) for c in self.board["channels"] if c["id"] == o["channels"]["motor"]), 9)
                st.setdefault("feeder", {"left": slots, "today": 0, "max_today": o.get("max_per_day", 1)})
                st["feeder"]["max_today"] = max(st["feeder"]["today"], min(o.get("max_per_day", 1), st["feeder"]["max_today"])) \
                    if st["feeder"]["today"] else o.get("max_per_day", 1)
            if o["kind"] == "cycle":
                st = self.state[o["key"]]
                st.pop("level", None)
                if st.get("mode") not in o["modes"]:
                    st["mode"] = o["modes"][0]
                if st.get("at") not in ["off", *o["modes"]]:
                    st["at"] = "off"

    def info(self) -> dict:
        d = {"v": 1, "id": self.device_id, "chip": self.board["chip"], "fw": self.fw,
             "profile": self.profile or f"{self.board['chip'].removeprefix('esp32')}-sim", "idf": "sim",
             "board": self.board["board"], "board_crc": self.board_crc, "mac": self.mac,
             "channels": self.board["channels"], "outputs": self.outputs, "config_rev": self.config_rev}
        if self.config_error:
            d["config_error"] = self.config_error
        return d

    async def pub(self, topic: str, payload: dict, schema: str, qos: int = 1, retain: bool = False) -> None:
        contracts.validate(schema, payload)
        assert self.client is not None
        await self.client.publish(topic, json.dumps(payload), qos=qos, retain=retain)

    async def publish_state(self, key: str, src: str | None = None, seq: int | None = None) -> None:
        st = {k: v for k, v in self.state[key].items() if not k.startswith("_")}
        if "feeder" in st:
            st["feeder"] = {k: v for k, v in st["feeder"].items() if not k.startswith("_")}
        src = src or self.state[key].get("_src", "device")
        seq = self.last_seq.get(key, 0) if seq is None else seq
        await self.pub(self.t("state", key), {**st, "src": src, "seq": seq}, "state", retain=True)

    def tls(self) -> ssl.SSLContext:
        ctx = _ctx(self.server_ca, check_hostname=self.connect_ip is None)
        ctx.load_cert_chain(self.cert_file, self.key_file)
        return ctx

    async def run(self, stop: asyncio.Event | None = None) -> None:
        will = aiomqtt.Will(self.t("status"), json.dumps({"online": False}), qos=1, retain=True)
        async with aiomqtt.Client(self.connect_ip or self.host, self.port, identifier=self.device_id,
                                  tls_context=self.tls(), will=will, keepalive=30, clean_session=True) as c:
            self.client = c
            await c.subscribe([(self.t("config"), 1), (self.t("set", "+"), 1), (self.t("live", "+"), 0), (self.t("cmd"), 1)])
            await self.pub(self.t("status"), {"online": True}, "status", retain=True)
            await self.pub(self.t("info"), self.info(), "info", retain=True)
            await self.pub(self.t("health"), self.health(), "health", qos=0)
            for o in self.outputs:
                await self.publish_state(o["key"])
            self.connected.set()
            reader = asyncio.create_task(self._read(c))
            ticker = asyncio.create_task(self._program_loop())
            try:
                if stop:
                    await stop.wait()
                    await self.pub(self.t("status"), {"online": False}, "status", retain=True)
                else:
                    await reader
            finally:
                reader.cancel()
                ticker.cancel()
                self.connected.clear()

    def health(self) -> dict:
        return {"uptime_s": 1, "heap_free": 200000, "heap_min": 180000, "rssi": -55, "ip": "192.168.1.200",
                "reset_reason": "poweron", "wifi_reconnects": 0, "mqtt_reconnects": 0}

    async def _read(self, c: aiomqtt.Client) -> None:
        async for m in c.messages:
            topic = str(m.topic)
            if not m.payload:
                if topic == self.t("config"):  # empty config = back to the default mapping
                    self.config_rev, self.config_error = 0, None
                    self._apply_outputs(contracts.default_outputs(self.board))
                    await self.pub(self.t("info"), self.info(), "info", retain=True)
                continue
            doc = json.loads(m.payload)
            self.received.append((topic, doc))
            parts = topic.split("/")
            kind = parts[4]
            try:
                if kind == "config":
                    await self._on_config(doc)
                elif kind in ("set", "live"):
                    await self._on_state(kind, parts[5], doc)
                elif kind == "cmd":
                    await self._on_cmd(doc)
            except contracts.ContractError as e:
                log.warning("bad %s from server: %s", kind, e)

    async def _on_config(self, doc: dict) -> None:
        contracts.validate("config", doc)
        errs = contracts.check_config(self.board, doc)
        if errs:
            self.config_error = errs[0][:200]
            await self.pub(self.t("evt"), {"type": "error", "code": "config_rejected", "detail": self.config_error}, "evt")
        else:
            self.config_error = None
            self.config_rev = doc["rev"]
            self.programs = {p["id"]: p for p in doc.get("programs", [])}
            self._apply_outputs(doc["outputs"])
        await self.pub(self.t("info"), self.info(), "info", retain=True)

    async def _on_state(self, kind: str, key: str, doc: dict) -> None:
        contracts.validate(kind, doc)
        if key not in self.state:
            await self.pub(self.t("evt"), {"type": "error", "code": "no_such_output", "out": key}, "evt")
            return
        if doc["seq"] <= self.last_seq.get(key, 0):
            return  # stale or already applied
        self.last_seq[key] = doc["seq"]
        out = next(o for o in self.outputs if o["key"] == key)
        caps = out["caps"]
        if out["kind"] == "feeder":
            return  # as ul_core: a feeder only feeds on its own schedule
        if kind == "set" and "program" in out:
            st = self.state[key]
            st["auto"] = bool(doc.get("auto"))
            st.pop("manual_until", None)
            if doc.get("auto") and doc.get("manual_until", 0) > self._unix():
                st["manual_until"] = doc["manual_until"]
            if st["auto"] and "manual_until" not in st:
                self.state[key]["_src"] = doc.get("src", "device")
                await self.publish_state(key)
                await self._program_step(force=True)  # the program decides the look, not this message
                return
        for f in ("on", "level", "cct", "color", "white", "effect", "mode"):
            if f in doc and (f == "on" or f in caps):
                if f == "mode" and doc[f] not in out["modes"]:
                    continue  # as ul_cycle_apply: a mode the appliance doesn't have is ignored
                self.state[key][f] = doc[f]
        self.state[key]["_src"] = doc.get("src", "device")
        log.info("%s %s -> %s", kind, key, self.state[key])
        await self.publish_state(key)
        if out["kind"] == "cycle":
            self._step(out)

    async def _on_cmd(self, doc: dict) -> None:
        contracts.validate("cmd", doc)
        ok, err = True, None
        if doc["op"] in ("pulse", "close"):
            out = next((o for o in self.outputs if o["key"] == doc["out"]), None)
            if out is None:
                ok, err = False, "no_such_output"
            elif out["kind"] != "solenoid":
                ok, err = False, "not_a_solenoid"
            elif doc["op"] == "pulse":
                await self._open(out, min(doc["ms"], out["max_on_ms"]))
            else:
                await self._close(out["key"])
        elif doc["op"] == "ota":
            if self._ota_task and not self._ota_task.done():
                ok, err = False, "ESP_ERR_INVALID_STATE"
            else:  # accepted: like ul_ota, no result until progress, success or failure
                self._ota_task = asyncio.create_task(self._ota(doc))
                return
        elif doc["op"] == "sync":
            out = next((o for o in self.outputs if o["key"] == doc["out"]), None)
            if out is None:
                ok, err = False, "no_such_output"
            elif out["kind"] != "cycle":
                ok, err = False, "not_a_cycle"
            elif (t := self._cycle_tasks.get(out["key"])) and not t.done():
                ok, err = False, "busy"
            elif doc["at"] not in ["off", *out["modes"]]:
                ok, err = False, "no_such_mode"
            else:  # as ul_cycle_sync: position and target, no presses
                st = self.state[out["key"]]
                st.update(at=doc["at"], on=doc["at"] != "off", _src=doc.get("src", "device"))
                if doc["at"] != "off":
                    st["mode"] = doc["at"]
                await self.publish_state(out["key"])
        elif doc["op"] in ("load", "clear_fault"):
            out = next((o for o in self.outputs if o["key"] == doc["out"]), None)
            if out is None:
                ok, err = False, "no_such_output"
            elif out["kind"] != "feeder":
                ok, err = False, "not_a_feeder"
            else:
                fs = self.state[out["key"]]["feeder"]
                if doc["op"] == "load":
                    fs["left"] = next((c.get("slots", 9) for c in self.board["channels"] if c["id"] == out["channels"]["motor"]), 9)
                else:
                    fs.pop("fault", None)
                fs.pop("skip", None)
                await self.publish_state(out["key"])
        elif doc["op"] == "selftest":
            ok, err = False, "unsupported"
        res = {"type": "cmd_result", "cmd_id": doc["id"], "ok": ok}
        if err:
            res["error"] = err
        await self.pub(self.t("evt"), res, "evt")


    # OTA, as ul_ota: download, check version and sha256, report progress, "restart" into it.
    async def _result(self, cid: str, ok: bool, error: str | None = None, progress: int | None = None) -> None:
        res: dict[str, Any] = {"type": "cmd_result", "cmd_id": cid, "ok": ok}
        if error:
            res["error"] = error
        if progress is not None:
            res["progress"] = progress
        await self.pub(self.t("evt"), res, "evt")

    def _https_get(self, url: str) -> bytes:
        u = urllib.parse.urlsplit(url)
        conn = _HTTPS(u.hostname or self.host, self.connect_ip, u.port or self.https_port, _ctx(self.server_ca))
        conn.request("GET", u.path)
        r = conn.getresponse()
        data = r.read()
        if r.status != 200:
            raise RuntimeError(f"HTTP {r.status}")
        return data

    async def _ota(self, doc: dict) -> None:
        cid = doc["id"]
        try:
            image = await (self.fetch(doc["url"]) if self.fetch else asyncio.to_thread(self._https_get, doc["url"]))
        except Exception as e:  # noqa: BLE001
            log.warning("ota download failed: %s", e)
            await self._result(cid, False, "download_failed")
            return
        if app_version(image) != doc["version"]:
            await self._result(cid, False, "version_mismatch")
            return
        for pct in range(10, 100, 10):
            await self._result(cid, True, progress=pct)
            await asyncio.sleep(0.01)
        if hashlib.sha256(image).hexdigest() != doc["sha256"]:
            await self._result(cid, False, "sha256_mismatch")
            return
        await self._result(cid, True)
        log.info("ota: restarting into %s", doc["version"])
        await asyncio.sleep(0.2)
        self.fw = doc["version"]
        await self.pub(self.t("status"), {"online": True}, "status", retain=True)
        await self.pub(self.t("info"), self.info(), "info", retain=True)

    # Valves, as ul_core: a pulse is clamped to max_on_ms and timed here; the valve reports on
    # with pulse_ms_left, then closes itself. close ends a run early (a no-op when closed).
    async def _open(self, out: dict, ms: int) -> None:
        key = out["key"]
        if (t := self._valve_tasks.get(key)) and not t.done():
            t.cancel()
        self.state[key].update(on=True, pulse_ms_left=ms)
        log.info("valve %s open for %d ms", key, ms)
        await self.publish_state(key)
        self._valve_tasks[key] = asyncio.get_running_loop().create_task(self._run_valve(key, ms))

    async def _run_valve(self, key: str, ms: int) -> None:
        await asyncio.sleep(ms / 1000)
        await self._close(key, timer=True)

    async def _close(self, key: str, timer: bool = False) -> None:
        t = self._valve_tasks.pop(key, None)
        if t and not t.done() and not timer:
            t.cancel()
        if self.state[key].get("on"):
            self.state[key]["on"] = False
            self.state[key].pop("pulse_ms_left", None)
            log.info("valve %s closed", key)
            await self.publish_state(key)

    # Cycle outputs, as ul_core + ul_servo: one press at a time (hold + release), counting
    # positions off -> modes[0] -> ... -> off, publishing state after each press.
    def _step(self, out: dict) -> None:
        t = self._cycle_tasks.get(out["key"])
        if t is None or t.done():
            self._cycle_tasks[out["key"]] = asyncio.get_running_loop().create_task(self._run_cycle(out))

    async def _run_cycle(self, out: dict) -> None:
        key, ch = out["key"], self._press_channel(out)
        positions = ["off", *out["modes"]]
        st = self.state[key]
        while st["at"] != (st["mode"] if st.get("on") else "off"):
            await asyncio.sleep((ch["hold_ms"] + ch.get("release_ms", 400)) / 1000 * self.press_scale)
            st["at"] = positions[(positions.index(st["at"]) + 1) % len(positions)]
            log.info("cycle %s pressed: now %s", key, st["at"])
            await self.publish_state(key)


    # Programs, as ul_program + ul_core: every tick, outputs that follow their program (auto,
    # not held) are told the program's look; publishes on on/off changes, big changes, or once a
    # minute. Feeders, as ul_feeder: each feed time once a day, within today's cap and 4 h apart.
    def _now(self) -> dt.datetime:
        return self.clock() if self.clock else dt.datetime.now().astimezone()

    def _unix(self) -> int:
        return int(self._now().timestamp())

    async def _program_loop(self) -> None:
        while True:
            try:
                await self._program_step()
                await self._feeder_step()
            except Exception:  # noqa: BLE001 - keep simulating
                log.exception("program tick failed")
            await asyncio.sleep(self.program_tick)

    async def _program_step(self, force: bool = False) -> None:
        r = contracts.program_tool()
        now = self._now()
        sec = now.hour * 3600 + now.minute * 60 + now.second
        for o in self.outputs:
            ref = o.get("program")
            st = self.state.get(o["key"])
            if not ref or st is None or not st.get("auto") or ref["id"] not in self.programs:
                continue
            if st.get("manual_until"):
                if st["manual_until"] > self._unix():
                    continue
                st.pop("manual_until")
                force = True
            want = r.render(o["kind"], self.programs[ref["id"]], sec, ref.get("gain", 1.0), tuple(o.get("cct_range", (2700, 6500))))
            if "level" in want and "level" not in o["caps"]:
                want.pop("level")
            st.update(want)
            st["_src"] = f"program:{ref['id']}"
            last_t, last = self._published.get(o["key"], (0.0, {}))
            big = abs(want.get("level", 0) - last.get("level", 0)) > 0.05 or want.get("on") != last.get("on")
            if force or big or now.timestamp() - last_t > 60:
                self._published[o["key"]] = (now.timestamp(), dict(want))
                await self.publish_state(o["key"])

    async def _feeder_step(self) -> None:
        now = self._now()
        day, minute = now.toordinal(), now.hour * 60 + now.minute
        for o in self.outputs:
            if o["kind"] != "feeder":
                continue
            fs = self.state[o["key"]]["feeder"]
            if fs.get("_day") != day:
                fs.update(_day=day, today=0, max_today=o.get("max_per_day", 1))
            for t in o.get("feed_times", []):
                m = int(t[:2]) * 60 + int(t[3:])
                if not 0 <= minute - m < 30 or (o["key"], day, m) in self._fed:
                    continue
                self._fed.add((o["key"], day, m))
                skip = ("fault" if fs.get("fault") else "empty" if fs["left"] == 0 else
                        "day_cap" if fs["today"] >= fs["max_today"] else
                        "too_soon" if fs.get("last") and self._unix() - fs["last"] < 4 * 3600 else None)
                if skip:
                    fs["skip"] = skip
                else:
                    fs.pop("skip", None)
                    fs.update(today=fs["today"] + 1, left=fs["left"] - 1, last=self._unix())
                    log.info("feeder %s fed (%d left)", o["key"], fs["left"])
                self.state[o["key"]]["_src"] = "device"
                await self.publish_state(o["key"])


def random_mac() -> str:
    return "02:" + ":".join(f"{random.randrange(256):02x}" for _ in range(5))


def now() -> str:
    return dt.datetime.now(dt.timezone.utc).isoformat()

