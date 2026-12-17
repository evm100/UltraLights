#include <math.h>
#include <stdlib.h>
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "feeder_motion.h"

static const char *TAG = "ul_feeder";

#define RAMP_MAX     512
#define PERIOD_MIN   30      /* us: ~33 kHz microsteps, far above any profile */
#define PERIOD_MAX   65535   /* us */
#define PULSE_US     2       /* TMC2209 needs ~100 ns high */
#define ENABLE_US    20000   /* driver settle after EN (FIRMWARE.md: 20 ms) */

static gptimer_handle_t s_tmr;
static uint16_t s_ramp[RAMP_MAX];
static uint32_t s_ramp_n;

/* Shared with the ISR for the move in progress. */
static volatile uint32_t s_total, s_done;
static int s_step_gpio;
static int s_home_gpio = -1;  /* >= 0: seek, stop on the switch */
static int s_home_level;
static uint32_t s_ms;
static uint8_t s_need, s_hits;
static volatile bool s_found;
static TaskHandle_t s_waiter;

static bool on_alarm(gptimer_handle_t t, const gptimer_alarm_event_data_t *ed, void *arg)
{
    BaseType_t woken = pdFALSE;
    gpio_set_level(s_step_gpio, 1);
    esp_rom_delay_us(PULSE_US);
    gpio_set_level(s_step_gpio, 0);
    uint32_t done = ++s_done;
    if (s_home_gpio >= 0 && !s_found) {
        if (gpio_get_level(s_home_gpio) == s_home_level) {
            if (++s_hits >= s_need) {
                s_found = true;
                uint32_t end = (done + s_ms - 1) / s_ms * s_ms; /* finish this full step */
                if (end < s_total) {
                    s_total = end;
                }
            }
        } else {
            s_hits = 0;
        }
    }
    if (done >= s_total) {
        gptimer_stop(t);
        vTaskNotifyGiveFromISR(s_waiter, &woken);
        return woken == pdTRUE;
    }
    uint32_t left = s_total - done;
    uint32_t i = done < left ? done : left;
    if (i >= s_ramp_n) {
        i = s_ramp_n - 1;
    }
    gptimer_alarm_config_t a = {.alarm_count = ed->alarm_value + s_ramp[i]};
    gptimer_set_alarm_action(t, &a);
    return woken == pdTRUE;
}

esp_err_t fm_init(void)
{
    if (s_tmr) {
        return ESP_OK;
    }
    gptimer_config_t cfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,
    };
    esp_err_t err = gptimer_new_timer(&cfg, &s_tmr);
    if (err != ESP_OK) {
        return err;
    }
    gptimer_event_callbacks_t cbs = {.on_alarm = on_alarm};
    err = gptimer_register_event_callbacks(s_tmr, &cbs, NULL);
    return err == ESP_OK ? gptimer_enable(s_tmr) : err;
}

esp_err_t fm_pins_init(const fm_pins_t *p)
{
    /* Inactive levels before the pins become outputs, so the motor never twitches. */
    gpio_set_level(p->en, 1);
    gpio_set_level(p->step, 0);
    gpio_set_level(p->dir, 0);
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << p->step) | (1ULL << p->dir) | (1ULL << p->en),
        .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = gpio_config(&out);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level(p->en, 1);
    gpio_set_level(p->step, 0);
    gpio_config_t in = {
        .pin_bit_mask = 1ULL << p->home,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    return gpio_config(&in);
}

void fm_enable(const fm_pins_t *p, bool on)
{
    gpio_set_level(p->en, on ? 0 : 1);
    if (on) {
        vTaskDelay(pdMS_TO_TICKS(ENABLE_US / 1000));
    }
}

bool fm_home_raw(const fm_pins_t *p)
{
    return gpio_get_level(p->home) == (p->home_active_low ? 0 : 1);
}

/* Periods (us) for each microstep of the ramp, from v0 up to vmax at accel. */
static void build_ramp(const fm_pins_t *p, const fm_profile_t *pr)
{
    float v0 = (float)(pr->v0 * p->ms), vmax = (float)(pr->vmax * p->ms), a = (float)(pr->accel * p->ms);
    if (vmax < v0) {
        vmax = v0;
    }
    s_ramp_n = 0;
    for (uint32_t k = 0; k < RAMP_MAX; k++) {
        float v = sqrtf(v0 * v0 + 2.0f * a * (float)k);
        bool top = v >= vmax;
        if (top) {
            v = vmax;
        }
        float per = 1e6f / v;
        s_ramp[k] = (uint16_t)(per < PERIOD_MIN ? PERIOD_MIN : per > PERIOD_MAX ? PERIOD_MAX : per);
        s_ramp_n = k + 1;
        if (top) {
            break;
        }
    }
}

static esp_err_t run(const fm_pins_t *p, int dir, uint32_t usteps, const fm_profile_t *pr, bool seek)
{
    if (usteps == 0) {
        return ESP_OK;
    }
    build_ramp(p, pr);
    gpio_set_level(p->dir, (dir > 0) != p->reverse ? 1 : 0);
    esp_rom_delay_us(5);
    s_step_gpio = p->step;
    s_ms = p->ms;
    s_need = p->ms >= 4 ? 3 : 1;
    s_hits = 0;
    s_found = false;
    s_home_level = p->home_active_low ? 0 : 1;
    s_home_gpio = seek ? p->home : -1;
    s_done = 0;
    s_total = usteps;
    s_waiter = xTaskGetCurrentTaskHandle();
    ulTaskNotifyTake(pdTRUE, 0);
    /* Worst case every step at the slowest period, plus a second. */
    uint64_t budget_us = (uint64_t)usteps * s_ramp[0] + 1000000;
    gptimer_set_raw_count(s_tmr, 0);
    gptimer_alarm_config_t a = {.alarm_count = s_ramp[0]};
    gptimer_set_alarm_action(s_tmr, &a);
    esp_err_t err = gptimer_start(s_tmr);
    if (err != ESP_OK) {
        return err;
    }
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(budget_us / 1000 + 1)) == 0) {
        gptimer_stop(s_tmr);
        ESP_LOGE(TAG, "move timed out after %u of %u microsteps", (unsigned)s_done, (unsigned)s_total);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t fm_move(const fm_pins_t *p, int32_t full_steps, const fm_profile_t *pr)
{
    return run(p, full_steps < 0 ? -1 : 1, (uint32_t)abs(full_steps) * p->ms, pr, false);
}

esp_err_t fm_seek(const fm_pins_t *p, int dir, int32_t max_full, const fm_profile_t *pr, int32_t *moved,
                  bool *found)
{
    esp_err_t err = run(p, dir, (uint32_t)max_full * p->ms, pr, true);
    *moved = (int32_t)(s_done / p->ms);
    *found = s_found;
    s_home_gpio = -1;
    return err;
}
