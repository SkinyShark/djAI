/*
 * djai_menu.c — the djAI menu, running inside the goggles' UI process.
 *
 * Opened by holding the stick up (the video view creates the "open" flag),
 * closed with Back. While it is open this file
 *   - reads the stick and hands each press to dm_key() (dm_core.h),
 *   - paints the window with dm_paint() (dm_paint.h) into a canvas,
 *   - lays the canvas over the screen: over the DJI screen planes before each
 *     display push, or, while analog video runs, the video view asks for it
 *     once per frame,
 *   - writes the settings file and passes commands to the receiver program.
 * Once a second, open or not, it reads the receiver's status: a finished scan
 * becomes the last channel, and "record by itself" starts and stops clips.
 *
 * License: MIT.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "api.h"
#include "dm_paint.h"

/* Files shared with the receiver program, the video view and the boot script. */
#define DIR_STATE    "/data/local/tmp/odji"
#define F_OPEN       DIR_STATE "/analog-on"       /* exists while the menu is open */
#define F_SETTINGS   DIR_STATE "/analog.conf"
#define F_COMMANDS   DIR_STATE "/analog.cmd"
#define F_STATUS     DIR_STATE "/analog.status"
#define F_CLIPLIST   DIR_STATE "/playlist.txt"
#define F_TO_CLIPS   DIR_STATE "/open-gallery"    /* Back during playback: reopen on the clips */
#define F_SOUNDS     DIR_STATE "/sounds.mode"
#define F_CAL        DIR_STATE "/cal-hide.mode"
#define F_CAL_NOW    DIR_STATE "/cal-hide.on"
#define F_TINT_DJI   DIR_STATE "/night-ui.on"
#define F_WALLS      DIR_STATE "/bg.conf"
#define F_OLED       DIR_STATE "/oled-hz.mode"
#define F_LOG        DIR_STATE "/djai-menu.log"
#define F_SWITCH_OFF DIR_STATE "/DISABLED"        /* the boot hook stays stock while this exists */
#define F_REMOVE_LOG DIR_STATE "/remove.log"
#define DIR_INSTALL  "/vendor/odji"
#define F_UNINSTALL  DIR_INSTALL "/uninstall.sh"
#define DIR_WALLS    DIR_STATE "/bg"
#define DIR_THUMBS   DIR_STATE "/thumbs"
#define F_VIDEO_A    "/tmp/odji-sdr-shm.bin"      /* analog video is running */
#define F_VIDEO_B    "/tmp/odji-sdr-canvas.bin"

#define MAX_PLANES 8

/* ------------------------------------------------------------- state ---- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static volatile int g_running;

static dm_cfg_t g_cfg;
static dm_status_t g_st;
static dm_ui_t g_ui;
static dm_env_t g_env;
static dm_autorec_t g_rec;
static int g_scans_seen = -2;

static unsigned short g_thumb[240 * 135];
static int g_thumb_clip = -1;        /* clip number g_thumb belongs to */

/* Two canvases: one is shown, the other is painted; swapped under the lock. */
static uint32_t *g_show, *g_spare;
static volatile int g_open;          /* the shown canvas holds the open menu */
static volatile unsigned long g_rev = 1;
static unsigned long g_painted_rev;
static unsigned long g_mixed_rev;   /* painted picture last put over the DJI screen */

/* The DJI screen planes, and what lay under the window before we covered it. */
static unsigned long g_plane[MAX_PLANES];
static int g_planes;
static uint32_t *g_under;            /* window-sized copy of plane 0 */
static int g_have_under;
static uint32_t *g_mixed;            /* window-sized: g_under with the menu laid over it */
static int g_mixed_ok;

static void (*g_set_hook)(void (*)(void));
static int (*g_repush)(void);
static int (*g_push_sync)(void (*)(void *), void *);
static int (*g_tick)(int);
static int (*g_hear)(int, int, int);
static void (*g_oled_reload)(void);
static int g_hooked;

/* --------------------------------------------------------------- small ---- */

static void say(const char *fmt, ...)
{
    FILE *f = fopen(F_LOG, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int slurp(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t got = read(fd, buf, n - 1);
    close(fd);
    if (got < 0) return -1;
    buf[got] = 0;
    return (int)got;
}

/* Write a whole file so that a reader never sees half of it. */
static void put(const char *path, const char *text)
{
    char tmp[160];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    size_t len = strlen(text);
    int ok = write(fd, text, len) == (ssize_t)len;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) unlink(tmp);
}

static int exists(const char *path) { return access(path, F_OK) == 0; }

static int video_running(void) { return exists(F_VIDEO_A) || exists(F_VIDEO_B); }

static void command(const char *line)
{
    struct stat st;
    if (stat(F_COMMANDS, &st) == 0 && st.st_size > 64 * 1024) {
        char old[160];
        snprintf(old, sizeof old, "%s.1", F_COMMANDS);
        rename(F_COMMANDS, old);
    }
    int fd = open(F_COMMANDS, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char buf[96];
    int n = snprintf(buf, sizeof buf, "%s\n", line);
    if (write(fd, buf, (size_t)n) != n) say("command lost: %s", line);
    close(fd);
}

/* ------------------------------------------------------------ settings ---- */

static void save_settings(void)
{
    char text[2048];
    dm_cfg_write(text, sizeof text, &g_cfg);
    put(F_SETTINGS, text);
}

/* The small files the sound, calibration, wallpaper and screen mods read. */
static void save_side_files(void)
{
    char t[256];
    snprintf(t, sizeof t, "menu=%d\nwarn=%d\nodji=%d\nvol=%d\npack=%d\n",
             g_cfg.beep_dji, g_cfg.warn_dji, g_cfg.beep_menu, g_cfg.volume, g_cfg.tone);
    put(F_SOUNDS, t);
    put(F_CAL, g_cfg.cal_banner == 2 ? "always\n" : (g_cfg.cal_banner == 1 ? "auto=15\n" : "off\n"));
    unlink(F_CAL_NOW);
    snprintf(t, sizeof t, "home=%s/%s\nidle=%s/%s\n", DIR_WALLS, g_cfg.wall_home, DIR_WALLS, g_cfg.wall_idle);
    put(F_WALLS, t);
    if (g_env.has_oled) {
        snprintf(t, sizeof t, "mode=%d\n", g_cfg.oled);
        put(F_OLED, t);
        if (g_oled_reload) g_oled_reload();
    }
}

static int by_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static int ends_jpg(const char *n)
{
    size_t l = strlen(n);
    return (l > 4 && !strcasecmp(n + l - 4, ".jpg")) || (l > 5 && !strcasecmp(n + l - 5, ".jpeg"));
}

/* Our wallpapers on the goggles. A setting naming one that is not there
 * falls back to the default one. Returns 1 if a setting changed. */
static int find_walls(void)
{
    g_env.wall_n = 0;
    DIR *d = opendir(DIR_WALLS);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && g_env.wall_n < DM_WALL_MAX)
            if (e->d_name[0] != '.' && ends_jpg(e->d_name) && strlen(e->d_name) < 64)
                snprintf(g_env.wall[g_env.wall_n++], 64, "%s", e->d_name);
        closedir(d);
    }
    qsort(g_env.wall, (size_t)g_env.wall_n, sizeof g_env.wall[0], by_name);
    int changed = 0;
    char *slot[2] = { g_cfg.wall_home, g_cfg.wall_idle };
    for (int k = 0; k < 2; k++) {
        int found = 0;
        for (int i = 0; i < g_env.wall_n; i++) found |= !strcmp(g_env.wall[i], slot[k]);
        if (!found && strcmp(slot[k], DM_WALL_DEFAULT)) {
            snprintf(slot[k], 64, "%s", DM_WALL_DEFAULT);
            changed = 1;
        }
    }
    return changed;
}

static int newest_first(const void *a, const void *b) { return *(const int *)b - *(const int *)a; }

/* Ask the receiver for a fresh list of clips and wait for it (up to 1 s). */
static void find_clips(void)
{
    char buf[256 * 6];
    unlink(F_CLIPLIST);
    command("play-list");
    g_env.clip_n = 0;
    for (int tries = 0; tries < 200; tries++) {
        if (slurp(F_CLIPLIST, buf, sizeof buf) >= 0) {
            char *p = buf;
            while (*p && g_env.clip_n < DM_CLIP_MAX) {
                char *end;
                long v = strtol(p, &end, 10);
                if (end == p) { p++; continue; }
                if (v > 0) g_env.clip[g_env.clip_n++] = (int)v;
                p = end;
            }
            break;
        }
        usleep(5000);
    }
    qsort(g_env.clip, (size_t)g_env.clip_n, sizeof g_env.clip[0], newest_first);
    g_thumb_clip = -1;
    g_env.thumb = NULL;
}

/* The preview of the chosen clip, made by the receiver program. 1 = it changed. */
static int load_thumb(void)
{
    if (g_ui.view != V_CLIPS || g_env.clip_n <= 0) return 0;
    int clip = g_env.clip[dm_limit(g_ui.clip, 0, g_env.clip_n - 1)];
    if (clip == g_thumb_clip && g_env.thumb) return 0;
    char path[96];
    unsigned char head[16];
    snprintf(path, sizeof path, "%s/%04d.thm", DIR_THUMBS, clip);
    int had = g_env.thumb != NULL;
    g_env.thumb = NULL;
    g_thumb_clip = clip;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return had;
    int ok = read(fd, head, 16) == 16 && !memcmp(head, "THM1", 4) &&
             (head[4] | head[5] << 8) == 240 && (head[6] | head[7] << 8) == 135 &&
             read(fd, g_thumb, sizeof g_thumb) == (ssize_t)sizeof g_thumb;
    close(fd);
    if (!ok) return had;
    g_env.thumb = g_thumb;
    g_env.thumb_ms = (unsigned)head[12] | (unsigned)head[13] << 8 |
                     (unsigned)head[14] << 16 | (unsigned)head[15] << 24;
    return 1;
}

static void find_screen(void)
{
    int (*has100)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_has_100hz");
    g_env.has_oled = 0;
    if (has100) { g_env.has_oled = has100() ? 1 : 0; return; }
#ifdef __ANDROID__
    char dev[PROP_VALUE_MAX] = {0};
    if (__system_property_get("ro.product.device", dev) > 0 && !strcmp(dev, "e3t_zv902"))
        g_env.has_oled = 1;
#endif
}

/* ----------------------------------------------------------- the screen ---- */

/* The DJI screen planes: 1920 x 1080 x 4 byte dma buffers mapped into this process. */
static void find_planes(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    const unsigned long size = (unsigned long)DM_SCREEN_W * DM_SCREEN_H * 4;
    unsigned long before[MAX_PLANES];
    int n = 0;
    if (!f) return;
    memcpy(before, g_plane, sizeof before);
    while (n < MAX_PLANES && fgets(line, sizeof line, f)) {
        unsigned long a, b;
        if (!strstr(line, "dmabuf") || sscanf(line, "%lx-%lx", &a, &b) != 2 || b - a != size) continue;
        int dup = 0;
        for (int i = 0; i < n; i++) dup |= g_plane[i] == a;
        if (!dup) g_plane[n++] = a;
    }
    fclose(f);
    if (n != g_planes || memcmp(before, g_plane, (size_t)n * sizeof g_plane[0])) {
        g_have_under = 0;
        g_mixed_rev = 0;
    }
    g_planes = n;
}

static uint32_t *plane_row(int i, int y) { return (uint32_t *)g_plane[i] + (long)y * DM_SCREEN_W; }

/* Lay one row of the canvas (src) over dst. */
static void lay_over(uint32_t *dst, const uint32_t *src, int n)
{
    int x = 0;
#ifdef __ARM_NEON
    const uint16x8_t round = vdupq_n_u16(128);
    for (; x + 8 <= n; x += 8) {
        uint8x8x4_t s = vld4_u8((const uint8_t *)(src + x));
        uint8x8x4_t d = vld4_u8((const uint8_t *)(dst + x));
        uint8x8_t a = s.val[3], keep = vmvn_u8(a);
        for (int k = 0; k < 3; k++) {
            uint16x8_t m = vmlal_u8(vmlal_u8(round, s.val[k], a), d.val[k], keep);
            d.val[k] = vshrn_n_u16(vsraq_n_u16(m, m, 8), 8);    /* divide by 255 */
        }
        d.val[3] = vdup_n_u8(255);
        vst4_u8((uint8_t *)(dst + x), d);
    }
#endif
    for (; x < n; x++) {
        uint32_t s = src[x], d = dst[x], a = s >> 24, keep = 255 - a, o = 0xFF000000u;
        for (int sh = 0; sh < 24; sh += 8) {
            uint32_t m = ((s >> sh) & 255) * a + ((d >> sh) & 255) * keep + 128;
            o |= ((m + (m >> 8)) >> 8) << sh;
        }
        dst[x] = o;
    }
}

/* Before each display push: put the menu back over whatever DJI drew. */
static void before_push(void)
{
    if (!g_open || !g_mixed_ok || video_running()) return;
    for (int i = 0; i < g_planes; i++)
        for (int y = 0; y < DM_WIN_H; y++)
            memcpy(plane_row(i, DM_WIN_Y + y) + DM_WIN_X, g_mixed + (long)y * DM_WIN_W,
                   (size_t)DM_WIN_W * 4);
}

static void hook_up(void)
{
    if (!g_hooked) {
        g_set_hook = (void (*)(void (*)(void)))dlsym(RTLD_DEFAULT, "odji_display_hook_set_pre_push");
        if (g_set_hook) { g_set_hook(before_push); g_hooked = 1; say("hooked into the display push"); }
    }
    if (!g_repush) g_repush = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_repush");
    if (!g_push_sync)
        g_push_sync = (int (*)(void (*)(void *), void *))dlsym(RTLD_DEFAULT, "odji_display_hook_push_sync");
    if (!g_tick) g_tick = (int (*)(int))dlsym(RTLD_DEFAULT, "odji_sounds_menu_tick");
    if (!g_hear) g_hear = (int (*)(int, int, int))dlsym(RTLD_DEFAULT, "odji_sounds_preview");
    if (!g_oled_reload) g_oled_reload = (void (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_reload_oled_mode");
}

/* Paint a new picture of the menu if anything changed, and get it on screen. */
static void refresh(void)
{
    unsigned long rev = g_rev;
    if (!g_spare || rev == g_painted_rev) return;
    pthread_mutex_lock(&g_lock);
    dm_cfg_t c = g_cfg;
    dm_status_t s = g_st;
    dm_ui_t u = g_ui;
    pthread_mutex_unlock(&g_lock);

    dm_paint(g_spare, &c, &s, &u, &g_env);        /* slow part, nobody waits for it */

    pthread_mutex_lock(&g_lock);
    uint32_t *t = g_show; g_show = g_spare; g_spare = t;
    g_open = 1;
    g_painted_rev = rev;
    pthread_mutex_unlock(&g_lock);

}

static void blit_menu(void *unused) { (void)unused; before_push(); }

/* Over the DJI screen (no video): mix the painted menu with what DJI drew and
 * push it at once. Retried every round until it worked: right after the UI
 * starts there may be no screen buffers yet, and just after analog stops the
 * video view no longer lays the menu over its frames. */
static void put_on_screen(void)
{
    if (video_running()) { g_mixed_rev = 0; return; }   /* the video view lays it over each frame */
    if (!g_open || g_mixed_rev == g_painted_rev) return;
    if (g_planes <= 0) find_planes();
    if (g_planes <= 0 || !g_under || !g_mixed) return;
    if (!g_have_under) {
        for (int y = 0; y < DM_WIN_H; y++)
            memcpy(g_under + (long)y * DM_WIN_W, plane_row(0, DM_WIN_Y + y) + DM_WIN_X, (size_t)DM_WIN_W * 4);
        g_have_under = 1;
    }
    pthread_mutex_lock(&g_lock);
    g_mixed_ok = 0;
    for (int y = 0; y < DM_WIN_H; y++) {
        uint32_t *row = g_mixed + (long)y * DM_WIN_W;
        memcpy(row, g_under + (long)y * DM_WIN_W, (size_t)DM_WIN_W * 4);
        lay_over(row, g_show + (long)(DM_WIN_Y + y) * DM_SCREEN_W + DM_WIN_X, DM_WIN_W);
    }
    g_mixed_ok = 1;
    g_mixed_rev = g_painted_rev;
    pthread_mutex_unlock(&g_lock);
    /* a repush alone does not run the pre-push step, so write the menu in under the push lock */
    if (g_push_sync && g_push_sync(blit_menu, NULL) == 0) return;
    before_push();
    if (g_repush) g_repush();
}

/* The menu is gone: give the planes back what was under the window. */
static void uncover(void)
{
    pthread_mutex_lock(&g_lock);
    g_open = 0;
    g_mixed_ok = 0;
    pthread_mutex_unlock(&g_lock);
    if (g_have_under && !video_running())
        for (int i = 0; i < g_planes; i++)
            for (int y = 0; y < DM_WIN_H; y++)
                memcpy(plane_row(i, DM_WIN_Y + y) + DM_WIN_X, g_under + (long)y * DM_WIN_W,
                       (size_t)DM_WIN_W * 4);
    g_have_under = 0;
    g_painted_rev = 0;
    g_mixed_rev = 0;
    if (g_repush) g_repush();
}

/* Asked by the video view once per frame while analog runs.
 * 0 = the menu is closed; anything else changes whenever it looks different. */
ODJI_MOD_API_EXPORT unsigned long odji_analog_menu_version(void)
{
    return g_open ? g_painted_rev : 0UL;
}

ODJI_MOD_API_EXPORT int odji_analog_menu_composite_rect(uint32_t *fb, int stride, int *x, int *y,
                                                        int *w, int *h)
{
    if (!fb || stride < DM_SCREEN_W) return 0;
    pthread_mutex_lock(&g_lock);
    if (!g_open || !g_show) { pthread_mutex_unlock(&g_lock); return 0; }
    for (int j = 0; j < DM_WIN_H; j++)
        lay_over(fb + (long)(DM_WIN_Y + j) * stride + DM_WIN_X,
                 g_show + (long)(DM_WIN_Y + j) * DM_SCREEN_W + DM_WIN_X, DM_WIN_W);
    pthread_mutex_unlock(&g_lock);
    if (x) *x = DM_WIN_X;
    if (y) *y = DM_WIN_Y;
    if (w) *w = DM_WIN_W;
    if (h) *h = DM_WIN_H;
    return 1;
}

ODJI_MOD_API_EXPORT int odji_analog_menu_composite(uint32_t *fb, int stride)
{
    return odji_analog_menu_composite_rect(fb, stride, NULL, NULL, NULL, NULL);
}

/* ------------------------------------------------------------ remove djAI -- */

/* The goggles only let a process write /vendor while SELinux is permissive. */
static int vendor_writable(void)
{
    char b[8];
    return slurp("/sys/fs/selinux/enforce", b, sizeof b) > 0 && b[0] == '0';
}

/* Run the installed uninstaller (it restores the stock files in /vendor) and wait
 * up to 30 s. Its result is read from /vendor itself, so it does not matter
 * whether this process may wait for its children. */
static int run_uninstaller(void)
{
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        int fd = open(F_REMOVE_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
        char *argv[] = { (char *)"sh", (char *)F_UNINSTALL, NULL };
        char *envp[] = { (char *)"ODJI_KEEP_UI=1", (char *)"PATH=/system/bin:/vendor/bin:/system/xbin", NULL };
        execve("/system/bin/sh", argv, envp);
        _exit(127);
    }
    for (int i = 0; i < 150; i++) {
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && !exists(DIR_INSTALL))) break;
        usleep(200 * 1000);
    }
    return !exists(DIR_INSTALL);
}

/* Analog off, djAI switched off for every later boot, and if the goggles allow
 * it the files in /vendor go too. Runs on its own so the menu can show progress. */
static void *remove_worker(void *unused)
{
    (void)unused;
    command("set-mode digital");
    int fd = open(F_SWITCH_OFF, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
    int gone = exists(F_UNINSTALL) && vendor_writable() && run_uninstaller();
    pthread_mutex_lock(&g_lock);
    g_cfg.analog = 0;
    g_env.removal = gone ? DM_RM_GONE : DM_RM_OFF;
    g_rev++;
    pthread_mutex_unlock(&g_lock);
    say("remove djAI: %s", gone ? "files removed from /vendor" : "switched off (DISABLED), files kept");
    return NULL;
}

static void start_removal(void)
{
    pthread_t th;
    if (g_env.removal == DM_RM_WORKING) return;
    g_env.removal = DM_RM_WORKING;
    say("remove djAI: asked from the menu");
    if (pthread_create(&th, NULL, remove_worker, NULL) == 0) pthread_detach(th);
    else remove_worker(NULL);
}

/* ------------------------------------------------------------- the work ---- */

static void act(int fx)
{
    for (int i = 0; i < g_ui.cmd_n; i++) command(g_ui.cmd[i]);
    if (fx & FX_SAVE) save_settings();
    if (fx & FX_FILES) save_side_files();
    if (fx & FX_HAND_REC) g_rec.hands_off = 1;
    if ((fx & FX_HEAR) && g_hear) g_hear(g_cfg.tone, g_cfg.volume, 1);
    else if (g_tick && g_ui.beep) g_tick(g_ui.beep - 1);
    if (fx & FX_CLIPS) find_clips();
    if (fx & FX_REMOVE) start_removal();
    if (fx & FX_CLOSE) unlink(F_OPEN);
}

static void on_open(void)
{
    char buf[2048];
    pthread_mutex_lock(&g_lock);
    if (slurp(F_SETTINGS, buf, sizeof buf) > 0) dm_cfg_read(buf, &g_cfg);
    if (slurp(F_STATUS, buf, sizeof buf) > 0) dm_status_read(buf, &g_st);
    g_cfg.analog = video_running();
    find_planes();
    find_walls();
    int to_clips = exists(F_TO_CLIPS);
    if (to_clips) { unlink(F_TO_CLIPS); find_clips(); }
    dm_open(&g_ui, &g_cfg, &g_env, to_clips);
    g_rev++;
    pthread_mutex_unlock(&g_lock);
    say("open: %c%d analog=%d", DM_BAND_LETTER[g_cfg.band], g_cfg.chan + 1, g_cfg.analog);
}

/* Once a second, open or closed. */
static void every_second(long now, int open_now)
{
    char buf[2048];
    dm_status_t s = g_st;
    if (slurp(F_STATUS, buf, sizeof buf) <= 0) return;
    dm_status_read(buf, &s);

    pthread_mutex_lock(&g_lock);
    int redraw = memcmp(&s, &g_st, sizeof s) != 0;
    g_st = s;
    if (dm_scan_done(&g_scans_seen, &s, &g_cfg)) {
        save_settings();
        redraw = 1;
        say("scan found %c%d, saved", DM_BAND_LETTER[g_cfg.band], g_cfg.chan + 1);
    }
    int rec = dm_autorec(&g_rec, g_cfg.auto_rec && video_running(), &s, now);
    if (redraw && open_now) g_rev++;
    pthread_mutex_unlock(&g_lock);
    if (rec > 0) { command("record-start"); say("record by itself: start"); }
    if (rec < 0) { command("record-stop"); say("record by itself: stop"); }
}

/* Stick codes as the goggles send them. */
static int to_key(int code)
{
    switch (code) {
    case 108: return DM_UP;
    case 103: return DM_DOWN;
    case 106: return DM_LEFT;
    case 105: return DM_RIGHT;
    case 28:  return DM_OK;
    case 158: case 1: return DM_BACK;
    }
    return -1;
}

struct stick_event { long sec, usec; unsigned short type, code; int value; };

static void *worker(void *unused)
{
    (void)unused;
    static const char *const sticks[3] = { "/dev/input/event0", "/dev/input/event2", "/dev/input/event3" };
    int fd[3] = { -1, -1, -1 };
    int was_open = 0;
    long opened = 0, last_second = 0, last_planes = 0, last_thumb = 0;

    say("djAI menu running");
    while (g_running) {
        long now = now_ms();
        int open_now = exists(F_OPEN);

        if (now - last_planes > 2000) { find_planes(); hook_up(); last_planes = now; }

        if (open_now && !was_open) {
            on_open();
            opened = now;
            for (int i = 0; i < 3; i++) {
                if (fd[i] < 0) fd[i] = open(sticks[i], O_RDONLY | O_NONBLOCK);
                struct stick_event junk;
                while (fd[i] >= 0 && read(fd[i], &junk, sizeof junk) > 0) {}
            }
        } else if (!open_now && was_open) {
            uncover();
            say("closed");
        }
        was_open = open_now;

        if (now - last_second >= 1000) { every_second(now, open_now); last_second = now; }

        if (open_now) {
            for (int i = 0; i < 3; i++) {
                struct stick_event ev;
                if (fd[i] < 0) fd[i] = open(sticks[i], O_RDONLY | O_NONBLOCK);
                while (fd[i] >= 0 && read(fd[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
                    int k = to_key(ev.code);
                    if (ev.type != 1 || k < 0) continue;
                    if (ev.value == 2 && k > DM_RIGHT) continue;     /* only arrows repeat */
                    if (ev.value != 1 && ev.value != 2) continue;
                    if (now - opened < 400 && (k == DM_UP || k == DM_OK)) continue;   /* the opening push */
                    pthread_mutex_lock(&g_lock);
                    int fx = dm_key(&g_ui, &g_cfg, &g_st, &g_env, k, now);
                    g_rev++;
                    pthread_mutex_unlock(&g_lock);
                    act(fx);
                    if (fx & FX_CLIPS) { pthread_mutex_lock(&g_lock); g_rev++; pthread_mutex_unlock(&g_lock); }
                }
            }
            if (g_ui.note[0] && now > g_ui.note_until) {
                pthread_mutex_lock(&g_lock);
                g_ui.note[0] = 0;
                g_rev++;
                pthread_mutex_unlock(&g_lock);
            }
            if (now - last_thumb > 300) {
                last_thumb = now;
                pthread_mutex_lock(&g_lock);
                if (load_thumb()) g_rev++;
                pthread_mutex_unlock(&g_lock);
            }
            if (exists(F_OPEN)) { refresh(); put_on_screen(); }
        }

        struct timespec nap = { 0, 10 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }
    for (int i = 0; i < 3; i++) if (fd[i] >= 0) close(fd[i]);
    return NULL;
}

/* ------------------------------------------------------------- start/stop -- */

static int start(void)
{
    char buf[2048];
    if (g_running) return 0;
    size_t frame = (size_t)DM_SCREEN_W * DM_SCREEN_H;
    g_show = calloc(frame, 4);
    g_spare = calloc(frame, 4);
    g_under = malloc((size_t)DM_WIN_W * DM_WIN_H * 4);
    g_mixed = malloc((size_t)DM_WIN_W * DM_WIN_H * 4);
    if (!g_show || !g_spare || !g_under || !g_mixed) return 1;

    dm_cfg_reset(&g_cfg);
    dm_status_reset(&g_st);
    int rewrite = 1;
    if (slurp(F_SETTINGS, buf, sizeof buf) > 0) {
        dm_cfg_read(buf, &g_cfg);
        rewrite = strstr(buf, "bg_rev=3") == NULL;    /* first start of this menu: write it our way */
    }
    find_screen();
    hook_up();
    if (find_walls() || rewrite) save_settings();
    save_side_files();
    unlink(F_TINT_DJI);                               /* the old night tint is not part of this menu */
    find_planes();
    say("start: planes=%d walls=%d oled=%d", g_planes, g_env.wall_n, g_env.has_oled);

    g_running = 1;
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) { g_running = 0; return 1; }
    return 0;
}

static void stop(void)
{
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_thread, NULL);
    if (g_open) uncover();
    free(g_show); free(g_spare); free(g_under); free(g_mixed);
    g_show = g_spare = g_under = g_mixed = NULL;
    say("stop");
}

static int mod_init(void) { return start(); }
static void mod_exit(void) { stop(); }

static const odji_mod_t MOD = {
    .name = "djai-menu",
    .version = "2.0.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void) { return &MOD; }

/* Entry point used by the goggles' preload loader (same as the display hook). */
ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *, const char *))
{
    (void)loader_dlsym;
    return start();
}
