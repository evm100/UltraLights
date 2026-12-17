/*
 * ul_core: the device model. Owns the outputs, their state and the boot
 * sequence. Drivers register channels with it; services change outputs only
 * through it. See docs/blueprint.html#firmware.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_event.h"
#include "ul_core_logic.h"
#include "ul_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- events (posted to the default event loop) ---------- */

ESP_EVENT_DECLARE_BASE(UL_EVENT);

typedef enum {
    UL_EV_STATE,            /* data: int, output index whose state changed */
    UL_EV_INFO,             /* outputs or config changed: republish info */
    UL_EV_NET_UP,           /* got an IP in station mode */
    UL_EV_NET_DOWN,
    UL_EV_SETUP_STARTED,    /* setup access point is up */
    UL_EV_IDENTITY_READY,   /* certificate and key are available */
    UL_EV_IDENTITY_FAILED,  /* data: ul_error_t */
    UL_EV_MQTT_UP,
    UL_EV_MQTT_DOWN,
    UL_EV_BUTTON,           /* data: ul_btn_action_t */
    UL_EV_ERROR,            /* data: ul_error_t, published as an evt error */
    UL_EV_PROGRAM,          /* programs or an output's auto/hold changed: re-evaluate programs now */
} ul_event_id_t;

typedef struct {
    char code[33];
    char detail[128];
    char out[UL_KEY_SZ];
} ul_error_t;

/* Post UL_EV_ERROR (also logged). out may be NULL. */
void ul_core_report_error(const char *code, const char *out, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* ---------- modules ---------- */

typedef enum { UL_STAGE_DRIVER = 0, UL_STAGE_SERVICE = 1 } ul_stage_t;

typedef struct {
    const char *name;
    ul_stage_t stage;
    int order;               /* lower runs first within a stage */
    esp_err_t (*init)(void);
} ul_module_t;

void ul_module_register(const ul_module_t *m);

/*
 * Register a module from its own component. The component must be built with
 * WHOLE_ARCHIVE so the constructor is linked. main never lists modules.
 */
#define UL_MODULE_REGISTER(id_, name_, stage_, order_, fn_)                         \
    static const ul_module_t ul_module_##id_ = {name_, stage_, order_, fn_};       \
    __attribute__((constructor)) static void ul_module_ctor_##id_(void)             \
    {                                                                               \
        ul_module_register(&ul_module_##id_);                                       \
    }

/* ---------- channels (drivers) ---------- */

typedef struct {
    /*
     * pwm: move to the last of n duty values (0..1 light output), passing
     * through the others at equal intervals over fade_ms. n >= 1.
     */
    esp_err_t (*set_duty)(void *ctx, const float *points, int n, uint32_t fade_ms);
    /* switch: energize or release. */
    esp_err_t (*set_on)(void *ctx, bool on);
    /* argb: like set_duty, with linear r, g, b, w per point, on the first `pixels` pixels. */
    esp_err_t (*set_rgbw)(void *ctx, const float (*points)[4], int n, uint16_t pixels, uint32_t fade_ms);
    /*
     * servo: start one full button press (press, hold, back to rest, settle) and
     * return at once. The driver calls ul_core_press_done when the arm is back at
     * rest. ul_core never starts a press while one is running on that channel.
     */
    esp_err_t (*press)(void *ctx);
    /*
     * feeder: the output now using this channel, or def = NULL when none does
     * (then it must never feed). ul_core has already set the process time zone
     * (TZ) from the config, so localtime_r gives local time. Copy what you need;
     * called with ul_core's lock held, so don't call back. The driver keeps its
     * own schedule and decides every feed itself: nothing in ul_core can make it feed.
     */
    void (*feeder_setup)(void *ctx, const ul_output_def_t *def);
    /* feeder: load or clear_fault. NULL = done, else an error code for cmd_result ("busy", ...). */
    const char *(*feeder_cmd)(void *ctx, ul_op_t op);
} ul_channel_ops_t;

esp_err_t ul_core_register_channel(const char *id, const ul_channel_ops_t *ops, void *ctx);

/* A press started with ops->press has finished (ok = false: it could not be done). Any task. */
void ul_core_press_done(const char *channel_id, bool ok);

/* A feeder channel's state changed (moving = the rotor is turning). Any task; publishes state. */
void ul_core_feeder_report(const char *channel_id, const ul_feeder_state_t *st, bool moving);

/* ---------- boot ---------- */

/* NVS, event loop, board, drivers, outputs, then services. Called by app_main only. */
esp_err_t ul_core_boot(void);

/* ---------- outputs (services) ---------- */

int ul_core_output_count(void);
int ul_core_find_output(const char *key);
bool ul_core_output_def(int idx, ul_output_def_t *out);
bool ul_core_output_state(int idx, ul_state_msg_t *out);

/* Copy of the current mapping (caps filled) for info. */
void ul_core_config(ul_config_t *out);
int ul_core_config_rev(void);
/* Why the last config or the board was rejected, or NULL. Valid until the next call into ul_core. */
const char *ul_core_config_error(void);

/*
 * Apply a set (live = false) or live (live = true) message to an output.
 * An output following its program (auto, no manual_until ahead, clock valid)
 * keeps showing the program: only seq, auto and manual_until are taken.
 * A live message on an auto output holds the program off for 10 s.
 * ESP_OK applied, ESP_ERR_INVALID_STATE stale seq, ESP_ERR_NOT_FOUND no such output.
 */
esp_err_t ul_core_apply(const char *key, const ul_state_msg_t *msg, bool live);

/* Apply a config message; an empty payload restores the default mapping. */
esp_err_t ul_core_apply_config(const char *json, size_t len);

/* Solenoid pulse, clamped to the output's max_on_ms. */
esp_err_t ul_core_pulse(const char *key, uint32_t ms);

/* End a solenoid's running pulse now (no-op if it is closed). Not retained, unlike set. */
esp_err_t ul_core_close(const char *key);

/*
 * cycle: the appliance is really at `at` ("off" or a mode). Taken as both the
 * position and the target, without pressing. ESP_ERR_INVALID_STATE while a press
 * runs, ESP_ERR_INVALID_ARG for a mode the output doesn't have.
 */
esp_err_t ul_core_sync(const char *key, const char *at, const char *src);

/*
 * feeder: UL_OP_LOAD or UL_OP_CLEAR_FAULT. NULL = done, else an error code:
 * no_such_output, not_a_feeder, busy, not_at_park, ...
 */
const char *ul_core_feeder_cmd(const char *key, ul_op_t op);

/* Blink one output (key) or all of them (NULL) for ms, then restore. */
esp_err_t ul_core_identify(const char *key, uint32_t ms);

/* ---------- programs (ul_program) ---------- */

/* Unix time before which the clock was never set (as ul_wifi's SNTP check). */
#define UL_TIME_VALID 1700000000

/* The clock has been set (SNTP, or kept across a soft reset). Local time follows the config's tz. */
bool ul_core_clock_valid(void);

/* Output idx's definition and the program it follows. false if it has none. */
bool ul_core_output_program(int idx, ul_output_def_t *def, ul_program_t *prog);

typedef struct {
    uint32_t fade_ms;       /* a step of a running program: about a tick long, so it moves smoothly */
    uint32_t takeover_ms;   /* the program takes the output (back) after a manual change: a short fade */
    bool publish;           /* post state even without an on/off change (the service's rate limit) */
} ul_program_drive_t;

/*
 * Show a program's look (ul_program_render) on output idx, if the output
 * follows its program right now: auto, the clock valid, no manual hold (set
 * manual_until, or the 10 s after a live message), not identifying. Ends an
 * expired manual_until first. The state's src becomes program:<id>. Never
 * saved to flash: the program can always recompute it. State is posted on an
 * on/off change, when the program takes over, and when o->publish asks.
 * *posted (may be NULL) tells whether it was.
 * ESP_OK driven (or already showing it), ESP_ERR_INVALID_STATE not following
 * now, ESP_ERR_NOT_FOUND no such output or no program.
 */
esp_err_t ul_core_program_drive(int idx, const ul_state_msg_t *look, const ul_program_drive_t *o, bool *posted);

/* Erase saved state and config (factory reset helper). */
esp_err_t ul_core_forget(void);

#ifdef __cplusplus
}
#endif
