/*
 * mod_cal_hide — Surgical O4 "Camera Calibration" live-view capsule banner filter
 * with default 15-second auto-hide after O4 connection (original MIT code for AnalG3N).
 *
 * Modes (/data/local/tmp/odji/cal-hide.mode, default when missing = auto 15s):
 *   - auto / auto=15 (DEFAULT): shows the O4 camera calibration banner for 15 s
 *     after connecting to an O4 air unit, then automatically hides it cleanly.
 *     If the banner isn't queried for >30 s (air unit disconnected / swapped),
 *     the 15 s timer resets automatically for the next O4 connection.
 *   - always / 1: hides the flight-view banner immediately (0 s).
 *   - off / 0:    stock DJI behavior (always shown).
 *
 * Backward-compatible with legacy /data/local/tmp/odji/cal-hide.on (maps to always
 * when cal-hide.mode is absent).
 *
 * GetStatusContentSky / GetStatusContentGnd are NEVER hooked, so the notice
 * stays visible on the Status page and all critical warnings pass untouched.
 *
 * License: MIT. Original code for AnalG3N (based on OpenDJI); no vendor code copied.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/mman.h>

#include "../../api.h"

#define CAL_DIR             "/data/local/tmp/odji"
#define CAL_MODE_FILE       CAL_DIR "/cal-hide.mode"
#define CAL_FLAG_FILE       CAL_DIR "/cal-hide.on"
#define CAL_LOG_FILE        CAL_DIR "/cal-hide.log"

#define CAL_VMT_SCAN_MIN    8
#define CAL_VMT_SCAN_MAX    36
#define CAL_MAX_TARGETS     6
#define CAL_DEFAULT_AUTO_S  15
#define CAL_RESET_GAP_MS    30000L

enum {
    CAL_MODE_OFF    = 0, /* stock: always show */
    CAL_MODE_AUTO   = 1, /* default: show for timeout_s (15 s) after connect, then hide */
    CAL_MODE_ALWAYS = 2  /* hide immediately */
};

typedef struct {
    int mode;       /* CAL_MODE_OFF / AUTO / ALWAYS */
    int timeout_s;  /* seconds before auto-hide (default 15) */
} cal_cfg_t;

typedef struct {
    long first_seen_ms;
    long last_seen_ms;
} cal_timer_t;

typedef const void *(*cal_get_capsule_fn)(void *self, int32_t alarm_id);
typedef const void *(*cal_variant_fn)(const void *str_desc);
typedef int         (*cal_comp_str_fn)(const void *a, const void *b);

/* ---- Pure decision & VMT slot helpers (host unit-tested) ---------------- */

int cal_find_vmt_slot(void *const *vmt, int min_slot, int max_slot,
                      const void *expected)
{
    if (!vmt || !expected || min_slot < 0 || max_slot <= min_slot) return -1;
    for (int i = min_slot; i < max_slot; i++) {
        if (vmt[i] == expected) return i;
    }
    return -1;
}

int cal_match_suppressed(const void *res, void *const *descs, int ndescs,
                         cal_variant_fn get_variant, cal_comp_str_fn comp_str)
{
    if (!res || !descs || ndescs <= 0 || !get_variant) return 0;
    for (int i = 0; i < ndescs; i++) {
        if (!descs[i]) continue;
        const void *target = get_variant(descs[i]);
        if (!target) continue;
        if (res == target) return 1;
        if (comp_str && comp_str(res, target) == 0) return 1;
    }
    return 0;
}

void cal_parse_mode(const char *text, int legacy_flag_present, cal_cfg_t *out)
{
    if (!out) return;
    out->mode      = CAL_MODE_AUTO;
    out->timeout_s = CAL_DEFAULT_AUTO_S;

    if (!text || !text[0]) {
        if (legacy_flag_present) {
            out->mode = CAL_MODE_ALWAYS;
            out->timeout_s = 0;
        }
        return;
    }
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') text++;
    if (!strncmp(text, "off", 3) || !strncmp(text, "show", 4) || *text == '0') {
        out->mode = CAL_MODE_OFF;
        out->timeout_s = 0;
        return;
    }
    if (!strncmp(text, "always", 6) || !strncmp(text, "hide", 4) ||
        (*text == '2' && (text[1] == 0 || text[1] == '\n' || text[1] == '\r')) ||
        (*text == '1' && (text[1] == 0 || text[1] == '\n' || text[1] == '\r'))) {
        out->mode = CAL_MODE_ALWAYS;
        out->timeout_s = 0;
        return;
    }
    if (!strncmp(text, "auto", 4)) {
        out->mode = CAL_MODE_AUTO;
        out->timeout_s = CAL_DEFAULT_AUTO_S;
        const char *eq = strchr(text, '=');
        if (eq) {
            int s = atoi(eq + 1);
            if (s >= 1 && s <= 300) out->timeout_s = s;
        }
        return;
    }
    /* Plain numeric seconds (e.g. "15") -> auto-hide after N seconds */
    int sec = atoi(text);
    if (sec >= 3 && sec <= 300) {
        out->mode = CAL_MODE_AUTO;
        out->timeout_s = sec;
    }
}

/* Decide whether a matched O4 camera-calibration capsule should be suppressed now. */
int cal_decide_suppress(const cal_cfg_t *cfg, cal_timer_t *tm, long now_ms)
{
    if (!cfg || cfg->mode == CAL_MODE_OFF) return 0;
    if (cfg->mode == CAL_MODE_ALWAYS) return 1;
    if (!tm) return 1;
    /* Reset auto-hide timer after a >30 s gap (new O4 connection / air unit swap). */
    if (tm->first_seen_ms == 0L || (now_ms - tm->last_seen_ms) > CAL_RESET_GAP_MS) {
        tm->first_seen_ms = now_ms;
    }
    tm->last_seen_ms = now_ms;
    long limit_ms = (long)(cfg->timeout_s > 0 ? cfg->timeout_s : CAL_DEFAULT_AUTO_S) * 1000L;
    return ((now_ms - tm->first_seen_ms) >= limit_ms) ? 1 : 0;
}

#ifndef ODJI_CAL_HIDE_TEST

static const char *const CAL_TARGET_SYMS[] = {
    "DuStringshms_capsule_camera_calibration_abnormal",
    "DuStringshms_capsule_camera_calibration_abnormal_da2",
    "DuStringshms_capsule_camera_not_calibration",
    "DuStringshms_capsule_camera_sensor_chip_image_not_calibrated",
    "DuStringshms_capsule_camera_sensor_chip_image_part_calibrated",
    NULL
};

static volatile int g_run = 0;
static pthread_t    g_thread;

static cal_get_capsule_fn g_orig_sky = NULL;
static cal_get_capsule_fn g_orig_gnd = NULL;
static cal_variant_fn     g_get_variant = NULL;
static cal_comp_str_fn    g_comp_str = NULL;
static void              *g_target_descs[CAL_MAX_TARGETS];
static int                g_num_targets = 0;
static cal_timer_t        g_timer = { 0L, 0L };
static volatile unsigned long g_suppressed = 0;
static volatile int           g_logs = 0;

static long cal_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 1L;
    long ms = (long)ts.tv_sec * 1000L + (long)(ts.tv_nsec / 1000000L);
    return ms > 0L ? ms : 1L;
}

static void cal_log(const char *fmt, ...)
{
    FILE *f = fopen(CAL_LOG_FILE, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "[cal-hide] ");
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
    fclose(f);
}

static int cal_is_ui(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = 0;
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

static void cal_read_cfg(cal_cfg_t *out)
{
    char buf[64] = {0};
    FILE *f = fopen(CAL_MODE_FILE, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        buf[n] = 0;
        fclose(f);
        cal_parse_mode(buf, 0, out);
        return;
    }
    cal_parse_mode(NULL, access(CAL_FLAG_FILE, F_OK) == 0, out);
}

static int cal_patch_slot(void **slot, void *expected, void *replacement,
                          const char *name)
{
    if (!slot || *slot != expected) {
        cal_log("verify failed for %s: slot=%p got=%p exp=%p",
                name, (void *)slot, slot ? *slot : NULL, expected);
        return 0;
    }
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    uintptr_t page = (uintptr_t)slot & ~((uintptr_t)ps - 1u);
    if (mprotect((void *)page, (size_t)ps, PROT_READ | PROT_WRITE) != 0) {
        cal_log("mprotect RW failed for %s", name);
        return 0;
    }
    *slot = replacement;
    __builtin___clear_cache((char *)slot, (char *)slot + sizeof(void *));
    cal_log("patched %s (%p -> %p)", name, expected, replacement);
    return 1;
}

static const void *cal_filter_result(const void *res, int32_t alarm_id,
                                     const char *which)
{
    if (!res) return NULL;
    cal_cfg_t cfg;
    cal_read_cfg(&cfg);
    if (cfg.mode == CAL_MODE_OFF) return res;
    if (cal_match_suppressed(res, g_target_descs, g_num_targets,
                             g_get_variant, g_comp_str)) {
        long now = cal_now_ms();
        if (cal_decide_suppress(&cfg, &g_timer, now)) {
            unsigned long n = __atomic_add_fetch(&g_suppressed, 1, __ATOMIC_RELAXED);
            if (g_logs < 30) {
                g_logs++;
                cal_log("suppressed %s capsule alarm=0x%x mode=%d (total=%lu)",
                        which, (unsigned)alarm_id, cfg.mode, n);
            }
            return NULL;
        }
    }
    return res;
}

static const void *hook_capsule_sky(void *self, int32_t alarm_id)
{
    if (!g_orig_sky) return NULL;
    return cal_filter_result(g_orig_sky(self, alarm_id), alarm_id, "sky");
}

static const void *hook_capsule_gnd(void *self, int32_t alarm_id)
{
    if (!g_orig_gnd) return NULL;
    return cal_filter_result(g_orig_gnd(self, alarm_id), alarm_id, "gnd");
}

static void *cal_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 160 && g_run; i++) {
        void *ew = dlopen("/system/lib64/libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ew) ew = dlopen("libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ew) {
            usleep(250 * 1000);
            continue;
        }

        void **vmt = (void **)dlsym(ew, "__vmt_DuNotificationContentsContentTableHms");
        g_orig_sky    = (cal_get_capsule_fn)dlsym(ew, "DuNotificationContentsContentTableHms_GetCapsuleContentSky");
        g_orig_gnd    = (cal_get_capsule_fn)dlsym(ew, "DuNotificationContentsContentTableHms_GetCapsuleContentGnd");
        g_get_variant = (cal_variant_fn)dlsym(ew, "EwGetVariantOfString");
        g_comp_str    = (cal_comp_str_fn)dlsym(ew, "EwCompString");
        if (!g_get_variant) g_get_variant = (cal_variant_fn)dlsym(RTLD_DEFAULT, "EwGetVariantOfString");
        if (!g_comp_str)    g_comp_str    = (cal_comp_str_fn)dlsym(RTLD_DEFAULT, "EwCompString");

        if (!vmt || !g_orig_sky || !g_orig_gnd || !g_get_variant) {
            cal_log("missing symbols (vmt=%p sky=%p gnd=%p var=%p) — staying inactive",
                    (void *)vmt, (void *)g_orig_sky, (void *)g_orig_gnd, (void *)g_get_variant);
            return NULL;
        }

        g_num_targets = 0;
        for (int k = 0; CAL_TARGET_SYMS[k] && g_num_targets < CAL_MAX_TARGETS; k++) {
            void *p = dlsym(ew, CAL_TARGET_SYMS[k]);
            if (p) g_target_descs[g_num_targets++] = p;
        }
        if (g_num_targets == 0) {
            cal_log("no camera calibration string symbols resolved — staying inactive");
            return NULL;
        }

        int sky_slot = cal_find_vmt_slot(vmt, CAL_VMT_SCAN_MIN, CAL_VMT_SCAN_MAX,
                                         (const void *)g_orig_sky);
        int gnd_slot = cal_find_vmt_slot(vmt, CAL_VMT_SCAN_MIN, CAL_VMT_SCAN_MAX,
                                         (const void *)g_orig_gnd);
        if (sky_slot < 0 || gnd_slot < 0) {
            cal_log("VMT slots not found (sky=%d gnd=%d) — aborting safely",
                    sky_slot, gnd_slot);
            return NULL;
        }

        int ok = 1;
        ok &= cal_patch_slot(&vmt[sky_slot], (void *)g_orig_sky,
                             (void *)hook_capsule_sky, "Hms.GetCapsuleContentSky");
        ok &= cal_patch_slot(&vmt[gnd_slot], (void *)g_orig_gnd,
                             (void *)hook_capsule_gnd, "Hms.GetCapsuleContentGnd");
        cal_cfg_t cfg;
        cal_read_cfg(&cfg);
        cal_log("O4 camera calibration capsule filter %s (slots=%d,%d targets=%d mode=%d timeout=%ds)",
                ok ? "ACTIVE" : "PARTIAL", sky_slot, gnd_slot, g_num_targets, cfg.mode, cfg.timeout_s);
        return NULL;
    }
    cal_log("timed out waiting for libew_gls.so");
    return NULL;
}

static int cal_init(void)
{
    if (!cal_is_ui()) return 0;
    g_run = 1;
    if (pthread_create(&g_thread, NULL, cal_worker, NULL) != 0) {
        g_run = 0;
        return -1;
    }
    return 0;
}

static void cal_exit(void)
{
    if (g_run) {
        g_run = 0;
        pthread_join(g_thread, NULL);
    }
}

static const odji_mod_t MOD = {
    .name          = "cal-hide",
    .version       = "0.2.0",
    .api_version   = ODJI_MOD_API_VERSION,
    .init          = cal_init,
    .exit          = cal_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

#endif /* !ODJI_CAL_HIDE_TEST */
