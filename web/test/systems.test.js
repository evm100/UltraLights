import { describe, expect, it } from "vitest";
import { rolesFor, guessRole, holdOf, windowText, whenText, onMinutes, nextFeed, logText } from "../src/lib/systems.js";
import { roomCards, tileItems } from "../src/lib/tiles.js";

const SKY = { times: { rise: "07:30", full: "10:00", fade: "18:00", off: "21:00" }, day: { level: 1, k: 5600 } };

describe("systems", () => {
  it("roles fit kinds", () => {
    expect(rolesFor("feeder")).toEqual(["feeder"]);
    expect(rolesFor("argb")).toEqual(["light"]);
    expect(rolesFor("motion")).toEqual([]);
    expect(guessRole({ kind: "relay", name: "CO2 solenoid" })).toBe("co2");
    expect(guessRole({ kind: "relay", name: "Filter" })).toBe("pump");
  });
  it("hold states", () => {
    expect(holdOf({ program: null, state: {} })).toBeNull();
    expect(holdOf({ program: 3, state: { auto: true } }).mode).toBe("program");
    expect(holdOf({ program: 3, state: { auto: true, manual_until: 2000 } }, 1000)).toEqual({ mode: "held", until: 2000 });
    expect(holdOf({ program: 3, state: { auto: true, manual_until: 500 } }, 1000).mode).toBe("program");
    expect(holdOf({ program: 3, state: { auto: false } }).mode).toBe("manual");
  });
  it("timer text follows the curve", () => {
    const doc = { window: { windows: [{ on: { program: 3, at: "rise", offset_min: -60 }, off: { program: 3, at: "fade", offset_min: 120 } }] } };
    expect(windowText(doc, { 3: SKY })).toEqual(["06:30–20:00 (1 h before sunrise – 2 h after sunset starts)"]);
    expect(whenText({ program: 3, at: "off", offset_min: 0 })).toBe("at dark");
    expect(onMinutes(doc, { 3: SKY })).toBe(810);
    expect(onMinutes({ window: { windows: [{ on: "22:00", off: "02:00" }] } }, {})).toBe(240);
  });
  it("feeder helpers", () => {
    expect(nextFeed(["18:00", "08:30"], 9 * 60)).toBe("18:00");
    expect(nextFeed(["18:00", "08:30"], 19 * 60)).toBe("08:30");
    expect(nextFeed([], 0)).toBeNull();
    expect(logText({ action: "feeder_skipped", detail: { why: "day_cap" } })).toContain("used up");
  });
  it("room cards leave system members out; system cards summarise", () => {
    const dev = { id: "ul-1", online: true, outputs: [
      { key: "tank", kind: "cct", caps: ["onoff", "level", "cct"], room_id: 1, system: 5, state: { on: true } },
      { key: "lamp", kind: "white", caps: ["onoff", "level"], room_id: 1, system: null, state: { on: false } },
      { key: "fd", kind: "feeder", caps: ["feed"], room_id: 1, system: 5, state: { on: false, feeder: { left: 0, today: 1, max_today: 1 } } },
    ] };
    const homes = [{ id: 1, rooms: [{ id: 1, name: "Living" }], can: ["control"],
                     systems: [{ id: 5, name: "Tank", kind: "aquarium", members: [{ dev: "ul-1", out: "tank", role: "light" }, { dev: "ul-1", out: "fd", role: "feeder" }] }] }];
    const [c] = roomCards(homes, tileItems([dev]));
    expect(c.rooms[0].lights.map((x) => x.o.key)).toEqual(["lamp"]);
    expect(c.systems[0].on).toBe(1);
    expect(c.systems[0].feeder).toMatchObject({ left: 0, alert: true });
  });
});

