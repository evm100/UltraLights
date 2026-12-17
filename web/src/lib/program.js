// Programs (contracts/schemas/program): daylight curves and timers, evaluated exactly as
// contracts/tools/program.py does (tested against examples/vectors/program-eval.json), so the
// editor's preview is what the node will do.
import { kelvinToRgb } from "./color.js";

export const DAY_S = 86400;
export const ANCHORS = ["rise", "full", "fade", "off"];

export const hhmm = (s) => Number(s.slice(0, 2)) * 60 + Number(s.slice(3, 5));
export const fmt = (m) => {
  m = ((Math.round(m) % 1440) + 1440) % 1440;
  return `${String(Math.floor(m / 60)).padStart(2, "0")}:${String(m % 60).padStart(2, "0")}`;
};
const roundHalfUp = (v) => Math.floor(v + 0.5);
const mod = (a, n) => ((a % n) + n) % n;

/** Monotone cubic (Fritsch-Carlson) through the points, with flat ends. */
export function mono(xs, ys, x) {
  const n = xs.length;
  if (n === 1) return ys[0];
  const d = [];
  for (let i = 0; i < n - 1; i++) d.push((ys[i + 1] - ys[i]) / (xs[i + 1] - xs[i]));
  const m = new Array(n).fill(0);
  for (let i = 1; i < n - 1; i++) m[i] = d[i - 1] * d[i] <= 0 ? 0 : (d[i - 1] + d[i]) / 2;
  for (let i = 0; i < n - 1; i++) {
    if (d[i] === 0) { m[i] = 0; m[i + 1] = 0; continue; }
    const a = m[i] / d[i], b = m[i + 1] / d[i], s = a * a + b * b;
    if (s > 9) { const t = 3 / Math.sqrt(s); m[i] = t * a * d[i]; m[i + 1] = t * b * d[i]; }
  }
  let i = 0;
  while (i < n - 2 && x > xs[i + 1]) i++;
  const h = xs[i + 1] - xs[i];
  const t = Math.min(Math.max((x - xs[i]) / h, 0), 1), t2 = t * t, t3 = t2 * t;
  return (2 * t3 - 3 * t2 + 1) * ys[i] + (t3 - 2 * t2 + t) * h * m[i] + (-2 * t3 + 3 * t2) * ys[i + 1] + (t3 - t2) * h * m[i + 1];
}

const rgbOf = (look) => (look.color ? [...look.color] : kelvinToRgb(look.k));

/** [rise ramp, day, set ramp] in minutes, or null when the times aren't a valid day. */
export function spans(times) {
  const m = ANCHORS.map((a) => hhmm(times[a]));
  const r = mod(m[1] - m[0], 1440), p = mod(m[2] - m[1], 1440), s = mod(m[3] - m[2], 1440);
  return r < 1 || s < 1 || r + p + s > 1439 ? null : [r, p, s];
}

export const stopsOk = (stops = []) =>
  stops.every((s, i) => s.at > 0 && s.at < 1 && (i === 0 || s.at > stops[i - 1].at));

function track(points, f) {
  const xs = points.map((p) => p[0]);
  const level = mono(xs, points.map((p) => p[1].level), f);
  const mired = mono(xs, points.map((p) => 1e6 / p[1].k), f);
  const rgbs = points.map((p) => rgbOf(p[1]));
  const rgb = [0, 1, 2].map((i) => Math.max(0, Math.min(255, roundHalfUp(mono(xs, rgbs.map((c) => c[i]), f)))));
  return [Math.min(Math.max(level, 0), 1), roundHalfUp(1e6 / mired), rgb];
}

/** The look at sec seconds after local midnight: {phase, level (after scale), k, rgb}. */
export function daylight(d, sec) {
  const sp = spans(d.times);
  if (!sp) throw new Error("invalid times");
  const scale = d.scale ?? 1, day = d.day, rise = d.rise ?? [], set = d.set ?? [];
  const first = rise[0] ?? day, last = set.at(-1) ?? day;
  const start = { level: 0, k: first.k, ...(first.color ? { color: first.color } : {}) };
  const end = { level: 0, k: last.k, ...(last.color ? { color: last.color } : {}) };
  const [rs, ps, ss] = sp.map((v) => v * 60);
  const t = mod(sec - hhmm(d.times.rise) * 60, DAY_S);
  let phase, level, k, rgb;
  if (t < rs) {
    phase = "rise";
    [level, k, rgb] = track([[0, start], ...rise.map((s) => [s.at, s]), [1, day]], t / rs);
  } else if (t < rs + ps) {
    phase = "day"; level = day.level; k = day.k; rgb = rgbOf(day);
  } else if (t < rs + ps + ss) {
    phase = "set";
    [level, k, rgb] = track([[0, day], ...set.map((s) => [s.at, s]), [1, end]], (t - rs - ps) / ss);
  } else {
    phase = "night"; level = 0; k = end.k; rgb = rgbOf(end);
  }
  return { phase, level: level * scale, k, rgb };
}

export function windowOn(windows, sec) {
  return windows.some(([on, off]) => {
    const a = hhmm(on) * 60, b = hhmm(off) * 60;
    return mod(sec - a, DAY_S) < mod(b - a, DAY_S);
  });
}

export function anchors(p) {
  const ms = p.daylight ? ANCHORS.map((a) => hhmm(p.daylight.times[a])) : p.window.flatMap((w) => w.map(hhmm));
  return [...new Set(ms)].sort((a, b) => a - b);
}

export function nextChange(p, sec) {
  let best = DAY_S;
  for (const m of anchors(p)) {
    const dt = mod(m * 60 - sec, DAY_S);
    best = Math.min(best, dt > 0 ? dt : DAY_S);
  }
  return best;
}

export function render(kind, p, sec, gain = 1, cctRange = [2700, 6500]) {
  if (p.window) return { on: windowOn(p.window, sec) };
  const look = daylight(p.daylight, sec);
  const level = look.level * gain;
  const out = { on: level > 0, level: Math.round(level * 1e4) / 1e4 };
  if (kind === "cct" || kind === "rgbcct") out.cct = Math.min(Math.max(look.k, cctRange[0]), cctRange[1]);
  if (["rgb", "argb", "rgbcct"].includes(kind)) out.color = look.rgb;
  if (kind === "rgbw") {
    const w = Math.min(...look.rgb);
    out.color = look.rgb.map((c) => c - w);
    out.white = Math.round((w / 255) * 1e4) / 1e4;
  }
  return out;
}

/** Resolve a timer's on/off ("HH:MM" or relative to a curve) given the home's curves by id. */
export function resolveWhen(w, daylights) {
  if (typeof w === "string") return w;
  const d = daylights[w.program];
  return d ? fmt(hhmm(d.times[w.at]) + (w.offset_min ?? 0)) : null;
}

/** Seconds after local midnight, now, in a time zone (IANA). */
export function secondsNow(zone, now = new Date()) {
  const parts = new Intl.DateTimeFormat("en-GB", { timeZone: zone || undefined, hour: "2-digit", minute: "2-digit", second: "2-digit", hourCycle: "h23" })
    .formatToParts(now);
  const get = (t) => Number(parts.find((p) => p.type === t)?.value ?? 0);
  return get("hour") * 3600 + get("minute") * 60 + get("second");
}

/** A starting point for a new curve: blue dawn, neutral day, red dusk (the aquarium look). */
export function defaultDaylight() {
  return {
    times: { rise: "07:30", full: "10:00", fade: "18:00", off: "21:00" },
    scale: 1,
    day: { level: 1, k: 5600 },
    rise: [{ at: 0.25, level: 0.08, k: 15000, color: [110, 140, 255] }, { at: 0.6, level: 0.45, k: 9000 }],
    set: [{ at: 0.35, level: 0.6, k: 4000 }, { at: 0.7, level: 0.2, k: 2200 }, { at: 0.9, level: 0.05, k: 1500, color: [255, 70, 25] }],
  };
}

export const PHASE_NAMES = { rise: "Sunrise", day: "Day", set: "Sunset", night: "Night" };
