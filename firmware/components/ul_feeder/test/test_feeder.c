/* Host tests for the feeder's safety logic (ul_feeder_logic.c). Built by firmware/test/host. */
#include <stdlib.h>
#include <string.h>
#include "test_util.h"
#include "ul_feeder_logic.h"

#define DAY1 20261217u
#define DAY2 20261218u
#define T0   1766000000LL /* any unix time; the logic only compares differences */
#define H    3600LL

static const ul_feed_limits_t LIM = {.hard_cap = 2, .min_gap_s = 4 * 3600, .grace_min = 30};

static ul_feed_sched_t sched1(uint16_t min, uint8_t max)
{
    ul_feed_sched_t s = {.n = 1, .min = {min}, .max_per_day = max};
    return s;
}

static void test_memory_checks(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    TEST_ASSERT_TRUE(ul_feed_mem_valid(&m, 9));
    m.version = 0;
    TEST_ASSERT_FALSE(ul_feed_mem_valid(&m, 9));
    ul_feed_mem_init(&m);
    m.feeds_done = 10;
    TEST_ASSERT_FALSE(ul_feed_mem_valid(&m, 9));
    ul_feed_mem_init(&m);
    m.feeds_done = 3;
    m.in_feed = 5; /* in_feed is always the slot after the last one fed */
    TEST_ASSERT_FALSE(ul_feed_mem_valid(&m, 9));
    m.in_feed = 4;
    TEST_ASSERT_TRUE(ul_feed_mem_valid(&m, 9));
    m.fault = UL_FAULT_COUNT;
    TEST_ASSERT_FALSE(ul_feed_mem_valid(&m, 9));
    m.fault = 0;
    m.today = 5;
    TEST_ASSERT_FALSE(ul_feed_mem_valid(&m, 9));
}

static void test_cap(void)
{
    ul_feed_sched_t s = sched1(480, 4);
    TEST_ASSERT_EQUAL_UINT8(2, ul_feed_cap(&s, &LIM)); /* firmware ceiling wins */
    s.max_per_day = 1;
    TEST_ASSERT_EQUAL_UINT8(1, ul_feed_cap(&s, &LIM));
}

static void test_day_roll(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    TEST_ASSERT_TRUE(ul_feed_roll_day(&m, DAY1, 1));
    ul_feed_begin(&m, T0);
    ul_feed_finish(&m);
    TEST_ASSERT_EQUAL_UINT8(1, m.today);
    TEST_ASSERT_FALSE(ul_feed_roll_day(&m, DAY1, 1));
    TEST_ASSERT_EQUAL_UINT8(1, m.today);
    /* The clock was set back a day: keep today's count. */
    TEST_ASSERT_FALSE(ul_feed_roll_day(&m, DAY1 - 1, 1));
    TEST_ASSERT_EQUAL_UINT8(1, m.today);
    TEST_ASSERT_TRUE(ul_feed_roll_day(&m, DAY2, 1));
    TEST_ASSERT_EQUAL_UINT8(0, m.today);
    TEST_ASSERT_EQUAL_UINT32(DAY2, m.day);
}

/* The request that started this: a schedule change after today's feed can't feed again today. */
static void test_schedule_change_after_feed(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    ul_feed_sched_t s = sched1(8 * 60, 1);
    ul_feed_roll_day(&m, DAY1, ul_feed_cap(&s, &LIM));
    TEST_ASSERT_EQUAL(UL_GATE_OK, ul_feed_gate(&m, 9, &LIM, T0));
    ul_feed_begin(&m, T0);
    ul_feed_finish(&m);
    /* Owner moves the feed to 18:00, and also raises the cap to 2. */
    s = sched1(18 * 60, 2);
    ul_feed_cap_changed(&m, DAY1, ul_feed_cap(&s, &LIM));
    TEST_ASSERT_EQUAL_UINT8(1, m.cap_today); /* a raise waits for tomorrow */
    TEST_ASSERT_EQUAL(UL_GATE_DAY_CAP, ul_feed_gate(&m, 9, &LIM, T0 + 10 * H));
    /* A reboot keeps all of it (the memory is what NVS holds). */
    ul_feed_mem_t after_reboot = m;
    TEST_ASSERT_EQUAL(UL_GATE_DAY_CAP, ul_feed_gate(&after_reboot, 9, &LIM, T0 + 10 * H));
    /* Next day the new cap applies. */
    ul_feed_roll_day(&m, DAY2, ul_feed_cap(&s, &LIM));
    TEST_ASSERT_EQUAL_UINT8(2, m.cap_today);
    TEST_ASSERT_EQUAL(UL_GATE_OK, ul_feed_gate(&m, 9, &LIM, T0 + 34 * H));
}

static void test_cap_changes(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    ul_feed_roll_day(&m, DAY1, 1);
    /* Before the first feed of the day a raise applies at once. */
    ul_feed_cap_changed(&m, DAY1, 2);
    TEST_ASSERT_EQUAL_UINT8(2, m.cap_today);
    ul_feed_begin(&m, T0);
    ul_feed_finish(&m);
    /* After it a lower cap applies at once... */
    ul_feed_cap_changed(&m, DAY1, 1);
    TEST_ASSERT_EQUAL_UINT8(1, m.cap_today);
    TEST_ASSERT_EQUAL(UL_GATE_DAY_CAP, ul_feed_gate(&m, 9, &LIM, T0 + 5 * H));
    /* ...and raising it back the same day doesn't reopen it. */
    ul_feed_cap_changed(&m, DAY1, 2);
    TEST_ASSERT_EQUAL_UINT8(1, m.cap_today);
    /* Removing the schedule entirely (cap 0) also holds for today. */
    ul_feed_cap_changed(&m, DAY1, 0);
    TEST_ASSERT_EQUAL_UINT8(0, m.cap_today);
}

static void test_gap_and_clock(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    ul_feed_roll_day(&m, DAY1, 2);
    ul_feed_begin(&m, T0);
    ul_feed_finish(&m);
    TEST_ASSERT_EQUAL(UL_GATE_TOO_SOON, ul_feed_gate(&m, 9, &LIM, T0 + 4 * H - 1));
    TEST_ASSERT_EQUAL(UL_GATE_OK, ul_feed_gate(&m, 9, &LIM, T0 + 4 * H));
    /* A clock behind the last feed never opens a feed, whatever the date says. */
    TEST_ASSERT_EQUAL(UL_GATE_TOO_SOON, ul_feed_gate(&m, 9, &LIM, T0 - 10 * H));
    /* Around midnight: 23:30 then 00:30 is a new day but too soon. */
    ul_feed_roll_day(&m, DAY2, 2);
    TEST_ASSERT_EQUAL(UL_GATE_TOO_SOON, ul_feed_gate(&m, 9, &LIM, T0 + 1 * H));
}

static void test_interrupted_feed(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    ul_feed_roll_day(&m, DAY1, 2);
    m.feeds_done = 3;
    TEST_ASSERT_EQUAL_UINT8(4, ul_feed_begin(&m, T0));
    /* Power lost before finish: the saved memory says in_feed 4, today 1. */
    TEST_ASSERT_EQUAL_UINT8(1, m.today);
    TEST_ASSERT_EQUAL(UL_GATE_RECOVER, ul_feed_gate(&m, 9, &LIM, T0 + 10 * H));
    TEST_ASSERT_EQUAL_INT(4 * 20 + 10, ul_feed_search_steps(&m, 9, 20, 5, false));
    ul_feed_recovered(&m);
    TEST_ASSERT_EQUAL_UINT8(4, m.feeds_done); /* the interrupted slot counts as used */
    TEST_ASSERT_EQUAL_UINT8(0, m.in_feed);
    TEST_ASSERT_EQUAL_UINT8(1, m.today);
    TEST_ASSERT_EQUAL_UINT8(5, ul_feed_begin(&m, T0 + 10 * H));
}

static void test_empty_load_fault(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    ul_feed_roll_day(&m, DAY1, 2);
    m.feeds_done = 9;
    TEST_ASSERT_EQUAL(UL_GATE_EMPTY, ul_feed_gate(&m, 9, &LIM, T0));
    TEST_ASSERT_EQUAL_STRING("empty", ul_feed_gate_name(UL_GATE_EMPTY));
    ul_feed_begin(&m, T0 - 20 * H); /* (pretend a feed happened earlier today) */
    m.in_feed = 0;
    m.feeds_done = 9;
    ul_feed_load(&m);
    TEST_ASSERT_EQUAL_UINT8(0, m.feeds_done);
    TEST_ASSERT_EQUAL_UINT8(1, m.today); /* loading never resets today's count */
    m.fault = UL_FAULT_LOST_STEPS;
    TEST_ASSERT_EQUAL(UL_GATE_FAULT, ul_feed_gate(&m, 9, &LIM, T0));
    TEST_ASSERT_EQUAL_STRING("lost_steps", ul_feed_fault_name(m.fault));
    TEST_ASSERT_EQUAL_STRING("", ul_feed_fault_name(UL_FAULT_NONE));
}

static void test_due_times(void)
{
    ul_feed_sched_t s = {.n = 2, .min = {8 * 60, 18 * 60}, .max_per_day = 2};
    ul_feed_tried_t t = {0, -1};
    TEST_ASSERT_EQUAL_INT(-1, ul_feed_next_due(&s, DAY1, 8 * 60 - 1, 30, &t));
    TEST_ASSERT_EQUAL_INT(480, ul_feed_next_due(&s, DAY1, 8 * 60, 30, &t));
    TEST_ASSERT_EQUAL_INT(-1, ul_feed_next_due(&s, DAY1, 8 * 60 + 5, 30, &t)); /* tried once */
    TEST_ASSERT_EQUAL_INT(-1, ul_feed_next_due(&s, DAY1, 8 * 60 + 30, 30, &t)); /* window over */
    TEST_ASSERT_EQUAL_INT(1080, ul_feed_next_due(&s, DAY1, 18 * 60 + 29, 30, &t)); /* late, in grace */
    TEST_ASSERT_EQUAL_INT(480, ul_feed_next_due(&s, DAY2, 8 * 60 + 1, 30, &t)); /* next day again */
    /* A window ends at midnight. */
    ul_feed_sched_t late = sched1(23 * 60 + 50, 1);
    TEST_ASSERT_EQUAL_INT(-1, ul_feed_next_due(&late, DAY2, 5, 30, &t));
    TEST_ASSERT_EQUAL_INT(1430, ul_feed_next_due(&late, DAY1, 23 * 60 + 59, 30, &t));
    ul_feed_sched_t none = {0};
    TEST_ASSERT_EQUAL_INT(-1, ul_feed_next_due(&none, DAY1, 600, 30, &t));
}

static void test_search_and_lug(void)
{
    ul_feed_mem_t m;
    ul_feed_mem_init(&m);
    /* Asked by a person, nothing fed yet: half a position past one, never into the loaded slots. */
    TEST_ASSERT_EQUAL_INT(30, ul_feed_search_steps(&m, 9, 20, 5, true));
    m.feeds_done = 6;
    TEST_ASSERT_EQUAL_INT(130, ul_feed_search_steps(&m, 9, 20, 5, true));
    m.feeds_done = 9;
    TEST_ASSERT_EQUAL_INT(190, ul_feed_search_steps(&m, 9, 20, 5, true)); /* the spec's limit, at most */
    /* On its own with no feed in progress: only as far as a cut while centring can leave it. */
    TEST_ASSERT_EQUAL_INT(3, ul_feed_search_steps(&m, 9, 20, 5, false));
    TEST_ASSERT_EQUAL_INT(3, ul_feed_search_steps(&m, 9, 20, 7, false));
    /* With a feed in progress it may go back to that slot, asked or not. */
    m.feeds_done = 3;
    m.in_feed = 4;
    TEST_ASSERT_EQUAL_INT(90, ul_feed_search_steps(&m, 9, 20, 5, false));
    /* Odd lug: the middle. W = 5 pressed at -2..+2. */
    TEST_ASSERT_EQUAL_INT(2, ul_feed_rest_from_fwd_edge(5));
    TEST_ASSERT_EQUAL_INT(2, ul_feed_rest_from_back_edge(5));
    /* Even lug: W = 4 pressed at -1..+2, rest half a step back of the middle. */
    TEST_ASSERT_EQUAL_INT(2, ul_feed_rest_from_fwd_edge(4));
    TEST_ASSERT_EQUAL_INT(1, ul_feed_rest_from_back_edge(4));
    /* Centring probe: releases at W/2 + 1 ahead of PARK, allowed one more. */
    TEST_ASSERT_EQUAL_INT(4, ul_feed_center_probe(5));
    TEST_ASSERT_EQUAL_INT(5, ul_feed_center_probe(7)); /* 9 degrees, under the 9.9 degree margin */
    TEST_ASSERT_EQUAL_INT(78, ul_feed_return_expect(4, 20, 5));
}

/*
 * Many simulated days with random schedule edits, reboots, power cuts in the
 * middle of feeds, loads and clock jumps either way. Whatever happens:
 *  - feeds counted against the device's day never exceed the cap that was in
 *    force when that day's first feed started (or the firmware ceiling);
 *  - two feeds never start closer than the minimum gap by the device clock,
 *    even after the clock jumps back (a wrong but steady clock is the one
 *    thing the device can't see; it still never feeds more than the cap per
 *    day by that clock).
 */
static void test_never_overfeeds(void)
{
    srand(12345);
    int total = 0, capped = 0;
    for (int run = 0; run < 300; run++) {
        ul_feed_mem_t m;
        ul_feed_mem_init(&m);
        ul_feed_sched_t s = sched1((uint16_t)(rand() % 1440), (uint8_t)(1 + rand() % 4));
        ul_feed_tried_t tried = {0, -1};
        int count[64] = {0};
        int cap_first[64];
        for (int i = 0; i < 64; i++) {
            cap_first[i] = -1;
        }
        int64_t skew = 0, prev_start = 0;
        for (int minute = 0; minute < 10 * 1440; minute += 3) {
            int r = rand() % 1000;
            int64_t dev_now = T0 + (int64_t)minute * 60 + skew;
            int dev_minute = (int)((dev_now - T0) / 60) + 2 * 1440; /* test starts two days in */
            uint32_t dev_day = DAY1 + (uint32_t)(dev_minute / 1440);
            if (r < 6) {
                ul_feed_sched_t n = {.n = (uint8_t)(rand() % 3), .max_per_day = (uint8_t)(1 + rand() % 4)};
                for (int i = 0; i < n.n; i++) {
                    n.min[i] = (uint16_t)((rand() % 6) * 240 + rand() % 60);
                }
                s = n;
                ul_feed_cap_changed(&m, dev_day, ul_feed_cap(&s, &LIM));
            } else if (r < 10) {
                tried.day = 0; /* reboot: RAM forgotten, the memory (NVS) kept */
                tried.min = -1;
            } else if (r < 12) {
                skew += (rand() % 2 ? 1 : -1) * (int64_t)(rand() % 30) * H; /* clock jumps */
                continue;
            } else if (r < 14 && m.in_feed == 0) {
                ul_feed_load(&m);
            }
            ul_feed_roll_day(&m, dev_day, ul_feed_cap(&s, &LIM));
            if (m.in_feed) {
                ul_feed_recovered(&m); /* the boot after a power cut */
            }
            if (ul_feed_next_due(&s, dev_day, (uint16_t)(dev_minute % 1440), LIM.grace_min, &tried) < 0) {
                continue;
            }
            ul_feed_gate_t g = ul_feed_gate(&m, 9, &LIM, dev_now);
            capped += g == UL_GATE_DAY_CAP || g == UL_GATE_TOO_SOON;
            if (g != UL_GATE_OK) {
                continue;
            }
            int d = (int)(m.day - DAY1);
            TEST_ASSERT_TRUE(d >= 0 && d < 64);
            if (cap_first[d] < 0) {
                cap_first[d] = m.cap_today;
            }
            ul_feed_begin(&m, dev_now);
            if (rand() % 8 != 0) {
                ul_feed_finish(&m); /* else: power cut mid-feed */
            }
            count[d]++;
            TEST_ASSERT_TRUE(count[d] <= cap_first[d]);
            TEST_ASSERT_TRUE(count[d] <= LIM.hard_cap);
            if (prev_start) {
                TEST_ASSERT_TRUE(dev_now - prev_start >= (int64_t)LIM.min_gap_s);
            }
            prev_start = dev_now;
            total++;
        }
    }
    /* The simulation must really feed, and really get refused, to mean anything. */
    TEST_ASSERT_GREATER_THAN_INT(2000, total);
    TEST_ASSERT_GREATER_THAN_INT(100, capped);
}

void run_feeder_tests(void)
{
    RUN_TEST(test_memory_checks);
    RUN_TEST(test_cap);
    RUN_TEST(test_day_roll);
    RUN_TEST(test_schedule_change_after_feed);
    RUN_TEST(test_cap_changes);
    RUN_TEST(test_gap_and_clock);
    RUN_TEST(test_interrupted_feed);
    RUN_TEST(test_empty_load_fault);
    RUN_TEST(test_due_times);
    RUN_TEST(test_search_and_lug);
    RUN_TEST(test_never_overfeeds);
}
