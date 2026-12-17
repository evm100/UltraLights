"""Feeder events for the feed log, from the state a feeder node reports (contracts state.feeder)."""
from typing import Any


def feeder_events(prev: dict[str, Any] | None, cur: dict[str, Any]) -> list[tuple[str, dict[str, Any]]]:
    """Log entries for a feeder's state change (the bridge records them): a feed started, a due
    feed skipped, a fault latched."""
    p, c = (prev or {}).get("feeder") or {}, cur.get("feeder") or {}
    ev: list[tuple[str, dict[str, Any]]] = []
    if c.get("last") and c.get("last") != p.get("last"):
        ev.append(("feeder_fed", {"at": c["last"], "today": c.get("today"), "left": c.get("left")}))
    if c.get("skip") and c.get("skip") != p.get("skip"):
        ev.append(("feeder_skipped", {"why": c["skip"], "today": c.get("today")}))
    if c.get("fault") and c.get("fault") != p.get("fault"):
        ev.append(("feeder_fault", {"fault": c["fault"]}))
    return ev
