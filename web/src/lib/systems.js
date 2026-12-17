// Systems (contracts/schemas/system): an aquarium panel groups a node's outputs by role.
// Pure helpers for the panel; tested in test/systems.test.js.
import { fmt, hhmm, resolveWhen } from "./program.js";

export const ROLES = {
  light: "Light", co2: "CO2", pump: "Pump", air: "Air", heater: "Heater", valve: "Valve", feeder: "Feeder", other: "Other",
};
export const ROLE_ORDER = ["light", "co2", "pump", "air", "heater", "valve", "other", "feeder"];
export const SYSTEM_KINDS = { aquarium: "Aquarium" };
export const LIGHT_PROGRAM_KINDS = ["white", "cct", "rgb", "rgbw", "rgbcct", "argb"];
export const TIMER_KINDS = ["relay", "solenoid"];

/** Roles an output of this kind can take in a system. */
export function rolesFor(kind) {
  if (kind === "feeder") return ["feeder"];
  if (LIGHT_PROGRAM_KINDS.includes(kind) || kind === "cycle") return ["light"];
  if (TIMER_KINDS.includes(kind)) return ["co2", "pump", "air", "heater", "valve", "other"];
  return [];
}

/** A sensible default role from the output's kind and name. */
export function guessRole(o) {
  const roles = rolesFor(o.kind);
  const n = (o.name || o.key || "").toLowerCase();
  for (const r of roles) if (n.includes(r)) return r;
  if (roles.includes("pump") && /filter|circ/.test(n)) return "pump";
  if (roles.includes("air") && /bubbl|stone/.test(n)) return "air";
  return roles[0] ?? null;
}

/** Member outputs with their live device view, in role order. */
export function membersOf(system, devices) {
  return system.doc.members
    .map((m) => {
      const d = devices[m.dev];
      return { ...m, d, o: d?.outputs.find((x) => x.key === m.out) };
    })
    .sort((a, b) => ROLE_ORDER.indexOf(a.role) - ROLE_ORDER.indexOf(b.role));
}

/**
 * What drives a program output now: "program" (following), "held" (a manual change, until a
 * time), "manual" (taken off its program), or null when it has no program.
 */
export function holdOf(o, nowS = Date.now() / 1000) {
  if (o?.program == null) return null;
  const s = o.state ?? o.desired ?? {};
  if (s.auto === false) return { mode: "manual" };
  if (s.manual_until && s.manual_until > nowS) return { mode: "held", until: s.manual_until };
  return { mode: "program" };
}

export function holdText(h, timeZone) {
  if (!h) return "";
  if (h.mode === "program") return "Following its program";
  if (h.mode === "manual") return "Manual: not following its program";
  const t = new Date(h.until * 1000).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit", timeZone: timeZone || undefined });
  return `Manual until ${t}, then back to its program`;
}

/** A timer program's windows as text, e.g. "06:30–20:00 (1 h before sunrise – 2 h after sunset starts)". */
export function windowText(doc, daylights) {
  return (doc.window?.windows ?? []).map((w) => {
    const on = resolveWhen(w.on, daylights), off = resolveWhen(w.off, daylights);
    const rel = [w.on, w.off].some((x) => typeof x !== "string") ? ` (${whenText(w.on)} – ${whenText(w.off)})` : "";
    return `${on ?? "?"}–${off ?? "?"}${rel}`;
  });
}

const AT_NAMES = { rise: "sunrise", full: "full day", fade: "sunset starts", off: "dark" };
export function whenText(w) {
  if (typeof w === "string") return w;
  const m = w.offset_min ?? 0;
  if (!m) return `at ${AT_NAMES[w.at]}`;
  const a = Math.abs(m), span = a % 60 ? (a >= 60 ? `${Math.floor(a / 60)} h ${a % 60} min` : `${a} min`) : `${a / 60} h`;
  return `${span} ${m < 0 ? "before" : "after"} ${AT_NAMES[w.at]}`;
}

/** Minutes the timer is on per day. */
export function onMinutes(doc, daylights) {
  let total = 0;
  for (const w of doc.window?.windows ?? []) {
    const a = resolveWhen(w.on, daylights), b = resolveWhen(w.off, daylights);
    if (a && b) total += (((hhmm(b) - hhmm(a)) % 1440) + 1440) % 1440;
  }
  return total;
}

export const FAULTS = {
  not_at_park: "The rotor isn't at its park position. Check nothing is jammed, then clear the fault.",
  switch_stuck: "The home switch reads pressed all the time. Check its wiring, then clear the fault.",
  park_not_found: "The rotor turned a full circle without finding home. Check the switch and the drive.",
  lost_steps: "The rotor slipped (a jam or a weak motor). Check the pellets aren't caking.",
  motor: "The motor driver reported a problem. Check the power and the driver.",
  storage: "The node couldn't save the feed count, so it won't feed. Restart the node.",
};
export const SKIPS = {
  empty: "Skipped: the revolver is empty. Refill it and press Loaded.",
  fault: "Skipped: the feeder has a fault.",
  day_cap: "Skipped: today's feeds are used up.",
  too_soon: "Skipped: too soon after the last feed.",
  busy: "Skipped: the feeder was busy.",
};

/** The next feed time after now (minutes after midnight, local), or null. */
export function nextFeed(times, nowMin) {
  if (!times?.length) return null;
  const ms = times.map(hhmm).sort((a, b) => a - b);
  return fmt(ms.find((m) => m > nowMin) ?? ms[0]);
}

export function logText(e) {
  const d = e.detail ?? {};
  switch (e.action) {
    case "feeder_fed": return `Fed (${d.today ?? "?"} today, ${d.left ?? "?"} left)`;
    case "feeder_skipped": return SKIPS[d.why] ?? `Skipped (${d.why})`;
    case "feeder_fault": return d.fault ? `Fault: ${d.fault.replaceAll("_", " ")}` : "Fault cleared";
    case "feeder_loaded": return "Revolver loaded";
    case "feeding_changed": return `Schedule: ${(d.feed_times ?? []).join(", ") || "none"}, at most ${d.max_per_day}/day`;
    default: return e.action;
  }
}
