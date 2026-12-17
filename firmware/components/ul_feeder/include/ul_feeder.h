/*
 * ul_feeder: driver for every `feeder` channel, a revolver fish feeder (a
 * stepper on a STEP/DIR/EN driver such as the TMC2209, and a switch pressed
 * only at PARK). Registers with ul_core at the driver stage. No public API:
 * ul_core passes it the output's schedule (feeder_setup) and the load and
 * clear_fault commands (feeder_cmd), and it reports state back.
 *
 * Why the node schedules itself: a feed is the one action here that can harm
 * something, so the decision to feed lives next to the motor, with the count
 * that limits it. No set, scene, schedule, room toggle or command can start a
 * feed; the server can only change the schedule, and the daily cap, the
 * minimum gap and the fault latches all hold whatever it sends. The node also
 * keeps feeding while the server or Wi-Fi is down, as long as its clock is set.
 *
 * Motion rules (FIRMWARE.md, tightened): the rotor rests at PARK; a feed
 * centres on the PARK lug (which proves the switch toggles), goes forward to
 * the next loaded slot, shakes, and returns backward until the switch is hit
 * (never a blind step count, so steps lost on the way out can't carry the
 * rotor past PARK into the loaded slots). Recovery searches backward only, no
 * further than the last slot fed. The only forward moves near PARK stay inside
 * the lug's reach, short of exposing slot 1. Pure rules: ul_feeder_logic.h.
 */
#pragma once
