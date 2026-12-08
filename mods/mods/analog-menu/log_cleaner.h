/*
 * log_cleaner.h — Safe internal diagnostic log scanner & cleaner for AnalG3N.
 *
 * Frees internal flash space consumed by hidden DJI diagnostic/blackbox logs
 * (resolving "not enough storage" alerts) while guaranteeing:
 *   - NEVER touches SD-card storage (/sdcard, /storage, /mnt/media_rw, DCIM)
 *   - NEVER touches /cali, /vendor, /system, or /data/local/tmp/odji
 *   - NEVER follows symlinks or removes directories (lstat + S_ISREG only)
 *   - NEVER removes calibration, NVRAM, stock backup, or config files
 *
 * License: MIT. Original code for AnalG3N (based on OpenDJI).
 */
#ifndef ODJI_LOG_CLEANER_H
#define ODJI_LOG_CLEANER_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

typedef struct {
    unsigned long files;
    uint64_t      bytes;
} lc_stats_t;

/* Verified internal DJI Goggles 3 diagnostic log directories (from stock dji.json).
 * Strictly internal flash only — zero SD-card or calibration mount paths. */
static const char *const LC_DEFAULT_DIRS[] = {
    "/blackbox/system",
    "/blackbox/sdrs",
    "/blackbox/misc",
    "/blackbox/diag",
    "/blackbox/dji_system",
    "/blackbox/dji_glasses",
    "/blackbox/dji_sdrs_agent",
    "/blackbox/dji_wlm",
    "/blackbox/dji_gfsk_agent",
    "/blackbox/dji_mb_ctrl",
    "/blackbox/dji_upgrade",
    "/blackbox/dji_audio",
    "/blackbox/dji_camera3",
    "/blackbox/dji_dsp",
    "/blackbox/dji_charger",
    "/blackbox/dji_network",
    "/blackbox/dji_lte",
    "/blackbox/dji_rcam",
    "/blackbox/dji_sw_uav",
    "/blackbox/dji_arhome",
    "/blackbox/dji_cht",
    "/blackbox/dji_cst",
    "/blackbox/dji_disp_auto_test",
    "/blackbox/flyctrl",
    "/blackbox/gls_flyctrl",
    "/blackbox/big_fly",
    "/blackbox/f2d",
    "/blackbox/optee_log",
    "/blackbox/third_fc_log",
    "/blackbox/interconnect",
    "/blackbox/camera",
    "/data/tombstones",
    "/data/anr",
    NULL
};

static int lc_lower_c(int c)
{
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static int lc_contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && lc_lower_c((unsigned char)p[i]) == lc_lower_c((unsigned char)needle[i]))
            i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static int lc_ends_with_ci(const char *s, const char *suf)
{
    if (!s || !suf) return 0;
    size_t sl = strlen(s), fl = strlen(suf);
    if (sl < fl) return 0;
    const char *p = s + (sl - fl);
    for (size_t i = 0; i < fl; i++) {
        if (lc_lower_c((unsigned char)p[i]) != lc_lower_c((unsigned char)suf[i]))
            return 0;
    }
    return 1;
}

/* Reject any path outside safe internal log roots (defense-in-depth). */
static int lc_is_safe_dir(const char *dir)
{
    if (!dir || dir[0] != '/') return 0;
    if (strstr(dir, "..") != NULL) return 0;
    if (!strncmp(dir, "/sdcard", 7) || !strncmp(dir, "/storage", 8) ||
        !strncmp(dir, "/mnt", 4)    || !strncmp(dir, "/cali", 5) ||
        !strncmp(dir, "/vendor", 7) || !strncmp(dir, "/system", 7) ||
        !strncmp(dir, "/data/local/tmp/odji", 20))
        return 0;
    return 1;
}

/* Decide if a regular filename inside an allowlisted log dir is safe to clean. */
static int lc_is_safe_log_file(const char *name)
{
    if (!name || !name[0] || name[0] == '.') return 0;
    /* Never delete calibration, nvram, backups, configs, keys, or media */
    if (lc_contains_ci(name, "cali") || lc_contains_ci(name, "nvram") ||
        lc_contains_ci(name, "stock") || lc_contains_ci(name, "backup") ||
        lc_ends_with_ci(name, ".bak") || lc_ends_with_ci(name, ".conf") ||
        lc_ends_with_ci(name, ".json") || lc_ends_with_ci(name, ".ini") ||
        lc_ends_with_ci(name, ".mp4") || lc_ends_with_ci(name, ".mov") ||
        lc_ends_with_ci(name, ".jpg") || lc_ends_with_ci(name, ".png") ||
        lc_ends_with_ci(name, ".srt") || lc_ends_with_ci(name, ".so"))
        return 0;
    return 1;
}

static void lc_walk_dir(const char *dir, int do_unlink, int depth, lc_stats_t *st)
{
    if (!dir || !st || depth > 3 || !lc_is_safe_dir(dir)) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char path[512];
        int n = snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (n <= 0 || n >= (int)sizeof path) continue;
        struct stat sb;
        if (lstat(path, &sb) != 0) continue;
        if (S_ISLNK(sb.st_mode)) continue; /* NEVER follow symlinks */
        if (S_ISDIR(sb.st_mode)) {
            lc_walk_dir(path, do_unlink, depth + 1, st);
            continue;
        }
        if (!S_ISREG(sb.st_mode)) continue;
        if (!lc_is_safe_log_file(e->d_name)) continue;
        uint64_t sz = (sb.st_size > 0) ? (uint64_t)sb.st_size : 0ULL;
        if (do_unlink) {
            if (unlink(path) == 0) {
                st->files++;
                st->bytes += sz;
            }
        } else {
            st->files++;
            st->bytes += sz;
        }
    }
    closedir(d);
}

static void lc_scan_dirs(const char *const *dirs, lc_stats_t *out)
{
    if (!out) return;
    out->files = 0;
    out->bytes = 0;
    if (!dirs) return;
    for (int i = 0; dirs[i]; i++) {
        lc_walk_dir(dirs[i], 0, 0, out);
    }
}

static void lc_clean_dirs(const char *const *dirs, lc_stats_t *out)
{
    if (!out) return;
    out->files = 0;
    out->bytes = 0;
    if (!dirs) return;
    for (int i = 0; dirs[i]; i++) {
        lc_walk_dir(dirs[i], 1, 0, out);
    }
}

#endif /* ODJI_LOG_CLEANER_H */
