/* Port of contracts/tools/program.py. Keep the two in step: the vectors check it. */
#include <math.h>
#include <string.h>
#include "ul_contract.h"
#include "ul_program_logic.h"

#define MAX_PTS (UL_PROG_STOPS + 2)

static double pymod(double a, double b)
{
    double r = fmod(a, b);
    return r < 0 ? r + b : r;
}

static int round_half_up(double v)
{
    return (int)floor(v + 0.5);
}

static uint8_t clamp255(double v)
{
    int i = round_half_up(v);
    return (uint8_t)(i < 0 ? 0 : i > 255 ? 255 : i);
}

const char *ul_phase_name(ul_phase_t p)
{
    static const char *const names[] = {"rise", "day", "set", "night"};
    return (unsigned)p < 4 ? names[p] : "night";
}

void ul_kelvin_rgb(double k, uint8_t out[3])
{
    double t = k / 100.0, r, g, b;
    if (t <= 66) {
        r = 255.0;
        g = 99.4708025861 * log(t) - 161.1195681661;
        b = t <= 19 ? 0.0 : 138.5177312231 * log(t - 10) - 305.0447927307;
    } else {
        r = 329.698727446 * pow(t - 60, -0.1332047592);
        g = 288.1221695283 * pow(t - 60, -0.0755148492);
        b = 255.0;
    }
    out[0] = clamp255(r);
    out[1] = clamp255(g);
    out[2] = clamp255(b);
}

double ul_mono(const double *xs, const double *ys, int n, double x)
{
    if (n <= 1) {
        return n == 1 ? ys[0] : 0.0;
    }
    if (n > MAX_PTS) {
        n = MAX_PTS;
    }
    double d[MAX_PTS - 1], m[MAX_PTS] = {0};
    for (int i = 0; i < n - 1; i++) {
        d[i] = (ys[i + 1] - ys[i]) / (xs[i + 1] - xs[i]);
    }
    for (int i = 1; i < n - 1; i++) {
        m[i] = d[i - 1] * d[i] <= 0 ? 0.0 : (d[i - 1] + d[i]) / 2;
    }
    for (int i = 0; i < n - 1; i++) {
        if (d[i] == 0) {
            m[i] = m[i + 1] = 0.0;
            continue;
        }
        double a = m[i] / d[i], b = m[i + 1] / d[i];
        double s = a * a + b * b;
        if (s > 9) {
            double t = 3 / sqrt(s);
            m[i] = t * a * d[i];
            m[i + 1] = t * b * d[i];
        }
    }
    int i = 0;
    while (i < n - 2 && x > xs[i + 1]) {
        i++;
    }
    double h = xs[i + 1] - xs[i];
    double t = (x - xs[i]) / h;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    double t2 = t * t, t3 = t2 * t;
    return (2 * t3 - 3 * t2 + 1) * ys[i] + (t3 - 2 * t2 + t) * h * m[i] + (-2 * t3 + 3 * t2) * ys[i + 1] +
           (t3 - t2) * h * m[i + 1];
}

static void look_rgb(const ul_look_t *l, uint8_t out[3])
{
    if (l->has_color) {
        memcpy(out, l->color, 3);
    } else {
        ul_kelvin_rgb(l->k, out);
    }
}

/* Level, temperature (in mireds) and color along a monotone cubic through the looks. */
static void track(const double *xs, const ul_look_t *const *looks, int n, double f, ul_daylight_t *out)
{
    double ys[MAX_PTS];
    uint8_t rgbs[MAX_PTS][3];
    for (int i = 0; i < n; i++) {
        ys[i] = looks[i]->level;
    }
    double level = ul_mono(xs, ys, n, f);
    for (int i = 0; i < n; i++) {
        ys[i] = 1e6 / looks[i]->k;
    }
    double mired = ul_mono(xs, ys, n, f);
    for (int i = 0; i < n; i++) {
        look_rgb(looks[i], rgbs[i]);
    }
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < n; i++) {
            ys[i] = rgbs[i][c];
        }
        out->rgb[c] = clamp255(ul_mono(xs, ys, n, f));
    }
    out->level = level < 0 ? 0 : level > 1 ? 1 : level;
    out->k = round_half_up(1e6 / mired);
}

void ul_daylight_eval(const ul_program_t *p, double sec, ul_daylight_t *out)
{
    memset(out, 0, sizeof(*out));
    int sp[3];
    if (p->type != UL_PROG_DAYLIGHT || ul_daylight_spans(p->times, sp) < 0) {
        out->phase = UL_PHASE_NIGHT; /* the decoder never lets this through */
        out->k = p->day.k;
        return;
    }
    const ul_look_t *first = p->n_rise ? &p->rise[0].look : &p->day;
    const ul_look_t *last = p->n_set ? &p->set[p->n_set - 1].look : &p->day;
    /* The ramps start and end at level 0 with the nearest stop's color. */
    ul_look_t start = *first, end = *last;
    start.level = 0;
    end.level = 0;
    double rs = sp[0] * 60.0, ps = sp[1] * 60.0, ss = sp[2] * 60.0;
    double t = pymod(sec - p->times[UL_PROG_RISE] * 60.0, UL_DAY_S);
    double xs[MAX_PTS];
    const ul_look_t *looks[MAX_PTS];
    int n = 0;
    if (t < rs) {
        out->phase = UL_PHASE_RISE;
        xs[n] = 0;
        looks[n++] = &start;
        for (int i = 0; i < p->n_rise; i++) {
            xs[n] = p->rise[i].at;
            looks[n++] = &p->rise[i].look;
        }
        xs[n] = 1;
        looks[n++] = &p->day;
        track(xs, looks, n, t / rs, out);
    } else if (t < rs + ps) {
        out->phase = UL_PHASE_DAY;
        out->level = p->day.level;
        out->k = p->day.k;
        look_rgb(&p->day, out->rgb);
    } else if (t < rs + ps + ss) {
        out->phase = UL_PHASE_SET;
        xs[n] = 0;
        looks[n++] = &p->day;
        for (int i = 0; i < p->n_set; i++) {
            xs[n] = p->set[i].at;
            looks[n++] = &p->set[i].look;
        }
        xs[n] = 1;
        looks[n++] = &end;
        track(xs, looks, n, (t - rs - ps) / ss, out);
    } else {
        out->phase = UL_PHASE_NIGHT;
        out->level = 0;
        out->k = end.k;
        look_rgb(&end, out->rgb);
    }
    out->level *= p->scale;
}

bool ul_window_on(const ul_program_t *p, double sec)
{
    for (int i = 0; i < p->n_win; i++) {
        double a = p->win[i][0] * 60.0, b = p->win[i][1] * 60.0;
        if (pymod(sec - a, UL_DAY_S) < pymod(b - a, UL_DAY_S)) {
            return true;
        }
    }
    return false;
}

double ul_program_next_change(const ul_program_t *p, double sec)
{
    double best = UL_DAY_S;
    uint16_t marks[UL_PROG_WINDOWS * 2];
    int n = 0;
    if (p->type == UL_PROG_DAYLIGHT) {
        for (int i = 0; i < 4; i++) {
            marks[n++] = p->times[i];
        }
    } else {
        for (int i = 0; i < p->n_win; i++) {
            marks[n++] = p->win[i][0];
            marks[n++] = p->win[i][1];
        }
    }
    for (int i = 0; i < n; i++) {
        double dt = pymod(marks[i] * 60.0 - sec, UL_DAY_S);
        dt = dt > 0 ? dt : UL_DAY_S;
        best = dt < best ? dt : best;
    }
    return best;
}

void ul_program_render(ul_kind_t kind, const ul_program_t *p, double sec, double gain,
                       uint16_t cct_warm, uint16_t cct_cool, ul_state_msg_t *out)
{
    memset(out, 0, sizeof(*out));
    out->fields = UL_F_ON;
    if (p->type == UL_PROG_WINDOW) {
        out->on = ul_window_on(p, sec);
        return;
    }
    ul_daylight_t look;
    ul_daylight_eval(p, sec, &look);
    double level = look.level * gain;
    out->on = level > 0;
    out->level = (float)(round(level * 10000.0) / 10000.0);
    out->fields |= UL_F_LEVEL;
    if (kind == UL_KIND_CCT || kind == UL_KIND_RGBCCT) {
        int k = look.k < cct_warm ? cct_warm : look.k > cct_cool ? cct_cool : look.k;
        out->cct = (uint16_t)k;
        out->fields |= UL_F_CCT;
    }
    if (kind == UL_KIND_RGB || kind == UL_KIND_ARGB || kind == UL_KIND_RGBCCT) {
        memcpy(out->color, look.rgb, 3);
        out->fields |= UL_F_COLOR;
    }
    if (kind == UL_KIND_RGBW) {
        uint8_t w = look.rgb[0];
        for (int i = 1; i < 3; i++) {
            w = look.rgb[i] < w ? look.rgb[i] : w;
        }
        for (int i = 0; i < 3; i++) {
            out->color[i] = (uint8_t)(look.rgb[i] - w);
        }
        out->white = (float)(round(w / 255.0 * 10000.0) / 10000.0);
        out->fields |= UL_F_COLOR | UL_F_WHITE;
    }
}
