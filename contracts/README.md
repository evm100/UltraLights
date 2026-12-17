# Contracts

The shared language between firmware, server and web. Each schema in `schemas/` describes exactly one message or file, and `examples/` holds valid and invalid instances. Run `python3 contracts/tools/check.py` after every change here, since both sides test against these examples.

Rules:

- A field means the same thing everywhere. If firmware and server disagree, the schema decides, and the schema is fixed first.
- `v: 1` is the format version. Adding an optional field is allowed within v1. Renaming, removing or changing the meaning of a field needs v2.
- Unknown fields are rejected (`additionalProperties: false`), so typos fail loudly in tests.
- One exception keeps the device forward compatible: firmware ignores unknown fields in server-to-device messages (`config`, `set`, `live`, `cmd`, enrollment response) and still checks every known one. The server can add an optional field before every node is updated. Board descriptors and partition payloads stay strict.
- Integers are written as integer text, never in exponent form. This matters for `seq` (16 digits).

## Files

| File | What |
|---|---|
| `schemas/common.schema.json` | Shared types: device id, keys, level, kelvin, rgb, src, seq |
| `schemas/board.schema.json` | Board descriptor: channels, pins, reset button |
| `schemas/partition.schema.json` | `ul_board` partition payload: board + provisioning (see `board-partition.md`) |
| `schemas/output.schema.json` | One output built from channels (used by config and info) |
| `schemas/{info,status,config,set,state,live,cmd,evt,health}.schema.json` | MQTT payloads (`info` has a node and a bridge branch) |
| `schemas/enroll-{request,response}.schema.json` | HTTPS enrollment |
| `schemas/firmware-manifest.schema.json` | `manifest.json` inside a firmware package |
| `schemas/{program,system}.schema.json` | Daylight curves and timers; systems (aquarium panels). Stored by the server, compiled into node configs |
| `tools/program.py` | Reference program evaluation; `examples/vectors/program-eval.json` holds the cases every side tests |
| `schemas/worker.schema.json` | Worker API: claimed job, progress report, ack (build worker; AI worker later) |
| `chips.json` | Per-chip pin rules and limits for the builder and `ul_board` |
| `tools/pins.py` | Reference pin check; `examples/board-rules/` hold expected results |
| `tools/ulboard.py` | Reference encoder/decoder for the `ul_board` blob; `examples/vectors/` hold a byte-exact test vector |

## MQTT

Broker `lights.evm100.org:8883`, TLS 1.2+, mutual TLS. The client certificate CN is the device id, and the broker uses it as the username (`use_identity_as_username`). The client id is also the device id. Keepalive is 30 s and the session is clean.

| Topic | Direction | Retained | QoS | Schema |
|---|---|---|---|---|
| `ul/v1/d/{id}/info` | device → server | yes | 1 | `info` |
| `ul/v1/d/{id}/status` | device → server | yes | 1 | `status` (also the last will) |
| `ul/v1/d/{id}/state/{out}` | device → server | yes | 1 | `state` |
| `ul/v1/d/{id}/evt` | device → server | no | 1 | `evt` |
| `ul/v1/d/{id}/health` | device → server | no | 0 | `health` |
| `ul/v1/d/{id}/config` | server → device | yes | 1 | `config` |
| `ul/v1/d/{id}/set/{out}` | server → device | yes | 1 | `set` |
| `ul/v1/d/{id}/live/{out}` | server → device | no | 0 | `live` |
| `ul/v1/d/{id}/cmd` | server → device | never | 1 | `cmd` |

Broker ACL: a device may write only its own `info`, `status`, `state/+`, `evt` and `health`, and read only its own `config`, `set/+`, `live/+` and `cmd`. The server bridge connects with its own certificate (CN `ul-server`) and can read and write `ul/v1/#`.

### Connection sequence

1. The device connects with the last will set to `status` = `{"online":false}`, retained.
2. It subscribes to `config`, `set/+`, `live/+` and `cmd`.
3. It publishes `status` `{"online":true}`, then `info`, `health`, and `state` for each output.
4. Retained `config` and `set` messages arrive. The device applies config first, so it publishes `info` again if config changed the outputs. Then it applies each `set`.

### Ordering

`seq` is one counter per (device, output), shared by `set` and `live`. The server issues `max(last + 1, unix time in µs)`, so values keep increasing across server restarts. The device drops any `set` or `live` whose `seq` is not greater than the last one it applied to that output. It keeps that value in RAM only, so the first message after boot always applies.

### Live control

- The browser sends at most one update every 50 ms per output, and always sends the final value when the finger lifts.
- The server coalesces per (device, output), never per device (v5 did, and dropped other outputs' commands). It publishes `live` at most 20 Hz per output and then the final value as a retained `set`.
- The device fades with LEDC hardware over `fade_ms` (default 60 ms for `live`).

### Default mapping

With no retained `config`, the device builds one output per channel, keyed by the channel id: `pwm` becomes `white`, `argb` becomes `argb`, `switch` becomes `relay`, `motion` becomes `motion`, `servo` becomes `cycle`, `feeder` becomes a `feeder` with no feed times (so it never feeds). A fresh node is therefore controllable before anyone configures it.

### Cycle outputs (a servo pressing an appliance's button)

Some lights have their own controller that steps through modes on a button press and can't be opened. A `servo` channel presses that button; its board entry holds the angles, the hold and release times, and the appliance's `modes` in button order (off is implicit, after the last). The `cycle` output on top of it has caps `onoff` and `mode`.

- `set` carries `on` and `mode`. `mode` is kept while off, so `{"on": true}` alone returns to the last mode (the tile power button relies on this). The device works out how many presses get it from where the appliance is to `on ? mode : off`, always forward, and does them one after another. A press is always complete: press angle, hold, back to rest, settle. A new `set` mid-sequence re-plans after the running press.
- `state` adds `at`: where the device believes the appliance is. It counts presses and saves the count to flash after each one. While `at` differs from the target, the servo is still pressing. `info` lists the output's `modes`, so the server and UI don't need the board.
- The count is open loop. If someone uses the appliance's own button, `cmd` `sync` tells the device what the appliance is really showing. It takes that as both position and target without pressing, and the server then publishes a matching retained `set`, so a reconnect can't press it back.

### Feeder outputs (a revolver fish feeder on a stepper)

Overfeeding can kill an aquarium, so a feeder is not controlled like other outputs. The node feeds on its own schedule and nothing else can make it feed.

- Board: a `feeder` channel has the STEP pin as `gpio`, plus `dir_gpio`, `en_gpio` (active low) and `home_gpio` (the PARK switch), `microsteps` (to match the driver's MS pins), `slots`, `slot_steps` and `lug_steps` (full steps the PARK lug holds the switch; at most 7, measured at bring-up) and `shake_steps`.
- Config: the `feeder` output (role `motor`, cap `feed`) carries `feed_times` (up to 4 `"HH:MM"` local times, at least 4 h apart, counted round midnight too) and `max_per_day` (1 to 4, at least as many as there are times). Feed times need the config's top-level `tz` (POSIX, e.g. `PST8PDT,M3.2.0,M11.1.0`). A feeder can't have `power_on`, `max_level` or `max_on_ms`.
- No `set`, scene, room toggle or schedule can feed: the device refuses `set` for a feeder, it is not a light (grants and room toggles skip it), and there is no feed command. The only commands are `load` (the rotor was refilled; the device must be at PARK) and `clear_fault` (a person looked; the device then finds PARK, never feeding).
- The device keeps today's count in flash and writes it before the rotor moves. It never feeds more than today's cap: changing the schedule or raising `max_per_day` after a feed takes effect tomorrow (lowering it applies at once). The firmware has its own ceiling and minimum gap (Kconfig, default 2 a day, 4 h apart) that no config can exceed. If the clock goes backwards or isn't set, it doesn't feed. A missed feed time is tried for 30 minutes and then skipped, never made up.
- `state` adds `feeder`: `left` (loaded slots), `today`, `max_today`, `last` (Unix time), `fault` when one is latched and `skip` when the last due feed didn't run (`empty`, `fault`, `day_cap`, `too_soon`, `busy`). `on` is true only while the rotor moves. A fault (`not_at_park`, `switch_stuck`, `park_not_found`, `lost_steps`, `motor`, `storage`) stops all feeding until `clear_fault`.

### Programs: daylight curves and timers that run on the node

A program is something outputs follow by the clock: a **daylight curve** for lights, a **timer** for relays. The home's programs live on the server (`program` schema, REST); the server compiles the ones each node needs into that node's `config` (`programs`, plus `program` on each output that follows one, and `tz`). The node runs them itself, so an aquarium's day keeps going through a server outage or a Wi-Fi drop. The node needs a valid clock (SNTP): until it has one, outputs keep their saved state and `power_on`.

- **Daylight curve.** Four local times round the clock: `rise` (lights start up from off), `full` (the day look is reached), `fade` (they start down) and `off`. `day` is the look between full and fade; `rise` and `set` hold optional looks inside the two ramps (`at` is the fraction of the ramp). Each look has a level, a color temperature `k` (1000 to 20000 K) and optionally a `color` for color outputs. Level, temperature (in mireds) and color move along a monotone cubic through the looks, flat at both ends, so the light eases in and out without overshooting. `scale` multiplies every level: one control for the whole day's light. Each output takes its share with `gain`.
- **How each kind shows a look:** white: level. cct: level and `k` clamped to its `cct_range`. rgb and argb: level and color (`color`, or `k`'s blackbody color: bluish above 6500 K, orange-red below 2000 K). rgbcct: both. rgbw: the color with its common white part moved to the white channel. A warm/cool fixture and an RGB strip on one curve therefore give a cool blue dawn, a neutral day and a red dusk together.
- **Timer.** Up to four `[on, off]` windows (crossing midnight if off is earlier). On the server, a time may be relative to a daylight curve (`{"program": 3, "at": "rise", "offset_min": -60}`: CO2 on an hour before the lights). The server resolves it when it compiles, and recompiles when the curve changes.
- **Following and holding.** An output follows its program while its `set` says `auto: true`. A manual change from the UI keeps `auto` and adds `manual_until` (unix time): the change holds until then, and then the program takes back over. By default this is the program's next corner (rise, full, fade, off, or a timer edge), and never more than 3 h. The time is absolute, so a retained `set` replayed after a reboot can't hold it longer. `auto: false` takes the output off its program until `auto` is sent again. `live` messages hold for 10 s on the device, so a dragged slider isn't fought by the program. `state` reports `auto` and `manual_until`, and `src` is `program:<id>` while the program drives. The node saves `auto` and `manual_until` with the output's state, so it keeps following after a reboot without the server. Program-driven changes are published at most once a minute, plus every on/off change. They are not saved to flash, because the program can always recompute them.
- `examples/vectors/program-eval.json` pins down the math (from `tools/program.py`). Firmware, server and web test against it.

### Systems: an aquarium panel

A `system` (REST, stored by the server) groups outputs that work together under one panel instead of a room's tiles: an aquarium's lights, CO2, pumps and feeder. Each member has a role (light, co2, pump, air, heater, valve, feeder, other) for the panel's layout. Members are left out of room toggles. The panel shows and edits the programs its members follow, and the feeder's schedule.

## Bridges

A bridge agent (today: the OpenRGB agent in `bridges/openrgb`) is a device like a node: an id from the server, a certificate from enrollment, the same topics, ACL, `set`, `live`, `state`, `status` and `cmd`. The differences:

- `info` uses the **bridge** branch of `info.schema.json`: `bridge` (which agent), `fw` (agent version), `host`, `sources` (the foreign servers it drives and whether each answers), and outputs that are parts rather than board channels. A bridged output has `part` (what it is, for icons), `source`, `leds` and `reachable`. When a source goes down, its outputs stay, `reachable` turns false and the agent keeps their desired state, re-applying it when the source returns.
- `combine: true` means the outputs are parts of one object (a PC). The UI shows one light with a part picker instead of one tile per output. "All" sends the same change to each output, each with its own `seq`.
- There is no `config` topic: the agent's own config file defines its parts.
- Enrollment uses the bridge branch of `enroll-request.schema.json` (`bridge` and `fw` instead of `chip`, `mac` and `board_crc`). A node token can't enroll a bridge and the other way round (`chip_mismatch`).
- `cmd`: `identify` (optionally one `out`) and `reboot` (restarts the agent, never the machine). Every other op answers `unsupported`.

## Enrollment

`POST https://{server}/api/v1/enroll`, details in `schemas/enroll-request.schema.json` and `schemas/enroll-response.schema.json`.

- The device generates an EC P-256 key on first boot and stores it in NVS. The key never leaves the chip.
- The CSR's CN is `device_id`.
- The token is single use, tied to one device id, and expires after 7 days.
- Retrying with the same token and the same public key within 24 h returns the same certificate.
- The server's TLS certificate is checked against ESP-IDF's public CA bundle, or against `provision.server_ca` when a dev server needs it.
- If the `device_id` in the partition differs from the certificate's CN (the node was rebuilt as a different device), the device discards its identity and enrolls with the new token.
- Reflashing only the descriptor, with no token, keeps the identity.

## Ownership

`contracts/` changes on `beta` through small reviewed commits. Firmware and server tracks propose a change in their branch, with matching examples, and note it in their summary.
