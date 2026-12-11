/*
 * mod_background — moddable home background and screensaver (original MIT code).
 *
 * The stock N3 UI opens its home picture and the three anti-burn-in
 * screensaver pictures from /system/etc/extern_bitmap:
 *
 *   background_disconnect_bright.jpg    home screen
 *   screenprotector_1..3.jpg            screensaver slideshow
 *
 * This mod interposes open()/openat() in dji_glasses and serves a file from
 * /data/local/tmp/odji/bg instead. /system is never touched, and a missing or
 * unreadable replacement falls straight through to the stock picture, so a bad
 * config can never leave the goggles without a background.
 *
 * Config /data/local/tmp/odji/bg.conf (written by analog-menu or
 * host/background.py):
 *
 *   home=/data/local/tmp/odji/bg/aurora.jpg
 *   idle=/data/local/tmp/odji/bg/idle-aurora.jpg
 *   idle2=/data/local/tmp/odji/bg/idle-2.jpg     (optional per-slot)
 *   home=stock                                   (explicit stock)
 *
 * With no key at all, bg/home.jpg and bg/idle.jpg are used when present. The
 * home picture is read once at UI start; the screensaver is re-read as the
 * slideshow cycles, so a new idle picture applies live.
 *
 * License: MIT. Original code; the open/openat redirect idea is the same one
 * documented for the N3 by the public DJI-GOGGLE-N3-ADB-ROOT-SHELL-APP; no code
 * is copied.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <sys/syscall.h>

#include "../../api.h"

#define BG_DIR  "/data/local/tmp/odji/bg"
#define BG_CONF "/data/local/tmp/odji/bg.conf"
#define BG_LOG  "/data/local/tmp/odji/background.log"

#define BG_MAX 1024

/* ------------------------------------------------------------ pure logic */

static int bg_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static int bg_streq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (bg_lower((unsigned char)*a) != bg_lower((unsigned char)*b))
            return 0;
        a++, b++;
    }
    return *a == 0 && *b == 0;
}

static const char *bg_basename(const char *path)
{
    const char *base = path;
    for (const char *p = path; p && *p; p++)
        if (*p == '/') base = p + 1;
    return base;
}

/* Find "key=value" at the start of a line; leading blanks are ignored. */
int bg_find_key(const char *conf, const char *key, char *out, size_t n)
{
    if (!conf || !key || !out || n == 0) return 0;
    size_t klen = strlen(key);
    const char *p = conf;
    while (*p) {
        const char *ls = p;
        while (*ls == ' ' || *ls == '\t') ls++;
        if (!strncmp(ls, key, klen) && ls[klen] == '=') {
            const char *v = ls + klen + 1;
            size_t i = 0;
            while (*v && *v != '\n' && *v != '\r' && i + 1 < n)
                out[i++] = *v++;
            while (i > 0 && (out[i - 1] == ' ' || out[i - 1] == '\t')) i--;
            out[i] = 0;
            return 1;
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    out[0] = 0;
    return 0;
}

int bg_has_key(const char *conf, const char *key)
{
    char tmp[8];
    return bg_find_key(conf, key, tmp, sizeof tmp);
}

/* Map a stock basename to a config key (with an optional fallback key). */
static int bg_key_for(const char *base, const char **key, const char **fallback)
{
    static const struct {
        const char *base, *key, *fallback;
    } map[] = {
        {"background_disconnect_bright.jpg", "home",  NULL},
        {"background_disconnect.jpg",        "home",  NULL},
        {"screenprotector_1.jpg",            "idle1", "idle"},
        {"screenprotector_2.jpg",            "idle2", "idle"},
        {"screenprotector_3.jpg",            "idle3", "idle"},
        {NULL, NULL, NULL}
    };
    for (int i = 0; map[i].base; i++) {
        if (!strcmp(base, map[i].base)) {
            *key = map[i].key;
            *fallback = map[i].fallback;
            return 1;
        }
    }
    return 0;
}

/* Return 1 and fill out with the replacement path when path is redirected. */
int bg_redirect(const char *path, const char *conf, char *out, size_t n)
{
    if (!path || !conf || !out || n == 0) return 0;
    if (path[0] != '/') return 0; /* only the absolute stock paths */
    const char *key = NULL, *fallback = NULL;
    if (!bg_key_for(bg_basename(path), &key, &fallback)) return 0;
    char value[256];
    if (!bg_find_key(conf, key, value, sizeof value)) {
        if (!fallback || !bg_find_key(conf, fallback, value, sizeof value))
            return 0;
    }
    if (!value[0] || bg_streq_ci(value, "stock")) return 0;
    if (value[0] != '/') return 0; /* replacements are absolute */
    size_t len = strlen(value);
    if (len + 1 > n) return 0;
    memcpy(out, value, len + 1);
    return 1;
}

/* --------------------------------------------------------------- runtime */

#ifndef ODJI_BG_TEST

#define AT_FDCWD_ (-100)

typedef int (*open_fn)(const char *, int, ...);
typedef int (*openat_fn)(int, const char *, int, ...);

static open_fn g_open;
static openat_fn g_openat;
static volatile unsigned long g_served;
static volatile unsigned long g_stock;
static volatile int g_logs;

static void bg_put(int fd, const char *s)
{
    while (s && *s) {
        long n = syscall(SYS_write, fd, s, strlen(s));
        if (n <= 0) break;
        s += n;
    }
}

static void bg_log(const char *what, const char *path)
{
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, BG_LOG,
                          O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return;
    bg_put(fd, what);
    if (path) { bg_put(fd, " "); bg_put(fd, path); }
    bg_put(fd, "\n");
    close(fd);
}

/* Append s to buf when it fits; keeps the interposer free of stdio. */
static void bg_append(char *buf, size_t n, const char *s)
{
    size_t used = strlen(buf);
    size_t len = strlen(s);
    if (used + len + 1 > n) return;
    memcpy(buf + used, s, len + 1);
}

/* Read bg.conf with the "drop a file and it works" defaults. */
static void bg_load_conf(char *buf, size_t n)
{
    buf[0] = 0;
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, BG_CONF, O_RDONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        long got = syscall(SYS_read, fd, buf, n - 1);
        close(fd);
        if (got < 0) got = 0;
        buf[got] = 0;
    }
    if (!bg_has_key(buf, "home")) {
        if (access(BG_DIR "/home.jpg", R_OK) == 0)
            bg_append(buf, n, "home=" BG_DIR "/home.jpg\n");
        else if (access(BG_DIR "/djai_sharkskin_3d.jpg", R_OK) == 0)
            bg_append(buf, n, "home=" BG_DIR "/djai_sharkskin_3d.jpg\n");
    }
    if (!bg_has_key(buf, "idle") && access(BG_DIR "/idle.jpg", R_OK) == 0)
        bg_append(buf, n, "idle=" BG_DIR "/idle.jpg\n");
}

static int bg_should_serve(const char *path, char *out, size_t n)
{
    if (!path || path[0] != '/') return 0;
    const char *key = NULL, *fallback = NULL;
    if (!bg_key_for(bg_basename(path), &key, &fallback)) return 0;
    char conf[BG_MAX];
    bg_load_conf(conf, sizeof conf);
    if (!bg_redirect(path, conf, out, n)) return 0;
    if (access(out, R_OK) != 0) {
        if (g_logs++ < 20) bg_log("missing replacement, stock:", out);
        return 0;
    }
    g_served++;
    if (g_logs++ < 20) bg_log("served:", out);
    return 1;
}

static void bg_resolve(void)
{
    if (!g_open)   *(void **)&g_open   = dlsym(RTLD_NEXT, "open");
    if (!g_openat) *(void **)&g_openat = dlsym(RTLD_NEXT, "openat");
}

static int bg_do_openat(int dirfd, const char *path, int flags, mode_t mode)
{
    char out[256];
    if (path && bg_should_serve(path, out, sizeof out))
        path = out;
    else
        g_stock++;
    if (g_openat) return g_openat(dirfd, path, flags, mode);
    return (int)syscall(SYS_openat, dirfd, path, flags, mode);
}

__attribute__((visibility("default")))
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    bg_resolve();
    return bg_do_openat(AT_FDCWD_, path, flags, mode);
}

__attribute__((visibility("default")))
int openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    bg_resolve();
    return bg_do_openat(dirfd, path, flags, mode);
}

static int bg_init(void)
{
    bg_resolve();
    bg_log("init", (g_open && g_openat) ? "open/openat resolved" : "fallback syscall");
    return 0;
}

static void bg_exit(void)
{
    int fd = (int)syscall(SYS_openat, AT_FDCWD_,
                          "/data/local/tmp/odji/background.state",
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    bg_put(fd, "served=");
    char buf[24];
    int i = (int)sizeof buf - 1;
    unsigned long v = g_served;
    buf[i] = 0;
    do { buf[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    bg_put(fd, buf + i);
    bg_put(fd, " stock=");
    i = (int)sizeof buf - 1;
    v = g_stock;
    buf[i] = 0;
    do { buf[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    bg_put(fd, buf + i);
    bg_put(fd, "\n");
    close(fd);
}

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    (void)label;
    return 0;
}

static const odji_mod_t MOD = {
    .name = "background",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = bg_init,
    .exit = bg_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

__attribute__((constructor)) static void bg_ctor(void)
{
    bg_resolve();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return bg_init();
}

#endif /* !ODJI_BG_TEST */
