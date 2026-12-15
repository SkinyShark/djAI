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
#include <sys/statvfs.h>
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
#define F_RADIO      "/tmp/odji-rf-popup.txt"     /* the receiver switches the radio: STATE|PCT|.. */
#define F_SCAN       "/tmp/djai-scan.txt"         /* a scan is running, with how far it got */
#define F_SCAN_STOP  "/tmp/djai-scan-stop"        /* asks the receiver to call the scan off */
#define F_KEYS_OURS  DIR_STATE "/overlay-on"      /* DJI gets no keys while this exists */
#define F_WANT_SCREEN "/tmp/djai-want-screen"   /* the djAI app on the computer sends its screen */
#define F_SCREEN_ON   "/tmp/djai-screen-on"     /* ... and it is showing now */
#define F_SHARE_SH   DIR_STATE "/djai_share.sh"   /* shares the picture: cable, hotspot, join, off */
#define F_SHARE_SH2  DIR_INSTALL "/djai_share.sh" /* ... where an installed djAI keeps it */
#define F_SHARE      DIR_STATE "/share.state"     /* ... and what it got running */
#define F_CAST       DIR_STATE "/cast.state"      /* the picture server: who watches */
#define F_WANT_VIEW  "/tmp/djai-want-view"        /* the djAI app opens the picture on the computer */
#define F_APP_HERE   "/tmp/djai-app-here"         /* the djAI app on the computer touches it every few s */
#define F_UI_HERE    "/tmp/djai-ui"               /* the receiver leaves its own screens out */

#define MAX_PLANES 8

/* ------------------------------------------------------------- state ---- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static volatile int g_running;
static volatile int g_battery = -1;
static volatile int g_share_applied = -1;  /* the mode last handed to the share script */
static volatile long g_share_asked_at;     /* when the way of sharing was last changed */   /* goggles battery in %, -1 while unknown */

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
static volatile int g_open;          /* the shown canvas holds the menu or a busy screen */
static long g_wait_since;            /* when the menu began to wait for the picture or scan */
static int g_scan_seen;              /* the scan file has shown up since the scan was asked */
static long g_scan_asked_at;
static long g_menu_closed_at;         /* when the menu last closed */
static volatile unsigned long g_rev = 1;
static unsigned long g_painted_rev;
static unsigned long g_mixed_rev;   /* painted picture last put over the DJI screen */
static int g_show_video;             /* the shown picture is the menu over the live picture */

/* The DJI screen planes, and what lay under the window before we covered it. */
static unsigned long g_plane[MAX_PLANES];
static int g_planes;
static uint32_t *g_under;            /* screen-sized copy of plane 0, only without a wallpaper file */
static int g_have_under;
static uint32_t *g_mixed;            /* screen-sized: the painted menu, ready for the planes */
static int g_mixed_ok;
static uint32_t *g_wall;             /* the home wallpaper as pixels (bg/NAME.rgb), or NULL */
static char g_wall_name[64];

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

/* The djAI app on the computer is connected and listens: it touched F_APP_HERE lately. */
static int app_here(void)
{
    struct stat st;
    if (stat(F_APP_HERE, &st) != 0) return 0;
    long age = (long)time(NULL) - (long)st.st_mtime;
    return age >= -5 && age <= 10;
}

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

/* The home wallpaper as raw pixels: bg/NAME.rgb (1920 x 1080, 3 bytes a pixel, made
 * from NAME.jpg when djAI is built). The menu lays it over the whole screen so that
 * neither the DJI screen nor the video shows through. Without it: plain dark. */
static void load_wall(void)
{
    if (g_wall && !strcmp(g_wall_name, g_cfg.wall_home)) return;
    snprintf(g_wall_name, sizeof g_wall_name, "%s", g_cfg.wall_home);
    char path[160];
    snprintf(path, sizeof path, "%s/%s", DIR_WALLS, g_cfg.wall_home);
    char *dot = strrchr(path, '.');
    if (dot) snprintf(dot, sizeof path - (size_t)(dot - path), ".rgb");
    const size_t n = (size_t)DM_SCREEN_W * DM_SCREEN_H;
    unsigned char *raw = malloc(n * 3);
    uint32_t *px = g_wall ? g_wall : malloc(n * 4);
    int fd = open(path, O_RDONLY);
    size_t got = 0;
    if (fd >= 0 && raw) {
        ssize_t r;
        while (got < n * 3 && (r = read(fd, raw + got, n * 3 - got)) > 0) got += (size_t)r;
    }
    if (fd >= 0) close(fd);
    if (raw && px && got == n * 3) {
        for (size_t i = 0; i < n; i++)
            px[i] = (uint32_t)raw[i * 3] << 16 | (uint32_t)raw[i * 3 + 1] << 8 | raw[i * 3 + 2];
        g_wall = px;
        say("wallpaper %s laid under the menu", path);
    } else {
        if (px && px != g_wall) free(px);
        free(g_wall);
        g_wall = NULL;
        if (!g_under) g_under = malloc(n * 4);
        say("no %s: the menu sits on a plain dark screen", path);
    }
    free(raw);
    g_env.wall_px = g_wall;
}

/* Free space on the SD card in GB, -1 without a card. */
/* Bytes a second a recording takes: measured on the newest clips, else this guess
 * (djAI clips measured 1.2 .. 1.55 MB/s; the guess errs on the short side). */
#define REC_RATE_GUESS 1400000LL
static volatile long long g_rec_rate;

/* Free space on the card: in GB, and as minutes of recording. -1 = no card. */
static void sd_space(int *gb, int *min)
{
    struct statvfs v;
    *gb = *min = -1;
    if (statvfs("/mnt/media_rw/sdcard0", &v) != 0 || v.f_blocks == 0) return;
    unsigned long long free = (unsigned long long)v.f_bavail * v.f_frsize;
    long long rate = g_rec_rate > 0 ? g_rec_rate : REC_RATE_GUESS;
    *gb = (int)(free / 1000000000ULL);
    *min = (int)(free / (unsigned long long)rate / 60ULL);
}

/* Length of a clip from its preview file (the receiver writes it), in ms; 0 = unknown. */
static unsigned thm_ms(int clip)
{
    char path[96];
    unsigned char h[16];
    snprintf(path, sizeof path, "%s/%04d.thm", DIR_THUMBS, clip);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int ok = read(fd, h, 16) == 16 && !memcmp(h, "THM1", 4);
    close(fd);
    return ok ? (unsigned)h[12] | (unsigned)h[13] << 8 | (unsigned)h[14] << 16 | (unsigned)h[15] << 24 : 0;
}

/* The highest rate among the newest clips of 5 s or more (bright, busy pictures make
 * bigger files, so the highest keeps the time left honest). */
static void measure_rec_rate(const char *dir, const int *clip, int n)
{
    long long best = 0;
    for (int i = 0; i < n && i < 6; i++) {
        char path[128];
        struct stat st;
        unsigned ms = thm_ms(clip[i]);
        snprintf(path, sizeof path, "%s/djAI_%04d.avi", dir, clip[i]);
        if (ms < 5000 || stat(path, &st) != 0) continue;
        long long r = (long long)st.st_size * 1000 / ms;
        if (r > best) best = r;
    }
    if (best > 200000 && best != g_rec_rate) {
        g_rec_rate = best;
        say("recording takes %lld KB/s (from the newest clips)", best / 1000);
    }
}

/* Newest first by when it was recorded: the receiver reuses free numbers, so a new clip
 * can have a lower number than an old one. */
typedef struct { int num; long long when; } clip_age_t;
static int newest_first(const void *a, const void *b)
{
    const clip_age_t *x = a, *y = b;
    if (x->when != y->when) return x->when < y->when ? 1 : -1;
    return y->num - x->num;
}

/* Ask the receiver for a fresh list of clips and wait for it (up to 1 s). */
/* The recordings on the card: djAI_NNNN.avi in DCIM/djAI. Read straight from the card,
 * so the list is there at once even while the receiver is busy (switching the radio, a
 * scan). Clips with no picture in them (a recording that never got a frame) are left
 * out. The receiver is still asked for the list: it makes the missing previews. */
static void find_clips(void)
{
    static const char *const dirs[] = { "/mnt/media_rw/sdcard0/DCIM/djAI", "/sdcard/DCIM/djAI" };
    command("play-list");
    static clip_age_t age[DM_CLIP_MAX];
    g_env.clip_n = 0;
    for (unsigned d = 0; d < sizeof dirs / sizeof dirs[0] && g_env.clip_n == 0; d++) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir)) && g_env.clip_n < DM_CLIP_MAX) {
            const char *n = e->d_name;
            if (strncmp(n, "djAI_", 5) || strlen(n) != 13 || strcmp(n + 9, ".avi")) continue;
            int num = 0, ok = 1;
            for (int i = 5; i < 9; i++) {
                if (n[i] < '0' || n[i] > '9') ok = 0;
                num = num * 10 + (n[i] - '0');
            }
            char path[128];
            struct stat st;
            snprintf(path, sizeof path, "%s/%s", dirs[d], n);
            if (!ok || num <= 0 || stat(path, &st) != 0 || st.st_size < 16 * 1024) continue;
            age[g_env.clip_n].num = num;
            age[g_env.clip_n].when = (long long)st.st_mtime;
            g_env.clip_n++;
        }
        closedir(dir);
        if (g_env.clip_n > 0) {
            qsort(age, (size_t)g_env.clip_n, sizeof age[0], newest_first);
            for (int i = 0; i < g_env.clip_n; i++) g_env.clip[i] = age[i].num;
            measure_rec_rate(dirs[d], g_env.clip, g_env.clip_n);
        }
    }
    g_thumb_clip = -1;
    g_env.thumb = NULL;
}

/* One clip preview, made by the receiver program: 240 x 135 RGB565 after a 16 byte
 * header that also holds the clip length. 1 = read. */
static int read_thm(int clip, unsigned short *px, unsigned *ms)
{
    char path[96];
    unsigned char head[16];
    snprintf(path, sizeof path, "%s/%04d.thm", DIR_THUMBS, clip);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int ok = read(fd, head, 16) == 16 && !memcmp(head, "THM1", 4) &&
             (head[4] | head[5] << 8) == 240 && (head[6] | head[7] << 8) == 135 &&
             read(fd, px, 240 * 135 * 2) == 240 * 135 * 2;
    close(fd);
    if (ok) *ms = (unsigned)head[12] | (unsigned)head[13] << 8 | (unsigned)head[14] << 16 | (unsigned)head[15] << 24;
    return ok;
}

/* The preview of the chosen clip (list), or of all clips on screen (all previews).
 * A preview not made yet is looked for again next time. 1 = something changed. */
static int load_thumb(void)
{
    if (g_ui.view != V_CLIPS || g_env.clip_n <= 0) return 0;
    int n = g_env.clip_n, at = dm_limit(g_ui.clip, 0, n - 1);
    if (g_cfg.clip_grid) {
        static unsigned short px[DM_GRID_N][240 * 135];
        int first = dm_grid_first(at, n), changed = 0;
        for (int i = first; i < n && i < first + DM_GRID_N; i++) {
            int slot = i % DM_GRID_N, clip = g_env.clip[i];
            if (g_env.grid_clip[slot] == clip && g_env.grid[slot]) continue;
            if (g_env.grid_clip[slot] != clip && g_env.grid[slot]) changed = 1;
            g_env.grid_clip[slot] = clip;
            g_env.grid[slot] = NULL;
            if (read_thm(clip, px[slot], &g_env.grid_ms[slot])) { g_env.grid[slot] = px[slot]; changed = 1; }
        }
        return changed;
    }
    int clip = g_env.clip[at];
    if (clip == g_thumb_clip && g_env.thumb) return 0;
    int had = g_env.thumb != NULL;
    g_env.thumb = NULL;
    g_thumb_clip = clip;
    if (!read_thm(clip, g_thumb, &g_env.thumb_ms)) return had;
    g_env.thumb = g_thumb;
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
        for (int y = 0; y < DM_SCREEN_H; y++)
            memcpy(plane_row(i, y), g_mixed + (long)y * DM_SCREEN_W, (size_t)DM_SCREEN_W * 4);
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
    g_show_video = dm_over_video(&c, &g_env);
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
    if (g_planes <= 0 || !g_mixed) return;
    if (!g_wall && g_under && !g_have_under) {          /* no wallpaper file: keep what DJI drew */
        for (int y = 0; y < DM_SCREEN_H; y++)
            memcpy(g_under + (long)y * DM_SCREEN_W, plane_row(0, y), (size_t)DM_SCREEN_W * 4);
        g_have_under = 1;
    }
    pthread_mutex_lock(&g_lock);
    g_mixed_ok = 0;
    memcpy(g_mixed, g_show, (size_t)DM_SCREEN_W * DM_SCREEN_H * 4);   /* the menu covers it all */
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
    /* Our wallpaper is what the DJI home shows under its icons, so it is the clean
     * thing to leave behind (a copy taken earlier may hold an old video frame). */
    const uint32_t *back = g_wall ? g_wall : (g_have_under ? g_under : NULL);
    if (back && g_planes > 0 && !video_running())
        for (int i = 0; i < g_planes; i++)
            for (int y = 0; y < DM_SCREEN_H; y++) {
                uint32_t *row = plane_row(i, y);
                const uint32_t *src = back + (long)y * DM_SCREEN_W;
                for (int x = 0; x < DM_SCREEN_W; x++) row[x] = 0xFF000000u | src[x];
            }
    g_have_under = 0;
    g_painted_rev = 0;
    g_mixed_rev = 0;
    if (g_repush) g_repush();
}

/* Asked by the video view once per frame while analog runs.
 * 0 = the menu is closed; anything else changes whenever it looks different. */
/* Tells the video view that this menu draws the radio and scan screens itself. */
ODJI_MOD_API_EXPORT int odji_djai_draws_radio(void) { return 1; }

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
    int rx = 0, ry = 0, rw = DM_SCREEN_W, rh = DM_SCREEN_H;
    if (g_show_video) {                             /* the window over the picture, picture around */
        rx = DM_VEIL_X; ry = DM_VEIL_Y; rw = DM_VEIL_W; rh = DM_VEIL_H;
        for (int j = 0; j < rh; j++)
            lay_over(fb + (long)(ry + j) * stride + rx, g_show + (long)(ry + j) * DM_SCREEN_W + rx, rw);
    } else {                                        /* a busy screen: all of it is ours */
        for (int j = 0; j < DM_SCREEN_H; j++)
            memcpy(fb + (long)j * stride, g_show + (long)j * DM_SCREEN_W, (size_t)DM_SCREEN_W * 4);
    }
    pthread_mutex_unlock(&g_lock);
    if (x) *x = rx;
    if (y) *y = ry;
    if (w) *w = rw;
    if (h) *h = rh;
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

static void act(int fx, int was_analog)
{
    int starts = 0;                     /* asks for the picture or a scan */
    for (int i = 0; i < g_ui.cmd_n; i++) {
        const char *c = g_ui.cmd[i];
        if (!strncmp(c, "search", 6)) {
            unlink(F_SCAN_STOP);                       /* an old "stop" must not end the new scan */
            g_env.scan_asked = 1;
            g_env.scan_from_dji = !was_analog;    /* the key already marked analog as on */
            g_env.stopping = 0;
            g_scan_seen = 0;
            g_scan_asked_at = now_ms();
        }
        if (!strncmp(c, "set-mode analog", 15) || !strncmp(c, "search", 6)) starts = 1;
        command(c);
    }
    if (fx & FX_SAVE) save_settings();
    if (fx & FX_FILES) save_side_files();
    if (fx & FX_HAND_REC) g_rec.hands_off = 1;
    if ((fx & FX_HEAR) && g_hear) g_hear(g_cfg.tone, g_cfg.volume, 1);
    else if (g_tick && g_ui.beep) g_tick(g_ui.beep - 1);
    if (fx & FX_CLIPS) find_clips();
    if (fx & FX_REMOVE) start_removal();
    if (fx & FX_SHARE) {
        pthread_mutex_lock(&g_lock);
        g_share_asked_at = now_ms();
        pthread_mutex_unlock(&g_lock);
    }
    if (fx & FX_SCREEN) {
        /* Ask the computer, stay open until its screen shows (or give up after 45 s). */
        int fd = open(F_WANT_SCREEN, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) close(fd);
        pthread_mutex_lock(&g_lock);
        g_env.waiting = DM_WAIT_SCREEN;
        snprintf(g_ui.note, sizeof g_ui.note, "The djAI app on your computer sends its screen now.");
        g_ui.note_until = now_ms() + 45000;
        g_rev++;
        pthread_mutex_unlock(&g_lock);
        g_wait_since = now_ms();
        say("computer screen asked");
    } else if ((fx & FX_CLOSE) && starts && !video_running()) {
        /* Stay open until the picture (or the scan) is there: no DJI screen in between and,
         * if the radio still has to switch, no extra screen either; the header says it. */
        pthread_mutex_lock(&g_lock);
        g_env.waiting = DM_WAIT_PICTURE;
        g_rev++;
        pthread_mutex_unlock(&g_lock);
        g_wait_since = now_ms();
    } else if (fx & FX_CLOSE) unlink(F_OPEN);
}

/* The language DJI O4 is set to, read from its own settings (/data/us.db, the
 * SQLite library of the goggles, read only). DJI keeps it as a number; only the
 * numbers seen on real goggles are known here, any other shows English and is
 * written to the log so it can be added. -1 = could not read it. */
static int dji_language_value(void)
{
    static void *lib;
    static int (*op)(const char *, void **, int, const char *);
    static int (*prep)(void *, const char *, int, void **, const char **);
    static int (*step)(void *);
    static int (*col)(void *, int);
    static int (*fin)(void *);
    static int (*cls)(void *);
    if (!lib) {
        lib = dlopen("libsqlite.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return -1;
        op = (int (*)(const char *, void **, int, const char *))dlsym(lib, "sqlite3_open_v2");
        prep = (int (*)(void *, const char *, int, void **, const char **))dlsym(lib, "sqlite3_prepare_v2");
        step = (int (*)(void *))dlsym(lib, "sqlite3_step");
        col = (int (*)(void *, int))dlsym(lib, "sqlite3_column_int");
        fin = (int (*)(void *))dlsym(lib, "sqlite3_finalize");
        cls = (int (*)(void *))dlsym(lib, "sqlite3_close");
    }
    if (!op || !prep || !step || !col || !fin || !cls) return -1;
    void *db = 0, *st = 0;
    int v = -1;
    if (op("/data/us.db", &db, 1 /* read only */, 0) == 0
        && prep(db, "SELECT value FROM user_settings_kv WHERE name='language'", -1, &st, 0) == 0
        && step(st) == 100 /* a row */)
        v = col(st, 0);
    if (st) fin(st);
    if (db) cls(db);
    return v;
}

static int dji_language(void)
{
    static int last = -2;
    int v = dji_language_value();
    int lang = v == 1 ? DM_LANG_DE : DM_LANG_EN;
    if (v != last) {
        say("DJI language value %d: menu in %s when set to Like DJI", v, DM_LANG_NAME[lang]);
        last = v;
    }
    return lang;
}

static void on_open(void)
{
    char buf[2048];
    pthread_mutex_lock(&g_lock);
    if (slurp(F_SETTINGS, buf, sizeof buf) > 0) dm_cfg_read(buf, &g_cfg);
    if (slurp(F_STATUS, buf, sizeof buf) > 0) dm_status_read(buf, &g_st);
    g_cfg.analog = video_running();
    g_env.video = g_cfg.analog;
    g_env.waiting = 0;
    g_cfg.radio = g_st.radio;
    load_wall();
    sd_space(&g_env.sd_gb, &g_env.sd_min);
    g_env.battery = g_battery;
    g_env.dji_lang = dji_language();
    find_planes();
    find_walls();
    int to_clips = exists(F_TO_CLIPS);
    if (to_clips) { unlink(F_TO_CLIPS); find_clips(); }
    dm_open(&g_ui, &g_cfg, &g_env, to_clips);
    g_rev++;
    pthread_mutex_unlock(&g_lock);
    /* Opened over the DJI home: the radio switches to analog now, quietly, while you
     * choose, and stays analog until you pick Back to DJI O4. Already analog: nothing to do. */
    if (!g_cfg.analog && !g_st.radio) command("prepare-analog");
    say("open: %c%d analog=%d", DM_BAND_LETTER[g_cfg.band], g_cfg.chan + 1, g_cfg.analog);
}

/* The goggles' own battery. No file holds it: DJI's charger service reads the fuel gauge
 * and the DJI screen writes the value to the system log every second, as
 * "get battery dynamic info: voltage[8282mv], percent[100]". A small thread reads the
 * latest of those lines now and then, so nobody ever waits for it. */
static int battery_from_log(void)
{
    FILE *p = popen("logcat -d -t 3000 -s DUSS70:I 2>/dev/null | grep -a 'get battery dynamic info' | tail -1", "r");
    if (!p) return -1;
    char line[512];
    int pct = -1;
    while (fgets(line, sizeof line, p)) {
        const char *at = strstr(line, "percent[");
        if (at) {
            int v = atoi(at + 8);
            if (v >= 0 && v <= 100) pct = v;
        }
    }
    pclose(p);
    return pct;
}

static void *battery_worker(void *arg)
{
    (void)arg;
    while (g_running) {
        int pct = battery_from_log();
        if (pct >= 0) g_battery = pct;
        for (int i = 0; i < 20 && g_running; i++) sleep(1);
    }
    return NULL;
}

/* ------------------------------------------------------- sharing the picture -- */

static void value_of(const char *text, const char *key, char *out, size_t n)
{
    size_t k = strlen(key);
    out[0] = 0;
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, key, k) && p[k] == '=') {
            const char *v = p + k + 1;
            size_t m = strcspn(v, "\n");
            if (m >= n) m = n - 1;
            memcpy(out, v, m);
            out[m] = 0;
            return;
        }
}

/* What really runs, from the share script and the picture server. Caller holds g_lock. */
static void read_share(dm_env_t *e)
{
    char buf[512], w[24], v[16];
    memset(&e->share, 0, sizeof e->share);
    if (slurp(F_SHARE, buf, sizeof buf) <= 0) return;
    value_of(buf, "mode", w, sizeof w);
    for (int i = 0; i < DM_SHARE_N; i++)
        if (!strcmp(w, DM_SHARE_WORD[i])) e->share.mode = i;
    value_of(buf, "busy", v, sizeof v);
    e->share.busy = v[0] == '1';
    value_of(buf, "ip", e->share.ip, sizeof e->share.ip);
    value_of(buf, "port", v, sizeof v);
    e->share.port = atoi(v);
    value_of(buf, "ssid", e->share.ssid, sizeof e->share.ssid);
    value_of(buf, "psk", e->share.psk, sizeof e->share.psk);
    value_of(buf, "error", e->share.error, sizeof e->share.error);
    if (e->share.mode && slurp(F_CAST, buf, sizeof buf) > 0) {
        value_of(buf, "viewers", v, sizeof v);
        e->share.viewers = atoi(v);
    }
}

/* The script's short reasons, as a sentence for the line at the bottom. */
static const char *share_trouble(const char *why)
{
    if (!strcmp(why, "WiFi in use")) return "The goggles use their WiFi right now.";
    if (!strcmp(why, "no WiFi")) return "The WiFi of the goggles did not start.";
    if (!strcmp(why, "no hotspot")) return "The hotspot did not start.";
    if (!strcmp(why, "no network set")) return "Choose your WiFi in the djAI app first.";
    if (!strcmp(why, "bad network")) return "WiFi name or password has quotes.";
    if (!strcmp(why, "no picture server")) return "The picture server did not start.";
    return "Could not join your WiFi.";
}

/* Applies the chosen way of sharing a moment after the last change (Right walks
 * through the choices; only where it stops counts), one switch at a time. */
static void *share_worker(void *arg)
{
    (void)arg;
    while (g_running) {
        pthread_mutex_lock(&g_lock);
        int want = g_cfg.share;
        long at = g_share_asked_at;
        pthread_mutex_unlock(&g_lock);
        if (want != g_share_applied && now_ms() - at >= 1200) {
            g_share_applied = want;
            const char *sh = exists(F_SHARE_SH) ? F_SHARE_SH : exists(F_SHARE_SH2) ? F_SHARE_SH2 : NULL;
            if (!sh) {
                pthread_mutex_lock(&g_lock);
                g_cfg.share = g_share_applied = DM_SHARE_OFF;
                snprintf(g_ui.note, sizeof g_ui.note, "Sharing is not installed: update djAI from the app.");
                g_ui.note_until = now_ms() + 8000;
                g_rev++;
                pthread_mutex_unlock(&g_lock);
                continue;
            }
            say("share: %s", DM_SHARE_WORD[want]);
            int no_app = 0;
            if (want == DM_SHARE_CABLE) {
                int fd = open(F_WANT_VIEW, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                if (fd >= 0) close(fd);
                no_app = !app_here();       /* the picture waits on the cable, but nobody opens it */
            }
            char cmd[160];
            snprintf(cmd, sizeof cmd, "sh %s %s >/dev/null 2>&1 </dev/null", sh, DM_SHARE_WORD[want]);
            if (system(cmd) == -1) { /* the result is read from share.state below */ }
            pthread_mutex_lock(&g_lock);
            read_share(&g_env);
            if (g_cfg.share == want && g_env.share.mode != want) {   /* it did not take */
                g_cfg.share = g_share_applied = g_env.share.mode;
                snprintf(g_ui.note, sizeof g_ui.note, "%s",
                         dm_tr(share_trouble(g_env.share.error)));
                g_ui.note_until = now_ms() + 10000;
                say("share: %s did not start (%s)", DM_SHARE_WORD[want], g_env.share.error);
            } else if (no_app && g_cfg.share == DM_SHARE_CABLE) {
                snprintf(g_ui.note, sizeof g_ui.note, "%s",
                         dm_tr("Open the djAI app on your computer to see the picture there."));
                g_ui.note_until = now_ms() + 10000;
                say("share: cable without the djAI app");
            }
            g_rev++;
            pthread_mutex_unlock(&g_lock);
        }
        usleep(200000);
    }
    return NULL;
}

/* Once a second, open or closed. */
static void every_second(long now, int open_now)
{
    char buf[2048];
    dm_status_t s = g_st;
    int app = app_here();
    pthread_mutex_lock(&g_lock);
    g_env.app = app;
    pthread_mutex_unlock(&g_lock);
    if (slurp(F_STATUS, buf, sizeof buf) <= 0) return;
    dm_status_read(buf, &s);

    int sd = g_env.sd_gb, sd_min = g_env.sd_min;
    if (open_now) sd_space(&sd, &sd_min);
    pthread_mutex_lock(&g_lock);
    int bat = g_battery;
    int redraw = memcmp(&s, &g_st, sizeof s) != 0 || sd != g_env.sd_gb || sd_min != g_env.sd_min ||
                 bat != g_env.battery;
    g_env.sd_min = sd_min;
    if (open_now) {
        __typeof__(g_env.share) was = g_env.share;
        read_share(&g_env);
        if (memcmp(&was, &g_env.share, sizeof was)) redraw = 1;
    }
    g_st = s;
    g_env.battery = bat;
    g_cfg.radio = s.radio;
    g_env.sd_gb = sd;
    if (open_now && strcmp(g_wall_name, g_cfg.wall_home)) { load_wall(); redraw = 1; }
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

/* Read what the receiver is busy with. Returns 1 if anything on screen should change. */
static int read_busy(void)
{
    char buf[160];
    dm_radio_t r = { DM_RADIO_IDLE, 0 };
    dm_scan_t sc;
    memset(&sc, 0, sizeof sc);
    if (slurp(F_RADIO, buf, sizeof buf) > 0) dm_radio_read(buf, &r);
    if (slurp(F_SCAN, buf, sizeof buf) > 0) dm_scan_read(buf, &sc);
    pthread_mutex_lock(&g_lock);
    int moved = memcmp(&r, &g_env.radio, sizeof r) || memcmp(&sc, &g_env.scan, sizeof sc);
    g_env.radio = r;
    g_env.scan = sc;
    if (sc.on) g_scan_seen = 1;
    pthread_mutex_unlock(&g_lock);
    return moved;
}

/* Back during a scan (or while the radio gets ready for one): call it off. */
static void stop_scan(void)
{
    if (g_env.stopping) return;
    int fd = open(F_SCAN_STOP, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        const char *how = g_env.scan_from_dji ? "menu\n" : "keep\n";
        if (write(fd, how, strlen(how)) < 0) say("scan stop not written");
        close(fd);
    }
    pthread_mutex_lock(&g_lock);
    g_env.stopping = 1;
    g_rev++;
    pthread_mutex_unlock(&g_lock);
    say("scan: stop asked (%s)", g_env.scan_from_dji ? "picture stays off" : "keep channel");
}

static void keys_ours(int on)
{
    if (on) { int fd = open(F_KEYS_OURS, O_WRONLY | O_CREAT | O_TRUNC, 0666); if (fd >= 0) close(fd); }
    else unlink(F_KEYS_OURS);
}

static void *worker(void *unused)
{
    (void)unused;
    static const char *const sticks[3] = { "/dev/input/event0", "/dev/input/event2", "/dev/input/event3" };
    int fd[3] = { -1, -1, -1 };
    int shown = DM_SHOW_NONE;
    long opened = 0, last_second = 0, last_planes = 0, last_thumb = 0, last_busy = 0, last_pulse = 0;

    say("djAI menu running");
    while (g_running) {
        long now = now_ms();
        int open_now = exists(F_OPEN);

        if (now - last_planes > 2000) { find_planes(); hook_up(); last_planes = now; }
        if (now - last_busy >= 100) {
            last_busy = now;
            if (read_busy() && shown != DM_SHOW_NONE) { pthread_mutex_lock(&g_lock); g_rev++; pthread_mutex_unlock(&g_lock); }
        }

        /* The menu waits for the picture or scan it asked for, then gets out of the way. */
        int video = video_running();
        if (video != g_env.video || g_env.waiting) {
            pthread_mutex_lock(&g_lock);
            if (video != g_env.video) { g_env.video = video; g_rev++; }
            int there = g_env.waiting == DM_WAIT_SCREEN ? exists(F_SCREEN_ON) : (video || g_env.scan.on);
            int limit = g_env.waiting == DM_WAIT_SCREEN ? 45000 : 60000;
            if (g_env.waiting && (there || !open_now || now - g_wait_since >= limit)) {
                if (there && open_now) { unlink(F_OPEN); open_now = 0; }
                else if (open_now && g_env.waiting == DM_WAIT_SCREEN) {
                    unlink(F_WANT_SCREEN);           /* nobody took it: do not start by surprise later */
                    snprintf(g_ui.note, sizeof g_ui.note,
                             "No answer. Open the djAI app on your computer, then try again.");
                    g_ui.note_until = now + 10000;
                }
                g_env.waiting = DM_WAIT_NONE;
                g_rev++;
            }
            pthread_mutex_unlock(&g_lock);
        }
        if (shown == DM_SHOW_MENU && !open_now) g_menu_closed_at = now;

        /* what the window shows: the menu first, then a scan */
        int show = DM_SHOW_NONE;
        if (open_now) show = DM_SHOW_MENU;
        else if (g_env.scan.on) show = DM_SHOW_SCAN;
        else if (g_env.scan_asked && !g_scan_seen && now - g_menu_closed_at < 8000)
            show = DM_SHOW_SCAN;                      /* the menu closed, the first channel comes */
        if (g_env.scan_asked && g_scan_seen && !g_env.scan.on) {
            g_env.scan_asked = 0;                     /* the scan is over (done or called off) */
            g_env.stopping = 0;
            g_scan_seen = 0;
        }
        if (g_env.scan_asked && !g_scan_seen && now - g_scan_asked_at >= 8000 &&
            g_env.radio.state == DM_RADIO_IDLE) {
            g_env.scan_asked = 0;                     /* never started: do not wait for it */
            g_env.stopping = 0;
        }

        if (show != shown) {
            if (show == DM_SHOW_MENU) { on_open(); opened = now; }
            if (shown == DM_SHOW_MENU) say("closed");
            if (show == DM_SHOW_NONE) uncover();
            keys_ours(show == DM_SHOW_SCAN || show == DM_SHOW_RADIO);
            for (int i = 0; i < 3; i++) {            /* keys pressed before this do not count */
                if (fd[i] < 0) fd[i] = open(sticks[i], O_RDONLY | O_NONBLOCK);
                struct stick_event junk;
                while (fd[i] >= 0 && read(fd[i], &junk, sizeof junk) > 0) {}
            }
            pthread_mutex_lock(&g_lock);
            g_env.show = show;
            g_rev++;
            pthread_mutex_unlock(&g_lock);
            if (show != DM_SHOW_MENU && show != DM_SHOW_NONE) say("showing %s", show == DM_SHOW_SCAN ? "scan" : "radio");
            shown = show;
        }

        if (now - last_second >= 1000) { every_second(now, open_now); last_second = now; }

        if (show == DM_SHOW_SCAN || show == DM_SHOW_RADIO) {
            /* only Back (or Left) means something here: call off the scan */
            for (int i = 0; i < 3; i++) {
                struct stick_event ev;
                if (fd[i] < 0) fd[i] = open(sticks[i], O_RDONLY | O_NONBLOCK);
                while (fd[i] >= 0 && read(fd[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
                    int k = to_key(ev.code);
                    if (ev.type == 1 && ev.value == 1 && (k == DM_BACK || k == DM_LEFT) &&
                        (g_env.scan_asked || show == DM_SHOW_SCAN))
                        stop_scan();
                }
            }
            if (now - last_pulse >= 50) {             /* the wordmark breathes, 1.4 s a breath */
                last_pulse = now;
                int ph = (int)(now % 1400);
                int tri = ph < 700 ? ph * 255 / 700 : (1400 - ph) * 255 / 700;
                pthread_mutex_lock(&g_lock);
                g_env.pulse = tri * tri / 255;
                g_rev++;
                pthread_mutex_unlock(&g_lock);
            }
        }

        if (show == DM_SHOW_MENU) {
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
                    int was_analog = g_cfg.analog;
                    int fx = dm_key(&g_ui, &g_cfg, &g_st, &g_env, k, now);
                    g_rev++;
                    pthread_mutex_unlock(&g_lock);
                    act(fx, was_analog);
                    last_thumb = 0;                  /* previews for what is now on screen, at once */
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
        }
        if (show != DM_SHOW_NONE) { refresh(); put_on_screen(); }

        struct timespec nap = { 0, 10 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }
    keys_ours(0);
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
    g_mixed = malloc((size_t)DM_SCREEN_W * DM_SCREEN_H * 4);
    if (!g_show || !g_spare || !g_mixed) return 1;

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
    int ui = open(F_UI_HERE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (ui >= 0) close(ui);
    find_planes();
    say("start: planes=%d walls=%d oled=%d", g_planes, g_env.wall_n, g_env.has_oled);

    g_running = 1;
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) { g_running = 0; return 1; }
    pthread_t bt;
    if (pthread_create(&bt, NULL, battery_worker, NULL) == 0) pthread_detach(bt);
    pthread_mutex_lock(&g_lock);
    read_share(&g_env);                    /* sharing as it runs: kept over a menu restart */
    g_cfg.share = g_share_applied = g_env.share.mode;
    pthread_mutex_unlock(&g_lock);
    pthread_t st;
    if (pthread_create(&st, NULL, share_worker, NULL) == 0) pthread_detach(st);
    return 0;
}

static void stop(void)
{
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_thread, NULL);
    if (g_open) uncover();
    free(g_show); free(g_spare); free(g_under); free(g_mixed); free(g_wall);
    g_show = g_spare = g_under = g_mixed = g_wall = NULL;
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
