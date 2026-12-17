"""MQTT bridge: the server's only connection to devices.

Inbound (info, status, state/+, evt, health) is validated against the contract,
stored, and fanned out to browsers. Outbound payloads are validated before they
are published (see publish()). Runs inside the API process.
"""
import asyncio
import collections
import datetime as dt
import json
import logging
import re
import secrets
import ssl
from typing import TYPE_CHECKING, Any

import aiomqtt
from sqlalchemy import delete, select
from sqlalchemy.ext.asyncio import AsyncSession, async_sessionmaker

from . import contracts, ota
from . import programs as pg
from .config import Settings
from .feeders import feeder_events
from .hub import Hub
from .models import AuditLog, Node, Output
from .views import target

if TYPE_CHECKING:
    from .control import Control

log = logging.getLogger("ul.bridge")

TOPIC_RE = re.compile(r"^ul/v1/d/(ul-[0-9a-f]{6})/(info|status|evt|health|state/([a-z][a-z0-9_]{0,15}))$")
SUBSCRIPTIONS = ["info", "status", "state/+", "evt", "health"]


def tls_context(s: Settings) -> ssl.SSLContext:
    ctx = ssl.create_default_context(cafile=s.mqtt_ca_file) if s.mqtt_ca_file else ssl.create_default_context()
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(s.pki_dir / "ul-server.crt", s.pki_dir / "ul-server.key")
    if not s.mqtt_check_hostname:
        ctx.check_hostname = False
    return ctx


class NotConnected(RuntimeError):
    pass


class Bridge:
    def __init__(self, settings: Settings, hub: Hub, sm: async_sessionmaker[AsyncSession]):
        self.s = settings
        self.hub = hub
        self.sm = sm
        self.control: "Control | None" = None
        self.client: aiomqtt.Client | None = None
        self.connected = asyncio.Event()
        self.cmd_waiters: dict[str, asyncio.Future] = {}
        self.contract_errors: dict[str, collections.deque] = collections.defaultdict(lambda: collections.deque(maxlen=10))
        self._stop = False

    # ---------- outbound ----------
    async def publish(self, topic: str, payload: dict[str, Any] | None, *, schema: str | None, qos: int, retain: bool) -> None:
        """payload None clears a retained topic. Otherwise it must match the contract."""
        if payload is not None and schema:
            contracts.validate(schema, payload)
        if self.client is None or not self.connected.is_set():
            raise NotConnected("broker not connected")
        data = b"" if payload is None else json.dumps(payload, separators=(",", ":")).encode()
        await self.client.publish(topic, data, qos=qos, retain=retain)

    # ---------- connection loop ----------
    async def run(self) -> None:
        backoff = 1.0
        while not self._stop:
            try:
                async with aiomqtt.Client(
                    self.s.mqtt_host,
                    self.s.mqtt_port,
                    # The ACL keys on the certificate CN (ul-server); the client id only has to be
                    # unique, so a second instance (tests, a restart overlap) can't kick this one off.
                    identifier=f"ul-server-{secrets.token_hex(4)}",
                    tls_context=tls_context(self.s),
                    keepalive=30,
                    clean_session=True,
                ) as client:
                    self.client = client
                    await client.subscribe([(f"ul/v1/d/+/{t}", 1) for t in SUBSCRIPTIONS])
                    self.connected.set()
                    backoff = 1.0
                    log.info("connected to %s:%s", self.s.mqtt_host, self.s.mqtt_port)
                    async for msg in client.messages:
                        try:
                            await self.handle(str(msg.topic), bytes(msg.payload or b""))
                        except Exception:  # noqa: BLE001 - one bad message must not kill the bridge
                            log.exception("error handling %s", msg.topic)
            except aiomqtt.MqttError as e:
                log.warning("broker connection lost: %s; retrying in %.0fs", e, backoff)
            except (OSError, ssl.SSLError) as e:
                log.warning("cannot reach broker: %s; retrying in %.0fs", e, backoff)
            finally:
                self.connected.clear()
                self.client = None
            if self._stop:
                break
            await asyncio.sleep(backoff)
            backoff = min(backoff * 2, 30.0)

    def stop(self) -> None:
        self._stop = True

    # ---------- inbound ----------
    def _contract_error(self, dev: str, topic: str, err: str) -> None:
        log.warning("contract violation from %s on %s: %s", dev, topic, err)
        self.contract_errors[dev].append({"at": dt.datetime.now(dt.timezone.utc).isoformat(), "topic": topic, "error": err})

    async def handle(self, topic: str, payload: bytes) -> None:
        m = TOPIC_RE.match(topic)
        if not m:
            return
        dev, kind, out = m.group(1), m.group(2), m.group(3)
        if not payload:
            return  # a cleared retained message
        try:
            doc = json.loads(payload)
        except ValueError:
            self._contract_error(dev, topic, "not JSON")
            return
        schema = "state" if kind.startswith("state/") else kind
        try:
            contracts.validate(schema, doc)
        except contracts.ContractError as e:
            self._contract_error(dev, topic, str(e))
            return
        async with self.sm() as db:
            node = (await db.execute(select(Node).where(Node.device_id == dev))).scalar_one_or_none()
            if node is None:
                log.info("message from unknown device %s ignored", dev)
                return
            now = dt.datetime.now(dt.timezone.utc)
            if schema == "status":
                node.online = doc["online"]
                node.last_seen = now
                await db.commit()
                await self._push_device(db, node)
            elif schema == "info":
                await self._on_info(db, node, doc, now)
            elif schema == "state":
                o = (await db.execute(select(Output).where(Output.node_id == node.id, Output.key == out))).scalar_one_or_none()
                if o is None:
                    return
                if o.kind == "feeder":
                    for action, detail in feeder_events(o.actual, doc):
                        db.add(AuditLog(src="device", action=action, target=f"{dev}/{out}"[:64], detail=detail))
                o.actual, o.actual_at = doc, now
                node.last_seen = now
                await db.commit()
                self.hub.broadcast_output({"t": "state", "dev": dev, "out": out, "state": doc,
                                           "at": int(now.timestamp() * 1000)}, target(node, o))
            elif schema == "health":
                node.health = doc
                node.last_seen = now
                await db.commit()
                self.hub.broadcast_admin({"t": "health", "dev": dev, "health": doc})
            elif schema == "evt":
                if doc["type"] == "cmd_result":
                    fut = self.cmd_waiters.get(doc["cmd_id"])
                    if fut and not fut.done() and "progress" not in doc:
                        fut.set_result(doc)
                    if await ota.on_cmd_result(db, node, doc):
                        await db.commit()
                if doc["type"] == "error" or (doc["type"] == "cmd_result" and not doc["ok"]):
                    db.add(AuditLog(src="device", action="device_error", target=dev, detail=doc))
                    await db.commit()
                self.hub.broadcast_admin({"t": "evt", "dev": dev, "evt": doc})

    async def _on_info(self, db: AsyncSession, node: Node, doc: dict, now: dt.datetime) -> None:
        if doc["id"] != node.device_id:
            self._contract_error(node.device_id, "info", f"info.id {doc['id']} does not match topic")
            return
        is_bridge = "bridge" in doc
        if is_bridge != (node.kind == "bridge"):
            self._contract_error(node.device_id, "info", f"device sent {'bridge' if is_bridge else 'node'} info, it is a {node.kind}")
            return
        if not is_bridge and doc["chip"] != node.chip:
            self._contract_error(node.device_id, "info", f"device reports {doc['chip']}, node is {node.chip}")
        node.info = doc
        node.last_seen = now
        if not is_bridge:
            await ota.on_info(db, node, doc)
        existing = {o.key: o for o in (await db.execute(select(Output).where(Output.node_id == node.id))).scalars()}
        meta_keys = ("part", "source", "leds", "reachable") if is_bridge else ("cct_range", "pixels", "max_level", "max_on_ms", "modes", "channels")
        seen = set()
        for od in doc["outputs"]:
            seen.add(od["key"])
            o = existing.get(od["key"])
            if o is None:
                o = Output(node_id=node.id, key=od["key"], kind=od["kind"], name=od.get("name", ""))
                db.add(o)
            o.kind = od["kind"]
            o.caps = od["caps"]
            prev = o.meta or {}
            meta = {k: od[k] for k in meta_keys if k in od}
            if od.get("name"):
                # A node's names come from the server's own config, so they always win. A bridge names
                # its parts from the agent's config; an admin rename here sticks until the agent's name changes.
                if not is_bridge or not o.name or o.name == prev.get("info_name") or od["name"] != prev.get("info_name"):
                    o.name = od["name"]
                if is_bridge:
                    meta["info_name"] = od["name"]
            o.meta = meta
        stale = [k for k in existing if k not in seen]
        if stale:
            await db.execute(delete(Output).where(Output.node_id == node.id, Output.key.in_(stale)))
        await db.commit()
        if self.control:
            await self.control.load_node(db, node)
            await self._hand_over(node)
        await self._push_device(db, node)

    async def _hand_over(self, node: Node) -> None:
        """Outputs that follow a program but were never told so (they appeared after the program
        was saved, e.g. a node reporting for the first time) get set auto: true."""
        assert self.control is not None
        for (dev, out), _f in list(pg.INDEX.follow.items()):
            if dev != node.device_id:
                continue
            o = self.control.outputs.get((dev, out))
            if o is not None and "auto" not in o.desired:
                try:
                    await self.control.set(dev, out, {"auto": True}, "device")
                except Exception as e:  # noqa: BLE001 - best effort; the next sync retries
                    log.info("hand-over of %s/%s to its program failed: %s", dev, out, e)

    async def _push_device(self, db: AsyncSession, node: Node) -> None:
        outs = list((await db.execute(select(Output).where(Output.node_id == node.id))).scalars())
        self.hub.broadcast_device(node, outs)
