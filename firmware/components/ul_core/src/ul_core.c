#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ul_board.h"
#include "ul_contract.h"
#include "ul_core.h"

static const char *TAG = "ul_core";

ESP_EVENT_DEFINE_BASE(UL_EVENT);

#define NVS_NS            "ul_core"
#define SAVE_DELAY_US     (3 * 1000 * 1000)
#define MAX_MODULES       24
#define MAX_FADE_POINTS   8
#define IDENTIFY_TICK_US  (250 * 1000)
#define LIVE_HOLD_US      (10 * 1000 * 1000) /* contracts: a live message holds a program off for 10 s */

typedef struct {
    char id[UL_KEY_SZ];
    const ul_channel_ops_t *ops;
    void *ctx;
    ul_ch_type_t type;
    const ul_channel_desc_t *desc;
    /* servo: the appliance it presses (kept per channel, so it survives config changes) */
    bool busy;                    /* a press is running */
    int at;                       /* where the appliance is: 0 = off, i = modes[i-1] */
    char mode[UL_KEY_SZ];         /* selected mode, as last saved */
    /* feeder: last report from the driver */
    ul_feeder_state_t feeder;
    bool moving;
} chan_t;

typedef struct {
    ul_out_state_t st;
    int ch[UL_ROLE_COUNT];        /* index into s_chans, -1 = none */
    ul_state_msg_t shown;         /* what the hardware was last told */
    int64_t pulse_end_us;         /* 0 = no pulse */
    /* programs (RAM only) */
    int64_t live_hold_us;         /* a live message holds the program off until then (esp_timer time) */
    bool prog_driving;            /* the program drove it last (else the next program step is a takeover) */
} out_rt_t;

static SemaphoreHandle_t s_lock;
static const ul_board_desc_t *s_board;
static chan_t s_chans[UL_MAX_CHANNELS];
static int s_nchan;
static ul_config_t s_cfg;
static out_rt_t s_rt[UL_MAX_OUTPUTS];
static char s_cfg_err[160];
static esp_timer_handle_t s_save_timer, s_pulse_timer, s_identify_timer;
static int64_t s_identify_end_us;
static int s_identify_idx = -2; /* -2 none, -1 all, else index */
static bool s_identify_phase;
static char s_tz_applied[UL_TZ_SZ];
static bool s_tz_set;

static const ul_module_t *s_modules[MAX_MODULES];
static int s_nmodules;

#define LOCK() xSemaphoreTakeRecursive(s_lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGiveRecursive(s_lock)

/* ---------- modules and events ---------- */

void ul_module_register(const ul_module_t *m)
{
    if (s_nmodules < MAX_MODULES) {
        s_modules[s_nmodules++] = m;
    }
}

static int module_cmp(const void *a, const void *b)
{
    const ul_module_t *x = *(const ul_module_t *const *)a, *y = *(const ul_module_t *const *)b;
    if (x->stage != y->stage) {
        return (int)x->stage - (int)y->stage;
    }
    return x->order - y->order;
}

static void run_stage(ul_stage_t stage)
{
    for (int i = 0; i < s_nmodules; i++) {
        const ul_module_t *m = s_modules[i];
        if (m->stage != stage) {
            continue;
        }
        esp_err_t err = m->init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "module %s failed: %s", m->name, esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "module %s ready", m->name);
        }
    }
}

void ul_core_report_error(const char *code, const char *out, const char *fmt, ...)
{
    ul_error_t e = {0};
    snprintf(e.code, sizeof(e.code), "%s", code);
    if (out) {
        snprintf(e.out, sizeof(e.out), "%s", out);
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e.detail, sizeof(e.detail), fmt, ap);
    va_end(ap);
    ESP_LOGW(TAG, "error %s: %s", e.code, e.detail);
    esp_event_post(UL_EVENT, UL_EV_ERROR, &e, sizeof(e), 0);
}

static void post_state(int idx)
{
    esp_event_post(UL_EVENT, UL_EV_STATE, &idx, sizeof(idx), 0);
}

/* Ask ul_program (if built) to re-evaluate now; ul_core doesn't depend on it. */
static void kick_programs(void)
{
    esp_event_post(UL_EVENT, UL_EV_PROGRAM, NULL, 0, 0);
}

/*
 * The config's tz becomes the process time zone, for everything timed by the
 * local clock (programs, feeder schedules). Only ul_core calls setenv("TZ"),
 * always with its lock held, so two writers never race. Lock held.
 */
static void apply_tz(void)
{
    if (s_tz_set && strcmp(s_tz_applied, s_cfg.tz) == 0) {
        return;
    }
    memcpy(s_tz_applied, s_cfg.tz, sizeof(s_tz_applied));
    s_tz_set = true;
    if (s_tz_applied[0]) {
        setenv("TZ", s_tz_applied, 1);
    } else {
        unsetenv("TZ");
    }
    tzset();
    ESP_LOGI(TAG, "time zone %s", s_tz_applied[0] ? s_tz_applied : "UTC");
}

bool ul_core_clock_valid(void)
{
    return time(NULL) > UL_TIME_VALID;
}

/* ---------- channels ---------- */

esp_err_t ul_core_register_channel(const char *id, const ul_channel_ops_t *ops, void *ctx)
{
    if (!s_board || s_nchan >= UL_MAX_CHANNELS) {
        return ESP_ERR_INVALID_STATE;
    }
    int bi = ul_board_find_channel(s_board, id);
    if (bi < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    chan_t *c = &s_chans[s_nchan++];
    snprintf(c->id, sizeof(c->id), "%s", id);
    c->ops = ops;
    c->ctx = ctx;
    c->type = s_board->ch[bi].type;
    c->desc = &s_board->ch[bi];
    return ESP_OK;
}

static int find_chan(const char *id)
{
    for (int i = 0; i < s_nchan; i++) {
        if (strcmp(s_chans[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

static void chan_off(int ci)
{
    const chan_t *c = &s_chans[ci];
    static const float zero4[1][4] = {{0}};
    float zero = 0;
    if (c->ops->set_duty) {
        c->ops->set_duty(c->ctx, &zero, 1, 0);
    }
    if (c->ops->set_on) {
        c->ops->set_on(c->ctx, false);
    }
    if (c->ops->set_rgbw) {
        c->ops->set_rgbw(c->ctx, zero4, 1, 0, 0);
    }
}

/* ---------- cycle outputs: pressing an appliance's own button ---------- */

static chan_t *press_chan(int idx)
{
    int ci = s_rt[idx].ch[UL_ROLE_PRESS];
    return s_cfg.out[idx].kind == UL_KIND_CYCLE && ci >= 0 ? &s_chans[ci] : NULL;
}

/* The press channel's description, from the board even when its driver is missing. */
static const ul_channel_desc_t *press_desc(int idx)
{
    if (s_cfg.out[idx].kind != UL_KIND_CYCLE) {
        return NULL;
    }
    int bi = ul_board_find_channel(s_board, s_cfg.out[idx].ch[UL_ROLE_PRESS]);
    return bi < 0 ? NULL : &s_board->ch[bi];
}

static void save_cycles(void);
static void feeder_fill(int idx);

/* One press toward the target if none is running. Called with the lock held. */
static void cycle_step(int idx)
{
    chan_t *c = press_chan(idx);
    if (!c || c->busy || !c->ops->press) {
        return;
    }
    int target = ul_cycle_target(c->desc, &s_rt[idx].st.cur);
    if (ul_cycle_presses(c->desc, c->at, target) == 0) {
        return;
    }
    c->busy = true;
    esp_err_t err = c->ops->press(c->ctx);
    if (err != ESP_OK) {
        c->busy = false;
        ul_core_report_error("press_failed", s_cfg.out[idx].key, "%s: %s", c->id, esp_err_to_name(err));
    }
}

/* Fresh state for output idx (channels bound); cycle outputs start from their channel. */
static void init_out_state(int idx)
{
    const ul_output_def_t *d = &s_cfg.out[idx];
    const ul_channel_desc_t *pd = press_desc(idx);
    if (!pd) {
        ul_state_init(&s_rt[idx].st, d);
        feeder_fill(idx);
        return;
    }
    ul_cycle_init(&s_rt[idx].st, d, pd);
    chan_t *c = press_chan(idx);
    if (c) {
        if (ul_cycle_index(pd, c->mode) > 0) {
            snprintf(s_rt[idx].st.cur.mode, UL_KEY_SZ, "%s", c->mode);
        }
        snprintf(s_rt[idx].st.cur.at, UL_KEY_SZ, "%s", ul_cycle_name(pd, c->at));
    }
}

void ul_core_press_done(const char *channel_id, bool ok)
{
    int idx = -1;
    LOCK();
    int ci = find_chan(channel_id);
    if (ci < 0) {
        UNLOCK();
        return;
    }
    chan_t *c = &s_chans[ci];
    c->busy = false;
    if (ok) {
        c->at = (c->at + 1) % (c->desc->n_modes + 1);
    }
    for (int i = 0; i < s_cfg.n; i++) {
        if (s_rt[i].ch[UL_ROLE_PRESS] == ci) {
            idx = i;
        }
    }
    if (idx >= 0) {
        snprintf(s_rt[idx].st.cur.at, UL_KEY_SZ, "%s", ul_cycle_name(c->desc, c->at));
    }
    if (ok) {
        save_cycles(); /* every press: a reboot must not lose count */
    }
    if (idx >= 0) {
        if (ok) {
            cycle_step(idx);
        } else {
            ul_core_report_error("press_failed", s_cfg.out[idx].key, "%s: press not completed", c->id);
        }
    }
    UNLOCK();
    if (idx >= 0) {
        post_state(idx);
    }
}

/* ---------- feeder outputs: the driver schedules itself ---------- */

static int out_for_chan(int ci, ul_role_t role)
{
    for (int i = 0; i < s_cfg.n; i++) {
        if (s_rt[i].ch[role] == ci) {
            return i;
        }
    }
    return -1;
}

/* Copy the driver's last report into a feeder output's state. Called with the lock held. */
static void feeder_fill(int idx)
{
    int ci = s_cfg.out[idx].kind == UL_KIND_FEEDER ? s_rt[idx].ch[UL_ROLE_MOTOR] : -1;
    if (ci < 0) {
        return;
    }
    ul_state_msg_t *c = &s_rt[idx].st.cur;
    c->on = s_chans[ci].moving;
    c->feeder = s_chans[ci].feeder;
    c->fields |= UL_F_FEEDER;
    snprintf(c->src, sizeof(c->src), "device");
}

/* Tell every feeder channel which output (if any) uses it now. Called with the lock held. */
static void feeder_setup_all(void)
{
    for (int ci = 0; ci < s_nchan; ci++) {
        chan_t *c = &s_chans[ci];
        if (c->type != UL_CH_FEEDER || !c->ops->feeder_setup) {
            continue;
        }
        int idx = out_for_chan(ci, UL_ROLE_MOTOR);
        c->ops->feeder_setup(c->ctx, idx >= 0 ? &s_cfg.out[idx] : NULL);
    }
}

void ul_core_feeder_report(const char *channel_id, const ul_feeder_state_t *st, bool moving)
{
    LOCK();
    int ci = find_chan(channel_id);
    if (ci < 0) {
        UNLOCK();
        return;
    }
    s_chans[ci].feeder = *st;
    s_chans[ci].moving = moving;
    int idx = out_for_chan(ci, UL_ROLE_MOTOR);
    if (idx >= 0) {
        feeder_fill(idx);
    }
    UNLOCK();
    if (idx >= 0) {
        post_state(idx);
    }
}

const char *ul_core_feeder_cmd(const char *key, ul_op_t op)
{
    LOCK();
    int idx = ul_core_find_output(key);
    if (idx < 0 || s_cfg.out[idx].kind != UL_KIND_FEEDER) {
        UNLOCK();
        return idx < 0 ? "no_such_output" : "not_a_feeder";
    }
    int ci = s_rt[idx].ch[UL_ROLE_MOTOR];
    const chan_t *c = ci >= 0 ? &s_chans[ci] : NULL;
    UNLOCK();
    /* The driver takes its own lock and may read the switch: don't hold ul_core's. */
    if (!c || !c->ops->feeder_cmd) {
        return "channel_unavailable";
    }
    return c->ops->feeder_cmd(c->ctx, op);
}

/* ---------- driving outputs ---------- */

static void drive(int idx, const ul_state_msg_t *target, uint32_t fade_ms)
{
    const ul_output_def_t *d = &s_cfg.out[idx];
    out_rt_t *rt = &s_rt[idx];
    if (d->kind == UL_KIND_CYCLE) {
        rt->shown = *target;
        cycle_step(idx); /* the target is already in rt->st.cur */
        return;
    }
    if (d->kind == UL_KIND_FEEDER) {
        rt->shown = *target; /* nothing to drive: a feeder only ever moves on its own schedule */
        return;
    }
    int n = 1;
    if (fade_ms >= 300) {
        n = (int)(fade_ms / 100);
        n = n > MAX_FADE_POINTS ? MAX_FADE_POINTS : n;
    }
    float duty[UL_ROLE_COUNT][MAX_FADE_POINTS];
    float rgbw[MAX_FADE_POINTS][4];
    for (int i = 0; i < n; i++) {
        ul_state_msg_t mid;
        ul_render_t r;
        ul_state_lerp(&rt->shown, target, (float)(i + 1) / (float)n, &mid);
        ul_render(d, &mid, &r);
        for (int role = 0; role < UL_ROLE_COUNT; role++) {
            duty[role][i] = r.v[role];
        }
        memcpy(rgbw[i], r.rgbw, sizeof(rgbw[i]));
    }
    for (int role = 0; role < UL_ROLE_COUNT; role++) {
        int ci = rt->ch[role];
        if (ci < 0) {
            continue;
        }
        const chan_t *c = &s_chans[ci];
        if (role == UL_ROLE_COIL && c->ops->set_on) {
            c->ops->set_on(c->ctx, duty[role][n - 1] > 0.5f);
        } else if (role == UL_ROLE_DATA && c->ops->set_rgbw) {
            c->ops->set_rgbw(c->ctx, (const float (*)[4])rgbw, n, d->pixels, fade_ms);
        } else if (c->ops->set_duty) {
            c->ops->set_duty(c->ctx, duty[role], n, fade_ms);
        }
    }
    rt->shown = *target;
}

static void bind_channels(int idx)
{
    const ul_output_def_t *d = &s_cfg.out[idx];
    for (int role = 0; role < UL_ROLE_COUNT; role++) {
        s_rt[idx].ch[role] = d->ch[role][0] ? find_chan(d->ch[role]) : -1;
        if (d->ch[role][0] && s_rt[idx].ch[role] < 0) {
            ul_core_report_error("channel_unavailable", d->key, "channel %s has no driver", d->ch[role]);
        }
    }
}

/* ---------- persistence ---------- */

/* Each output's state, saved a few seconds after a change (key "states2"). */
typedef struct __attribute__((packed)) {
    char key[UL_KEY_SZ];
    uint8_t kind;
    uint8_t on;
    float level;
    uint16_t cct;
    uint8_t color[3];
    float white;
} saved_look_t;

typedef struct __attribute__((packed)) {
    saved_look_t look;
    uint8_t auto_;          /* follows its program, so it keeps following after a reboot without the server */
    int64_t manual_until;   /* unix time a manual change holds until, 0 = none */
} saved_t;

/* Firmware before programs saved saved_look_t records under "states": read once, then replaced. */
#define STATES_KEY     "states2"
#define STATES_OLD_KEY "states"

static void save_states(void *arg)
{
    static saved_t rec[UL_MAX_OUTPUTS]; /* esp_timer task only */
    LOCK();
    int n = s_cfg.n;
    for (int i = 0; i < n; i++) {
        const ul_state_msg_t *c = &s_rt[i].st.cur;
        saved_look_t *l = &rec[i].look;
        memset(&rec[i], 0, sizeof(rec[i]));
        memcpy(l->key, s_cfg.out[i].key, sizeof(l->key));
        l->kind = (uint8_t)s_cfg.out[i].kind;
        l->on = s_cfg.out[i].kind == UL_KIND_SOLENOID || s_cfg.out[i].kind == UL_KIND_FEEDER ? 0 : c->on;
        l->level = c->level;
        l->cct = c->cct;
        memcpy(l->color, c->color, 3);
        l->white = c->white;
        rec[i].auto_ = c->auto_;
        rec[i].manual_until = c->manual_until;
    }
    UNLOCK();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, STATES_KEY, rec, (size_t)n * sizeof(saved_t)) == ESP_OK) {
            nvs_erase_key(h, STATES_OLD_KEY); /* ESP_ERR_NVS_NOT_FOUND once it's gone */
        }
        nvs_commit(h);
        nvs_close(h);
    }
    save_cycles();
}

/* Servo channels: where each appliance is and its selected mode. Saved on every press. */
typedef struct __attribute__((packed)) {
    char ch[UL_KEY_SZ];
    uint8_t at;
    char mode[UL_KEY_SZ];
} saved_cycle_t;

static void save_cycles(void)
{
    saved_cycle_t rec[UL_MAX_CHANNELS];
    int n = 0;
    LOCK();
    for (int ci = 0; ci < s_nchan; ci++) {
        chan_t *c = &s_chans[ci];
        if (c->type != UL_CH_SERVO) {
            continue;
        }
        for (int i = 0; i < s_cfg.n; i++) {
            if (s_rt[i].ch[UL_ROLE_PRESS] == ci) {
                memcpy(c->mode, s_rt[i].st.cur.mode, sizeof(c->mode));
            }
        }
        memset(&rec[n], 0, sizeof(rec[n]));
        memcpy(rec[n].ch, c->id, sizeof(rec[n].ch));
        rec[n].at = (uint8_t)c->at;
        memcpy(rec[n].mode, c->mode, sizeof(rec[n].mode));
        n++;
    }
    UNLOCK();
    if (n == 0) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "cycles", rec, (size_t)n * sizeof(saved_cycle_t));
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load_cycles(void)
{
    saved_cycle_t rec[UL_MAX_CHANNELS];
    size_t len = sizeof(rec);
    int n = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "cycles", rec, &len) == ESP_OK) {
            n = (int)(len / sizeof(saved_cycle_t));
        }
        nvs_close(h);
    }
    for (int ci = 0; ci < s_nchan; ci++) {
        chan_t *c = &s_chans[ci];
        if (c->type != UL_CH_SERVO) {
            continue;
        }
        c->at = 0;
        snprintf(c->mode, sizeof(c->mode), "%s", ul_cycle_name(c->desc, 1));
        for (int k = 0; k < n; k++) {
            if (strncmp(rec[k].ch, c->id, UL_KEY_SZ) != 0) {
                continue;
            }
            /* The modes may have changed since (a rewritten board): stay in range. */
            c->at = rec[k].at <= c->desc->n_modes ? rec[k].at : 0;
            rec[k].mode[UL_KEY_SZ - 1] = '\0';
            if (ul_cycle_index(c->desc, rec[k].mode) > 0) {
                memcpy(c->mode, rec[k].mode, sizeof(c->mode));
            }
        }
    }
}

static void schedule_save(void)
{
    esp_timer_stop(s_save_timer);
    esp_timer_start_once(s_save_timer, SAVE_DELAY_US);
}

static void restore_states(void)
{
    static saved_t rec[UL_MAX_OUTPUTS];
    static saved_look_t old[UL_MAX_OUTPUTS];
    size_t len = sizeof(rec);
    int n = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, STATES_KEY, rec, &len) == ESP_OK) {
            n = (int)(len / sizeof(saved_t));
        } else {
            len = sizeof(old);
            if (nvs_get_blob(h, STATES_OLD_KEY, old, &len) == ESP_OK) {
                n = (int)(len / sizeof(saved_look_t));
                for (int k = 0; k < n; k++) {
                    memset(&rec[k], 0, sizeof(rec[k]));
                    rec[k].look = old[k];
                }
            }
        }
        nvs_close(h);
    }
    for (int i = 0; i < s_cfg.n; i++) {
        const ul_output_def_t *d = &s_cfg.out[i];
        init_out_state(i);
        s_rt[i].shown = s_rt[i].st.cur;
        s_rt[i].shown.on = false;
        ul_state_msg_t *c = &s_rt[i].st.cur;
        for (int k = 0; k < n; k++) {
            const saved_look_t *l = &rec[k].look;
            if (strncmp(l->key, d->key, UL_KEY_SZ) == 0 && l->kind == d->kind) {
                c->on = l->on;
                c->level = l->level;
                c->cct = l->cct;
                memcpy(c->color, l->color, 3);
                c->white = l->white;
                c->auto_ = rec[k].auto_ != 0;
                c->manual_until = c->auto_ ? rec[k].manual_until : 0;
                break;
            }
        }
        if (d->power_on == UL_POWER_ON_OFF || d->kind == UL_KIND_SOLENOID) {
            c->on = false;
        } else if (d->power_on == UL_POWER_ON_ON) {
            c->on = true;
        }
        snprintf(c->src, sizeof(c->src), "device");
        feeder_fill(i); /* on = moving, from the driver, never from saved state */
    }
}

/*
 * The config is kept as its JSON in a blob ("cfg"): an NVS string holds at most
 * 4000 bytes, which a full config with programs can pass. Older firmware kept
 * it as a string ("config"), still read once.
 */
#define CONFIG_KEY     "cfg"
#define CONFIG_OLD_KEY "config"

static void save_config(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_erase_key(h, CONFIG_OLD_KEY);
    if (s_cfg.rev == 0) {
        nvs_erase_key(h, CONFIG_KEY);
    } else {
        char *json = ul_config_encode(&s_cfg);
        if (json) {
            esp_err_t err = nvs_set_blob(h, CONFIG_KEY, json, strlen(json));
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "saving config rev %d: %s", s_cfg.rev, esp_err_to_name(err));
            }
            free(json);
        }
    }
    nvs_commit(h);
    nvs_close(h);
}

static void load_config(void)
{
    ul_mapping_default(s_board, &s_cfg);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = 0;
    bool blob = nvs_get_blob(h, CONFIG_KEY, NULL, &len) == ESP_OK && len > 0;
    if (blob || (nvs_get_str(h, CONFIG_OLD_KEY, NULL, &len) == ESP_OK && len > 1)) {
        char *json = malloc(len);
        ul_config_t *c = malloc(sizeof(*c));
        if (json && c &&
            (blob ? nvs_get_blob(h, CONFIG_KEY, json, &len) : nvs_get_str(h, CONFIG_OLD_KEY, json, &len)) == ESP_OK) {
            char err[120];
            if (ul_config_decode(json, blob ? len : len - 1, c, err, sizeof(err)) == 0 &&
                ul_mapping_validate(s_board, c, err, sizeof(err)) == 0) {
                s_cfg = *c;
            } else {
                snprintf(s_cfg_err, sizeof(s_cfg_err), "saved config ignored: %s", err);
                ESP_LOGW(TAG, "%s", s_cfg_err);
            }
        }
        free(json);
        free(c);
    }
    nvs_close(h);
}

/* ---------- timers: pulses and identify ---------- */

static void pulse_tick(void *arg)
{
    int64_t now = esp_timer_get_time();
    int64_t next = 0;
    int ended[UL_MAX_OUTPUTS], n_ended = 0;
    LOCK();
    for (int i = 0; i < s_cfg.n; i++) {
        out_rt_t *rt = &s_rt[i];
        if (!rt->pulse_end_us) {
            continue;
        }
        if (rt->pulse_end_us <= now) {
            rt->pulse_end_us = 0;
            rt->st.cur.on = false;
            rt->st.cur.fields &= ~(uint32_t)UL_F_PULSE_LEFT;
            drive(i, &rt->st.cur, 0);
            ended[n_ended++] = i;
        } else if (!next || rt->pulse_end_us < next) {
            next = rt->pulse_end_us;
        }
    }
    if (next) {
        esp_timer_start_once(s_pulse_timer, (uint64_t)(next - now));
    }
    UNLOCK();
    for (int i = 0; i < n_ended; i++) {
        post_state(ended[i]);
    }
}

static void identify_tick(void *arg)
{
    LOCK();
    bool done = esp_timer_get_time() >= s_identify_end_us;
    s_identify_phase = !s_identify_phase;
    for (int i = 0; i < s_cfg.n; i++) {
        if (s_identify_idx != -1 && s_identify_idx != i) {
            continue;
        }
        ul_kind_t k = s_cfg.out[i].kind;
        if (k == UL_KIND_RELAY || k == UL_KIND_SOLENOID || k == UL_KIND_MOTION || k == UL_KIND_CYCLE ||
            k == UL_KIND_FEEDER) {
            continue; /* identify blinks lights only: never cycle relays, valves, servos or feeders */
        }
        if (done) {
            drive(i, &s_rt[i].st.cur, 0);
            continue;
        }
        ul_state_msg_t blink = s_rt[i].st.cur;
        blink.on = s_identify_phase;
        blink.level = 1.0f;
        drive(i, &blink, 0);
    }
    if (done) {
        esp_timer_stop(s_identify_timer);
        s_identify_idx = -2;
    }
    UNLOCK();
}

/* ---------- public API ---------- */

int ul_core_output_count(void)
{
    return s_cfg.n;
}

int ul_core_find_output(const char *key)
{
    for (int i = 0; i < s_cfg.n; i++) {
        if (strcmp(s_cfg.out[i].key, key) == 0) {
            return i;
        }
    }
    return -1;
}

bool ul_core_output_def(int idx, ul_output_def_t *out)
{
    LOCK();
    bool ok = idx >= 0 && idx < s_cfg.n;
    if (ok) {
        *out = s_cfg.out[idx];
    }
    UNLOCK();
    return ok;
}

bool ul_core_output_state(int idx, ul_state_msg_t *out)
{
    LOCK();
    bool ok = idx >= 0 && idx < s_cfg.n;
    if (ok) {
        *out = s_rt[idx].st.cur;
        if (s_rt[idx].pulse_end_us) {
            int64_t left = (s_rt[idx].pulse_end_us - esp_timer_get_time()) / 1000;
            out->pulse_ms_left = left > 0 ? (uint32_t)left : 0;
            out->fields |= UL_F_PULSE_LEFT;
        }
        out->fields &= ~(uint32_t)(UL_F_FADE | UL_F_AUTO | UL_F_MANUAL_UNTIL);
        if (s_cfg.out[idx].program[0]) {
            /* auto only for outputs with a program; manual_until only while it holds. */
            out->fields |= UL_F_AUTO;
            if (out->auto_ && out->manual_until > 0 &&
                (!ul_core_clock_valid() || out->manual_until > (int64_t)time(NULL))) {
                out->fields |= UL_F_MANUAL_UNTIL;
            }
        }
    }
    UNLOCK();
    return ok;
}

void ul_core_config(ul_config_t *out)
{
    LOCK();
    *out = s_cfg;
    UNLOCK();
}

int ul_core_config_rev(void)
{
    return s_cfg.rev;
}

const char *ul_core_config_error(void)
{
    if (!s_board && ul_board_error()) {
        return ul_board_error();
    }
    return s_cfg_err[0] ? s_cfg_err : NULL;
}

esp_err_t ul_core_apply(const char *key, const ul_state_msg_t *msg, bool live)
{
    LOCK();
    int idx = ul_core_find_output(key);
    if (idx < 0) {
        UNLOCK();
        return ESP_ERR_NOT_FOUND;
    }
    const ul_output_def_t *d = &s_cfg.out[idx];
    if (d->kind == UL_KIND_SOLENOID || d->kind == UL_KIND_MOTION || d->kind == UL_KIND_FEEDER) {
        UNLOCK();
        return ESP_ERR_NOT_SUPPORTED; /* solenoids only pulse; motion is an input; feeders feed on their own schedule */
    }
    const ul_channel_desc_t *pd = press_desc(idx);
    out_rt_t *rt = &s_rt[idx];
    ul_state_msg_t before = rt->st.cur;
    int applied = pd ? ul_cycle_apply(&rt->st, d, pd, msg, live) : ul_state_apply(&rt->st, d, msg, live);
    if (!applied) {
        UNLOCK();
        return ESP_ERR_INVALID_STATE;
    }
    int64_t now = (int64_t)time(NULL);
    bool has_prog = d->program[0] != '\0';
    if (has_prog && !live && now > UL_TIME_VALID && ul_state_follows(d, &rt->st.cur, now)) {
        /* The program is in charge: showing this set's own fields would flash a stale look.
         * Keep what is shown; the program service takes it from here (with a fade if it
         * was held). */
        ul_state_keep_look(&rt->st.cur, &before);
        rt->live_hold_us = 0;
    } else {
        if (has_prog) {
            rt->prog_driving = false;
            if (live && rt->st.cur.auto_) {
                rt->live_hold_us = esp_timer_get_time() + LIVE_HOLD_US; /* don't fight a dragged slider */
            } else if (!live) {
                rt->live_hold_us = 0;
            }
        }
        uint32_t fade = (msg->fields & UL_F_FADE) ? msg->fade_ms : (live ? 60 : 400);
        if (s_identify_idx == -2 || pd) {
            drive(idx, &rt->st.cur, fade);
        }
    }
    schedule_save();
    UNLOCK();
    post_state(idx);
    if (has_prog) {
        kick_programs();
    }
    return ESP_OK;
}

esp_err_t ul_core_apply_config(const char *json, size_t len)
{
    if (!s_board) {
        return ESP_ERR_INVALID_STATE;
    }
    ul_config_t *c = malloc(sizeof(*c));
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    char err[120];
    esp_err_t rc = ESP_OK;
    if (len == 0) {
        ul_mapping_default(s_board, c);
    } else if (ul_config_decode(json, len, c, err, sizeof(err)) != 0 ||
               ul_mapping_validate(s_board, c, err, sizeof(err)) != 0) {
        LOCK();
        snprintf(s_cfg_err, sizeof(s_cfg_err), "config rev rejected: %s", err);
        UNLOCK();
        ul_core_report_error("config_rejected", NULL, "%s", err);
        esp_event_post(UL_EVENT, UL_EV_INFO, NULL, 0, 0);
        free(c);
        return ESP_ERR_INVALID_ARG;
    }

    LOCK();
    if (c->rev == s_cfg.rev && len != 0 && s_cfg_err[0] == '\0') {
        UNLOCK();
        free(c);
        return ESP_OK; /* retained copy of what we already run */
    }
    /* Keep the state of outputs that survive with the same key and kind. */
    static out_rt_t old_rt[UL_MAX_OUTPUTS];
    static ul_config_t old_cfg;
    memcpy(old_rt, s_rt, sizeof(old_rt));
    old_cfg = s_cfg;
    s_cfg = *c;
    s_cfg_err[0] = '\0';
    bool used[UL_MAX_CHANNELS] = {0};
    for (int i = 0; i < s_cfg.n; i++) {
        const ul_output_def_t *d = &s_cfg.out[i];
        memset(&s_rt[i], 0, sizeof(s_rt[i]));
        bind_channels(i);
        init_out_state(i);
        s_rt[i].shown = s_rt[i].st.cur;
        s_rt[i].shown.on = false;
        for (int k = 0; k < old_cfg.n; k++) {
            if (strcmp(old_cfg.out[k].key, d->key) == 0 && old_cfg.out[k].kind == d->kind &&
                (d->kind != UL_KIND_CYCLE || strcmp(old_cfg.out[k].ch[UL_ROLE_PRESS], d->ch[UL_ROLE_PRESS]) == 0)) {
                s_rt[i].st = old_rt[k].st;
                s_rt[i].shown = old_rt[k].shown;
                break;
            }
        }
        for (int r = 0; r < UL_ROLE_COUNT; r++) {
            if (s_rt[i].ch[r] >= 0) {
                used[s_rt[i].ch[r]] = true;
            }
        }
    }
    for (int ci = 0; ci < s_nchan; ci++) {
        if (!used[ci]) {
            chan_off(ci);
        }
    }
    apply_tz();
    feeder_setup_all();
    for (int i = 0; i < s_cfg.n; i++) {
        feeder_fill(i);
        drive(i, &s_rt[i].st.cur, 0);
    }
    save_config();
    schedule_save();
    int n = s_cfg.n;
    UNLOCK();
    free(c);
    ESP_LOGI(TAG, "config rev %d applied, %d outputs", s_cfg.rev, n);
    esp_event_post(UL_EVENT, UL_EV_INFO, NULL, 0, 0);
    for (int i = 0; i < n; i++) {
        post_state(i);
    }
    kick_programs();
    return rc;
}

esp_err_t ul_core_pulse(const char *key, uint32_t ms)
{
    LOCK();
    int idx = ul_core_find_output(key);
    if (idx < 0 || s_cfg.out[idx].kind != UL_KIND_SOLENOID) {
        UNLOCK();
        return idx < 0 ? ESP_ERR_NOT_FOUND : ESP_ERR_NOT_SUPPORTED;
    }
    uint32_t max = s_cfg.out[idx].max_on_ms;
    if (ms > max) {
        ms = max;
    }
    out_rt_t *rt = &s_rt[idx];
    rt->st.cur.on = true;
    snprintf(rt->st.cur.src, sizeof(rt->st.cur.src), "device");
    rt->pulse_end_us = esp_timer_get_time() + (int64_t)ms * 1000;
    drive(idx, &rt->st.cur, 0);
    esp_timer_stop(s_pulse_timer);
    UNLOCK();
    pulse_tick(NULL); /* reschedules for the earliest end */
    post_state(idx);
    return ESP_OK;
}

esp_err_t ul_core_close(const char *key)
{
    LOCK();
    int idx = ul_core_find_output(key);
    if (idx < 0 || s_cfg.out[idx].kind != UL_KIND_SOLENOID) {
        UNLOCK();
        return idx < 0 ? ESP_ERR_NOT_FOUND : ESP_ERR_NOT_SUPPORTED;
    }
    bool running = s_rt[idx].pulse_end_us != 0;
    if (running) {
        s_rt[idx].pulse_end_us = esp_timer_get_time(); /* ends now: pulse_tick drives it off */
        esp_timer_stop(s_pulse_timer);
    }
    UNLOCK();
    if (running) {
        pulse_tick(NULL); /* closes it, posts state, reschedules for the other valves */
    }
    return ESP_OK;
}

esp_err_t ul_core_sync(const char *key, const char *at, const char *src)
{
    LOCK();
    int idx = ul_core_find_output(key);
    if (idx < 0 || s_cfg.out[idx].kind != UL_KIND_CYCLE) {
        UNLOCK();
        return idx < 0 ? ESP_ERR_NOT_FOUND : ESP_ERR_NOT_SUPPORTED;
    }
    chan_t *c = press_chan(idx);
    if (!c) {
        UNLOCK();
        return ESP_ERR_NOT_FOUND;
    }
    if (c->busy) {
        UNLOCK();
        return ESP_ERR_INVALID_STATE;
    }
    int pos = ul_cycle_index(c->desc, at);
    if (pos < 0) {
        UNLOCK();
        return ESP_ERR_INVALID_ARG;
    }
    c->at = pos;
    ul_cycle_sync(&s_rt[idx].st, c->desc, pos);
    snprintf(s_rt[idx].st.cur.src, sizeof(s_rt[idx].st.cur.src), "%s", src && src[0] ? src : "device");
    save_cycles();
    schedule_save();
    UNLOCK();
    post_state(idx);
    return ESP_OK;
}

esp_err_t ul_core_identify(const char *key, uint32_t ms)
{
    LOCK();
    int idx = -1;
    if (key && key[0]) {
        idx = ul_core_find_output(key);
        if (idx < 0) {
            UNLOCK();
            return ESP_ERR_NOT_FOUND;
        }
    }
    s_identify_idx = idx;
    s_identify_end_us = esp_timer_get_time() + (int64_t)ms * 1000;
    s_identify_phase = false;
    esp_timer_stop(s_identify_timer);
    esp_timer_start_periodic(s_identify_timer, IDENTIFY_TICK_US);
    UNLOCK();
    return ESP_OK;
}

bool ul_core_output_program(int idx, ul_output_def_t *def, ul_program_t *prog)
{
    bool ok = false;
    LOCK();
    if (idx >= 0 && idx < s_cfg.n && s_cfg.out[idx].program[0]) {
        for (int k = 0; k < s_cfg.n_programs; k++) {
            if (strcmp(s_cfg.programs[k].id, s_cfg.out[idx].program) == 0) {
                *def = s_cfg.out[idx];
                *prog = s_cfg.programs[k];
                ok = true;
                break;
            }
        }
    }
    UNLOCK();
    return ok;
}

esp_err_t ul_core_program_drive(int idx, const ul_state_msg_t *look, const ul_program_drive_t *o, bool *posted)
{
    if (posted) {
        *posted = false;
    }
    int64_t now = (int64_t)time(NULL);
    if (now <= UL_TIME_VALID) {
        return ESP_ERR_INVALID_STATE; /* outputs keep their saved state and power_on until the clock is set */
    }
    LOCK();
    if (idx < 0 || idx >= s_cfg.n || !s_cfg.out[idx].program[0]) {
        UNLOCK();
        return ESP_ERR_NOT_FOUND;
    }
    const ul_output_def_t *d = &s_cfg.out[idx];
    out_rt_t *rt = &s_rt[idx];
    ul_state_msg_t *cur = &rt->st.cur;
    bool post = false;
    if (cur->manual_until && cur->manual_until <= now) {
        cur->manual_until = 0; /* the manual change has had its time: back to the program */
        post = true;
        schedule_save();
    }
    bool identifying = s_identify_idx == -1 || s_identify_idx == idx;
    if (!ul_state_follows(d, cur, now) || rt->live_hold_us > esp_timer_get_time() || identifying) {
        UNLOCK();
        if (post) {
            post_state(idx);
            if (posted) {
                *posted = true;
            }
        }
        return ESP_ERR_INVALID_STATE;
    }
    rt->live_hold_us = 0;
    char src[UL_SRC_SZ];
    snprintf(src, sizeof(src), "program:%s", d->program);
    bool takeover = !rt->prog_driving || strcmp(cur->src, src) != 0;
    bool was_on = cur->on;
    bool changed = ul_state_apply_look(cur, d, look);
    memcpy(cur->src, src, sizeof(cur->src));
    if (changed || takeover) {
        uint32_t fade = d->kind == UL_KIND_RELAY ? 0 : takeover ? o->takeover_ms : o->fade_ms;
        drive(idx, cur, fade);
    }
    rt->prog_driving = true;
    /* No schedule_save(): a program's looks are recomputed, never written to flash. */
    post = post || takeover || cur->on != was_on || o->publish;
    UNLOCK();
    if (post) {
        post_state(idx);
        if (posted) {
            *posted = true;
        }
    }
    return ESP_OK;
}

esp_err_t ul_core_forget(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_erase_all(h);
        err = nvs_commit(h);
        nvs_close(h);
    }
    return err;
}

/* ---------- boot ---------- */

static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS unreadable (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

esp_err_t ul_core_boot(void)
{
    ESP_ERROR_CHECK(init_nvs());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_lock = xSemaphoreCreateRecursiveMutex();

    const esp_timer_create_args_t save = {.callback = save_states, .name = "ul_save"};
    const esp_timer_create_args_t pulse = {.callback = pulse_tick, .name = "ul_pulse"};
    const esp_timer_create_args_t ident = {.callback = identify_tick, .name = "ul_identify"};
    ESP_ERROR_CHECK(esp_timer_create(&save, &s_save_timer));
    ESP_ERROR_CHECK(esp_timer_create(&pulse, &s_pulse_timer));
    ESP_ERROR_CHECK(esp_timer_create(&ident, &s_identify_timer));

    qsort(s_modules, (size_t)s_nmodules, sizeof(s_modules[0]), module_cmp);

    ul_board_load();
    s_board = ul_board_get();
    if (s_board) {
        run_stage(UL_STAGE_DRIVER);
        LOCK();
        load_config();
        load_cycles();
        for (int i = 0; i < s_cfg.n; i++) {
            bind_channels(i);
        }
        apply_tz();
        feeder_setup_all();
        restore_states();
        for (int i = 0; i < s_cfg.n; i++) {
            drive(i, &s_rt[i].st.cur, s_cfg.out[i].kind == UL_KIND_RELAY ? 0 : 300);
        }
        UNLOCK();
        ESP_LOGI(TAG, "%d channels, %d outputs (config rev %d)", s_nchan, s_cfg.n, s_cfg.rev);
    } else {
        ESP_LOGW(TAG, "no usable board descriptor; outputs stay off");
    }
    run_stage(UL_STAGE_SERVICE);
    return ESP_OK;
}
