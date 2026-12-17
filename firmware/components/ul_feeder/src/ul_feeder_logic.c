#include <string.h>
#include "ul_feeder_logic.h"

void ul_feed_mem_init(ul_feed_mem_t *m)
{
    memset(m, 0, sizeof(*m));
    m->version = UL_FEED_MEM_VERSION;
}

bool ul_feed_mem_valid(const ul_feed_mem_t *m, uint8_t slots)
{
    return m->version == UL_FEED_MEM_VERSION && m->feeds_done <= slots && m->in_feed <= slots &&
           (m->in_feed == 0 || m->in_feed == m->feeds_done + 1) && m->fault < UL_FAULT_COUNT &&
           m->today <= UL_FEED_MAX_PER_DAY && m->cap_today <= UL_FEED_MAX_PER_DAY && m->last >= 0;
}

uint32_t ul_feed_day_key(int year, int month, int mday)
{
    return (uint32_t)(year * 10000 + month * 100 + mday);
}

uint8_t ul_feed_cap(const ul_feed_sched_t *s, const ul_feed_limits_t *l)
{
    uint8_t cap = s->max_per_day < l->hard_cap ? s->max_per_day : l->hard_cap;
    return cap > UL_FEED_MAX_PER_DAY ? UL_FEED_MAX_PER_DAY : cap;
}

bool ul_feed_roll_day(ul_feed_mem_t *m, uint32_t day, uint8_t cap)
{
    if (day <= m->day) {
        return false; /* same day, or the clock went back: keep the count */
    }
    m->day = day;
    m->today = 0;
    m->cap_today = cap;
    return true;
}

bool ul_feed_cap_changed(ul_feed_mem_t *m, uint32_t day, uint8_t cap)
{
    bool changed = ul_feed_roll_day(m, day, cap);
    uint8_t want = m->today == 0 ? cap : (cap < m->cap_today ? cap : m->cap_today);
    if (want != m->cap_today) {
        m->cap_today = want;
        changed = true;
    }
    return changed;
}

ul_feed_gate_t ul_feed_gate(const ul_feed_mem_t *m, uint8_t slots, const ul_feed_limits_t *l, int64_t now)
{
    if (m->fault != UL_FAULT_NONE) {
        return UL_GATE_FAULT;
    }
    if (m->in_feed != 0) {
        return UL_GATE_RECOVER;
    }
    if (m->feeds_done >= slots) {
        return UL_GATE_EMPTY;
    }
    if (m->today >= m->cap_today) {
        return UL_GATE_DAY_CAP;
    }
    if (m->last > 0 && (now < m->last || now - m->last < (int64_t)l->min_gap_s)) {
        return UL_GATE_TOO_SOON;
    }
    return UL_GATE_OK;
}

const char *ul_feed_gate_name(ul_feed_gate_t g)
{
    switch (g) {
    case UL_GATE_FAULT: return "fault";
    case UL_GATE_EMPTY: return "empty";
    case UL_GATE_DAY_CAP: return "day_cap";
    case UL_GATE_TOO_SOON: return "too_soon";
    default: return NULL;
    }
}

const char *ul_feed_fault_name(uint8_t fault)
{
    static const char *const names[UL_FAULT_COUNT] = {
        "", "not_at_park", "switch_stuck", "park_not_found", "lost_steps", "motor", "storage",
    };
    return fault < UL_FAULT_COUNT ? names[fault] : "storage";
}

int ul_feed_next_due(const ul_feed_sched_t *s, uint32_t day, uint16_t now_min, uint16_t grace_min,
                     ul_feed_tried_t *tried)
{
    for (int i = 0; i < s->n; i++) {
        uint16_t t = s->min[i];
        uint32_t end = (uint32_t)t + grace_min;
        if (end > 1440) {
            end = 1440;
        }
        if (now_min < t || now_min >= end) {
            continue;
        }
        if (tried->day == day && tried->min == (int16_t)t) {
            return -1;
        }
        tried->day = day;
        tried->min = (int16_t)t;
        return t;
    }
    return -1;
}

uint8_t ul_feed_begin(ul_feed_mem_t *m, int64_t now)
{
    m->in_feed = (uint8_t)(m->feeds_done + 1);
    m->today++;
    m->last = now;
    return m->in_feed;
}

void ul_feed_finish(ul_feed_mem_t *m)
{
    if (m->in_feed > m->feeds_done) {
        m->feeds_done = m->in_feed;
    }
    m->in_feed = 0;
}

void ul_feed_recovered(ul_feed_mem_t *m)
{
    ul_feed_finish(m); /* an interrupted feed counts as used: at worst a missed meal */
}

void ul_feed_load(ul_feed_mem_t *m)
{
    m->feeds_done = 0;
}

int ul_feed_search_steps(const ul_feed_mem_t *m, uint8_t slots, uint16_t slot_steps, uint8_t lug_steps, bool asked)
{
    if (!asked && m->in_feed == 0) {
        /* Centring stops one step past the lug's forward edge: 3 steps back reach it with a
         * step to spare, and even if a hand turned it the other way, 3 more (5.4 deg) stay
         * inside the 9.9 deg before the last slot opens. */
        (void)lug_steps;
        return 3;
    }
    int pos = m->in_feed ? m->in_feed : m->feeds_done;
    if (pos < 1) {
        pos = 1;
    }
    if (pos > slots) {
        pos = slots;
    }
    return pos * slot_steps + slot_steps / 2;
}

int ul_feed_rest_from_fwd_edge(uint8_t lug_steps)
{
    return lug_steps / 2;
}

int ul_feed_rest_from_back_edge(uint8_t lug_steps)
{
    return lug_steps - 1 - lug_steps / 2;
}

int ul_feed_center_probe(uint8_t lug_steps)
{
    /* From PARK the forward edge is W/2 ahead and the switch releases one step later; allow one more. */
    return lug_steps / 2 + 2;
}

int ul_feed_return_expect(uint8_t n, uint16_t slot_steps, uint8_t lug_steps)
{
    /* Slot n is n * slot_steps ahead of PARK, and the forward edge W/2 ahead of PARK. */
    return n * slot_steps - lug_steps / 2;
}
