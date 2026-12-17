/*
 * Pure logic of the revolver fish feeder: what is remembered across reboots,
 * when a feed is due, and whether one may run. Host-testable; no ESP-IDF
 * headers. See docs/blueprint.html#feeder.
 *
 * The rules, in the order the gate checks them:
 *   1. A latched fault blocks every forward move until a person clears it.
 *   2. An interrupted feed (in_feed set) is recovered first, never fed again.
 *   3. All slots fed since the last load: empty.
 *   4. Feeds started today (local day) reached today's cap. The count is saved
 *      before the rotor moves, so a feed cut short by a power loss still counts,
 *      and nothing (reboot, new schedule) resets it until the date changes.
 *   5. Less than the minimum gap since the last feed started, or the clock is
 *      behind it (a clock that jumped back can't open a second feed).
 *
 * Getting a value wrong in the safe direction means a missed meal; the code
 * always picks that over a possible extra feed.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "ul_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UL_FAULT_NONE = 0,
    UL_FAULT_NOT_AT_PARK,     /* a feed was due but the rotor wasn't at PARK: nothing moved */
    UL_FAULT_SWITCH_STUCK,    /* the switch read pressed where it must be released (or never released) */
    UL_FAULT_PARK_NOT_FOUND,  /* recovery searched as far as it safely may without finding PARK */
    UL_FAULT_LOST_STEPS,      /* PARK was missing after a feed's return trip; recovered, needs a look */
    UL_FAULT_MOTOR,           /* the step generator failed or timed out */
    UL_FAULT_STORAGE,         /* saved state unreadable or couldn't be written */
    UL_FAULT_COUNT
} ul_feed_fault_t;

#define UL_FEED_MEM_VERSION 1

/* Saved in NVS as-is after every change, and before any forward move. */
typedef struct {
    uint8_t version;
    uint8_t feeds_done;  /* slots fed since the last load, 0..slots */
    uint8_t in_feed;     /* 0 = idle, else the slot being fed (written before the rotor moves) */
    uint8_t fault;       /* ul_feed_fault_t, latched */
    uint32_t day;        /* local date of `today` as YYYYMMDD, 0 = none yet */
    uint8_t today;       /* feeds started on `day` */
    uint8_t cap_today;   /* the cap in force on `day` */
    uint8_t reserved[2];
    int64_t last;        /* unix seconds the last feed started, 0 = never */
} ul_feed_mem_t;

/* The owner's schedule (from config). */
typedef struct {
    uint8_t n;                          /* 0 = never feeds */
    uint16_t min[UL_FEED_TIMES_MAX];    /* minutes after local midnight */
    uint8_t max_per_day;
} ul_feed_sched_t;

/* Firmware limits (Kconfig), the same for every feeder on the node. */
typedef struct {
    uint8_t hard_cap;      /* max_per_day never exceeds this */
    uint32_t min_gap_s;    /* between feed starts */
    uint16_t grace_min;    /* a due time may still start this long after it */
} ul_feed_limits_t;

typedef enum {
    UL_GATE_OK = 0,
    UL_GATE_FAULT,
    UL_GATE_RECOVER,
    UL_GATE_EMPTY,
    UL_GATE_DAY_CAP,
    UL_GATE_TOO_SOON,
} ul_feed_gate_t;

/* Fresh memory: nothing fed, no fault. */
void ul_feed_mem_init(ul_feed_mem_t *m);

/*
 * Check memory read back from NVS against the board. Returns false if it can't
 * be trusted; the caller then starts fresh (feeds_done 0, which can only ever
 * land on an already empty slot) with a STORAGE fault latched, so a person
 * looks before the next feed.
 */
bool ul_feed_mem_valid(const ul_feed_mem_t *m, uint8_t slots);

/* Local date as YYYYMMDD (month 1..12). */
uint32_t ul_feed_day_key(int year, int month, int mday);

/* The schedule's cap after the firmware limit. */
uint8_t ul_feed_cap(const ul_feed_sched_t *s, const ul_feed_limits_t *l);

/*
 * The date moved forward: start a new day with today 0 and the current cap.
 * A date earlier than the saved one (clock set back) keeps the saved day and
 * its count. Returns true if m changed (save it).
 */
bool ul_feed_roll_day(ul_feed_mem_t *m, uint32_t day, uint8_t cap);

/*
 * The schedule changed. Rolls the day first. Before the first feed of the day
 * the new cap applies at once; after it, only a lower cap does, and a higher
 * one waits for tomorrow. Returns true if m changed.
 */
bool ul_feed_cap_changed(ul_feed_mem_t *m, uint32_t day, uint8_t cap);

/* May a feed start now? Call after ul_feed_roll_day for the current date. */
ul_feed_gate_t ul_feed_gate(const ul_feed_mem_t *m, uint8_t slots, const ul_feed_limits_t *l, int64_t now);

/* State name for a refusal ("empty", ...), or NULL for UL_GATE_OK / UL_GATE_RECOVER. */
const char *ul_feed_gate_name(ul_feed_gate_t g);
/* State name for a fault ("lost_steps", ...), or "" for none. */
const char *ul_feed_fault_name(uint8_t fault);

/* Last due time already acted on (RAM only), so each due time is tried once. */
typedef struct {
    uint32_t day;
    int16_t min;   /* -1 = none */
} ul_feed_tried_t;

/*
 * The schedule time whose window [time, time + grace) holds now_min (windows
 * end at midnight), if it hasn't been tried yet on this day. Marks it tried
 * and returns its minute, or -1.
 */
int ul_feed_next_due(const ul_feed_sched_t *s, uint32_t day, uint16_t now_min, uint16_t grace_min,
                     ul_feed_tried_t *tried);

/*
 * Start a feed: in_feed = the next slot, today + 1, last = now. Save m before
 * the rotor moves. Returns the slot (1..slots), which is also how many
 * positions forward it is from PARK.
 */
uint8_t ul_feed_begin(ul_feed_mem_t *m, int64_t now);

/* The rotor is back at PARK after a feed: that slot is used. */
void ul_feed_finish(ul_feed_mem_t *m);

/* PARK found again after an interrupted feed: the slot counts as used. */
void ul_feed_recovered(ul_feed_mem_t *m);

/* Every slot was refilled (rotor at PARK, nothing moving). Leaves today's count alone. */
void ul_feed_load(ul_feed_mem_t *m);

/*
 * How far (full steps) a backward search for PARK may go. The rotor can only
 * be forward of PARK by as many positions as the slot it was feeding (or the
 * last one fed), and every slot between there and PARK is already empty.
 * Searching further could sweep a loaded slot over the hole, so the search
 * stops there (plus half a position) and latches PARK_NOT_FOUND instead.
 *
 * With no feed in progress the only way the firmware leaves the rotor off PARK
 * is a power cut while centring, a few steps ahead of the lug. So unless a
 * person asked for the search (clear_fault), it goes no further than that: a
 * rotor turned by hand waits for a person instead of being searched for.
 */
int ul_feed_search_steps(const ul_feed_mem_t *m, uint8_t slots, uint16_t slot_steps, uint8_t lug_steps, bool asked);

/*
 * The PARK lug reads pressed for lug_steps (W) full steps. PARK (where the
 * rotor rests) is W / 2 steps backward of the forward edge (the first pressed
 * step coming back from the slots), which is the exact middle for an odd W and
 * half a step on the backward side, away from slot 1, for an even one. The
 * backward edge is W - 1 steps behind the forward edge.
 */
int ul_feed_rest_from_fwd_edge(uint8_t lug_steps);   /* steps backward from the forward edge */
int ul_feed_rest_from_back_edge(uint8_t lug_steps);  /* steps forward from the backward edge */

/*
 * Before each feed the rotor is centred: forward until the switch releases,
 * then back to PARK. This also proves the switch still toggles before anything
 * moves toward food. The forward probe stops after this many steps (a stuck
 * switch), which keeps it well short of exposing slot 1.
 */
int ul_feed_center_probe(uint8_t lug_steps);

/*
 * After the return trip found PARK, how many full steps it should have taken
 * from slot n to the forward edge. A difference of more than
 * UL_FEED_STEP_SLACK means steps were lost (on the way out or back).
 */
#define UL_FEED_STEP_SLACK 2
int ul_feed_return_expect(uint8_t n, uint16_t slot_steps, uint8_t lug_steps);

#ifdef __cplusplus
}
#endif
