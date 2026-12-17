/*
 * Revolver fish feeder driver: persistence, the schedule task, and the feed,
 * centring and recovery procedures. The rules that decide whether a feed may
 * run are in ul_feeder_logic.c (host-tested); everything here assumes a fault
 * latch stops all forward motion and that the rotor is lost unless the switch
 * says otherwise. See include/ul_feeder.h and docs/blueprint.html#feeder.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "ul_board.h"
#include "ul_core.h"
#include "ul_feeder.h"
#include "ul_feeder_logic.h"
#include "feeder_int.h"
#include "feeder_motion.h"

static const char *TAG = "ul_feeder";

#define NVS_NS       "ul_feeder"
#define TICK_MS      5000
#define TIME_VALID   1700000000  /* as ul_wifi: before this the clock was never set */

_Static_assert(CONFIG_UL_FEEDER_MIN_GAP_MIN >= UL_FEED_MIN_GAP_MIN, "the contract's 4 h floor");
_Static_assert(CONFIG_UL_FEEDER_GRACE_MIN < CONFIG_UL_FEEDER_MIN_GAP_MIN, "one due window at a time");
_Static_assert(CONFIG_UL_FEEDER_MAX_PER_DAY <= UL_FEED_MAX_PER_DAY, "contract ceiling");

typedef struct {
    const ul_channel_desc_t *d;
    fm_pins_t pins;
    char nvs_key[12];
    char out[UL_KEY_SZ];        /* output key using this channel, "" = none */
    ul_feed_mem_t mem;          /* as saved in NVS (or newer, then saving failed and a fault is latched) */
    ul_feed_sched_t sched;
    bool sched_new;             /* apply to today's cap on the next tick */
    ul_feed_tried_t tried;
    char skip[12];
    bool moving;
    bool want_home;
    bool home_asked;            /* a person asked (clear_fault): the full bounded search */
} feeder_t;

static feeder_t s_f[UL_MAX_CHANNELS];
static int s_n;
static SemaphoreHandle_t s_lock;    /* fields above; never held while calling ul_core or moving */
static SemaphoreHandle_t s_motion;  /* one rotor moves at a time (they share the step timer) */
static TaskHandle_t s_task;
static char s_tz[UL_TZ_SZ];
static bool s_tz_dirty;

static const ul_feed_limits_t LIMITS = {
    .hard_cap = CONFIG_UL_FEEDER_MAX_PER_DAY,
    .min_gap_s = CONFIG_UL_FEEDER_MIN_GAP_MIN * 60,
    .grace_min = CONFIG_UL_FEEDER_GRACE_MIN,
};
static const fm_profile_t P_FEED = {CONFIG_UL_FEEDER_START_SPEED, CONFIG_UL_FEEDER_FEED_SPEED, CONFIG_UL_FEEDER_ACCEL};
static const fm_profile_t P_RETURN = {CONFIG_UL_FEEDER_START_SPEED, CONFIG_UL_FEEDER_RETURN_SPEED, CONFIG_UL_FEEDER_ACCEL};
static const fm_profile_t P_PROBE = {CONFIG_UL_FEEDER_PROBE_SPEED, CONFIG_UL_FEEDER_PROBE_SPEED, 1000};
static const fm_profile_t P_SHAKE = {CONFIG_UL_FEEDER_START_SPEED, CONFIG_UL_FEEDER_SHAKE_SPEED, CONFIG_UL_FEEDER_SHAKE_ACCEL};

#define LOCK()   xSemaphoreTake(s_lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(s_lock)

/* ---------- persistence and reporting ---------- */

/* Call with the lock held. */
static bool save(feeder_t *f)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, f->nvs_key, &f->mem, sizeof(f->mem));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: saving state failed: %s", f->d->id, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static void load(feeder_t *f)
{
    ul_feed_mem_t m;
    size_t len = sizeof(m);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_blob(h, f->nvs_key, &m, &len);
        nvs_close(h);
    }
    if (err == ESP_OK && len == sizeof(m) && ul_feed_mem_valid(&m, f->d->slots)) {
        f->mem = m;
        return;
    }
    ul_feed_mem_init(&f->mem);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "%s: no saved state, starting with every slot loaded", f->d->id);
        return; /* first boot: going to slot 1 first can only ever find it full or empty */
    }
    /* Unreadable: start from slot 1 (never past a slot we can't vouch for) and make a person look. */
    ESP_LOGE(TAG, "%s: saved state unusable (%s), latching a storage fault", f->d->id, esp_err_to_name(err));
    f->mem.fault = UL_FAULT_STORAGE;
    save(f);
}

static void report(feeder_t *f)
{
    ul_feeder_state_t st = {0};
    LOCK();
    st.left = f->mem.feeds_done < f->d->slots ? (uint8_t)(f->d->slots - f->mem.feeds_done) : 0;
    st.today = f->mem.today;
    st.max_today = f->mem.cap_today;
    st.last = f->mem.last;
    snprintf(st.fault, sizeof(st.fault), "%s", ul_feed_fault_name(f->mem.fault));
    snprintf(st.skip, sizeof(st.skip), "%s", f->skip);
    bool moving = f->moving;
    UNLOCK();
    ul_core_feeder_report(f->d->id, &st, moving);
}

/* Latch a fault (the first one wins) and tell the server. Lock not held. */
static void latch(feeder_t *f, uint8_t fault, const char *detail)
{
    char out[UL_KEY_SZ], code[33];
    LOCK();
    if (f->mem.fault == UL_FAULT_NONE) {
        f->mem.fault = fault;
    }
    save(f); /* if this fails the fault still holds in RAM; the next boot finds the older state */
    snprintf(out, sizeof(out), "%s", f->out);
    UNLOCK();
    snprintf(code, sizeof(code), "feeder_%s", ul_feed_fault_name(fault));
    ul_core_report_error(code, out[0] ? out : NULL, "%s: %s", f->d->id, detail);
}

/* ---------- switch and small moves (motion lock held) ---------- */

/* Debounced: 1 pressed, 0 released, -1 never settled (three equal reads one tick apart). */
static int sw(feeder_t *f)
{
    int run = 0, last = -1;
    for (int i = 0; i < 12; i++) {
        int v = fm_home_raw(&f->pins) ? 1 : 0;
        run = v == last ? run + 1 : 1;
        last = v;
        if (run >= 3) {
            return v;
        }
        vTaskDelay(1);
    }
    return -1;
}

static bool step1(feeder_t *f, int dir)
{
    return fm_move(&f->pins, dir, &P_PROBE) == ESP_OK;
}

/*
 * From somewhere inside the PARK lug: forward until the switch releases (at
 * most max_probe steps), then back to PARK. Returns a fault or UL_FAULT_NONE.
 */
static uint8_t center(feeder_t *f, int max_probe)
{
    uint8_t w = f->d->lug_steps;
    int n = 0, s = 1;
    while (n < max_probe) {
        if (!step1(f, +1)) {
            return UL_FAULT_MOTOR;
        }
        n++;
        if ((s = sw(f)) == 0) {
            break;
        }
    }
    if (s != 0) {
        fm_move(&f->pins, -n, &P_PROBE); /* never released: back to where it was, trust nothing */
        return UL_FAULT_SWITCH_STUCK;
    }
    if (fm_move(&f->pins, -(1 + ul_feed_rest_from_fwd_edge(w)), &P_PROBE) != ESP_OK) {
        return UL_FAULT_MOTOR;
    }
    return sw(f) == 1 ? UL_FAULT_NONE : UL_FAULT_PARK_NOT_FOUND;
}

/* From the lug's backward edge (pressed) forward to PARK. */
static uint8_t from_back_edge(feeder_t *f)
{
    if (fm_move(&f->pins, ul_feed_rest_from_back_edge(f->d->lug_steps), &P_PROBE) != ESP_OK) {
        return UL_FAULT_MOTOR;
    }
    return sw(f) == 1 ? UL_FAULT_NONE : UL_FAULT_PARK_NOT_FOUND;
}

/*
 * Find PARK after a power cut, a fault or a jog. Never sweeps a loaded slot:
 *  - pressed with no feed in progress: at PARK already (the next feed centres);
 *  - pressed with a feed interrupted: PARK, or a stuck switch at the slot. Back
 *    out of the lug (at most lug_steps + 1, toward the slots already fed), then
 *    step onto its backward edge and forward to PARK;
 *  - released: first look up to 2 steps forward in case a cut left it just
 *    behind the lug (only when slot 1 is already empty), then search backward,
 *    no further than the last slot fed, stopping on the switch.
 */
static uint8_t recover(feeder_t *f, bool asked)
{
    const ul_channel_desc_t *d = f->d;
    uint8_t in_feed, feeds_done;
    LOCK();
    in_feed = f->mem.in_feed;
    feeds_done = f->mem.feeds_done;
    ul_feed_mem_t m = f->mem;
    UNLOCK();
    int s = sw(f);
    if (s < 0) {
        return UL_FAULT_SWITCH_STUCK;
    }
    if (s == 1) {
        if (in_feed == 0) {
            return UL_FAULT_NONE;
        }
        int n = 0;
        while (n < d->lug_steps + 1) {
            if (!step1(f, -1)) {
                return UL_FAULT_MOTOR;
            }
            n++;
            if ((s = sw(f)) == 0) {
                break;
            }
        }
        if (s != 0) {
            return UL_FAULT_SWITCH_STUCK;
        }
        if (!step1(f, +1)) {
            return UL_FAULT_MOTOR;
        }
        return sw(f) == 1 ? from_back_edge(f) : UL_FAULT_PARK_NOT_FOUND;
    }
    if (in_feed || feeds_done) {
        for (int i = 0; i < 2; i++) {
            if (!step1(f, +1)) {
                return UL_FAULT_MOTOR;
            }
            if (sw(f) == 1) {
                return from_back_edge(f);
            }
        }
        if (fm_move(&f->pins, -2, &P_PROBE) != ESP_OK) {
            return UL_FAULT_MOTOR;
        }
    }
    int32_t moved;
    bool found;
    int limit = ul_feed_search_steps(&m, d->slots, d->slot_steps, d->lug_steps, asked);
    if (fm_seek(&f->pins, -1, limit, &P_RETURN, &moved, &found) != ESP_OK) {
        return UL_FAULT_MOTOR;
    }
    if (!found || sw(f) != 1) {
        ESP_LOGE(TAG, "%s: PARK not found within %d steps back", d->id, limit);
        return asked || in_feed ? UL_FAULT_PARK_NOT_FOUND : UL_FAULT_NOT_AT_PARK;
    }
    return center(f, ul_feed_center_probe(d->lug_steps));
}

/* ---------- a feed ---------- */

/*
 * One feed. Motion lock held, f->moving set. test = bring-up: skip the
 * schedule's cap and gap (the count still goes up), keep every other check.
 */
static void do_feed(feeder_t *f, bool test)
{
    const ul_channel_desc_t *d = f->d;
    const int S = d->slot_steps, a = d->shake_steps;
    const int probe = ul_feed_center_probe(d->lug_steps);
    uint8_t fault = UL_FAULT_NONE;
    const char *why = "";
    fm_enable(&f->pins, true);

    /* At PARK, and the switch still toggles: centre before anything moves toward food. */
    if (sw(f) != 1) {
        fault = UL_FAULT_NOT_AT_PARK;
        why = "a feed was due but the rotor isn't at PARK; nothing moved";
        goto out;
    }
    if ((fault = center(f, probe)) != UL_FAULT_NONE) {
        why = "centring on PARK before the feed failed; nothing was fed";
        goto out;
    }

    /* Check again and count the feed, then save, all before the rotor leaves PARK. */
    LOCK();
    time_t now = time(NULL);
    ul_feed_gate_t g = ul_feed_gate(&f->mem, d->slots, &LIMITS, now);
    if (test && (g == UL_GATE_DAY_CAP || g == UL_GATE_TOO_SOON)) {
        g = UL_GATE_OK;
    }
    uint8_t n = 0;
    bool saved = false;
    if (g == UL_GATE_OK) {
        n = ul_feed_begin(&f->mem, now);
        f->skip[0] = '\0';
        saved = save(f);
    }
    UNLOCK();
    if (g != UL_GATE_OK) {
        ESP_LOGW(TAG, "%s: feed refused at the last check (%s)", d->id, ul_feed_gate_name(g) ? ul_feed_gate_name(g) : "recover");
        goto out;
    }
    if (!saved) {
        fault = UL_FAULT_STORAGE;
        why = "couldn't save the feed count; nothing was fed";
        goto out;
    }
    report(f);
    ESP_LOGI(TAG, "%s: feeding slot %u of %u%s", d->id, n, d->slots, test ? " (bench test)" : "");

    /* Out to slot n. Only slots already fed pass over the hole. */
    if (fm_move(&f->pins, n * S, &P_FEED) != ESP_OK) {
        fault = UL_FAULT_MOTOR;
        why = "step generator failed on the way out";
        goto out;
    }
    if (sw(f) != 0) {
        /*
         * Still pressed: the rotor never left PARK (jammed or stalled), or the switch
         * is stuck. Returning a full trip from here would sweep the loaded slots
         * behind PARK over the hole, so stop. The slot counts as used.
         */
        fault = UL_FAULT_SWITCH_STUCK;
        why = "switch still pressed at the slot (rotor jammed or switch stuck); stopped without returning";
        goto out;
    }
    vTaskDelay(pdMS_TO_TICKS(CONFIG_UL_FEEDER_DWELL_BEFORE_MS));
    for (int c = 0; a > 0 && c < CONFIG_UL_FEEDER_SHAKE_CYCLES; c++) {
        /* Forward stays short of the next slot; backward only reaches the empty one. */
        if (fm_move(&f->pins, a, &P_SHAKE) != ESP_OK || fm_move(&f->pins, -2 * a, &P_SHAKE) != ESP_OK ||
            fm_move(&f->pins, a, &P_SHAKE) != ESP_OK) {
            fault = UL_FAULT_MOTOR;
            why = "step generator failed while shaking";
            goto out;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(CONFIG_UL_FEEDER_DWELL_AFTER_MS));

    /* Back until the switch says PARK: lost steps can stop it short, never carry it past. */
    int32_t moved;
    bool found;
    if (fm_seek(&f->pins, -1, n * S + S / 2, &P_RETURN, &moved, &found) != ESP_OK) {
        fault = UL_FAULT_MOTOR;
        why = "step generator failed on the way back";
        goto out;
    }
    if (!found || sw(f) != 1) {
        fault = UL_FAULT_PARK_NOT_FOUND;
        why = "PARK not found on the way back";
        goto out;
    }
    if ((fault = center(f, probe)) != UL_FAULT_NONE) {
        why = "centring on PARK after the feed failed";
        goto out;
    }
    int expect = ul_feed_return_expect(n, (uint16_t)S, d->lug_steps);
    bool lost = abs((int)moved - expect) > UL_FEED_STEP_SLACK;
    LOCK();
    ul_feed_finish(&f->mem);
    saved = save(f);
    UNLOCK();
    if (!saved) {
        fault = UL_FAULT_STORAGE;
        why = "couldn't save after the feed";
    } else if (lost) {
        fault = UL_FAULT_LOST_STEPS;
        why = "the return trip was a different length than the way out; back at PARK";
        ESP_LOGW(TAG, "%s: return took %d steps, expected %d", d->id, (int)moved, expect);
    } else {
        ESP_LOGI(TAG, "%s: fed slot %u, back at PARK", d->id, n);
    }
out:
    fm_enable(&f->pins, false);
    if (fault != UL_FAULT_NONE) {
        latch(f, fault, why);
    }
}

static void set_moving(feeder_t *f, bool on)
{
    LOCK();
    f->moving = on;
    UNLOCK();
    report(f);
}

/* Run a feed under the motion lock. ESP_ERR_INVALID_STATE if something else is moving. */
static esp_err_t run_feed(feeder_t *f, bool test)
{
    if (xSemaphoreTake(s_motion, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    set_moving(f, true);
    do_feed(f, test);
    set_moving(f, false);
    xSemaphoreGive(s_motion);
    return ESP_OK;
}

/* Find PARK (boot, clear_fault, bench). asked = a person asked for it. */
static esp_err_t run_home(feeder_t *f, bool asked)
{
    if (xSemaphoreTake(s_motion, pdMS_TO_TICKS(60000)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    LOCK();
    bool faulted = f->mem.fault != UL_FAULT_NONE;
    UNLOCK();
    if (faulted) {
        xSemaphoreGive(s_motion);
        return ESP_ERR_INVALID_STATE; /* a person clears it first */
    }
    set_moving(f, true);
    fm_enable(&f->pins, true);
    uint8_t fault = recover(f, asked);
    fm_enable(&f->pins, false);
    if (fault == UL_FAULT_NONE) {
        LOCK();
        bool had = f->mem.in_feed != 0;
        ul_feed_recovered(&f->mem);
        bool ok = !had || save(f);
        UNLOCK();
        if (!ok) {
            fault = UL_FAULT_STORAGE;
        } else if (had) {
            ESP_LOGW(TAG, "%s: recovered an interrupted feed; that slot counts as used", f->d->id);
        }
    }
    if (fault != UL_FAULT_NONE) {
        latch(f, fault, "finding PARK failed; stopped");
    }
    set_moving(f, false);
    xSemaphoreGive(s_motion);
    return fault == UL_FAULT_NONE ? ESP_OK : ESP_FAIL;
}

/* ---------- the schedule ---------- */

static void apply_tz(void)
{
    char tz[UL_TZ_SZ];
    LOCK();
    bool dirty = s_tz_dirty;
    s_tz_dirty = false;
    memcpy(tz, s_tz, sizeof(tz));
    UNLOCK();
    if (!dirty) {
        return;
    }
    if (tz[0]) {
        setenv("TZ", tz, 1);
    } else {
        unsetenv("TZ");
    }
    tzset();
    ESP_LOGI(TAG, "time zone %s", tz[0] ? tz : "UTC");
}

static void tick_one(feeder_t *f, time_t now, uint32_t day, uint16_t minute)
{
    LOCK();
    uint8_t cap = ul_feed_cap(&f->sched, &LIMITS);
    bool changed = f->sched_new ? ul_feed_cap_changed(&f->mem, day, cap) : ul_feed_roll_day(&f->mem, day, cap);
    f->sched_new = false;
    if (changed && !save(f)) {
        /* RAM and NVS disagree on today's count: feed nothing until a person looks. */
        f->mem.fault = UL_FAULT_STORAGE;
    }
    int due = ul_feed_next_due(&f->sched, day, minute, LIMITS.grace_min, &f->tried);
    ul_feed_gate_t g = UL_GATE_OK;
    if (due >= 0) {
        g = ul_feed_gate(&f->mem, f->d->slots, &LIMITS, now);
        const char *name = g == UL_GATE_RECOVER ? "busy" : ul_feed_gate_name(g);
        snprintf(f->skip, sizeof(f->skip), "%s", g == UL_GATE_OK ? "" : name);
    }
    UNLOCK();
    if (due < 0) {
        if (changed) {
            report(f);
        }
        return;
    }
    if (g != UL_GATE_OK) {
        ESP_LOGW(TAG, "%s: %02d:%02d feed skipped (%s)", f->d->id, due / 60, due % 60, f->skip);
        report(f);
        return;
    }
    if (run_feed(f, false) != ESP_OK) {
        LOCK();
        snprintf(f->skip, sizeof(f->skip), "busy");
        UNLOCK();
        report(f);
    }
}

static void task(void *arg)
{
    for (int i = 0; i < s_n; i++) {
        report(&s_f[i]);
    }
    for (;;) {
        apply_tz();
        for (int i = 0; i < s_n; i++) {
            feeder_t *f = &s_f[i];
            LOCK();
            bool home = f->want_home, asked = f->home_asked;
            f->want_home = f->home_asked = false;
            UNLOCK();
            if (home) {
                run_home(f, asked);
            }
        }
        time_t now = time(NULL);
        if (now > TIME_VALID) {
            struct tm lt;
            localtime_r(&now, &lt);
            uint32_t day = ul_feed_day_key(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
            uint16_t minute = (uint16_t)(lt.tm_hour * 60 + lt.tm_min);
            for (int i = 0; i < s_n; i++) {
                tick_one(&s_f[i], now, day, minute);
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_MS));
    }
}

/* ---------- channel ops (called by ul_core) ---------- */

static void op_setup(void *ctx, const ul_output_def_t *def, const char *tz)
{
    feeder_t *f = ctx;
    LOCK();
    memset(&f->sched, 0, sizeof(f->sched));
    f->out[0] = '\0';
    if (def) {
        f->sched.n = def->n_feed_times > UL_FEED_TIMES_MAX ? UL_FEED_TIMES_MAX : def->n_feed_times;
        memcpy(f->sched.min, def->feed_min, sizeof(f->sched.min));
        f->sched.max_per_day = def->max_per_day;
        snprintf(f->out, sizeof(f->out), "%s", def->key);
    }
    f->sched_new = true;
    if (strcmp(tz ? tz : "", s_tz) != 0) {
        snprintf(s_tz, sizeof(s_tz), "%s", tz ? tz : "");
        s_tz_dirty = true;
    }
    UNLOCK();
    ESP_LOGI(TAG, "%s: %u feed time(s), at most %u a day%s", f->d->id, f->sched.n, f->sched.max_per_day,
             def ? "" : " (no output: never feeds)");
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

static const char *feeder_cmd(feeder_t *f, ul_op_t op)
{
    const char *err = NULL;
    LOCK();
    if (f->moving) {
        err = "busy";
    } else if (op == UL_OP_LOAD) {
        if (f->mem.in_feed) {
            err = "busy"; /* recovery pending: PARK isn't confirmed */
        } else if (sw(f) != 1) {
            err = "not_at_park";
        } else {
            ul_feed_load(&f->mem);
            f->skip[0] = '\0';
            if (!save(f)) {
                f->mem.fault = UL_FAULT_STORAGE;
                err = "storage";
            }
        }
    } else if (op == UL_OP_CLEAR_FAULT) {
        f->mem.fault = UL_FAULT_NONE;
        f->skip[0] = '\0';
        f->want_home = f->home_asked = true;
        if (!save(f)) {
            f->mem.fault = UL_FAULT_STORAGE;
            f->want_home = f->home_asked = false;
            err = "storage";
        }
    } else {
        err = "unsupported";
    }
    UNLOCK();
    if (!err) {
        ESP_LOGI(TAG, "%s: %s", f->d->id, op == UL_OP_LOAD ? "loaded, every slot full" : "fault cleared, finding PARK");
    }
    if (!err && op == UL_OP_CLEAR_FAULT && s_task) {
        xTaskNotifyGive(s_task);
    }
    report(f);
    return err;
}

static const char *op_cmd(void *ctx, ul_op_t op)
{
    return feeder_cmd(ctx, op);
}

static const ul_channel_ops_t OPS = {.feeder_setup = op_setup, .feeder_cmd = op_cmd};

/* ---------- bench (feeder_int.h) ---------- */

int fd_count(void) { return s_n; }
const char *fd_id(int i) { return s_f[i].d->id; }

int fd_find(const char *id)
{
    if (!id || !id[0]) {
        return s_n == 1 ? 0 : -1;
    }
    for (int i = 0; i < s_n; i++) {
        if (strcmp(s_f[i].d->id, id) == 0) {
            return i;
        }
    }
    return -1;
}

int fd_switch(int i)
{
    return sw(&s_f[i]);
}

void fd_print_status(int i)
{
    feeder_t *f = &s_f[i];
    LOCK();
    ul_feed_mem_t m = f->mem;
    ul_feed_sched_t s = f->sched;
    bool moving = f->moving;
    UNLOCK();
    const ul_channel_desc_t *d = f->d;
    printf("%s: STEP %d DIR %d EN %d switch %d, %u microsteps, %u slots x %u steps, lug %u, shake %u%s\n", d->id,
           d->gpio, d->dir_gpio, d->en_gpio, d->home_gpio, d->microsteps, d->slots, d->slot_steps, d->lug_steps,
           d->shake_steps, d->reverse ? ", reversed" : "");
    printf("  switch now: %s%s\n", fm_home_raw(&f->pins) ? "pressed" : "released", moving ? " (moving)" : "");
    printf("  fed %u of %u since load, in_feed %u, fault %s\n", m.feeds_done, d->slots, m.in_feed,
           m.fault ? ul_feed_fault_name(m.fault) : "none");
    printf("  day %u: %u of %u today, last %lld\n", (unsigned)m.day, m.today, m.cap_today, (long long)m.last);
    printf("  schedule:");
    for (int k = 0; k < s.n; k++) {
        printf(" %02u:%02u", s.min[k] / 60, s.min[k] % 60);
    }
    printf("%s, max %u/day (firmware cap %d, gap %d min)\n", s.n ? "" : " none", s.max_per_day,
           CONFIG_UL_FEEDER_MAX_PER_DAY, CONFIG_UL_FEEDER_MIN_GAP_MIN);
}

esp_err_t fd_jog(int i, int32_t full_steps)
{
    feeder_t *f = &s_f[i];
    if (xSemaphoreTake(s_motion, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    set_moving(f, true);
    fm_enable(&f->pins, true);
    esp_err_t err = fm_move(&f->pins, full_steps, &P_PROBE);
    fm_enable(&f->pins, false);
    set_moving(f, false);
    xSemaphoreGive(s_motion);
    return err;
}

esp_err_t fd_measure_lug(int i, int *width)
{
    feeder_t *f = &s_f[i];
    if (xSemaphoreTake(s_motion, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_FAIL;
    set_moving(f, true);
    fm_enable(&f->pins, true);
    *width = 0;
    if (sw(f) == 1) {
        int n = 0;
        while (n < 12 && step1(f, -1) && sw(f) == 1) { /* back out of the lug */
            n++;
        }
        if (n < 12 && step1(f, +1) && sw(f) == 1) {
            int w = 1;
            while (w < 12 && step1(f, +1) && sw(f) == 1) { /* across it, counting */
                w++;
            }
            if (w < 12) {
                *width = w;
                err = fm_move(&f->pins, -(1 + w / 2), &P_PROBE); /* to its middle: PARK */
            }
        }
    }
    fm_enable(&f->pins, false);
    set_moving(f, false);
    xSemaphoreGive(s_motion);
    return err;
}

esp_err_t fd_home(int i)
{
    return run_home(&s_f[i], true);
}

esp_err_t fd_test_feed(int i)
{
    return run_feed(&s_f[i], true);
}

const char *fd_cmd(int i, bool load)
{
    return feeder_cmd(&s_f[i], load ? UL_OP_LOAD : UL_OP_CLEAR_FAULT);
}

/* ---------- init ---------- */

static esp_err_t ul_feeder_init(void)
{
    const ul_board_desc_t *b = ul_board_get();
    for (int i = 0; i < b->n_channels; i++) {
        const ul_channel_desc_t *d = &b->ch[i];
        if (d->type != UL_CH_FEEDER) {
            continue;
        }
        if (!s_lock) {
            s_lock = xSemaphoreCreateMutex();
            s_motion = xSemaphoreCreateMutex();
            esp_err_t err = fm_init();
            if (err != ESP_OK) {
                ul_core_report_error("feeder_timer", NULL, "step timer: %s", esp_err_to_name(err));
                return err;
            }
        }
        feeder_t *f = &s_f[s_n];
        memset(f, 0, sizeof(*f));
        f->d = d;
        f->pins = (fm_pins_t){
            .step = d->gpio, .dir = d->dir_gpio, .en = d->en_gpio, .home = d->home_gpio,
            .reverse = d->reverse, .home_active_low = d->home_active_low, .ms = d->microsteps,
        };
        f->tried.min = -1;
        snprintf(f->nvs_key, sizeof(f->nvs_key), "m%08x", (unsigned)ul_crc32(d->id, strlen(d->id)));
        esp_err_t err = fm_pins_init(&f->pins);
        if (err != ESP_OK) {
            ul_core_report_error("feeder_gpio", NULL, "%s: %s", d->id, esp_err_to_name(err));
            continue;
        }
        load(f);
        /* After a power cut mid-feed, or if the rotor isn't at PARK, find it (backward only).
         * Never with a fault latched: a person looks first. */
        f->want_home = f->mem.fault == UL_FAULT_NONE && (f->mem.in_feed != 0 || sw(f) != 1);
        s_n++;
        ESP_ERROR_CHECK(ul_core_register_channel(d->id, &OPS, f));
        ESP_LOGI(TAG, "%s: STEP %d DIR %d EN %d switch %d; fed %u of %u, %s%s", d->id, d->gpio, d->dir_gpio,
                 d->en_gpio, d->home_gpio, f->mem.feeds_done, d->slots,
                 f->mem.fault ? ul_feed_fault_name(f->mem.fault) : "no fault", f->want_home ? ", finding PARK" : "");
    }
    if (s_n == 0) {
        return ESP_OK;
    }
    if (xTaskCreate(task, "ul_feeder", 4096, NULL, 3, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_UL_FEEDER_BRINGUP
    fd_bringup_start();
#endif
    return ESP_OK;
}

UL_MODULE_REGISTER(feeder, "ul_feeder", UL_STAGE_DRIVER, 40, ul_feeder_init)
