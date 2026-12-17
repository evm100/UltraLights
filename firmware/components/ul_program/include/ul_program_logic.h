/*
 * Pure math of programs (contracts/schemas/program.schema.json): what a
 * daylight curve or a timer asks of an output at a local time of day. A port
 * of contracts/tools/program.py, checked against
 * contracts/examples/vectors/program-eval.json. No ESP-IDF headers.
 */
#pragma once

#include "ul_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UL_DAY_S 86400

typedef enum { UL_PHASE_RISE = 0, UL_PHASE_DAY, UL_PHASE_SET, UL_PHASE_NIGHT } ul_phase_t;

/* A daylight curve's look at one moment. */
typedef struct {
    ul_phase_t phase;
    double level;       /* after scale, 0..1 */
    int k;              /* kelvin */
    uint8_t rgb[3];     /* the look's color, or k's blackbody color */
} ul_daylight_t;

const char *ul_phase_name(ul_phase_t p);

/* sRGB of a blackbody at k kelvin (Tanner Helland's fit, as web/src/lib/color.js). */
void ul_kelvin_rgb(double k, uint8_t out[3]);

/* Monotone cubic (Fritsch-Carlson) through n points (xs increasing), flat at both ends. n <= 8. */
double ul_mono(const double *xs, const double *ys, int n, double x);

/* A daylight program's look at sec seconds after local midnight (0 <= sec < 86400). */
void ul_daylight_eval(const ul_program_t *p, double sec, ul_daylight_t *out);

/* A timer program: on at sec? */
bool ul_window_on(const ul_program_t *p, double sec);

/* Seconds from sec until the program's next corner (rise, full, fade, off, or a timer edge); always > 0. */
double ul_program_next_change(const ul_program_t *p, double sec);

/*
 * What an output of this kind is told by the program at sec: fills a set-like
 * message (fields UL_F_ON, plus UL_F_LEVEL/CCT/COLOR/WHITE as the kind uses
 * them), as render() in program.py. gain is the output's share of the level;
 * cct_warm..cct_cool the output's range (cct and rgbcct).
 */
void ul_program_render(ul_kind_t kind, const ul_program_t *p, double sec, double gain,
                       uint16_t cct_warm, uint16_t cct_cool, ul_state_msg_t *out);

#ifdef __cplusplus
}
#endif
