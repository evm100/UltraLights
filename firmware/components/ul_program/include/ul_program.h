/*
 * ul_program: runs the config's programs on the node (contracts/README.md,
 * "Programs"). A service task evaluates every output's program by the local
 * clock (the config's tz) each tick, or at once when ul_core posts
 * UL_EV_PROGRAM, and hands the look to ul_core_program_drive, which decides
 * whether the output follows its program right now (auto, not held). The
 * math is in ul_program_logic.h. No public API.
 */
#pragma once
