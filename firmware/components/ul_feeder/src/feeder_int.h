/* Shared between ul_feeder.c and the bring-up console (feeder_bringup.c). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

int fd_count(void);
int fd_find(const char *id);           /* index, or -1; NULL or "" = the only feeder */
const char *fd_id(int i);
void fd_print_status(int i);
int fd_switch(int i);                  /* 1 pressed, 0 released, -1 unstable */

/* Bench only: each takes the motion lock and refuses while a feed runs. */
esp_err_t fd_jog(int i, int32_t full_steps);
esp_err_t fd_measure_lug(int i, int *width);
esp_err_t fd_home(int i);
esp_err_t fd_test_feed(int i);         /* skips schedule, daily cap and gap; never the mechanical checks */
const char *fd_cmd(int i, bool load);  /* load (true) or clear_fault (false), as the MQTT command */

void fd_bringup_start(void);
