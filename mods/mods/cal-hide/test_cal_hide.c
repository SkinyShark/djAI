/* Host test for mod_cal_hide VMT slot discovery, string matching, and 15s auto-hide logic. */
#include <stdio.h>
#include <string.h>
#include <assert.h>

#define ODJI_CAL_HIDE_TEST 1
#include "cal_hide.c"

static const void *fake_variant(const void *desc) { return desc; }
static int fake_comp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int main(void)
{
    /* 1. VMT slot scan */
    void *vmt[36] = {0};
    int dummy_sky = 0, dummy_gnd = 0;
    vmt[13] = &dummy_sky;
    vmt[14] = &dummy_gnd;
    assert(cal_find_vmt_slot(vmt, 8, 36, &dummy_sky) == 13);
    assert(cal_find_vmt_slot(vmt, 8, 36, &dummy_gnd) == 14);
    assert(cal_find_vmt_slot(vmt, 8, 36, (void *)0x1234) == -1);

    /* 2. String matching (pointer + EwCompString fallback) */
    void *descs[2] = { (void *)"Camera calibration abnormal", (void *)"Camera not calibrated" };
    char copy_buf[64];
    strcpy(copy_buf, "Camera calibration abnormal");
    assert(cal_match_suppressed(descs[0], descs, 2, fake_variant, fake_comp) == 1);
    assert(cal_match_suppressed(copy_buf, descs, 2, fake_variant, fake_comp) == 1);
    assert(cal_match_suppressed("Air unit overheating", descs, 2, fake_variant, fake_comp) == 0);

    /* 3. Mode parsing: default is AUTO (15s) */
    cal_cfg_t cfg;
    cal_parse_mode(NULL, 0, &cfg);
    assert(cfg.mode == CAL_MODE_AUTO && cfg.timeout_s == 15);
    cal_parse_mode(NULL, 1, &cfg);
    assert(cfg.mode == CAL_MODE_ALWAYS);
    cal_parse_mode("off\n", 0, &cfg);
    assert(cfg.mode == CAL_MODE_OFF);
    cal_parse_mode("always\n", 0, &cfg);
    assert(cfg.mode == CAL_MODE_ALWAYS);
    cal_parse_mode("auto=15\n", 0, &cfg);
    assert(cfg.mode == CAL_MODE_AUTO && cfg.timeout_s == 15);
    cal_parse_mode("auto=20\n", 0, &cfg);
    assert(cfg.mode == CAL_MODE_AUTO && cfg.timeout_s == 20);

    /* 4. 15-second auto-hide state machine + disconnect reset */
    cal_parse_mode("auto=15", 0, &cfg);
    cal_timer_t tm = {0, 0};
    /* First seen at t=10000 ms -> show for 15 s */
    assert(cal_decide_suppress(&cfg, &tm, 10000L) == 0);
    assert(cal_decide_suppress(&cfg, &tm, 24999L) == 0);
    /* At t=25000 ms (15 s elapsed) -> auto-hide! */
    assert(cal_decide_suppress(&cfg, &tm, 25000L) == 1);
    assert(cal_decide_suppress(&cfg, &tm, 40000L) == 1);
    /* Gap > 30 s (air unit disconnected, reconnected at t=75000 ms) -> resets 15 s timer */
    assert(cal_decide_suppress(&cfg, &tm, 75000L) == 0);
    assert(cal_decide_suppress(&cfg, &tm, 89999L) == 0);
    assert(cal_decide_suppress(&cfg, &tm, 90000L) == 1);

    /* Always & Off modes */
    cal_parse_mode("always", 0, &cfg);
    assert(cal_decide_suppress(&cfg, &tm, 1000L) == 1);
    cal_parse_mode("off", 0, &cfg);
    assert(cal_decide_suppress(&cfg, &tm, 999999L) == 0);

    printf("cal-hide: all checks passed\n");
    return 0;
}
