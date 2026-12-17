import { describe, expect, it } from "vitest";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { daylight, windowOn, nextChange, render, spans, stopsOk, resolveWhen, fmt } from "../src/lib/program.js";

const V = JSON.parse(readFileSync(join(__dirname, "../../contracts/examples/vectors/program-eval.json"), "utf8"));
const sec = (at) => { const [h, m, s] = at.split(":").map(Number); return h * 3600 + m * 60 + s; };

describe("programs match contracts/tools/program.py", () => {
  for (const c of V.cases) {
    it(`${c.program.id} ${c.at} ${c.kind ?? ""}`, () => {
      const s = sec(c.at), e = c.expect;
      expect(nextChange(c.program, s)).toBe(e.next_change_s);
      if (c.kind) {
        const r = render(c.kind, c.program, s, c.gain);
        expect(r.on).toBe(e.render.on);
        if ("level" in e.render) expect(r.level).toBeCloseTo(e.render.level, 3);
        for (const f of ["cct", "color", "white"]) if (f in e.render) expect(r[f]).toEqual(e.render[f]);
      } else if (c.program.window) {
        expect(windowOn(c.program.window, s)).toBe(e.on);
      } else {
        const l = daylight(c.program.daylight, s);
        expect(l.phase).toBe(e.phase);
        expect(Math.abs(l.level - e.level)).toBeLessThan(0.002);
        expect(Math.abs(l.k - e.k)).toBeLessThanOrEqual(3);
        l.rgb.forEach((v, i) => expect(Math.abs(v - e.rgb[i])).toBeLessThanOrEqual(1));
      }
    });
  }
  it("checks times and stops", () => {
    expect(spans({ rise: "07:00", full: "07:00", fade: "18:00", off: "19:00" })).toBeNull();
    expect(spans({ rise: "20:00", full: "21:00", fade: "01:00", off: "02:30" })).toEqual([60, 240, 90]);
    expect(stopsOk([{ at: 0.5 }, { at: 0.3 }])).toBe(false);
    expect(resolveWhen({ program: 3, at: "rise", offset_min: -60 }, { 3: { times: { rise: "00:30" } } })).toBe("23:30");
    expect(fmt(-30)).toBe("23:30");
  });
});
