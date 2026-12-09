/* Host test for the display-hook pass-through logic (x86-64, no device). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define ODJI_DISPLAY_HOOK_TEST 1
#include "display_hook.c"

static int calls;
static void *last_h;
static int last_plane;
static void *last_buf;

static int fake_push(void *h, int plane, void *buf)
{
    calls++;
    last_h = h;
    last_plane = plane;
    last_buf = buf;
    return 42;
}

static int pre_calls;
static void pre_cb(void) { pre_calls++; }

static int bl_hist[16];
static int bl_hist_n;
static int bl_fake_last_mode = DH_BL_ON;

static int fake_bl_set(void *ud, int mode)
{
    (void)ud;
    if (bl_hist_n < 16) bl_hist[bl_hist_n++] = mode;
    if (mode == DH_BL_OFF) {
        bl_fake_last_mode = DH_BL_OFF;
        g_test_hw_off = 1;
    } else if (mode == DH_BL_ON) {
        /* Mirrors dji_glasses gs_display_set_backlight_control:
         * hardware only exits sleep on a 2 -> 3 transition! */
        if (bl_fake_last_mode == DH_BL_OFF)
            g_test_hw_off = 0;
        bl_fake_last_mode = DH_BL_ON;
    } else {
        bl_fake_last_mode = mode;
    }
    return 0;
}

static void *fake_get_ud(void) { return (void *)0x1234; }

int main(void)
{
    unsigned long n = 0;
    assert(dh_forward(NULL, (void *)1, 4, (void *)2, &n) == 0);
    assert(n == 1);

    n = 0;
    int r = dh_forward(fake_push, (void *)0xAA, 4, (void *)0xBB, &n);
    assert(r == 42 && n == 1 && calls == 1);
    assert(last_h == (void *)0xAA && last_plane == 4 && last_buf == (void *)0xBB);

    /* NULL surface/handle must NOT arm repush */
    g_real = fake_push;
    g_have_args = 0;
    assert(duss_hal_display_push_frame(NULL, 5, NULL) == 42);
    assert(g_have_args == 0 && odji_display_hook_repush() == -1);

    /* the exported interposition forwards through g_real and counts */
    g_pushes = 0;
    assert(duss_hal_display_push_frame((void *)0xCC, 5, (void *)0xDD) == 42);
    assert(g_pushes == 1 && last_plane == 5 && last_h == (void *)0xCC);

    /* pre-push callback runs before the real push */
    pre_calls = 0;
    odji_display_hook_set_pre_push(pre_cb);
    assert(duss_hal_display_push_frame((void *)0xEE, 6, (void *)0xFF) == 42);
    assert(pre_calls == 1 && g_pushes == 2 && last_plane == 6);
    odji_display_hook_set_pre_push(NULL);

    /* repush re-presents the captured arguments through the real function */
    calls = 0;
    assert(odji_display_hook_repush() == 42);
    assert(calls == 1 && last_plane == 6 && last_h == (void *)0xEE);

    /* /proc/self/maps dmabuf parser */
    {
        uintptr_t addrs[4] = {0};
        const char *maps =
            "7f0000000000-7f00007e9000 rw-s 00000000 00:0e 1 /dmabuf:ui0\n"
            "7f1000000000-7f10007e9000 rw-s 00000000 00:0e 2 /dmabuf:ui1\n"
            "7f2000000000-7f2000100000 rw-s 00000000 00:0e 3 /dmabuf:small\n";
        int found = dh_maps_find(maps, addrs, 4);
        assert(found == 2 && addrs[0] == 0x7f0000000000ULL && addrs[1] == 0x7f1000000000ULL);
    }

    /* MJPEG encoder: full 1920x1080 and half 960x540 produce valid JPEGs */
    {
        uint32_t *fb = (uint32_t *)malloc(DH_FRAME_BYTES);
        uint8_t  *jb = (uint8_t  *)malloc(DH_JPEG_CAP);
        assert(fb && jb);
        for (int y = 0; y < DH_FRAME_H; y++) {
            for (int x = 0; x < DH_FRAME_W; x++) {
                uint32_t r = (uint32_t)(x * 255 / DH_FRAME_W);
                uint32_t g = (uint32_t)(y * 255 / DH_FRAME_H);
                uint32_t b = (uint32_t)(((x ^ y) & 0xff));
                fb[(size_t)y * DH_FRAME_W + (size_t)x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        uint64_t h1 = dh_surf_hash(fb);
        fb[0] ^= 0x00FFFFFFu;
        uint64_t h2 = dh_surf_hash(fb);
        assert(h1 != h2);

        mj_ctx_t mj;
        memset(&mj, 0, sizeof mj);
        size_t n_full = mj_encode_argb(&mj, fb, DH_FRAME_W, DH_FRAME_H, 0, 82, jb, DH_JPEG_CAP);
        assert(n_full > 1000 && jb[0] == 0xff && jb[1] == 0xd8 &&
               jb[n_full - 2] == 0xff && jb[n_full - 1] == 0xd9);

        size_t n_half = mj_encode_argb(&mj, fb, DH_FRAME_W, DH_FRAME_H, 1, 82, jb, DH_JPEG_CAP);
        assert(n_half > 500 && n_half < n_full && jb[0] == 0xff && jb[1] == 0xd8 &&
               jb[n_half - 2] == 0xff && jb[n_half - 1] == 0xd9);

        /* 4-thread parallel DRI/RST JPEG encode (1080p + 540p) */
        uint8_t *jtmp = (uint8_t *)malloc(DH_JPEG_CAP);
        assert(jtmp != NULL);
        size_t n_mt = dh_encode_jpeg_mt(&mj, fb, DH_FRAME_W, DH_FRAME_H, 0, 82,
                                        jb, DH_JPEG_CAP, jtmp, DH_JPEG_CAP);
        assert(n_mt > 1000 && jb[0] == 0xff && jb[1] == 0xd8 &&
               jb[n_mt - 2] == 0xff && jb[n_mt - 1] == 0xd9);
        size_t n_mt_h = dh_encode_jpeg_mt(&mj, fb, DH_FRAME_W, DH_FRAME_H, 1, 82,
                                          jb, DH_JPEG_CAP, jtmp, DH_JPEG_CAP);
        assert(n_mt_h > 500 && jb[0] == 0xff && jb[1] == 0xd8 &&
               jb[n_mt_h - 2] == 0xff && jb[n_mt_h - 1] == 0xd9);

        /* Persistent 3-worker pool encode (1080p + 540p) */
        dh_pool_t pool;
        dh_pool_arg_t pa[3];
        dh_pool_init(&pool, pa);
        size_t n_p = dh_encode_jpeg_pool(&pool, &mj, fb, DH_FRAME_W, DH_FRAME_H, 0, 82,
                                         jb, DH_JPEG_CAP, jtmp, DH_JPEG_CAP);
        assert(n_p == n_mt);
        size_t n_ph = dh_encode_jpeg_pool(&pool, &mj, fb, DH_FRAME_W, DH_FRAME_H, 1, 82,
                                          jb, DH_JPEG_CAP, jtmp, DH_JPEG_CAP);
        assert(n_ph == n_mt_h);

        /* Strip math: 1080p (68 -> 4x17), 540p (34 -> 4x 9/9/9/7), small edge (5 -> 3x 2/2/1) */
        {
            int rp = 0;
            assert(dh_calc_strips(68, &rp) == 4 && rp == 17);
            assert(dh_calc_strips(34, &rp) == 4 && rp == 9);
            assert(dh_calc_strips(5,  &rp) == 3 && rp == 2);
        }

        /* Worst-case full-screen Analog static/snow (high-contrast pseudo-random noise):
         * must fit cleanly in DH_JPEG_CAP (4 MB) at Q=84 and Q=95 for both 1080p & 540p,
         * and adaptive encoder must gracefully step down Q under tight buffer caps! */
        {
            uint32_t rng = 0x12345678u;
            for (size_t i = 0; i < (size_t)DH_FRAME_W * DH_FRAME_H; i++) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                uint32_t yv = rng & 0xffu;
                fb[i] = 0xFF000000u | (yv << 16) | (yv << 8) | yv;
            }
            int uq = 0;
            size_t n_snow84 = dh_encode_jpeg_adaptive(&pool, &mj, fb, DH_FRAME_W, DH_FRAME_H,
                                                      0, 84, jb, DH_JPEG_CAP, jtmp, DH_JPEG_CAP, &uq);
            assert(n_snow84 > 500000 && uq == 84 &&
                   jb[0] == 0xff && jb[1] == 0xd8 &&
                   jb[n_snow84 - 2] == 0xff && jb[n_snow84 - 1] == 0xd9);

            size_t n_snow95 = dh_encode_jpeg_adaptive(&pool, &mj, fb, DH_FRAME_W, DH_FRAME_H,
                                                      0, 95, jb, DH_JPEG_CAP, jtmp, DH_JPEG_CAP, &uq);
            assert(n_snow95 > n_snow84 && uq == 95 &&
                   jb[0] == 0xff && jb[1] == 0xd8 &&
                   jb[n_snow95 - 2] == 0xff && jb[n_snow95 - 1] == 0xd9);

            size_t n_snow540 = dh_encode_jpeg_adaptive(&pool, &mj, fb, DH_FRAME_W, DH_FRAME_H,
                                                       1, 84, jb, DH_JPEG_CAP, jtmp, DH_JPEG_CAP, &uq);
            assert(n_snow540 > 100000 && uq == 84 &&
                   jb[0] == 0xff && jb[1] == 0xd8 &&
                   jb[n_snow540 - 2] == 0xff && jb[n_snow540 - 1] == 0xd9);

            /* Tight 1 MB cap (old limit) must auto-step-down quality instead of returning 0 */
            size_t tight = 1024u * 1024u;
            size_t n_tight = dh_encode_jpeg_adaptive(&pool, &mj, fb, DH_FRAME_W, DH_FRAME_H,
                                                     0, 84, jb, tight, jtmp, tight, &uq);
            assert(n_tight > 100000 && n_tight <= tight && uq > 0 && uq < 84 &&
                   jb[0] == 0xff && jb[1] == 0xd8 &&
                   jb[n_tight - 2] == 0xff && jb[n_tight - 1] == 0xd9);
        }

        dh_pool_destroy(&pool);
        free(jtmp);

        assert(sizeof(dh_mirror_req_t) == 12);
        assert(sizeof(dh_mirror_hdr_t) == 32);
        free(fb);
        free(jb);
    }

    /* Backlight keep-awake & cold-restart hardware-sleep recovery */
    {
        g_real_bl_set   = fake_bl_set;
        g_get_user_data = fake_get_ud;
        g_bl_ud         = NULL;
        g_bl_wanted     = DH_BL_ON;
        g_bl_applied    = DH_BL_ON;
        g_mirror_connected = 0;

        /* Case 1: Normal off-head -> mirror connect wakes OLED -> disconnect sleeps */
        bl_hist_n = 0;
        bl_fake_last_mode = DH_BL_ON;
        g_test_hw_off = 0;
        assert(DeviceDisplayBackLightControlMode_set_func((void *)0x1234, DH_BL_OFF) == 0);
        assert(g_bl_wanted == DH_BL_OFF && g_bl_applied == DH_BL_OFF && g_test_hw_off == 1);

        g_mirror_connected = 1;
        assert(dh_bl_ensure_awake() == 0);
        assert(g_bl_applied == DH_BL_ON && g_test_hw_off == 0);

        /* While mirroring: EW off-head / dim commands are suppressed, wanted tracked */
        assert(DeviceDisplayBackLightControlMode_set_func((void *)0x1234, DH_BL_OFF) == 0);
        assert(g_bl_wanted == DH_BL_OFF && g_bl_applied == DH_BL_ON && g_test_hw_off == 0);

        /* Disconnect while still off-head -> restores OLED OFF */
        g_mirror_connected = 0;
        dh_bl_restore_after_mirror();
        assert(g_bl_applied == DH_BL_OFF && g_test_hw_off == 1);

        /* Case 2: Cold dji_glasses restart where previous process left hardware asleep
         * (g_test_hw_off == 1) while new dji_glasses starts with last_bl_mode == 3.
         * Mirror connect must cycle OFF -> ON to wake hardware panel out of sleep! */
        bl_hist_n = 0;
        bl_fake_last_mode = DH_BL_ON;
        g_bl_wanted = DH_BL_ON;
        g_bl_applied = DH_BL_ON;
        g_test_hw_off = 1;
        g_mirror_connected = 1;
        assert(dh_bl_ensure_awake() == 0);
        assert(bl_hist_n == 2 && bl_hist[0] == DH_BL_OFF && bl_hist[1] == DH_BL_ON);
        assert(g_bl_applied == DH_BL_ON && g_test_hw_off == 0);

        /* Disconnect while on-head (wanted == ON) -> stays ON */
        assert(DeviceDisplayBackLightControlMode_set_func((void *)0x1234, DH_BL_ON) == 0);
        g_mirror_connected = 0;
        dh_bl_restore_after_mirror();
        assert(g_bl_applied == DH_BL_ON && g_test_hw_off == 0);
    }

    /* McTutorial::Manager::init() uninitialized +0x38 guard */
    {
        unsigned char fake_mgr[0xe8];
        memset(fake_mgr, 0x79, sizeof fake_mgr);
        _ZN10McTutorial7Manager4initEv(fake_mgr);
        assert(*(void **)(fake_mgr + 0x38) == NULL);
    }

    /* Capability-gated G3 vs N3 OLED 100 Hz detection, timing matrix, and Genlock state machine */
    {
        assert(dh_device_supports_100hz("e3t_zv902") == 1); /* DJI Goggles 3 (100 Hz OLED) */
        assert(dh_device_supports_100hz("e3t_zv300") == 0); /* DJI Goggles N3 (60 Hz LCD) */
        assert(dh_device_supports_100hz("") == 0);
        assert(dh_device_supports_100hz(NULL) == 0);
        assert(dh_device_supports_100hz("e3t_unknown") == 0);

        /* Probe cap: N3 MUST return 0 even when HAL symbols exist; G3 requires HAL symbols */
        g_timing_get = (dh_timing_get_fn)(uintptr_t)1;
        g_timing_set_sync = (dh_timing_set_fn)(uintptr_t)1;
        g_wait_vsync = (dh_wait_vsync_fn)(uintptr_t)1;
        g_oled_100hz_cap = -1;
        snprintf(g_test_device_prop, sizeof g_test_device_prop, "e3t_zv300");
        assert(odji_display_hook_has_100hz() == 0);

        g_oled_100hz_cap = -1;
        snprintf(g_test_device_prop, sizeof g_test_device_prop, "e3t_zv902");
        assert(odji_display_hook_has_100hz() == 1);

        /* Config parser */
        assert(dh_parse_oled_mode("mode=0\n") == DH_OLED_60HZ_ECO);
        assert(dh_parse_oled_mode("mode=1\n") == DH_OLED_100HZ_FIXED);
        assert(dh_parse_oled_mode("mode=2\n") == DH_OLED_100HZ_GENLOCK);
        assert(dh_parse_oled_mode("60\n") == DH_OLED_60HZ_ECO);
        assert(dh_parse_oled_mode("genlock\n") == DH_OLED_100HZ_GENLOCK);
        assert(dh_parse_oled_mode("") == DH_OLED_100HZ_GENLOCK);

        /* Timing matrix: PAL & NTSC x Eco / Fixed 100 / Genlock */
        uint32_t tm = 0;
        int per = 0;
        assert(dh_select_timing(DH_OLED_60HZ_ECO, 0, 0, &tm, &per) == 0 && tm == DH_TIMING_60_ECO && per == 16667);
        assert(dh_select_timing(DH_OLED_60HZ_ECO, 1, 0, &tm, &per) == 1 && tm == DH_TIMING_5994_NOM && per == 16683);
        assert(dh_select_timing(DH_OLED_60HZ_ECO, 1, +1, &tm, &per) == 1 && tm == DH_TIMING_5994_FAST);
        assert(dh_select_timing(DH_OLED_60HZ_ECO, 1, -1, &tm, &per) == 1 && tm == DH_TIMING_5994_SLOW);
        assert(dh_select_timing(DH_OLED_100HZ_FIXED, 0, +1, &tm, &per) == 0 && tm == DH_TIMING_100_NOM);
        assert(dh_select_timing(DH_OLED_100HZ_GENLOCK, 0, 0, &tm, &per) == 1 && tm == DH_TIMING_100_NOM && per == 10000);
        assert(dh_select_timing(DH_OLED_100HZ_GENLOCK, 0, +1, &tm, &per) == 1 && tm == DH_TIMING_100_FAST);
        assert(dh_select_timing(DH_OLED_100HZ_GENLOCK, 0, -1, &tm, &per) == 1 && tm == DH_TIMING_100_SLOW);
        assert(dh_select_timing(DH_OLED_100HZ_GENLOCK, 1, +1, &tm, &per) == 0 && tm == DH_TIMING_100_NOM);

        /* Verify dh_maps_find_ex extracts exact dmabuf inodes for single-surface matching */
        const char *maps_ino =
            "7cf22ba000-7cf2aa3000 rw-s 00000000 00:0a 250282 /dmabuf:\n"
            "7cf2aa3000-7cf328c000 rw-s 00000000 00:0a 250281 /dmabuf:\n"
            "7cef0f8000-7cef47c000 rw-s 00000000 00:0a 247733 /dmabuf:\n";
        uintptr_t addrs_i[4] = {0};
        unsigned long inos_i[4] = {0};
        int ni = dh_maps_find_ex(maps_ino, addrs_i, inos_i, 4);
        assert(ni == 2);
        assert(addrs_i[0] == 0x7cf22ba000UL && inos_i[0] == 250282UL);
        assert(addrs_i[1] == 0x7cf2aa3000UL && inos_i[1] == 250281UL);

        /* Genlock phase-error convergence & hysteresis:
         * VSync arriving 4.0 ms AFTER present (too late, err = +2400 us) -> must slew FAST (+1). */
        dh_genlock_t gl;
        dh_genlock_reset(&gl);
        int st1 = dh_genlock_step(&gl, 1006000ULL, 1000000ULL, 10000, 1006000ULL);
        assert(st1 == +1);
        /* Within 300 ms dwell, stays +1 even if margin hits target */
        int st2 = dh_genlock_step(&gl, 1028400ULL, 1020000ULL, 10000, 1028400ULL);
        assert(st2 == +1);
        /* Once margin converges to ~1.6 ms and >= 300 ms elapsed -> returns to NOM (0) */
        for (int k = 0; k < 16; k++) {
            uint64_t t = 1400000ULL + (uint64_t)k * 20000ULL;
            st2 = dh_genlock_step(&gl, t + 8400ULL, t, 10000, t + 8400ULL);
        }
        assert(st2 == 0);
        /* VSync arriving just BEFORE present (present = vsync + 300 us -> margin = 9700 -> err = -1900 us) -> SLOW (-1) */
        dh_genlock_reset(&gl);
        int st3 = dh_genlock_step(&gl, 2000300ULL, 2000000ULL, 10000, 2000300ULL);
        assert(st3 == -1);

        /* NTSC/PAL hysteresis: unlocked snow frames MUST NOT flip standard, and transient
         * opposite-standard glitches (< 8 consecutive locked fields) MUST NOT flip OLED timing! */
        odji_display_hook_notify_analog_present(0ULL, 0, 0, 0);
        odji_display_hook_notify_analog_present(100000ULL, 1, 1, 1); /* locks NTSC immediately */
        assert(g_analog_is_ntsc == 1);
        for (int k = 0; k < 20; k++) {
            odji_display_hook_notify_analog_present(110000ULL + (uint64_t)k * 10000ULL, 0, 1, 0); /* snow/mid-strip */
        }
        assert(g_analog_is_ntsc == 1);
        for (int k = 0; k < 7; k++) {
            odji_display_hook_notify_analog_present(400000ULL + (uint64_t)k * 20000ULL, 0, 1, 1); /* 7 PAL fields */
        }
        assert(g_analog_is_ntsc == 1);
        odji_display_hook_notify_analog_present(600000ULL, 0, 1, 1); /* 8th PAL field -> flips cleanly */
        assert(g_analog_is_ntsc == 0);
    }

    printf("test_display_hook: OK\n");
    return 0;
}
