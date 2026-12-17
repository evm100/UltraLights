# ul_program tests

`test_program.c` runs on the host (`tools/host_test.sh`). It checks the math in
`ul_program_logic.c` against every case of `contracts/examples/vectors/program-eval.json`
(phases, levels, color temperatures, colors, next change, and `render` for each output
kind), the monotone curve, and the config codec for programs: `aquarium.json` decodes and
round-trips, and bad times, stops, looks, windows, ids and counts are rejected. The
follow/hold rules in `ul_core_logic.c` are tested in `ul_core/test/test_core.c`.

Timing, holds and persistence can only be checked on a node. Use a bench node with a cct
(or white) output and an argb strip, Wi-Fi and the server, and watch the log
(`ul_program`, `ul_core`) and the `state/<out>` topics.

## Checks

1. **A short curve.** Send a config with a daylight program a few minutes ahead, with
   short ramps (e.g. rise now+2 min, full +7, fade +9, off +14) and a rise stop with a
   blue `color` and a set stop with a red one, and `program: {id}` on both outputs, then a
   set with `auto: true`. Before rise: off. Through the rise the light eases in (no
   steps you can see, no overshoot), the strip goes blue then neutral; through the set it
   warms and dims to off. `state` shows `src: "program:<id>"`, `auto: true`, and is
   published on each on/off change and otherwise about once a minute, not every tick.
2. **gain and scale.** Give the strip `gain: 0.5`, and the program `scale: 0.5`: the strip
   at day is a quarter of full, the white half.
3. **Hold and resume.** During the day, send a set with `auto: true`, a different level
   and `manual_until` two minutes ahead: it shows the set's level at once and holds; state
   carries `manual_until`. When it passes, state drops `manual_until` and the light fades
   back to the curve over about 3 s. Send `auto: false`: it stays put past every corner.
   Send `auto: true` alone: it fades back to the curve, without first flashing the set's
   own level.
4. **live.** Drag a slider (live messages) on a following output: the program doesn't
   fight it, and about 10 s after the last live message it takes back over (unless a set
   with a hold followed).
5. **Retained set replay.** Restart the broker connection (or the server) mid-curve: the
   retained `auto: true` set must not make the light jump.
6. **Offline reboot mid-curve.** With a curve running, block the server and power-cycle
   the node with Wi-Fi up but MQTT unreachable: once SNTP sets the clock it picks the curve
   up where it is (saved `auto`), fading in from the saved state. Then soft-reset
   (`esp_restart`) with Wi-Fi off: the clock survives a soft reset, so it follows at once.
   Power-cycle with Wi-Fi off: it stays on its saved state and `power_on` (no clock).
7. **Timer relay.** A window program on a relay switches it at the window's edges (within
   a tick), crossing midnight correctly.
8. **Time zone.** Change the config's `tz`: the curve and the feeder schedule both move
   with it (one `time zone ...` log line from `ul_core`).
9. **Identify** during a curve blinks the light and then returns to the curve, not to an
   old look.
