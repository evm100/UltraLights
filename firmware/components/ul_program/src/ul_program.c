#include <math.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "ul_core.h"
#include "ul_program.h"
#include "ul_program_logic.h"

static const char *TAG = "ul_program";

#define PUBLISH_US ((int64_t)CONFIG_UL_PROGRAM_PUBLISH_S * 1000 * 1000)
#define PUBLISH_STEP (CONFIG_UL_PROGRAM_PUBLISH_STEP / 100.0f)

/* What each output's state message last said, for the publish rate limit. */
typedef struct {
    char key[UL_KEY_SZ];
    bool valid;
    int64_t at_us;
    ul_state_msg_t look;
} published_t;

static TaskHandle_t s_task;
static published_t s_pub[UL_MAX_OUTPUTS];
/* Task-only scratch, kept off the task's stack. */
static ul_output_def_t s_def;
static ul_program_t s_prog;

/* The state message would say something different from the last one. */
static bool differs(const ul_state_msg_t *a, const ul_state_msg_t *b)
{
    return a->on != b->on || fabsf(a->level - b->level) >= 0.0001f || a->cct != b->cct ||
           memcmp(a->color, b->color, 3) != 0 || fabsf(a->white - b->white) >= 0.0001f;
}

static void run_output(int idx, double sec)
{
    if (!ul_core_output_program(idx, &s_def, &s_prog)) {
        s_pub[idx].valid = false;
        return;
    }
    published_t *p = &s_pub[idx];
    if (strcmp(p->key, s_def.key) != 0) {
        memset(p, 0, sizeof(*p)); /* the mapping changed under this index */
        memcpy(p->key, s_def.key, sizeof(p->key));
    }
    ul_state_msg_t look;
    ul_program_render(s_def.kind, &s_prog, sec, s_def.program_gain, s_def.cct_warm, s_def.cct_cool, &look);
    int64_t now = esp_timer_get_time();
    bool publish = !p->valid ||
                   (differs(&look, &p->look) &&
                    (now - p->at_us >= PUBLISH_US || fabsf(look.level - p->look.level) >= PUBLISH_STEP));
    ul_program_drive_t o = {
        .fade_ms = CONFIG_UL_PROGRAM_TICK_MS,
        .takeover_ms = CONFIG_UL_PROGRAM_TAKEOVER_FADE_MS,
        .publish = publish,
    };
    bool posted = false;
    esp_err_t err = ul_core_program_drive(idx, &look, &o, &posted);
    if (err != ESP_OK) {
        p->valid = false; /* held or off its program: publish at once when it takes over */
    }
    if (posted) {
        p->valid = true;
        p->at_us = now;
        p->look = look;
    }
}

static void task(void *arg)
{
    bool was_valid = false;
    for (;;) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        bool valid = tv.tv_sec > UL_TIME_VALID;
        if (valid != was_valid) {
            ESP_LOGI(TAG, "%s", valid ? "clock set: programs running" : "clock not set: programs wait");
            was_valid = valid;
        }
        if (valid) {
            time_t t = tv.tv_sec;
            struct tm lt;
            localtime_r(&t, &lt);
            double sec = lt.tm_hour * 3600.0 + lt.tm_min * 60.0 + lt.tm_sec + tv.tv_usec / 1e6;
            if (sec >= UL_DAY_S) {
                sec = UL_DAY_S - 0.001; /* a leap second */
            }
            int n = ul_core_output_count();
            for (int i = 0; i < n && i < UL_MAX_OUTPUTS; i++) {
                run_output(i, sec);
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CONFIG_UL_PROGRAM_TICK_MS));
    }
}

static void on_core(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

static esp_err_t ul_program_init(void)
{
    if (xTaskCreate(task, "ul_program", 4096, NULL, 4, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return esp_event_handler_register(UL_EVENT, UL_EV_PROGRAM, on_core, NULL);
}

UL_MODULE_REGISTER(program, "ul_program", UL_STAGE_SERVICE, 35, ul_program_init)
