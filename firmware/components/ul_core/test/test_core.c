/* Host tests: default mapping, mapping checks, seq ordering, rendering. */
#include "cJSON.h"
#include "test_util.h"
#include "ul_contract.h"
#include "ul_core_logic.h"

static char errbuf[160];
static ul_board_desc_t board;
static ul_config_t cfg;

static void load_board(void)
{
    char *j = ut_read(EX("board/c3-bench.json"), NULL);
    cJSON *root = cJSON_Parse(j);
    TEST_ASSERT_EQUAL_INT(0, ul_board_from_cjson(root, &board, errbuf, sizeof(errbuf)));
    cJSON_Delete(root);
    free(j);
}

static int load_config(const char *json)
{
    if (ul_config_decode(json, strlen(json), &cfg, errbuf, sizeof(errbuf)) != 0) {
        return -2;
    }
    return ul_mapping_validate(&board, &cfg, errbuf, sizeof(errbuf));
}

static void test_default_mapping(void)
{
    load_board();
    ul_mapping_default(&board, &cfg);
    TEST_ASSERT_EQUAL_INT(0, cfg.rev);
    TEST_ASSERT_EQUAL_INT(4, cfg.n);
    TEST_ASSERT_EQUAL(UL_KIND_WHITE, cfg.out[0].kind);
    TEST_ASSERT_EQUAL_STRING("warm", cfg.out[0].ch[UL_ROLE_W]);
    TEST_ASSERT_EQUAL(UL_KIND_ARGB, cfg.out[2].kind);
    TEST_ASSERT_EQUAL_UINT16(60, cfg.out[2].pixels);
    TEST_ASSERT_EQUAL(UL_KIND_RELAY, cfg.out[3].kind);
    TEST_ASSERT_EQUAL_HEX32(UL_CAP_ONOFF, cfg.out[3].caps);
    TEST_ASSERT_EQUAL_HEX32(UL_CAP_ONOFF | UL_CAP_LEVEL | UL_CAP_COLOR, cfg.out[2].caps);
}

static void test_mapping_checks(void)
{
    load_board();
    char *j = ut_read(EX("config/c3-bench-cct.json"), NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, load_config(j), errbuf);
    free(j);

    TEST_ASSERT_EQUAL_INT(-1, load_config(
        "{\"v\":1,\"rev\":1,\"outputs\":[{\"key\":\"a\",\"kind\":\"cct\",\"channels\":{\"warm\":\"warm\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "needs role cool"));
    TEST_ASSERT_EQUAL_INT(-1, load_config(
        "{\"v\":1,\"rev\":1,\"outputs\":[{\"key\":\"a\",\"kind\":\"white\",\"channels\":{\"w\":\"nope\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "not on board"));
    TEST_ASSERT_EQUAL_INT(-1, load_config(
        "{\"v\":1,\"rev\":1,\"outputs\":[{\"key\":\"a\",\"kind\":\"white\",\"channels\":{\"w\":\"strip\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "is argb"));
    TEST_ASSERT_EQUAL_INT(-1, load_config(
        "{\"v\":1,\"rev\":1,\"outputs\":[{\"key\":\"a\",\"kind\":\"white\",\"channels\":{\"w\":\"warm\"}},"
        "{\"key\":\"b\",\"kind\":\"white\",\"channels\":{\"w\":\"warm\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "already used"));
    TEST_ASSERT_EQUAL_INT(-1, load_config(
        "{\"v\":1,\"rev\":1,\"outputs\":[{\"key\":\"s\",\"kind\":\"argb\",\"channels\":{\"data\":\"strip\"},\"pixels\":61}]}"));
    TEST_ASSERT_EQUAL_INT(-1, load_config(
        "{\"v\":1,\"rev\":1,\"outputs\":[{\"key\":\"a\",\"kind\":\"white\",\"channels\":{\"w\":\"warm\"}},"
        "{\"key\":\"a\",\"kind\":\"white\",\"channels\":{\"w\":\"cool\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "duplicate key"));
}

static ul_state_msg_t msg(bool on, float level, uint64_t seq)
{
    ul_state_msg_t m = {0};
    m.fields = UL_F_ON | UL_F_LEVEL | UL_F_SEQ;
    m.on = on;
    m.level = level;
    m.seq = seq;
    return m;
}

static void test_seq_ordering(void)
{
    load_board();
    ul_mapping_default(&board, &cfg);
    ul_out_state_t s;
    ul_state_init(&s, &cfg.out[0]);
    ul_state_msg_t a = msg(true, 0.5f, 100);
    TEST_ASSERT_EQUAL_INT(1, ul_state_apply(&s, &cfg.out[0], &a, false));
    ul_state_msg_t stale = msg(true, 0.9f, 100);
    TEST_ASSERT_EQUAL_INT(0, ul_state_apply(&s, &cfg.out[0], &stale, true));
    stale.seq = 99;
    TEST_ASSERT_EQUAL_INT(0, ul_state_apply(&s, &cfg.out[0], &stale, false));
    TEST_ASSERT_EQUAL_FLOAT(0.5f, s.cur.level);
    ul_state_msg_t live = {0};
    live.fields = UL_F_LEVEL | UL_F_SEQ;
    live.level = 0.7f;
    live.seq = 101;
    TEST_ASSERT_EQUAL_INT(1, ul_state_apply(&s, &cfg.out[0], &live, true));
    TEST_ASSERT_TRUE(s.cur.on);
    TEST_ASSERT_EQUAL_FLOAT(0.7f, s.cur.level);
    TEST_ASSERT_TRUE(s.cur.seq == 101);

    /* After a reboot (fresh RAM state) the first message applies whatever its seq. */
    ul_out_state_t fresh;
    ul_state_init(&fresh, &cfg.out[0]);
    ul_state_msg_t low = msg(true, 0.2f, 1);
    TEST_ASSERT_EQUAL_INT(1, ul_state_apply(&fresh, &cfg.out[0], &low, false));
}

static void test_fields_follow_kind(void)
{
    load_board();
    ul_mapping_default(&board, &cfg);
    ul_out_state_t s;
    ul_state_init(&s, &cfg.out[3]); /* relay */
    ul_state_msg_t m = msg(true, 0.3f, 1);
    ul_state_apply(&s, &cfg.out[3], &m, false);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, s.cur.level); /* level ignored on a relay */
    ul_render_t r;
    ul_render(&cfg.out[3], &s.cur, &r);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, r.v[UL_ROLE_COIL]);
}

static void test_curve(void)
{
    TEST_ASSERT_EQUAL_FLOAT(0.0f, ul_curve_cie(0));
    TEST_ASSERT_EQUAL_FLOAT(1.0f, ul_curve_cie(1));
    TEST_ASSERT_FLOAT_WITHIN(0.0005f, 0.1842f, ul_curve_cie(0.5f));
    TEST_ASSERT_FLOAT_WITHIN(0.00001f, 5.0f / 903.3f, ul_curve_cie(0.05f));
    float prev = 0;
    for (int i = 1; i <= 1000; i++) {
        float y = ul_curve_cie(i / 1000.0f);
        TEST_ASSERT_TRUE(y > prev);
        prev = y;
    }
    TEST_ASSERT_EQUAL_FLOAT(1.0f, ul_srgb_to_linear(255));
    TEST_ASSERT_EQUAL_FLOAT(0.0f, ul_srgb_to_linear(0));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.2159f, ul_srgb_to_linear(128));
}

static void test_render_cct_and_limits(void)
{
    load_board();
    char *j = ut_read(EX("config/c3-bench-cct.json"), NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, load_config(j), errbuf);
    free(j);
    const ul_output_def_t *d = &cfg.out[0]; /* cct 2700-6500, min_duty 0.004 */
    ul_state_msg_t st = {0};
    st.on = true;
    st.level = 1.0f;
    st.cct = 2700;
    ul_render_t r;
    ul_render(d, &st, &r);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, r.v[UL_ROLE_WARM]);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, r.v[UL_ROLE_COOL]);
    st.cct = 6500;
    ul_render(d, &st, &r);
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 1.0f, r.v[UL_ROLE_COOL]);
    st.cct = 3820; /* about halfway in mireds */
    ul_render(d, &st, &r);
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 1.0f, r.v[UL_ROLE_WARM] + r.v[UL_ROLE_COOL]);
    TEST_ASSERT_FLOAT_WITHIN(0.02f, 0.5f, r.v[UL_ROLE_COOL]);
    /* min_duty lifts the lowest level; zero stays zero. */
    st.cct = 2700;
    st.level = 0.001f;
    ul_render(d, &st, &r);
    TEST_ASSERT_TRUE(r.v[UL_ROLE_WARM] >= 0.004f);
    st.level = 0;
    ul_render(d, &st, &r);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, r.v[UL_ROLE_WARM]);
    st.on = false;
    st.level = 1;
    ul_render(d, &st, &r);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, r.v[UL_ROLE_WARM]);
    /* max_level caps the strip. */
    const ul_output_def_t *strip = &cfg.out[1];
    ul_state_msg_t s2 = {0};
    s2.on = true;
    s2.level = 1;
    s2.color[0] = 255;
    ul_render(strip, &s2, &r);
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 0.8f, r.rgbw[0]);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, r.rgbw[1]);
}

static void test_lerp(void)
{
    ul_state_msg_t a = {0}, b = {0}, o;
    a.on = false;
    a.level = 1;
    b.on = true;
    b.level = 0.8f;
    b.cct = 4000;
    a.cct = 3000;
    ul_state_lerp(&a, &b, 0.5f, &o);
    TEST_ASSERT_TRUE(o.on);
    TEST_ASSERT_EQUAL_FLOAT(0.4f, o.level);
    TEST_ASSERT_EQUAL_UINT16(3500, o.cct);
    ul_state_lerp(&b, &a, 1.0f, &o);
    TEST_ASSERT_FALSE(o.on);
}

/* ---------- cycle: a servo pressing an appliance's mode button ---------- */

static void load_servo_board(void)
{
    char *j = ut_read(EX("board/c3-xmas-servo.json"), NULL);
    cJSON *root = cJSON_Parse(j);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ul_board_from_cjson(root, &board, errbuf, sizeof(errbuf)), errbuf);
    cJSON_Delete(root);
    free(j);
}

static ul_state_msg_t cycle_set(bool on, const char *mode, uint64_t seq)
{
    ul_state_msg_t m = {0};
    m.fields = UL_F_ON | UL_F_SEQ;
    m.on = on;
    m.seq = seq;
    if (mode) {
        m.fields |= UL_F_MODE;
        snprintf(m.mode, sizeof(m.mode), "%s", mode);
    }
    return m;
}

static void test_cycle_mapping(void)
{
    load_servo_board();
    ul_mapping_default(&board, &cfg);
    TEST_ASSERT_EQUAL_INT(1, cfg.n);
    TEST_ASSERT_EQUAL(UL_KIND_CYCLE, cfg.out[0].kind);
    TEST_ASSERT_EQUAL_STRING("xmas", cfg.out[0].ch[UL_ROLE_PRESS]);
    TEST_ASSERT_EQUAL_HEX32(UL_CAP_ONOFF | UL_CAP_MODE, cfg.out[0].caps);
    char *j = ut_read(EX("config/cycle.json"), NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, load_config(j), errbuf);
    free(j);
    /* The press role needs a servo channel. */
    load_board();
    TEST_ASSERT_EQUAL_INT(-1, load_config(
        "{\"v\":1,\"rev\":1,\"outputs\":[{\"key\":\"a\",\"kind\":\"cycle\",\"channels\":{\"press\":\"relay\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "needs servo"));
}

static void test_cycle_planning(void)
{
    load_servo_board();
    ul_mapping_default(&board, &cfg);
    const ul_channel_desc_t *ch = &board.ch[0];
    const ul_output_def_t *d = &cfg.out[0];
    ul_out_state_t s;
    ul_cycle_init(&s, d, ch);
    TEST_ASSERT_FALSE(s.cur.on);
    TEST_ASSERT_EQUAL_STRING("white", s.cur.mode);
    TEST_ASSERT_EQUAL_STRING("off", s.cur.at);
    TEST_ASSERT_EQUAL_INT(0, ul_cycle_target(ch, &s.cur));

    /* Off -> white: one press. White -> off: three (white, color, alternating, off). */
    ul_state_msg_t m = cycle_set(true, "white", 1);
    TEST_ASSERT_EQUAL_INT(1, ul_cycle_apply(&s, d, ch, &m, false));
    TEST_ASSERT_EQUAL_INT(1, ul_cycle_target(ch, &s.cur));
    TEST_ASSERT_EQUAL_INT(1, ul_cycle_presses(ch, 0, ul_cycle_target(ch, &s.cur)));
    m = cycle_set(false, NULL, 2);
    ul_cycle_apply(&s, d, ch, &m, false);
    TEST_ASSERT_EQUAL_INT(0, ul_cycle_target(ch, &s.cur));
    TEST_ASSERT_EQUAL_INT(3, ul_cycle_presses(ch, 1, 0));
    /* Off keeps the selected mode; on alone goes back to it. */
    TEST_ASSERT_EQUAL_STRING("white", s.cur.mode);
    m = cycle_set(true, NULL, 3);
    ul_cycle_apply(&s, d, ch, &m, false);
    TEST_ASSERT_EQUAL_INT(1, ul_cycle_target(ch, &s.cur));
    /* Color -> alternating: one. Alternating -> color: three (off, white, color). */
    TEST_ASSERT_EQUAL_INT(1, ul_cycle_presses(ch, 2, 3));
    TEST_ASSERT_EQUAL_INT(3, ul_cycle_presses(ch, 3, 2));
    TEST_ASSERT_EQUAL_INT(0, ul_cycle_presses(ch, 2, 2));
    TEST_ASSERT_EQUAL_INT(0, ul_cycle_presses(ch, 9, 1)); /* out of range: never press */

    /* A mode the appliance doesn't have is ignored; on still applies. */
    m = cycle_set(true, "color", 4);
    ul_cycle_apply(&s, d, ch, &m, false);
    m = cycle_set(false, "disco", 5);
    TEST_ASSERT_EQUAL_INT(1, ul_cycle_apply(&s, d, ch, &m, false));
    TEST_ASSERT_FALSE(s.cur.on);
    TEST_ASSERT_EQUAL_STRING("color", s.cur.mode);
    /* Stale seq: dropped. */
    m = cycle_set(true, "alternating", 5);
    TEST_ASSERT_EQUAL_INT(0, ul_cycle_apply(&s, d, ch, &m, false));

    /* Sync: the appliance is really in alternating, so that's the target too. */
    ul_cycle_sync(&s, ch, 3);
    TEST_ASSERT_TRUE(s.cur.on);
    TEST_ASSERT_EQUAL_STRING("alternating", s.cur.mode);
    TEST_ASSERT_EQUAL_STRING("alternating", s.cur.at);
    TEST_ASSERT_EQUAL_INT(0, ul_cycle_presses(ch, 3, ul_cycle_target(ch, &s.cur)));
    ul_cycle_sync(&s, ch, 0);
    TEST_ASSERT_FALSE(s.cur.on);
    TEST_ASSERT_EQUAL_STRING("alternating", s.cur.mode); /* remembered for the next on */
    TEST_ASSERT_EQUAL_STRING("off", s.cur.at);

    /* The state a device publishes carries mode and at. */
    char *enc = ul_state_encode(&s.cur);
    TEST_ASSERT_NOT_NULL(strstr(enc, "\"mode\":\"alternating\""));
    TEST_ASSERT_NOT_NULL(strstr(enc, "\"at\":\"off\""));
    TEST_ASSERT_NULL(strstr(enc, "\"level\""));
    ut_emit("state", "cycle-synced", enc);
    free(enc);
}

/* ---------- programs: mapping checks, following, holds ---------- */

static void load_fish_board(void)
{
    char *j = ut_read(EX("board/fish-tank.json"), NULL);
    cJSON *root = cJSON_Parse(j);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ul_board_from_cjson(root, &board, errbuf, sizeof(errbuf)), errbuf);
    cJSON_Delete(root);
    free(j);
}

#define PROGS "\"tz\":\"UTC0\",\"programs\":[{\"id\":\"sky\",\"daylight\":{\"times\":{\"rise\":\"07:00\",\"full\":\"08:00\"," \
              "\"fade\":\"18:00\",\"off\":\"19:00\"},\"day\":{\"level\":1,\"k\":5000}}},{\"id\":\"co2\",\"window\":[[\"06:00\",\"20:00\"]]}]"

static void test_program_mapping(void)
{
    load_fish_board();
    char *j = ut_read(EX("config/aquarium.json"), NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, load_config(j), errbuf);
    free(j);
    /* The output's program must be in the config. */
    TEST_ASSERT_EQUAL_INT(-1, load_config("{\"v\":1,\"rev\":1," PROGS ",\"outputs\":[{\"key\":\"a\",\"kind\":\"relay\","
                                          "\"channels\":{\"coil\":\"co2\"},\"program\":{\"id\":\"nope\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "not in the config"));
    /* Daylight curves drive lights, timers drive relays. */
    TEST_ASSERT_EQUAL_INT(-1, load_config("{\"v\":1,\"rev\":1," PROGS ",\"outputs\":[{\"key\":\"a\",\"kind\":\"relay\","
                                          "\"channels\":{\"coil\":\"co2\"},\"program\":{\"id\":\"sky\"}}]}"));
    TEST_ASSERT_NOT_NULL(strstr(errbuf, "can't follow"));
    TEST_ASSERT_EQUAL_INT(-1, load_config("{\"v\":1,\"rev\":1," PROGS ",\"outputs\":[{\"key\":\"a\",\"kind\":\"argb\","
                                          "\"channels\":{\"data\":\"tank_rgb\"},\"program\":{\"id\":\"co2\"}}]}"));
    TEST_ASSERT_EQUAL_INT(-1, load_config("{\"v\":1,\"rev\":1," PROGS ",\"outputs\":[{\"key\":\"f\",\"kind\":\"feeder\","
                                          "\"channels\":{\"motor\":\"feeder\"},\"program\":{\"id\":\"co2\"}}]}"));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, load_config("{\"v\":1,\"rev\":1," PROGS ",\"outputs\":[{\"key\":\"a\",\"kind\":\"white\","
                                                 "\"channels\":{\"w\":\"tank_warm\"},\"program\":{\"id\":\"sky\",\"gain\":0.5}}]}"), errbuf);
    TEST_ASSERT_TRUE(ul_program_fits(UL_PROG_DAYLIGHT, UL_KIND_RGBCCT));
    TEST_ASSERT_FALSE(ul_program_fits(UL_PROG_WINDOW, UL_KIND_SOLENOID));
}

static void test_program_follow_and_hold(void)
{
    load_fish_board();
    char *j = ut_read(EX("config/aquarium.json"), NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, load_config(j), errbuf);
    free(j);
    const ul_output_def_t *tank = &cfg.out[0], *pump = &cfg.out[3];
    const int64_t now = 1763650000;
    ul_out_state_t s;
    ul_state_init(&s, tank);
    TEST_ASSERT_FALSE(ul_state_follows(tank, &s.cur, now)); /* auto starts false */

    /* auto: follows. A hold ahead: doesn't, until it passes. */
    ul_state_msg_t m = msg(true, 0.3f, 1);
    m.fields |= UL_F_AUTO;
    m.auto_ = true;
    ul_state_apply(&s, tank, &m, false);
    TEST_ASSERT_TRUE(s.cur.auto_);
    TEST_ASSERT_TRUE(ul_state_follows(tank, &s.cur, now));
    m.seq = 2;
    m.fields |= UL_F_MANUAL_UNTIL;
    m.manual_until = now + 600;
    ul_state_apply(&s, tank, &m, false);
    TEST_ASSERT_FALSE(ul_state_follows(tank, &s.cur, now));
    TEST_ASSERT_TRUE(ul_state_follows(tank, &s.cur, now + 600));
    /* live leaves auto and the hold alone; a set without auto clears both. */
    ul_state_msg_t live = {0};
    live.fields = UL_F_LEVEL | UL_F_SEQ;
    live.level = 0.9f;
    live.seq = 3;
    ul_state_apply(&s, tank, &live, true);
    TEST_ASSERT_TRUE(s.cur.auto_);
    TEST_ASSERT_TRUE(s.cur.manual_until == now + 600);
    ul_state_msg_t plain = msg(true, 0.5f, 4);
    ul_state_apply(&s, tank, &plain, false);
    TEST_ASSERT_FALSE(s.cur.auto_);
    TEST_ASSERT_TRUE(s.cur.manual_until == 0);
    /* A hold without auto means nothing. */
    ul_state_msg_t odd = msg(true, 0.5f, 5);
    odd.fields |= UL_F_MANUAL_UNTIL;
    odd.manual_until = now + 600;
    ul_state_apply(&s, tank, &odd, false);
    TEST_ASSERT_TRUE(s.cur.manual_until == 0);
    /* No program: never follows, whatever auto says. */
    ul_out_state_t ps;
    ul_state_init(&ps, pump);
    m.seq = 6;
    m.fields &= ~(uint32_t)UL_F_MANUAL_UNTIL;
    ul_state_apply(&ps, pump, &m, false);
    TEST_ASSERT_FALSE(ul_state_follows(pump, &ps.cur, now));

    /* Following: keep_look puts back what was shown, but keeps seq and auto. */
    ul_state_init(&s, tank);
    s.cur.on = true;
    s.cur.level = 0.42f;
    s.cur.cct = 5600;
    snprintf(s.cur.src, sizeof(s.cur.src), "program:p3");
    ul_state_msg_t before = s.cur;
    ul_state_msg_t stale = msg(true, 1.0f, 10);
    stale.fields |= UL_F_AUTO | UL_F_CCT | UL_F_SRC;
    stale.auto_ = true;
    stale.cct = 3000;
    snprintf(stale.src, sizeof(stale.src), "ui:31");
    ul_state_apply(&s, tank, &stale, false);
    ul_state_keep_look(&s.cur, &before);
    TEST_ASSERT_EQUAL_FLOAT(0.42f, s.cur.level);
    TEST_ASSERT_EQUAL_UINT16(5600, s.cur.cct);
    TEST_ASSERT_EQUAL_STRING("program:p3", s.cur.src);
    TEST_ASSERT_TRUE(s.cur.auto_);
    TEST_ASSERT_TRUE(s.cur.seq == 10);

    /* apply_look: only the kind's fields; off keeps the last look; reports changes. */
    ul_state_msg_t look = {0};
    look.fields = UL_F_ON | UL_F_LEVEL | UL_F_CCT | UL_F_COLOR;
    look.on = true;
    look.level = 0.5f;
    look.cct = 9000;
    look.color[0] = 10;
    TEST_ASSERT_TRUE(ul_state_apply_look(&s.cur, tank, &look));
    TEST_ASSERT_EQUAL_FLOAT(0.5f, s.cur.level);
    TEST_ASSERT_EQUAL_UINT16(tank->cct_cool, s.cur.cct); /* clamped */
    TEST_ASSERT_EQUAL_UINT8(255, s.cur.color[0]);         /* cct has no color */
    TEST_ASSERT_FALSE(ul_state_apply_look(&s.cur, tank, &look));
    look.on = false;
    look.level = 0;
    TEST_ASSERT_TRUE(ul_state_apply_look(&s.cur, tank, &look));
    TEST_ASSERT_FALSE(s.cur.on);
    TEST_ASSERT_EQUAL_FLOAT(0.5f, s.cur.level);
    TEST_ASSERT_FALSE(ul_state_apply_look(&s.cur, tank, &look));

    /* The state carries auto and (while it holds) manual_until; schema-checked. */
    s.cur.fields |= UL_F_AUTO | UL_F_MANUAL_UNTIL;
    s.cur.manual_until = now + 600;
    char *enc = ul_state_encode(&s.cur);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(enc, "\"auto\":true,\"manual_until\":1763650600"), enc);
    ut_emit("state", "program-held", enc);
    free(enc);
    s.cur.manual_until = 0;
    enc = ul_state_encode(&s.cur);
    TEST_ASSERT_NULL(strstr(enc, "manual_until"));
    ut_emit("state", "program-following", enc);
    free(enc);
}

void run_core_tests(void)
{
    RUN_TEST(test_program_mapping);
    RUN_TEST(test_program_follow_and_hold);
    RUN_TEST(test_cycle_mapping);
    RUN_TEST(test_cycle_planning);
    RUN_TEST(test_default_mapping);
    RUN_TEST(test_mapping_checks);
    RUN_TEST(test_seq_ordering);
    RUN_TEST(test_fields_follow_kind);
    RUN_TEST(test_curve);
    RUN_TEST(test_render_cct_and_limits);
    RUN_TEST(test_lerp);
}
