/*
 * Step generator for feeder channels: one GPTimer (1 MHz) shared by every
 * feeder, one move at a time. Each alarm emits one STEP pulse and sets the
 * next alarm from a precomputed ramp (trapezoid, symmetric), so the ISR does no
 * arithmetic beyond an index. A seek move also watches the PARK switch from the
 * ISR and stops at the next full step once it reads pressed, so it can never
 * run past PARK.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    int step, dir, en, home;
    bool reverse;          /* swap DIR */
    bool home_active_low;  /* pressed reads low */
    uint8_t ms;            /* microsteps per full step */
} fm_pins_t;

typedef struct {
    uint32_t v0, vmax;     /* full steps/s */
    uint32_t accel;        /* full steps/s^2 */
} fm_profile_t;

esp_err_t fm_init(void);

/* Outputs safe (EN high = motor off, STEP low), switch input with pull-up. */
esp_err_t fm_pins_init(const fm_pins_t *p);

/* Driver on (EN low) and let it settle, or off. */
void fm_enable(const fm_pins_t *p, bool on);

/* Raw switch level as pressed (true) or not, no debounce. */
bool fm_home_raw(const fm_pins_t *p);

/* Move full_steps (sign = direction: + forward, - backward). Blocks. */
esp_err_t fm_move(const fm_pins_t *p, int32_t full_steps, const fm_profile_t *pr);

/*
 * Move backward (dir -1) or forward (+1) up to max_full full steps, stopping at
 * the end of the full step during which the switch first reads pressed.
 * *moved = full steps actually moved; *found = stopped on the switch.
 */
esp_err_t fm_seek(const fm_pins_t *p, int dir, int32_t max_full, const fm_profile_t *pr, int32_t *moved,
                  bool *found);
