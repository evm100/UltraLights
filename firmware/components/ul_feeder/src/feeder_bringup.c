/*
 * Bench bring-up commands on the serial console (CONFIG_UL_FEEDER_BRINGUP).
 * Follows the bring-up checklist in docs/blueprint.html#feeder: run them with
 * an EMPTY rotor and nothing under the hole. They are only reachable over the
 * cable, never over the network.
 *
 *   feeder [id]              status
 *   feeder_switch [id]       print the switch for 20 s while you move the rotor by hand
 *   feeder_jog <steps> [id]  move full steps (+ forward, - backward), at most 2 slots
 *   feeder_lug [id]          measure lug_steps from PARK and end at its middle
 *   feeder_home [id]         find PARK (backward only)
 *   feeder_feed [id]         one feed now, ignoring the schedule, daily cap and gap
 *   feeder_load [id]         mark every slot full
 *   feeder_clear [id]        clear a latched fault and find PARK
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_console.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "ul_board.h"
#include "feeder_int.h"

static const char *TAG = "ul_feeder";

static int pick(int argc, char **argv, int pos)
{
    const char *id = argc > pos ? argv[pos] : NULL;
    int i = fd_find(id);
    if (i < 0) {
        printf("no feeder '%s'; feeders:", id ? id : "");
        for (int k = 0; k < fd_count(); k++) {
            printf(" %s", fd_id(k));
        }
        printf("\n");
    }
    return i;
}

static int done(esp_err_t err)
{
    printf("%s\n", err == ESP_OK ? "ok" : err == ESP_ERR_INVALID_STATE ? "busy, or a fault is latched" : esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int c_status(int argc, char **argv)
{
    if (argc > 1) {
        int i = pick(argc, argv, 1);
        if (i >= 0) {
            fd_print_status(i);
        }
        return i < 0;
    }
    for (int i = 0; i < fd_count(); i++) {
        fd_print_status(i);
    }
    return 0;
}

static int c_switch(int argc, char **argv)
{
    int i = pick(argc, argv, 1);
    if (i < 0) {
        return 1;
    }
    int last = -2;
    printf("switch on %s for 20 s:\n", fd_id(i));
    for (int t = 0; t < 400; t++) {
        int s = fd_switch(i);
        if (s != last) {
            printf("  %s\n", s == 1 ? "PRESSED" : s == 0 ? "released" : "bouncing");
            last = s;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return 0;
}

static int c_jog(int argc, char **argv)
{
    if (argc < 2) {
        printf("feeder_jog <full steps> [id]\n");
        return 1;
    }
    int i = pick(argc, argv, 2);
    if (i < 0) {
        return 1;
    }
    long n = strtol(argv[1], NULL, 10);
    const ul_board_desc_t *b = ul_board_get();
    int lim = 40;
    for (int k = 0; b && k < b->n_channels; k++) {
        if (strcmp(b->ch[k].id, fd_id(i)) == 0) {
            lim = 2 * b->ch[k].slot_steps;
        }
    }
    if (n == 0 || labs(n) > lim) {
        printf("steps must be 1..%d either way\n", lim);
        return 1;
    }
    return done(fd_jog(i, (int32_t)n));
}

static int c_lug(int argc, char **argv)
{
    int i = pick(argc, argv, 1);
    if (i < 0) {
        return 1;
    }
    int w = 0;
    esp_err_t err = fd_measure_lug(i, &w);
    if (err == ESP_OK) {
        printf("lug_steps = %d (now at its middle). Put it in the board descriptor;"
               " the firmware accepts 1 to 7.\n", w);
    } else {
        printf("start at PARK with the switch pressed; the lug must be under 12 steps wide\n");
    }
    return done(err);
}

static int c_home(int argc, char **argv)
{
    int i = pick(argc, argv, 1);
    return i < 0 ? 1 : done(fd_home(i));
}

static int c_feed(int argc, char **argv)
{
    int i = pick(argc, argv, 1);
    if (i < 0) {
        return 1;
    }
    ESP_LOGW(TAG, "bench feed on %s: skips the schedule, daily cap and gap (it still counts)", fd_id(i));
    esp_err_t err = fd_test_feed(i);
    fd_print_status(i);
    return done(err);
}

static int c_load(int argc, char **argv)
{
    int i = pick(argc, argv, 1);
    if (i < 0) {
        return 1;
    }
    const char *e = fd_cmd(i, true);
    printf("%s\n", e ? e : "ok: every slot full");
    return e != NULL;
}

static int c_clear(int argc, char **argv)
{
    int i = pick(argc, argv, 1);
    if (i < 0) {
        return 1;
    }
    const char *e = fd_cmd(i, false);
    printf("%s\n", e ? e : "ok: fault cleared, finding PARK");
    return e != NULL;
}

void fd_bringup_start(void)
{
    static const esp_console_cmd_t cmds[] = {
        {.command = "feeder", .help = "Feeder status: feeder [id]", .func = c_status},
        {.command = "feeder_switch", .help = "Show the PARK switch for 20 s: feeder_switch [id]", .func = c_switch},
        {.command = "feeder_jog", .help = "Move full steps (+fwd/-back), EMPTY rotor: feeder_jog <n> [id]", .func = c_jog},
        {.command = "feeder_lug", .help = "Measure lug_steps from PARK: feeder_lug [id]", .func = c_lug},
        {.command = "feeder_home", .help = "Find PARK, backward only: feeder_home [id]", .func = c_home},
        {.command = "feeder_feed", .help = "Feed now, no schedule/cap/gap (bench only): feeder_feed [id]", .func = c_feed},
        {.command = "feeder_load", .help = "Every slot is full: feeder_load [id]", .func = c_load},
        {.command = "feeder_clear", .help = "Clear a latched fault, find PARK: feeder_clear [id]", .func = c_clear},
    };
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "ul>";
    esp_err_t err;
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t hw = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    err = esp_console_new_repl_usb_serial_jtag(&hw, &rc, &repl);
#else
    esp_console_dev_uart_config_t hw = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    err = esp_console_new_repl_uart(&hw, &rc, &repl);
#endif
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bring-up console: %s", esp_err_to_name(err));
        return;
    }
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        esp_console_cmd_register(&cmds[i]);
    }
    esp_console_register_help_command();
    esp_console_start_repl(repl);
    ESP_LOGW(TAG, "bring-up console on: type 'help'. Bench use only, with an empty rotor.");
}
