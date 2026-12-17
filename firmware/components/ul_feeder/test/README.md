# ul_feeder tests

`test_feeder.c` runs on the host (`tools/host_test.sh`). It covers the pure rules in
`ul_feeder_logic.c`: day roll, today's cap, the minimum gap, due windows, the
recovery search bounds, and a randomized run over thousands of days of schedule
changes, reboots and clock jumps that checks no day ever exceeds its cap.

Motion can only be checked on the bench. Build with the bring-up console
(`CONFIG_UL_FEEDER_BRINGUP=y`, serial only, never in a deployed image) and follow
the checks below **with the rotor empty and nothing under the hole**.

## Wiring

- TMC2209 in standalone (STEP/DIR) mode. Set `microsteps` in the board descriptor to
  match MS1/MS2: both low or open = 8, MS1 high = 32, MS2 high = 64, both high = 16.
  If this is wrong, every move is the wrong length and the first feed latches
  `lost_steps` (or worse, stops between slots).
- EN is active low. Fit a pull-up on EN and a pull-down on STEP so the driver stays
  off and still while the ESP32 boots.
- Switch: NC contact to GND, internal pull-up, so pressed reads HIGH
  (`home_active_low: false`, the default). A broken wire then reads "pressed" all the
  time. The pre-feed centring catches that, because the switch never releases.

## Checks

1. `feeder`: pins, geometry and saved state are what you expect. With nothing saved,
   the state starts as "fed 0 of 9", which assumes the rotor is fully loaded.
2. `feeder_switch`: turn the rotor by hand across the lug. It must read PRESSED on the
   lug and released on the rim, never "bouncing" while still.
3. Direction: from PARK, `feeder_jog 20`. The slot next to PARK in the feed direction
   should now be over the hole. If it went the other way, set `reverse: true`.
   Then `feeder_home`.
4. `feeder_lug` from PARK measures `lug_steps` and stops at the middle of the lug. Put
   the value in the board descriptor and rebuild the node. The firmware accepts 1 to
   7: a wider lug probes so far forward that slot 1 could start to open. If yours
   reads more than 7, adjust the switch on its slotted tab.
5. `feeder_feed`, several times. This is a bench feed: it skips the schedule, the daily
   cap and the gap, but still counts and still does every mechanical check. Watch for:
   the shake staying clear of the next slot, the rotor returning to PARK, and no fault
   in `feeder`. A `lost_steps` fault means it returned to PARK but the distance didn't
   match: check the current, the speed (`CONFIG_UL_FEEDER_*_SPEED`) and the microsteps.
6. Power cuts. Pull power during the outbound move, the shake, the return and the
   centring, a few times each. After each one, the node should boot, find PARK by
   itself and report the interrupted slot as used. It must never sweep a loaded
   slot over the hole: put a pinch of something visible in the next slots to check.
7. Turn the rotor off PARK by hand and reboot. The node must NOT search: it latches
   `not_at_park` and waits. `feeder_clear` (or `clear_fault` from the server) then
   searches backward, at most as far as the last slot fed.
8. Jam the rotor (hold it) during a bench feed. Expect `switch_stuck` ("switch still
   pressed at the slot") with no return trip, or `park_not_found` on the return.
9. `feeder_load` after refilling, at PARK. It is refused anywhere else.
10. Last, with real food: set one feed time a few minutes ahead with `max_per_day: 1`.
    Check it feeds once, and that moving the time later the same day doesn't feed
    again (`skip: day_cap`).
