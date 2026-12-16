/*
 * analog_menu.c — AnalG3N Edge-Anchored Cascade UI (Analog FPV + QoL Suite).
 *
 * Original MIT code for AnalG3N (based on OpenDJI).
 *
 * UX Architecture (DJI Native Cascade):
 *   - Anchored cleanly to the LEFT edge (or RIGHT edge via Menu Side setting).
 *   - Column 1 (Parent Rail): 5 clear domains (ANALOG FPV, AUDIO & BEEPS,
 *     DISPLAY & UI, WARNINGS & QOL, SYSTEM & LOGS) with live status badges.
 *     Stays visible and dimmed with the active category highlighted when inside
 *     a submenu so spatial context is never lost.
 *   - Column 2 (Attached Submenu Drawer): opens beside the rail on OK.
 *     Boolean toggles flip immediately on OK; multi-choice settings open
 *     Column 3; actions run immediately with toast feedback.
 *   - Column 3 (Compact Radio-List Picker): pops beside Column 2 on OK for
 *     multi-option settings (Band, Channel, Video Mode, Aspect, Antenna, Gain,
 *     Theme with live preview, Wallpaper, TV Standard, Fine Tune, Brightness).
 *   - Strict 4-button navigation: UP / DOWN / OK / BACK only.
 *     LEFT / RIGHT are deliberately unused in the cascade menu (only used inside
 *     the optional 2D 11x8 Channel Grid).
 *
 * QoL Integrations (all persisted cleanly under /data/local/tmp/odji/):
 *   - Granular audio policy (sounds.mode -> mod_sounds.so):
 *       DJI Menu Beeps, DJI Warning Tones, AnalG3N Menu Beeps, Silent Preset
 *   - O4 Camera Calibration live-view capsule hide (cal-hide.on -> mod_cal_hide.so)
 *   - Custom Home & Idle Wallpapers (bg.conf -> mod_background.so)
 *   - Built-in Safe Internal Diagnostic Log Cleaner (log_cleaner.h; never touches SD)
 *   - Hot-reloadable themes including Night Green (phosphor green night palette)
 *
 * License: MIT. Original code; no vendor code is copied or redistributed.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "api.h"
#include "log_cleaner.h"

#define AM_FRAME_W 1920
#define AM_FRAME_H 1080
#define AM_MAX_SURF 8

#define AM_DIR          "/data/local/tmp/odji"
#define AM_FLAG_ON      AM_DIR "/analog-on"
#define AM_FLAG_TOUCH   AM_DIR "/analog-touch"
#define AM_CONF_FILE    AM_DIR "/analog.conf"
#define AM_CMD_FILE     AM_DIR "/analog.cmd"
#define AM_STATUS       AM_DIR "/analog.status"
#define AM_LOG_FILE     AM_DIR "/analog-menu.log"
#define AM_SOUNDS_FILE  AM_DIR "/sounds.mode"
#define AM_OLED_HZ_FILE AM_DIR "/oled-hz.mode"
#define AM_CAL_MODE     AM_DIR "/cal-hide.mode"
#define AM_CAL_FLAG     AM_DIR "/cal-hide.on"
#define AM_NIGHT_FLAG   AM_DIR "/night-ui.on"
#define AM_BG_CONF      AM_DIR "/bg.conf"
#define AM_BG_DIR       AM_DIR "/bg"
#define AM_THEME_DIR    AM_DIR "/themes"
#define AM_DEFAULT_THEME "dji-dark"
#define AM_DEFAULT_BG   "djai_sharkskin.jpg"
#define AM_VERSION      "9.1"

/* Cascade geometry on 1920x1080 OLED */
#define AM_EDGE_MGN  32
#define AM_TOP_Y     48
#define AM_RAIL_W    360
#define AM_SUB_W     560
#define AM_POP_W     400
#define AM_COL_GAP   14
#define AM_COL_H     680
#define AM_SHAD_PAD  10
#define AM_SUB_VIS   9
#define AM_POP_VIS   10

#define AM_CAT_COUNT 5
#define AM_MAX_BGS   16

/* ------------------------------------------------------------- types ---- */

typedef struct { int x, y, w, h; } am_rect_t;

typedef struct {
    char     name[64];
    uint32_t text;
    uint32_t data;
    uint32_t accent;
    uint32_t ground;
    uint32_t quiet;
    uint32_t border;
    uint32_t line;
    int      bg_alpha;
    am_rect_t panel;
    int      font_scale;
    char     bg_image[128];
} am_theme_t;

typedef struct {
    /* Analog FPV */
    int mode;            /* 0 digital, 1 analog */
    int band;            /* 0..10 A,B,E,F,R,L,D,U,O,H,X */
    int channel;         /* 0..7 */
    int freq_mhz;        /* 4900..6000 */
    int fine_tune;       /* 99 = AUTO, else -3..3 */
    int standard;        /* 0 AUTO, 1 NTSC, 2 PAL */
    int video_mode;      /* 0 QUALITY, 1 FAST B/W, 2 RAW CLR */
    int deinterlace;     /* 0 BOB, 1 ELA, 2 WEAVE, 3 ADAPTIVE */
    int scan_bands;      /* 0 ALL 88, 1 COMMON 48 */
    int aspect;          /* 0 4:3, 1 16:9, 2 ZOOM */
    int oled_hz_mode;    /* G3 only: 0 60HZ ECO, 1 100HZ LOW-LAT, 2 100HZ GENLOCK */
    int antenna;         /* 0 AUTO, 1 ANT2, 2 ANT3, 3 RX0, 4 RX1, 5 DUAL MRC (ANT2+3) */
    int gain;            /* 0 AUTO, 1..10 */
    int startup;         /* 0 ALWAYS DIGITAL, 1 REMEMBER */

    /* Display & UI */
    int menu_side;       /* 0 LEFT, 1 RIGHT */
    int ant_hud;         /* 4:3 side antenna visual: 0 OFF, 1 LEFT, 2 RIGHT */
    int theme_idx;
    char theme[64];
    int night_stock_ui;  /* 1 = tint stock DJI UI/OSD Night Green, 0 = stock */
    int brightness;      /* -40..+20 panel alpha offset */
    char home_bg[64];    /* "stock" = stock DJI, else filename in AM_BG_DIR (default AM_DEFAULT_BG) */
    char idle_bg[64];    /* "stock" = stock DJI, else filename in AM_BG_DIR */
    int  bg_rev;         /* 1 = default home wallpaper initialized (preserves explicit stock) */

    /* Audio & QoL */
    int dji_menu_beeps;  /* 1 = ON, 0 = MUTE */
    int dji_warnings;    /* 1 = ON, 0 = MUTE */
    int odji_menu_beeps; /* 1 = ON, 0 = MUTE */
    int sound_vol;       /* 0..100 hardware PWM volume (10% steps) */
    int sound_pack;      /* 0..5 AnalG3N sound profile */
    int hide_cam_cal;    /* 0 = SHOW (STOCK), 1 = AUTO (15S, default), 2 = ALWAYS HIDE */

    /* Legacy persisted fields kept for backward conf compatibility */
    int banner;
    int signal_readout;
    int without_signal;
    int dvr_source;
    int dvr_log;
    int dvr_quality;
    int debug;
    int contrast, saturation, mirror, flip, preset_slot;
} am_settings_t;

typedef struct {
    int  link, armed, signal_db, temp_c, frames, uptime_s;
    int  recording;
    char die[32];
    char air_model[48], air_sw[32], air_hw[32];
    char scan_mask[32]; /* hex, 88 bits: 11 bands x 8 channels */
    unsigned long log_files;
    uint64_t      log_bytes;
    int           log_scanned;
} am_status_t;

enum {
    AM_DEPTH_RAIL = 0,
    AM_DEPTH_SUB  = 1,
    AM_DEPTH_PICK = 2
};

enum {
    AM_CAT_ANALOG   = 0,
    AM_CAT_AUDIO    = 1,
    AM_CAT_DISPLAY  = 2,
    AM_CAT_WARNINGS = 3,
    AM_CAT_SYSTEM   = 4
};

/* Return codes from am_input() */
enum {
    AM_RES_NONE       = 0,
    AM_RES_CLOSE      = 1,
    AM_RES_THEME_PREV = 2, /* live theme preview while scrolling picker */
    AM_RES_APPLY      = 3, /* persist conf + optional backend/QoL sync */
    AM_RES_APPLY_CLOSE= 4, /* apply & close menu (e.g. exit analog) */
    AM_RES_CLEAN_LOGS = 5, /* trigger safe internal log cleanup */
    AM_RES_SCAN_LOGS  = 6, /* rescan internal log size */
    AM_RES_SOUND_PREV = 7  /* live audio sample while scrolling pack/volume */
};

typedef struct {
    int depth;            /* AM_DEPTH_RAIL / SUB / PICK */
    int cat;              /* 0..4 active category on Parent Rail */
    int sub_row[AM_CAT_COUNT]; /* remembered row cursor per category */
    int pick_idx;         /* selected index inside Column 3 radio picker */
    int pick_orig_theme;  /* saved theme_idx for BACK undo during live theme preview */

    int channel_panel;    /* 1 = full 11x8 Channel Grid overlay */
    int clip_panel;       /* 1 = recordings gallery overlay (thumbnail grid) */
    int clip_sel;         /* gallery cursor: index into g_play_clips[] */
    int clip_menu;        /* 1 = per-clip dropdown (Open/Delete/Cancel) open over the gallery */
    int clip_menu_sel;    /* dropdown cursor: 0=Open 1=Delete 2=Cancel */
    int stats;            /* 1 = Live Telemetry & Pipeline Stats overlay */
    int chan_band, chan_ch;

    int scan_running;
    long scan_start;
    char action[64];      /* backend command queued for analog.cmd */
    char toast[96];
    long toast_until;

    int dirty;            /* settings changed -> write analog.conf */
    int backend_dirty;    /* RF setting changed -> send to analog.cmd */
    int qol_dirty;        /* audio/cal-hide/bg/night changed -> sync QoL files */
    int tick_kind;        /* 0 none, 1 move, 2 confirm, 3 back */
    int preview_pack;     /* sound pack for live AM_RES_SOUND_PREV sample */
    int preview_vol;      /* volume % for live AM_RES_SOUND_PREV sample */
} am_ui_t;

static const char *const AM_BANDS[11] = {
    "A", "B", "E", "F", "R", "L", "D", "U", "O", "H", "X"
};

static const char *const AM_BAND_FULL[11] = {
    "BOSCAM A", "BOSCAM B", "BOSCAM E", "FATSHARK", "RACEBAND",
    "LOWBAND", "D-BAND", "U-BAND", "O-BAND", "H-BAND", "X-BAND"
};

static const int AM_BAND_FREQ[11][8] = {
    {5865,5845,5825,5805,5785,5765,5745,5725},
    {5733,5752,5771,5790,5809,5828,5847,5866},
    {5705,5685,5665,5645,5885,5905,5925,5945},
    {5740,5760,5780,5800,5820,5840,5860,5880},
    {5658,5695,5732,5769,5806,5843,5880,5917},
    {5333,5373,5413,5453,5493,5533,5573,5613},
    {5362,5399,5436,5473,5510,5547,5584,5621},
    {5325,5348,5371,5394,5417,5440,5463,5486},
    {5474,5492,5510,5528,5546,5564,5582,5600},
    {5653,5703,5753,5803,5853,5903,5953,6003},
    {4990,5020,5050,5080,5110,5140,5170,5200}
};

/* Available theme & wallpaper catalogs (populated at runtime or by tests) */
static int  g_theme_count = 1;
static char g_theme_names[16][64] = { "dji-dark" };
static uint32_t g_theme_swatches[16] = { 0xFF00D1C1u };

static int  g_bg_count = 1;
/* Clip playback: AnalG3N_*.avi numbers on the SD card, read from playlist.txt. */
static int  g_play_clips[256];
static int  g_play_clip_n = 0;
static int  g_play_sel_idx = 0;
#ifndef ODJI_ANALOG_TEST
static void am_append_cmd(const char *fmt, ...);
static void am_refresh_clips(void);
#else
/* Host tests have no daemon: the clip list is whatever the test put into g_play_clips[]. */
static void am_refresh_clips(void) {}
#endif

/* Recordings gallery: one 240x135 RGB565 preview per clip, written by the SDR daemon to
 * AM_DIR/thumbs/NNNN.thm (file layout: sdr/dvr_thumb.h). Only the visible page is cached. */
#define AM_THM_W        240
#define AM_THM_H        135
#define AM_THM_HDR      16
#define AM_CLIP_COLS    4
#define AM_CLIP_ROWS    3
#define AM_CLIP_PAGE    (AM_CLIP_COLS * AM_CLIP_ROWS)
#define AM_FLAG_GALLERY AM_DIR "/open-gallery"  /* sdr-view asks for the gallery on the next menu open */
typedef struct {
    int      clip;      /* clip number, 0 = slot unused */
    int      ok;        /* pixels loaded */
    unsigned dur_ms;    /* 0 = unknown */
    uint16_t px[AM_THM_W * AM_THM_H];
} am_thumb_t;
static am_thumb_t g_thumbs[AM_CLIP_PAGE];
static int        g_thumbs_missing;   /* visible clips whose preview is not on disk yet */
static long       g_last_thumb_poll;
static const char *g_thumb_dir = AM_DIR "/thumbs";   /* host tests point this elsewhere */
static char g_bg_names[AM_MAX_BGS][64] = { "stock" };

/* Hardware capability flag: 1 ONLY on DJI Goggles 3 (e3t_zv902, 100 Hz OLED);
 * 0 on DJI Goggles N3 (e3t_zv300, 60 Hz LCD) so unsupported 100 Hz options stay hidden. */
static int  g_has_oled_100hz = 0;

static int am_clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static uint32_t am_rgb(const char *s)
{
    unsigned v = 0;
    if (!s || s[0] != '#') return 0xFFFFFFFFu;
    for (int i = 1; i <= 6; i++) {
        char c = s[i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return 0xFFFFFFFFu;
        v = (v << 4) | d;
    }
    return 0xFF000000u | v;
}

static const char *am_json_find(const char *json, const char *key)
{
    char pat[96];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static int am_json_str(const char *json, const char *key, char *out, size_t n)
{
    const char *p = am_json_find(json, key);
    if (!p || *p != '"') return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < n) out[i++] = *p++;
    out[i] = 0;
    return 0;
}

static int am_json_int(const char *json, const char *key, int *out)
{
    const char *p = am_json_find(json, key);
    if (!p) return -1;
    char *end = NULL;
    long v = strtol(p, &end, 0);
    if (end == p) return -1;
    *out = (int)v;
    return 0;
}

static int am_json_color(const char *json, const char *key, uint32_t *out)
{
    char s[16];
    if (am_json_str(json, key, s, sizeof s) != 0) return -1;
    *out = am_rgb(s);
    return 0;
}

static void am_theme_defaults(am_theme_t *t)
{
    memset(t, 0, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", AM_DEFAULT_THEME);
    t->text   = 0xFFFFFFFFu;
    t->data   = 0xFF7DE3FFu;
    t->accent = 0xFF00D1C1u;
    t->ground = 0xFF0E1014u;
    t->quiet  = 0xFF9AA7B4u;
    t->border = 0xFF2FD3C8u;
    t->line   = 0xFF2A2F3Au;
    t->bg_alpha = 232;
    t->panel.x = AM_EDGE_MGN; t->panel.y = AM_TOP_Y;
    t->panel.w = AM_RAIL_W + AM_COL_GAP + AM_SUB_W;
    t->panel.h = AM_COL_H;
    t->font_scale = 2;
}

int am_theme_parse(const char *json, am_theme_t *t)
{
    am_theme_defaults(t);
    am_json_str(json, "name", t->name, sizeof t->name);
    am_json_color(json, "text", &t->text);
    am_json_color(json, "border", &t->border);
    am_json_color(json, "line", &t->line);
    if (am_json_color(json, "ground", &t->ground) != 0)
        am_json_color(json, "bg", &t->ground);
    if (am_json_color(json, "quiet", &t->quiet) != 0)
        am_json_color(json, "dim", &t->quiet);
    if (am_json_color(json, "data", &t->data) != 0)
        am_json_color(json, "accent", &t->data);
    if (am_json_color(json, "accent2", &t->accent) != 0) {
        if (am_json_color(json, "accent", &t->accent) != 0)
            t->accent = t->data;
    }
    am_json_int(json, "bg_alpha", &t->bg_alpha);
    am_json_int(json, "font_scale", &t->font_scale);
    am_json_str(json, "background_image", t->bg_image, sizeof t->bg_image);

    const char *p = am_json_find(json, "panel");
    if (p && *p == '{') {
        const char *e = strchr(p, '}');
        if (e) {
            char block[256];
            size_t n = (size_t)(e - p + 1);
            if (n >= sizeof block) n = sizeof block - 1;
            memcpy(block, p, n);
            block[n] = 0;
            am_json_int(block, "x", &t->panel.x);
            am_json_int(block, "y", &t->panel.y);
            am_json_int(block, "w", &t->panel.w);
            am_json_int(block, "h", &t->panel.h);
        }
    }
    t->bg_alpha = am_clampi(t->bg_alpha, 0, 255);
    t->font_scale = am_clampi(t->font_scale, 1, 4);
    t->panel.w = am_clampi(t->panel.w, 320, AM_FRAME_W);
    t->panel.h = am_clampi(t->panel.h, 200, AM_FRAME_H);
    t->panel.x = am_clampi(t->panel.x, 0, AM_FRAME_W - t->panel.w);
    t->panel.y = am_clampi(t->panel.y, 0, AM_FRAME_H - t->panel.h);
    return 0;
}

/* --------------------------------------------------------------- font --- */

typedef struct { char ch; unsigned char rows[7]; } am_glyph_t;

static const am_glyph_t AM_GLYPHS[] = {
    {'A', {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'B', {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
    {'C', {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}},
    {'D', {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
    {'E', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
    {'F', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
    {'G', {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}},
    {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'I', {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
    {'J', {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}},
    {'K', {0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
    {'L', {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
    {'M', {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
    {'N', {0x11,0x19,0x19,0x15,0x13,0x13,0x11}},
    {'O', {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'P', {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
    {'Q', {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}},
    {'R', {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
    {'S', {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}},
    {'T', {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
    {'U', {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'V', {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
    {'W', {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}},
    {'X', {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
    {'Y', {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
    {'Z', {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
    {'a', {0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F}},
    {'b', {0x10,0x10,0x1E,0x11,0x11,0x11,0x1E}},
    {'c', {0x00,0x00,0x0E,0x10,0x10,0x10,0x0E}},
    {'d', {0x01,0x01,0x0F,0x11,0x11,0x11,0x0F}},
    {'e', {0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E}},
    {'f', {0x06,0x08,0x1E,0x08,0x08,0x08,0x08}},
    {'g', {0x00,0x0F,0x11,0x11,0x0F,0x01,0x0E}},
    {'h', {0x10,0x10,0x1E,0x11,0x11,0x11,0x11}},
    {'i', {0x04,0x00,0x0C,0x04,0x04,0x04,0x0E}},
    {'j', {0x02,0x00,0x06,0x02,0x02,0x12,0x0C}},
    {'k', {0x10,0x10,0x12,0x14,0x18,0x14,0x12}},
    {'l', {0x0C,0x04,0x04,0x04,0x04,0x04,0x06}},
    {'m', {0x00,0x00,0x1A,0x15,0x15,0x15,0x11}},
    {'n', {0x00,0x00,0x16,0x19,0x11,0x11,0x11}},
    {'o', {0x00,0x00,0x0E,0x11,0x11,0x11,0x0E}},
    {'p', {0x00,0x1E,0x11,0x11,0x1E,0x10,0x10}},
    {'q', {0x00,0x0F,0x11,0x11,0x0F,0x01,0x01}},
    {'r', {0x00,0x00,0x16,0x19,0x10,0x10,0x10}},
    {'s', {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E}},
    {'t', {0x08,0x08,0x1E,0x08,0x08,0x09,0x06}},
    {'u', {0x00,0x00,0x11,0x11,0x11,0x13,0x0D}},
    {'v', {0x00,0x00,0x11,0x11,0x11,0x0A,0x04}},
    {'w', {0x00,0x00,0x11,0x11,0x15,0x15,0x0A}},
    {'x', {0x00,0x00,0x11,0x0A,0x04,0x0A,0x11}},
    {'y', {0x00,0x11,0x11,0x0F,0x01,0x02,0x0C}},
    {'z', {0x00,0x00,0x1F,0x02,0x04,0x08,0x1F}},
    {'0', {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}},
    {'1', {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
    {'2', {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}},
    {'3', {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}},
    {'4', {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}},
    {'5', {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
    {'6', {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}},
    {'7', {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
    {'8', {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}},
    {'9', {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
    {'-', {0x00,0x00,0x00,0x0E,0x00,0x00,0x00}},
    {'.', {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
    {':', {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}},
    {'=', {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}},
    {'/', {0x01,0x02,0x02,0x04,0x08,0x08,0x10}},
    {'>', {0x08,0x04,0x02,0x01,0x02,0x04,0x08}},
    {'<', {0x02,0x04,0x08,0x10,0x08,0x04,0x02}},
    {'+', {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
    {'*', {0x00,0x0A,0x04,0x1F,0x04,0x0A,0x00}},
    {'(', {0x04,0x08,0x10,0x10,0x10,0x08,0x04}},
    {')', {0x04,0x02,0x01,0x01,0x01,0x02,0x04}},
    {'&', {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}},
    {'%', {0x18,0x19,0x02,0x04,0x08,0x13,0x03}},
    {'_', {0x00,0x00,0x00,0x00,0x00,0x00,0x1F}},
    {'!', {0x04,0x04,0x04,0x04,0x04,0x00,0x04}},
    {'^', {0x04,0x0A,0x11,0x00,0x00,0x00,0x00}},
    {' ', {0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
};

static const unsigned char *am_glyph(char ch)
{
    for (size_t i = 0; i < sizeof AM_GLYPHS / sizeof AM_GLYPHS[0]; i++)
        if (AM_GLYPHS[i].ch == ch) return AM_GLYPHS[i].rows;
    return AM_GLYPHS[sizeof AM_GLYPHS / sizeof AM_GLYPHS[0] - 1].rows;
}

/* ------------------------------------------------------------ drawing --- */

static void am_rect(uint32_t *fb, int stride, int x, int y, int w, int h,
                    uint32_t c)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > AM_FRAME_W ? AM_FRAME_W : x + w;
    int y1 = y + h > AM_FRAME_H ? AM_FRAME_H : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = fb + (long)py * stride;
        for (int px = x0; px < x1; px++) row[px] = c;
    }
}

static void am_blend_rect(uint32_t *fb, int stride, int x, int y, int w,
                          int h, uint32_t c, int a)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > AM_FRAME_W ? AM_FRAME_W : x + w;
    int y1 = y + h > AM_FRAME_H ? AM_FRAME_H : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    uint32_t ua = (uint32_t)am_clampi(a, 0, 255);
    uint32_t ia = 256u - ua;
    uint32_t s_rb = (c & 0x00ff00ffu) * ua;
    uint32_t s_g  = (c & 0x0000ff00u) * ua;
    uint32_t empty_px = (ua << 24) | (c & 0x00ffffffu);
    for (int py = y0; py < y1; py++) {
        uint32_t *row = fb + (long)py * stride;
        for (int px = x0; px < x1; px++) {
            uint32_t d = row[px];
            uint32_t da = d >> 24;
            if (da == 0u) {
                row[px] = empty_px;
            } else {
                uint32_t rb = ((s_rb + (d & 0x00ff00ffu) * ia) >> 8) & 0x00ff00ffu;
                uint32_t g  = ((s_g  + (d & 0x0000ff00u) * ia) >> 8) & 0x0000ff00u;
                uint32_t oa = (da > ua) ? da : ua;
                row[px] = (oa << 24) | rb | g;
            }
        }
    }
}

static void am_frame_rect(uint32_t *fb, int stride, int x, int y, int w,
                          int h, int t, uint32_t c)
{
    am_rect(fb, stride, x, y, w, t, c);
    am_rect(fb, stride, x, y + h - t, w, t, c);
    am_rect(fb, stride, x, y, t, h, c);
    am_rect(fb, stride, x + w - t, y, t, h, c);
}

static uint32_t am_mix_rgb(uint32_t c1, uint32_t c2, int t256)
{
    uint32_t t = (uint32_t)am_clampi(t256, 0, 256);
    uint32_t it = 256u - t;
    uint32_t rb = (((c1 & 0x00ff00ffu) * it + (c2 & 0x00ff00ffu) * t) >> 8) & 0x00ff00ffu;
    uint32_t g  = (((c1 & 0x0000ff00u) * it + (c2 & 0x0000ff00u) * t) >> 8) & 0x0000ff00u;
    return 0xFF000000u | rb | g;
}

static void am_round_blend_rect(uint32_t *fb, int stride, int x, int y, int w,
                                int h, int r, uint32_t c, int a)
{
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r == 0) { am_blend_rect(fb, stride, x, y, w, h, c, a); return; }
    for (int row = 0; row < h; row++) {
        int inset = 0;
        if (row < r) {
            int dy = r - 1 - row, dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        } else if (row >= h - r) {
            int dy = row - (h - r), dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        }
        int rw = w - 2 * inset;
        if (rw > 0) am_blend_rect(fb, stride, x + inset, y + row, rw, 1, c, a);
    }
}

static void am_shadow_rect(uint32_t *fb, int stride, int x, int y, int w, int h, int r)
{
    am_round_blend_rect(fb, stride, x - 6, y - 2, w + 12, h + 10, r + 4, 0xFF000000u, 36);
    am_round_blend_rect(fb, stride, x - 3, y,     w + 6,  h + 6,  r + 2, 0xFF000000u, 54);
}

static void am_round_frame_rect(uint32_t *fb, int stride, int x, int y, int w,
                                int h, int r, int t, uint32_t c)
{
    if (w <= 0 || h <= 0 || t <= 0) return;
    if (r <= 1) { am_frame_rect(fb, stride, x, y, w, h, t, c); return; }
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (int row = 0; row < h; row++) {
        int inset = 0;
        if (row < r) {
            int dy = r - 1 - row, dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        } else if (row >= h - r) {
            int dy = row - (h - r), dx = 0;
            while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
            inset = dx;
        }
        if (row < t || row >= h - t) {
            int rw = w - 2 * inset;
            if (rw > 0) am_rect(fb, stride, x + inset, y + row, rw, 1, c);
        } else {
            int prev_in = inset;
            if (row < r) {
                int dy = r - row, dx = 0;
                while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
                if (dx > prev_in) prev_in = dx;
            } else if (row >= h - r) {
                int dy = row - (h - r) + 1, dx = 0;
                while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) dx++;
                if (dx > prev_in) prev_in = dx;
            }
            int span = (prev_in - inset) + t;
            if (span < t) span = t;
            am_rect(fb, stride, x + inset, y + row, span, 1, c);
            am_rect(fb, stride, x + w - inset - span, y + row, span, 1, c);
        }
    }
}

static uint32_t am_rssi_color(int db, const am_theme_t *t)
{
    if (db >= -58) return t->accent;
    if (db >= -74) return t->data;
    if (db >= -84) return 0xFFFFB830u;
    return 0xFFFF5A5Au;
}

static int am_text_w(const char *s, int scale)
{
    return (int)strlen(s) * 6 * scale;
}

static void am_text(uint32_t *fb, int stride, int x, int y, const char *s,
                    int scale, uint32_t c)
{
    for (int k = 0; s[k]; k++) {
        const unsigned char *g = am_glyph(s[k]);
        int ox = x + k * 6 * scale;
        for (int r = 0; r < 7; r++) {
            unsigned char row = g[r];
            for (int col = 0; col < 5; col++)
                if (row & (1u << (4 - col)))
                    am_rect(fb, stride, ox + col * scale, y + r * scale,
                            scale, scale, c);
        }
    }
}

static void am_text_clipped(uint32_t *fb, int stride, int x, int y,
                            const char *s, int scale, uint32_t c, int max_w)
{
    int max_chars = max_w / (6 * scale);
    if (max_chars <= 0) return;
    char buf[96];
    size_t len = strlen(s);
    if ((int)len <= max_chars) {
        am_text(fb, stride, x, y, s, scale, c);
        return;
    }
    if (max_chars >= (int)sizeof buf) max_chars = (int)sizeof buf - 1;
    memcpy(buf, s, (size_t)max_chars);
    buf[max_chars] = 0;
    am_text(fb, stride, x, y, buf, scale, c);
}

static int am_draw_pill(uint32_t *fb, int stride, int x, int y, int h,
                        const char *label, int scale, uint32_t bg_col,
                        int bg_alpha, uint32_t rim_col, uint32_t txt_col)
{
    int tw = am_text_w(label, scale);
    int pad = (scale >= 2) ? 14 : 10;
    int pw = tw + pad * 2;
    int r = h / 3;
    if (r > 7) r = 7;
    am_round_blend_rect(fb, stride, x, y, pw, h, r, bg_col, bg_alpha);
    if (rim_col) am_round_frame_rect(fb, stride, x, y, pw, h, r, 1, rim_col);
    am_text(fb, stride, x + pad, y + (h - 7 * scale) / 2, label, scale, txt_col);
    return pw;
}

static void am_draw_slider(uint32_t *fb, int stride, int x, int y, int w, int h,
                           int val, int max_val, uint32_t fill_col, uint32_t track_col)
{
    am_round_blend_rect(fb, stride, x, y, w, h, h / 2, track_col, 160);
    if (max_val > 0 && val > 0) {
        int fw = (w * am_clampi(val, 0, max_val)) / max_val;
        if (fw < h) fw = h;
        if (fw > w) fw = w;
        am_round_blend_rect(fb, stride, x, y, fw, h, h / 2, fill_col, 235);
    }
}

static void am_draw_bars(uint32_t *fb, int stride, int x, int y, int db,
                         uint32_t c, uint32_t dim)
{
    int level = am_clampi((db + 92) * 5 / 45, 0, 5);
    for (int i = 0; i < 5; i++) {
        int h = 6 + i * 4;
        am_round_blend_rect(fb, stride, x + i * 10, y + 24 - h, 7, h, 2,
                            i < level ? c : dim, i < level ? 245 : 130);
    }
}

/* ------------------------------------------------------------ images ---- */

typedef struct { int w, h; uint32_t *px; } am_image_t;

int am_ppm_load(const char *path, am_image_t *img)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char magic[3] = {0};
    int w = 0, h = 0, maxv = 0;
    if (fscanf(f, "%2s", magic) != 1 || strcmp(magic, "P6") != 0) {
        fclose(f); return -1;
    }
    if (fscanf(f, "%d %d %d", &w, &h, &maxv) != 3 || maxv != 255 ||
        w <= 0 || h <= 0) {
        fclose(f); return -1;
    }
    if (fgetc(f) == EOF) { fclose(f); return -1; }
    size_t n = (size_t)w * (size_t)h;
    unsigned char *rgb = malloc(n * 3);
    uint32_t *px = malloc(n * sizeof(uint32_t));
    if (!rgb || !px) { free(rgb); free(px); fclose(f); return -1; }
    if (fread(rgb, 1, n * 3, f) != n * 3) {
        free(rgb); free(px); fclose(f); return -1;
    }
    fclose(f);
    for (size_t i = 0; i < n; i++)
        px[i] = 0xFF000000u | ((uint32_t)rgb[i*3] << 16) |
                ((uint32_t)rgb[i*3+1] << 8) | rgb[i*3+2];
    free(rgb);
    img->w = w; img->h = h; img->px = px;
    return 0;
}

void am_image_free(am_image_t *img)
{
    free(img->px);
    img->px = NULL;
    img->w = img->h = 0;
}

/* ------------------------------------------------------------ settings -- */

void am_settings_defaults(am_settings_t *s)
{
    memset(s, 0, sizeof *s);
    s->mode = 0;
    s->band = 4;               /* R (Raceband) */
    s->channel = 0;
    s->freq_mhz = AM_BAND_FREQ[4][0];
    s->fine_tune = 99;         /* AUTO */
    s->standard = 0;           /* AUTO */
    s->video_mode = 0;         /* QUALITY */
    s->deinterlace = 0;        /* BOB (FAST) */
    s->scan_bands = 1;         /* COMMON 48 */
    s->aspect = 0;             /* 4:3 */
    s->oled_hz_mode = 1;       /* 100HZ LOW-LAT (default on G3; hidden on N3). GENLOCK switches the panel's
                                * timing every few seconds; with the analog picture that showed as bars */
    s->antenna = 0;            /* AUTO 4CH */
    s->gain = 0;               /* AUTO */
    s->startup = 0;            /* ALWAYS DIGITAL */
    s->menu_side = 0;          /* LEFT */
    s->theme_idx = 0;
    snprintf(s->theme, sizeof s->theme, "%s", AM_DEFAULT_THEME);
    s->brightness = 0;
    snprintf(s->home_bg, sizeof s->home_bg, "%s", AM_DEFAULT_BG);
    snprintf(s->idle_bg, sizeof s->idle_bg, "stock");
    s->bg_rev = 1;

    /* QoL defaults: 15 s O4 camera-cal auto-hide enabled out of the box! */
    s->night_stock_ui  = 0;
    s->dji_menu_beeps  = 1;
    s->dji_warnings    = 1;
    s->odji_menu_beeps = 0;
    s->sound_vol       = 100;
    s->sound_pack      = 0;
    s->hide_cam_cal    = 1; /* AUTO (15S) default */

    s->banner = 1;
    s->ant_hud = 1; /* 4:3 side antenna visual: LEFT default */
    s->signal_readout = 2;
    s->without_signal = 0;
    s->dvr_source = 0;
    s->dvr_log = 1;
    s->dvr_quality = 6;
    s->contrast = 100;
    s->saturation = 100;
}

static const char *am_find_key(const char *text, const char *key)
{
    size_t klen = strlen(key);
    const char *p = text;
    while (*p) {
        const char *ls = p;
        while (*ls == ' ' || *ls == '\t') ls++;
        if (!strncmp(ls, key, klen) && ls[klen] == '=')
            return ls + klen + 1;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return NULL;
}

static int am_get_int(const char *text, const char *key, int *out)
{
    const char *p = am_find_key(text, key);
    if (!p) return -1;
    *out = atoi(p);
    return 0;
}

static int am_get_str(const char *text, const char *key, char *out, size_t n)
{
    const char *p = am_find_key(text, key);
    if (!p) return -1;
    size_t i = 0;
    while (*p && *p != '\n' && *p != '\r' && i + 1 < n) out[i++] = *p++;
    out[i] = 0;
    return 0;
}

void am_settings_parse(const char *text, am_settings_t *s)
{
    am_settings_defaults(s);
    if (!text) return;
    char v[64];
    am_get_int(text, "mode", &s->mode);
    if (am_get_str(text, "band", v, sizeof v) == 0) {
        for (int i = 0; i < 11; i++)
            if (!strcmp(v, AM_BANDS[i])) { s->band = i; break; }
    }
    am_get_int(text, "channel", &s->channel);
    am_get_int(text, "freq_mhz", &s->freq_mhz);
    if (am_get_str(text, "fine_tune", v, sizeof v) == 0)
        s->fine_tune = !strcmp(v, "auto") ? 99 : atoi(v);
    if (am_get_str(text, "standard", v, sizeof v) == 0) {
        if (!strcmp(v, "ntsc")) s->standard = 1;
        else if (!strcmp(v, "pal")) s->standard = 2;
        else if (!strcmp(v, "auto")) s->standard = 0;
        else s->standard = atoi(v);
    }
    if (am_get_str(text, "video_mode", v, sizeof v) == 0) {
        if (!strcmp(v, "fast") || !strcmp(v, "bw")) s->video_mode = 1;
        else if (!strcmp(v, "raw")) s->video_mode = 2;
        else if (!strcmp(v, "quality")) s->video_mode = 0;
        else s->video_mode = atoi(v);
    }
    if (am_get_str(text, "deinterlace", v, sizeof v) == 0) {
        if (!strcmp(v, "bob")) s->deinterlace = 0;
        else if (!strcmp(v, "ela")) s->deinterlace = 1;
        else if (!strcmp(v, "weave")) s->deinterlace = 2;
        else if (!strcmp(v, "adaptive") || !strcmp(v, "auto") || !strcmp(v, "yadif")) s->deinterlace = 3;
        else s->deinterlace = atoi(v);
    }
    am_get_int(text, "scan_bands", &s->scan_bands);
    am_get_int(text, "aspect", &s->aspect);
    am_get_int(text, "oled_hz_mode", &s->oled_hz_mode);
    am_get_int(text, "antenna", &s->antenna);
    am_get_int(text, "gain", &s->gain);
    am_get_int(text, "startup", &s->startup);
    am_get_int(text, "menu_side", &s->menu_side);
    am_get_int(text, "theme_idx", &s->theme_idx);
    am_get_str(text, "theme", s->theme, sizeof s->theme);
    am_get_int(text, "night_stock_ui", &s->night_stock_ui);
    am_get_int(text, "brightness", &s->brightness);
    am_get_str(text, "home_bg", s->home_bg, sizeof s->home_bg);
    am_get_str(text, "idle_bg", s->idle_bg, sizeof s->idle_bg);
    s->bg_rev = 0;
    am_get_int(text, "bg_rev", &s->bg_rev);
    am_get_int(text, "dji_menu_beeps", &s->dji_menu_beeps);
    am_get_int(text, "dji_warnings", &s->dji_warnings);
    am_get_int(text, "odji_menu_beeps", &s->odji_menu_beeps);
    am_get_int(text, "sound_vol", &s->sound_vol);
    am_get_int(text, "sound_pack", &s->sound_pack);
    am_get_int(text, "hide_cam_cal", &s->hide_cam_cal);

    /* Legacy compatibility + Analog HUD */
    am_get_int(text, "banner", &s->banner);
    am_get_int(text, "ant_hud", &s->ant_hud);
    s->banner  = s->banner ? 1 : 0;
    s->ant_hud = am_clampi(s->ant_hud, 0, 2);
    am_get_int(text, "signal_readout", &s->signal_readout);
    am_get_int(text, "without_signal", &s->without_signal);
    am_get_int(text, "dvr_source", &s->dvr_source);
    am_get_int(text, "dvr_log", &s->dvr_log);
    am_get_int(text, "dvr_quality", &s->dvr_quality);
    am_get_int(text, "debug", &s->debug);
    am_get_int(text, "contrast", &s->contrast);
    am_get_int(text, "saturation", &s->saturation);
    am_get_int(text, "mirror", &s->mirror);
    am_get_int(text, "flip", &s->flip);
    am_get_int(text, "preset_slot", &s->preset_slot);

    s->mode = am_clampi(s->mode, 0, 1);
    s->band = am_clampi(s->band, 0, 10);
    s->channel = am_clampi(s->channel, 0, 7);
    s->freq_mhz = am_clampi(s->freq_mhz, 4900, 6000);
    s->fine_tune = (s->fine_tune == 99) ? 99 : am_clampi(s->fine_tune, -3, 3);
    s->standard = am_clampi(s->standard, 0, 2);
    s->video_mode = am_clampi(s->video_mode, 0, 2);
    s->deinterlace = am_clampi(s->deinterlace, 0, 3);
    s->scan_bands = am_clampi(s->scan_bands, 0, 1);
    s->aspect = am_clampi(s->aspect, 0, 2);
    s->oled_hz_mode = am_clampi(s->oled_hz_mode, 0, 2);
    s->antenna = am_clampi(s->antenna, 0, 8);
    if (s->antenna > 5) s->antenna = 5; /* migrate legacy dual 6/7/8 -> clean 0x0c DUAL MRC (2+3) */
    s->gain = am_clampi(s->gain, 0, 10);
    s->startup = am_clampi(s->startup, 0, 1);
    s->menu_side = am_clampi(s->menu_side, 0, 1);
    s->theme_idx = am_clampi(s->theme_idx, 0, 15);
    s->night_stock_ui = am_clampi(s->night_stock_ui, 0, 1);
    s->brightness = am_clampi(s->brightness, -40, 20);
    s->dji_menu_beeps = am_clampi(s->dji_menu_beeps, 0, 1);
    s->dji_warnings = am_clampi(s->dji_warnings, 0, 1);
    s->odji_menu_beeps = am_clampi(s->odji_menu_beeps, 0, 1);
    s->sound_vol = (am_clampi(s->sound_vol, 0, 100) / 10) * 10;
    s->sound_pack = am_clampi(s->sound_pack, 0, 5);
    s->hide_cam_cal = am_clampi(s->hide_cam_cal, 0, 2);
    if (s->bg_rev < 1 && (!s->home_bg[0] || !strcmp(s->home_bg, "stock")))
        snprintf(s->home_bg, sizeof s->home_bg, "%s", AM_DEFAULT_BG);
    s->bg_rev = 1;
    if (!s->home_bg[0]) snprintf(s->home_bg, sizeof s->home_bg, "%s", AM_DEFAULT_BG);
    if (!s->idle_bg[0]) snprintf(s->idle_bg, sizeof s->idle_bg, "stock");
    s->dvr_quality = s->dvr_quality >= 7 ? 8 : (s->dvr_quality >= 5 ? 6 : 4);
}

int am_settings_format(char *out, size_t n, const am_settings_t *s)
{
    char fine[16];
    if (s->fine_tune == 99) snprintf(fine, sizeof fine, "auto");
    else snprintf(fine, sizeof fine, "%d", s->fine_tune);
    return snprintf(out, n,
        "mode=%d\nband=%s\nchannel=%d\nfreq_mhz=%d\nfine_tune=%s\n"
        "standard=%d\nvideo_mode=%d\ndeinterlace=%d\nscan_bands=%d\naspect=%d\noled_hz_mode=%d\nantenna=%d\n"
        "gain=%d\nstartup=%d\nmenu_side=%d\ntheme=%s\ntheme_idx=%d\n"
        "night_stock_ui=%d\nbrightness=%d\nhome_bg=%s\nidle_bg=%s\nbg_rev=%d\n"
        "dji_menu_beeps=%d\ndji_warnings=%d\nodji_menu_beeps=%d\n"
        "sound_vol=%d\nsound_pack=%d\nhide_cam_cal=%d\n"
        "banner=%d\nant_hud=%d\nsignal_readout=%d\nwithout_signal=%d\ndvr_source=%d\n"
        "dvr_log=%d\ndvr_quality=%d\ndebug=%d\ncontrast=%d\nsaturation=%d\n"
        "mirror=%d\nflip=%d\npreset_slot=%d\n",
        s->mode, AM_BANDS[s->band], s->channel, s->freq_mhz, fine,
        s->standard, s->video_mode, s->deinterlace, s->scan_bands, s->aspect, s->oled_hz_mode, s->antenna,
        s->gain, s->startup, s->menu_side, s->theme, s->theme_idx,
        s->night_stock_ui, s->brightness, s->home_bg, s->idle_bg, s->bg_rev,
        s->dji_menu_beeps, s->dji_warnings, s->odji_menu_beeps,
        s->sound_vol, s->sound_pack, s->hide_cam_cal,
        s->banner, s->ant_hud, s->signal_readout, s->without_signal, s->dvr_source,
        s->dvr_log, s->dvr_quality, s->debug, s->contrast, s->saturation,
        s->mirror, s->flip, s->preset_slot);
}

void am_status_defaults(am_status_t *st)
{
    memset(st, 0, sizeof *st);
    st->signal_db = -90;
    snprintf(st->die, sizeof st->die, "-");
    snprintf(st->air_model, sizeof st->air_model, "-");
    snprintf(st->air_sw, sizeof st->air_sw, "-");
    snprintf(st->air_hw, sizeof st->air_hw, "-");
    snprintf(st->scan_mask, sizeof st->scan_mask, "0");
}

void am_status_parse(const char *text, am_status_t *st)
{
    am_status_t n = *st;
    int any = 0;
    if (am_get_int(text, "link", &n.link) == 0) any = 1;
    if (am_get_int(text, "armed", &n.armed) == 0) any = 1;
    if (am_get_int(text, "signal_db", &n.signal_db) == 0) any = 1;
    if (am_get_int(text, "temp_c", &n.temp_c) == 0) any = 1;
    if (am_get_int(text, "frames", &n.frames) == 0) any = 1;
    if (am_get_int(text, "uptime_s", &n.uptime_s) == 0) any = 1;
    if (am_get_int(text, "recording", &n.recording) == 0) any = 1;
    if (am_get_str(text, "die", n.die, sizeof n.die) == 0) any = 1;
    if (am_get_str(text, "air_model", n.air_model, sizeof n.air_model) == 0) any = 1;
    if (am_get_str(text, "air_sw", n.air_sw, sizeof n.air_sw) == 0) any = 1;
    if (am_get_str(text, "air_hw", n.air_hw, sizeof n.air_hw) == 0) any = 1;
    if (am_get_str(text, "scan_mask", n.scan_mask, sizeof n.scan_mask) == 0) any = 1;
    if (!any) return;
    n.signal_db = am_clampi(n.signal_db, -120, 0);
    *st = n;
}

static int am_scan_found(const am_status_t *st, int band, int ch)
{
    int idx = band * 8 + ch;
    int byte = idx / 8, bit = idx % 8;
    const char *p = st->scan_mask;
    if ((int)strlen(p) < 2 * (byte + 1)) return 0;
    char b[3] = { p[byte * 2], p[byte * 2 + 1], 0 };
    unsigned v = (unsigned)strtoul(b, NULL, 16);
    return (int)((v >> bit) & 1u);
}

/* ----------------------------------------------------- cascade catalog -- */

enum {
    /* Analog FPV */
    R_MODE = 0, R_DVR_REC, R_PLAY_CLIP, R_PLAY_STOP, R_BAND, R_CHANNEL, R_VIDEO_MODE, R_DEINTERLACE, R_ASPECT, R_OLED_HZ,
    R_ANTENNA, R_TOP_BAR, R_ANT_HUD, R_GAIN, R_STANDARD, R_FINE, R_SEARCH, R_CH_GRID,
    /* Audio & Beeps */
    R_DJI_BEEPS, R_DJI_WARNS, R_ODJI_BEEPS, R_VOL_SLIDER, R_SOUND_PACK, R_SILENT_PRESET,
    /* Display & UI */
    R_THEME, R_NIGHT_STOCK, R_MENU_SIDE, R_HOME_BG, R_IDLE_BG, R_BRIGHT,
    /* Warnings & QoL */
    R_HIDE_CAL, R_CAL_CRIT_INFO, R_CAL_STAT_INFO, R_STARTUP,
    /* System & Logs */
    R_CLEAN_LOGS, R_RESCAN_LOGS, R_STATS, R_DIAG, R_SD_SAFE_INFO, R_ABOUT
};

/* Row kinds:
 *   AM_RK_TOGGLE: 1-click OK flips boolean pill
 *   AM_RK_CHOICE: OK opens Column 3 radio picker
 *   AM_RK_ACTION: OK runs action immediately
 *   AM_RK_INFO:   read-only informational row
 *   AM_RK_SLIDER: LEFT/RIGHT steps inline with live preview; OK opens picker
 */
enum {
    AM_RK_TOGGLE = 0,
    AM_RK_CHOICE = 1,
    AM_RK_ACTION = 2,
    AM_RK_INFO   = 3,
    AM_RK_SLIDER = 4
};

static const char *const AM_SOUND_PACK_NAMES[6] = {
    "STOCK DJI", "CRISP TICK", "SOFT CHIME", "RETRO BLIP", "STEALTH PIP", "DJI CHIRP"
};

static const char *const AM_CAL_MODE_NAMES[3] = {
    "SHOW (STOCK)", "AUTO (15S)", "ALWAYS HIDE"
};

static const char *const AM_CAT_NAMES[AM_CAT_COUNT] = {
    "ANALOG FPV", "AUDIO & BEEPS", "DISPLAY & UI", "WARNINGS & QOL", "SYSTEM & LOGS"
};

static const int AM_CAT_ANALOG_G3[20] = {
    R_MODE, R_DVR_REC, R_PLAY_CLIP, R_PLAY_STOP, R_BAND, R_CHANNEL, R_VIDEO_MODE, R_DEINTERLACE,
    R_ASPECT, R_OLED_HZ, R_ANTENNA, R_TOP_BAR, R_ANT_HUD, R_GAIN, R_STANDARD, R_FINE, R_SEARCH,
    R_CH_GRID, -1
};

static const int AM_CAT_ROWS[AM_CAT_COUNT][20] = {
    { R_MODE, R_DVR_REC, R_PLAY_CLIP, R_PLAY_STOP, R_BAND, R_CHANNEL, R_VIDEO_MODE, R_DEINTERLACE,
      R_ASPECT, R_ANTENNA, R_TOP_BAR, R_ANT_HUD, R_GAIN, R_STANDARD, R_FINE, R_SEARCH, R_CH_GRID, -1 },
    { R_DJI_BEEPS, R_DJI_WARNS, R_ODJI_BEEPS, R_VOL_SLIDER, R_SOUND_PACK, R_SILENT_PRESET, -1 },
    { R_THEME, R_NIGHT_STOCK, R_MENU_SIDE, R_HOME_BG, R_IDLE_BG, R_BRIGHT, -1 },
    { R_HIDE_CAL, R_CAL_CRIT_INFO, R_CAL_STAT_INFO, R_STARTUP, -1 },
    { R_CLEAN_LOGS, R_RESCAN_LOGS, R_STATS, R_DIAG, R_SD_SAFE_INFO, R_ABOUT, -1 }
};

static const int *am_cat_rows(int cat, int *count)
{
    cat = am_clampi(cat, 0, AM_CAT_COUNT - 1);
    const int *rows = (cat == AM_CAT_ANALOG && g_has_oled_100hz)
                          ? AM_CAT_ANALOG_G3 : AM_CAT_ROWS[cat];
    int n = 0;
    while (rows[n] >= 0) n++;
    if (count) *count = n;
    return rows;
}

typedef struct {
    const char *label;
    int kind;
    int warn_accent;
} am_row_meta_t;

static am_row_meta_t am_row_meta(int id, const am_settings_t *s, const am_status_t *st)
{
    switch (id) {
    case R_MODE:          return (am_row_meta_t){ s->mode ? "EXIT TO DJI O4" : "START ANALOG FPV", AM_RK_ACTION, s->mode ? 1 : 0 };
    case R_DVR_REC:       return (am_row_meta_t){ "ANALOG DVR", AM_RK_ACTION, (st && st->recording) ? 1 : 0 };
    case R_PLAY_CLIP:     return (am_row_meta_t){ "PLAY RECORDING", AM_RK_ACTION, 0 };
    case R_PLAY_STOP:     return (am_row_meta_t){ "STOP PLAYBACK", AM_RK_ACTION, 0 };
    case R_BAND:          return (am_row_meta_t){ "BAND", AM_RK_CHOICE, 0 };
    case R_CHANNEL:       return (am_row_meta_t){ "CHANNEL", AM_RK_CHOICE, 0 };
    case R_VIDEO_MODE:    return (am_row_meta_t){ "VIDEO MODE", AM_RK_CHOICE, 0 };
    case R_DEINTERLACE:   return (am_row_meta_t){ "DEINTERLACE", AM_RK_CHOICE, 0 };
    case R_ASPECT:        return (am_row_meta_t){ "ASPECT RATIO", AM_RK_CHOICE, 0 };
    case R_OLED_HZ:       return (am_row_meta_t){ "OLED REFRESH", AM_RK_CHOICE, 0 };
    case R_ANTENNA:       return (am_row_meta_t){ "ANTENNA", AM_RK_CHOICE, 0 };
    case R_TOP_BAR:       return (am_row_meta_t){ "TOP INFO BAR", AM_RK_TOGGLE, 0 };
    case R_ANT_HUD:       return (am_row_meta_t){ "4:3 ANTENNA HUD", AM_RK_CHOICE, 0 };
    case R_GAIN:          return (am_row_meta_t){ "RX GAIN", AM_RK_CHOICE, 0 };
    case R_STANDARD:      return (am_row_meta_t){ "TV STANDARD", AM_RK_CHOICE, 0 };
    case R_FINE:          return (am_row_meta_t){ "FINE TUNE", AM_RK_CHOICE, 0 };
    case R_SEARCH:        return (am_row_meta_t){ "AUTO SEARCH 5.8G", AM_RK_ACTION, 0 };
    case R_CH_GRID:       return (am_row_meta_t){ "CHANNEL GRID", AM_RK_ACTION, 0 };

    case R_DJI_BEEPS:     return (am_row_meta_t){ "DJI MENU BEEPS", AM_RK_TOGGLE, 0 };
    case R_DJI_WARNS:     return (am_row_meta_t){ "DJI WARNING TONES", AM_RK_TOGGLE, 0 };
    case R_ODJI_BEEPS:    return (am_row_meta_t){ "djAI MENU BEEPS", AM_RK_TOGGLE, 0 };
    case R_VOL_SLIDER:    return (am_row_meta_t){ "BUZZER VOLUME", AM_RK_SLIDER, 0 };
    case R_SOUND_PACK:    return (am_row_meta_t){ "MENU SOUND PACK", AM_RK_CHOICE, 0 };
    case R_SILENT_PRESET: return (am_row_meta_t){ "SILENT FLIGHT PRESET", AM_RK_ACTION, 0 };

    case R_THEME:         return (am_row_meta_t){ "UI THEME", AM_RK_CHOICE, 0 };
    case R_NIGHT_STOCK:   return (am_row_meta_t){ "STOCK UI NIGHT TINT", AM_RK_TOGGLE, 0 };
    case R_MENU_SIDE:     return (am_row_meta_t){ "MENU SIDE", AM_RK_TOGGLE, 0 };
    case R_HOME_BG:       return (am_row_meta_t){ "HOME WALLPAPER", AM_RK_CHOICE, 0 };
    case R_IDLE_BG:       return (am_row_meta_t){ "IDLE SCREENSAVER", AM_RK_CHOICE, 0 };
    case R_BRIGHT:        return (am_row_meta_t){ "GLASS OPACITY", AM_RK_CHOICE, 0 };

    case R_HIDE_CAL:      return (am_row_meta_t){ "O4 CAM CAL BANNER", AM_RK_CHOICE, 0 };
    case R_CAL_CRIT_INFO: return (am_row_meta_t){ "CRITICAL WARNINGS", AM_RK_INFO, 0 };
    case R_CAL_STAT_INFO: return (am_row_meta_t){ "STATUS PAGE NOTICE", AM_RK_INFO, 0 };
    case R_STARTUP:       return (am_row_meta_t){ "STARTUP MODE", AM_RK_TOGGLE, 0 };

    case R_CLEAN_LOGS:    return (am_row_meta_t){ "CLEAN INTERNAL LOGS", AM_RK_ACTION, 0 };
    case R_RESCAN_LOGS:   return (am_row_meta_t){ "RESCAN LOG SIZE", AM_RK_ACTION, 0 };
    case R_STATS:         return (am_row_meta_t){ "LIVE STATS", AM_RK_ACTION, 0 };
    case R_DIAG:          return (am_row_meta_t){ "DIAGNOSTIC CAPTURE", AM_RK_ACTION, 0 };
    case R_SD_SAFE_INFO:  return (am_row_meta_t){ "SD CARD FOOTAGE", AM_RK_INFO, 0 };
    case R_ABOUT:         return (am_row_meta_t){ "VERSION", AM_RK_INFO, 0 };
    }
    return (am_row_meta_t){ "?", AM_RK_INFO, 0 };
}

static void am_fmt_bytes(uint64_t bytes, char *out, size_t n)
{
    if (bytes == 0ULL) snprintf(out, n, "CLEAN");
    else if (bytes < 1024ULL * 1024ULL)
        snprintf(out, n, "%lu KB", (unsigned long)((bytes + 512ULL) / 1024ULL));
    else
        snprintf(out, n, "%lu MB", (unsigned long)((bytes + 524288ULL) / (1024ULL * 1024ULL)));
}

static void am_cat_badge(int cat, const am_settings_t *s, const am_status_t *st,
                         char *buf, size_t n)
{
    switch (cat) {
    case AM_CAT_ANALOG:
        if (s->mode)
            snprintf(buf, n, "%s%d  %dM", AM_BANDS[s->band], s->channel + 1, s->freq_mhz);
        else
            snprintf(buf, n, "DIGITAL O4");
        break;
    case AM_CAT_AUDIO:
        if (s->sound_vol <= 0 || (!s->dji_menu_beeps && !s->dji_warnings && !s->odji_menu_beeps))
            snprintf(buf, n, "ALL MUTE");
        else if (!s->dji_menu_beeps)
            snprintf(buf, n, "UI MUTE  %d%%", s->sound_vol);
        else
            snprintf(buf, n, "VOL %d%%", s->sound_vol);
        break;
    case AM_CAT_DISPLAY:
        if (s->night_stock_ui) snprintf(buf, n, "NIGHT TINT");
        else snprintf(buf, n, "%s", s->theme[0] ? s->theme : AM_DEFAULT_THEME);
        break;
    case AM_CAT_WARNINGS:
        if (s->hide_cam_cal == 2)      snprintf(buf, n, "CAL HIDE");
        else if (s->hide_cam_cal == 1) snprintf(buf, n, "AUTO 15S");
        else                           snprintf(buf, n, "STOCK");
        break;
    case AM_CAT_SYSTEM:
        if (st->log_scanned) am_fmt_bytes(st->log_bytes, buf, n);
        else snprintf(buf, n, "v" AM_VERSION);
        break;
    default:
        snprintf(buf, n, "-");
        break;
    }
}

static int am_row_toggle_state(int id, const am_settings_t *s)
{
    switch (id) {
    case R_TOP_BAR:     return s->banner;
    case R_DJI_BEEPS:   return s->dji_menu_beeps;
    case R_DJI_WARNS:   return s->dji_warnings;
    case R_ODJI_BEEPS:  return s->odji_menu_beeps;
    case R_NIGHT_STOCK: return s->night_stock_ui;
    case R_MENU_SIDE:   return s->menu_side;
    case R_STARTUP:     return s->startup;
    default:            return 0;
    }
}

static void am_row_value(int id, const am_settings_t *s, const am_status_t *st,
                         const am_ui_t *ui, char *buf, size_t n)
{
    static const char *const vmode[3] = { "QUALITY CLR", "FAST B/W", "RAW CLR" };
    static const char *const deint[4] = { "BOB (FAST)", "ELA (SHARP)", "WEAVE", "ADAPTIVE" };
    static const char *const asp[3]   = { "4:3", "16:9", "ZOOM" };
    static const char *const ohz[3]   = { "60HZ ECO", "100HZ LOW-LAT", "100HZ GENLOCK" };
    static const char *const ant[6]   = {
        "AUTO 4CH", "ANT2", "ANT3", "RX0", "RX1", "DIVERSITY"
    };
    static const char *const stdn[3]  = { "AUTO", "NTSC", "PAL" };

    switch (id) {
    case R_MODE:          snprintf(buf, n, "%s", s->mode ? "REVERT" : "LAUNCH"); return;
    case R_DVR_REC:       snprintf(buf, n, "%s", (st && st->recording) ? "STOP REC" : "RECORD"); return;
    case R_PLAY_CLIP:     snprintf(buf, n, "BROWSE SD"); return;
    case R_PLAY_STOP:     snprintf(buf, n, "TO LIVE"); return;
    case R_BAND:          snprintf(buf, n, "%s (%s)", AM_BANDS[s->band], AM_BAND_FULL[s->band]); return;
    case R_CHANNEL:       snprintf(buf, n, "CH %d (%dM)", s->channel + 1, s->freq_mhz); return;
    case R_VIDEO_MODE:    snprintf(buf, n, "%s", vmode[am_clampi(s->video_mode, 0, 2)]); return;
    case R_DEINTERLACE:   snprintf(buf, n, "%s", deint[am_clampi(s->deinterlace, 0, 3)]); return;
    case R_ASPECT:        snprintf(buf, n, "%s", asp[am_clampi(s->aspect, 0, 2)]); return;
    case R_OLED_HZ:       snprintf(buf, n, "%s", ohz[am_clampi(s->oled_hz_mode, 0, 2)]); return;
    case R_ANTENNA:
        if (s->antenna == 0 && !g_has_oled_100hz) snprintf(buf, n, "AUTO 2CH");
        else snprintf(buf, n, "%s", ant[am_clampi(s->antenna, 0, 5)]);
        return;
    case R_TOP_BAR:
        snprintf(buf, n, "%s", s->banner ? "SHOW" : "HIDE");
        return;
    case R_ANT_HUD: {
        static const char *const ah[3] = { "OFF", "LEFT", "RIGHT" };
        snprintf(buf, n, "%s", ah[am_clampi(s->ant_hud, 0, 2)]);
        return;
    }
    case R_GAIN:
        if (s->gain == 0) snprintf(buf, n, "AUTO");
        else              snprintf(buf, n, "%d / 10", s->gain);
        return;
    case R_STANDARD:      snprintf(buf, n, "%s", stdn[am_clampi(s->standard, 0, 2)]); return;
    case R_FINE:
        if (s->fine_tune == 99) snprintf(buf, n, "AUTO");
        else                    snprintf(buf, n, "%+d MHZ", s->fine_tune);
        return;
    case R_SEARCH:        snprintf(buf, n, "%s", (ui && ui->scan_running) ? "SCANNING..." : "RUN"); return;
    case R_CH_GRID:       snprintf(buf, n, "11X8 MATRIX"); return;

    case R_DJI_BEEPS:     snprintf(buf, n, "%s", s->dji_menu_beeps ? "ON" : "MUTE"); return;
    case R_DJI_WARNS:     snprintf(buf, n, "%s", s->dji_warnings ? "ON" : "MUTE"); return;
    case R_ODJI_BEEPS:    snprintf(buf, n, "%s", s->odji_menu_beeps ? "ON" : "MUTE"); return;
    case R_VOL_SLIDER:
        if (s->sound_vol <= 0) snprintf(buf, n, "MUTE");
        else                   snprintf(buf, n, "%d%%", s->sound_vol);
        return;
    case R_SOUND_PACK:    snprintf(buf, n, "%s", AM_SOUND_PACK_NAMES[am_clampi(s->sound_pack, 0, 5)]); return;
    case R_SILENT_PRESET: snprintf(buf, n, "APPLY"); return;

    case R_THEME:         snprintf(buf, n, "%s", s->theme[0] ? s->theme : AM_DEFAULT_THEME); return;
    case R_NIGHT_STOCK:   snprintf(buf, n, "%s", s->night_stock_ui ? "GREEN" : "STOCK"); return;
    case R_MENU_SIDE:     snprintf(buf, n, "%s", s->menu_side ? "RIGHT" : "LEFT"); return;
    case R_HOME_BG:       snprintf(buf, n, "%s", !strcmp(s->home_bg, "stock") ? "STOCK DJI" : s->home_bg); return;
    case R_IDLE_BG:       snprintf(buf, n, "%s", !strcmp(s->idle_bg, "stock") ? "STOCK DJI" : s->idle_bg); return;
    case R_BRIGHT:        snprintf(buf, n, "%+d", s->brightness); return;

    case R_HIDE_CAL:      snprintf(buf, n, "%s", AM_CAL_MODE_NAMES[am_clampi(s->hide_cam_cal, 0, 2)]); return;
    case R_CAL_CRIT_INFO: snprintf(buf, n, "ALWAYS ON"); return;
    case R_CAL_STAT_INFO: snprintf(buf, n, "PRESERVED"); return;
    case R_STARTUP:       snprintf(buf, n, "%s", s->startup ? "REMEMBER" : "DIGITAL"); return;

    case R_CLEAN_LOGS:
        if (!st->log_scanned) snprintf(buf, n, "CLEAN NOW");
        else if (st->log_bytes == 0ULL) snprintf(buf, n, "0 MB (CLEAN)");
        else {
            char sz[24];
            am_fmt_bytes(st->log_bytes, sz, sizeof sz);
            snprintf(buf, n, "FREE %s", sz);
        }
        return;
    case R_RESCAN_LOGS:   snprintf(buf, n, "SCAN"); return;
    case R_STATS:         snprintf(buf, n, "SHOW"); return;
    case R_DIAG:          snprintf(buf, n, "CAPTURE"); return;
    case R_SD_SAFE_INFO:  snprintf(buf, n, "NEVER TOUCHED"); return;
    case R_ABOUT:         snprintf(buf, n, "djAI v" AM_VERSION); return;
    }
    snprintf(buf, n, "-");
}

/* ---- Column 3 Radio Picker helpers ------------------------------------- */

static const int AM_BRIGHT_OPTS[7] = { -40, -30, -20, -10, 0, 10, 20 };

/* Hardware-gated antenna picker order:
 *  - G3 (e3t_zv902, 4 RX chains): AUTO 4CH, DUAL MRC (ANT2+3), ANT2, ANT3, RX0, RX1
 *  - N3 (e3t_zv300, 2 RX chains): AUTO 2CH, DUAL MRC (ANT2+3), ANT2, ANT3 (hides G3-only RX0/RX1!)
 *  Note: 0x0c (ANT2+ANT3) is the sole 100%-continuous zero-duplicate 8 B/samp MRC pair on Sparrow2 silicon. */
static const int AM_ANT_OPTS_G3[6] = { 0, 5, 1, 2, 3, 4 };
static const int AM_ANT_OPTS_N3[4] = { 0, 5, 1, 2 };

static int am_ant_pick_val(int idx)
{
    if (g_has_oled_100hz) return AM_ANT_OPTS_G3[am_clampi(idx, 0, 5)];
    return AM_ANT_OPTS_N3[am_clampi(idx, 0, 3)];
}

static int am_ant_val_to_pick(int val)
{
    if (val > 5) val = 5;
    const int *opts = g_has_oled_100hz ? AM_ANT_OPTS_G3 : AM_ANT_OPTS_N3;
    int cnt = g_has_oled_100hz ? 6 : 4;
    for (int i = 0; i < cnt; i++) {
        if (opts[i] == val) return i;
    }
    return 0;
}

static int am_pick_count(int row_id, int theme_count)
{
    switch (row_id) {
    case R_BAND:       return 11;
    case R_CHANNEL:    return 8;
    case R_VIDEO_MODE:  return 3;
    case R_DEINTERLACE: return 4;
    case R_ASPECT:      return 3;
    case R_OLED_HZ:    return 3;
    case R_ANTENNA:    return g_has_oled_100hz ? 6 : 4;
    case R_ANT_HUD:    return 3; /* OFF, LEFT, RIGHT */
    case R_GAIN:       return 11; /* AUTO, 1..10 */
    case R_STANDARD:   return 3;
    case R_FINE:       return 8;  /* AUTO, -3..+3 */
    case R_VOL_SLIDER: return 11; /* 0%, 10%..100% */
    case R_SOUND_PACK: return 6;  /* 6 distinct audio profiles */
    case R_HIDE_CAL:   return 3;  /* SHOW / AUTO 15S / ALWAYS HIDE */
    case R_THEME:      return theme_count > 0 ? theme_count : 1;
    case R_HOME_BG:    return g_bg_count > 0 ? g_bg_count : 1;
    case R_IDLE_BG:    return g_bg_count > 0 ? g_bg_count : 1;
    case R_BRIGHT:     return 7;
    default:           return 0;
    }
}

static int am_pick_current(int row_id, const am_settings_t *s)
{
    switch (row_id) {
    case R_BAND:       return am_clampi(s->band, 0, 10);
    case R_CHANNEL:    return am_clampi(s->channel, 0, 7);
    case R_VIDEO_MODE:  return am_clampi(s->video_mode, 0, 2);
    case R_DEINTERLACE: return am_clampi(s->deinterlace, 0, 3);
    case R_ASPECT:      return am_clampi(s->aspect, 0, 2);
    case R_OLED_HZ:    return am_clampi(s->oled_hz_mode, 0, 2);
    case R_ANTENNA:    return am_ant_val_to_pick(am_clampi(s->antenna, 0, 5));
    case R_ANT_HUD:    return am_clampi(s->ant_hud, 0, 2);
    case R_GAIN:       return am_clampi(s->gain, 0, 10);
    case R_STANDARD:   return am_clampi(s->standard, 0, 2);
    case R_FINE:       return (s->fine_tune == 99) ? 0 : am_clampi(s->fine_tune + 4, 1, 7);
    case R_VOL_SLIDER: return am_clampi(s->sound_vol / 10, 0, 10);
    case R_SOUND_PACK: return am_clampi(s->sound_pack, 0, 5);
    case R_HIDE_CAL:   return am_clampi(s->hide_cam_cal, 0, 2);
    case R_THEME:      return am_clampi(s->theme_idx, 0, g_theme_count > 0 ? g_theme_count - 1 : 0);
    case R_HOME_BG:
        for (int i = 0; i < g_bg_count; i++)
            if (!strcmp(g_bg_names[i], s->home_bg)) return i;
        return 0;
    case R_IDLE_BG:
        for (int i = 0; i < g_bg_count; i++)
            if (!strcmp(g_bg_names[i], s->idle_bg)) return i;
        return 0;
    case R_BRIGHT:
        for (int i = 0; i < 7; i++)
            if (AM_BRIGHT_OPTS[i] == s->brightness) return i;
        return 4;
    default:
        return 0;
    }
}

static void am_pick_label(int row_id, int idx, const am_settings_t *s,
                          const am_status_t *st, char *buf, size_t n,
                          uint32_t *out_swatch)
{
    if (out_swatch) *out_swatch = 0u;
    switch (row_id) {
    case R_BAND:
        snprintf(buf, n, "%s  %s", AM_BANDS[idx], AM_BAND_FULL[idx]);
        return;
    case R_CHANNEL: {
        int found = am_scan_found(st, s->band, idx);
        snprintf(buf, n, "CH %d  %d MHZ%s", idx + 1,
                 AM_BAND_FREQ[s->band][idx], found ? "  *" : "");
        return;
    }
    case R_VIDEO_MODE: {
        static const char *const v[3] = { "QUALITY CLR (50/60F)", "FAST B/W (50/60F)", "RAW CLR (UNFILTERED)" };
        snprintf(buf, n, "%s", v[am_clampi(idx, 0, 2)]);
        return;
    }
    case R_DEINTERLACE: {
        static const char *const d[4] = {
            "BOB (FASTEST)",
            "ELA (SHARP EDGES)",
            "WEAVE (MAX DETAIL)",
            "ADAPTIVE (AUTO)"
        };
        snprintf(buf, n, "%s", d[am_clampi(idx, 0, 3)]);
        return;
    }
    case R_ASPECT: {
        static const char *const a[3] = { "4:3  NATIVE", "16:9 STRETCH", "ZOOM CROP" };
        snprintf(buf, n, "%s", a[am_clampi(idx, 0, 2)]);
        return;
    }
    case R_OLED_HZ: {
        static const char *const o[3] = {
            "60HZ ECO (LOW PWR)",
            "100HZ (LOW LATENCY)",
            "100HZ GENLOCK (FAST)"
        };
        snprintf(buf, n, "%s", o[am_clampi(idx, 0, 2)]);
        return;
    }
    case R_ANTENNA: {
        static const char *const a[6] = {
            "AUTO 4CH (BEST)", "ANT2 (LEFT)", "ANT3 (RIGHT)", "RX0", "RX1",
            "DIVERSITY (BEST OF 4)"
        };
        int val = am_ant_pick_val(idx);
        if (val == 0 && !g_has_oled_100hz) snprintf(buf, n, "AUTO 2CH (BEST)");
        else snprintf(buf, n, "%s", a[am_clampi(val, 0, 5)]);
        return;
    }
    case R_ANT_HUD: {
        static const char *const ah[3] = {
            "OFF (CLEAN 4:3)", "LEFT SIDEBAR", "RIGHT SIDEBAR"
        };
        snprintf(buf, n, "%s", ah[am_clampi(idx, 0, 2)]);
        return;
    }
    case R_GAIN:
        if (idx == 0) snprintf(buf, n, "AUTO (AGC)");
        else          snprintf(buf, n, "%d / 10%s", idx, idx == 1 ? " (CLOSE VTX)" : (idx == 10 ? " (MAX)" : ""));
        return;
    case R_STANDARD: {
        static const char *const st_l[3] = { "AUTO DETECT", "NTSC (60 HZ)", "PAL (50 HZ)" };
        snprintf(buf, n, "%s", st_l[am_clampi(idx, 0, 2)]);
        return;
    }
    case R_FINE:
        if (idx == 0) snprintf(buf, n, "AUTO TRACK");
        else          snprintf(buf, n, "%+d MHZ", idx - 4);
        return;
    case R_VOL_SLIDER:
        if (idx == 0) snprintf(buf, n, "0%%  (MUTED)");
        else          snprintf(buf, n, "%d%%", idx * 10);
        return;
    case R_SOUND_PACK:
        snprintf(buf, n, "%s", AM_SOUND_PACK_NAMES[am_clampi(idx, 0, 5)]);
        return;
    case R_HIDE_CAL:
        snprintf(buf, n, "%s", AM_CAL_MODE_NAMES[am_clampi(idx, 0, 2)]);
        return;
    case R_THEME:
        if (idx >= 0 && idx < g_theme_count) {
            snprintf(buf, n, "%s", g_theme_names[idx]);
            if (out_swatch) *out_swatch = g_theme_swatches[idx];
        } else {
            snprintf(buf, n, "%s", AM_DEFAULT_THEME);
        }
        return;
    case R_HOME_BG:
    case R_IDLE_BG:
        if (idx == 0 || idx >= g_bg_count || !strcmp(g_bg_names[idx], "stock"))
            snprintf(buf, n, "STOCK DJI");
        else
            snprintf(buf, n, "%s", g_bg_names[idx]);
        return;
    case R_BRIGHT:
        snprintf(buf, n, "%+d ALPHA", AM_BRIGHT_OPTS[am_clampi(idx, 0, 6)]);
        return;
    }
    snprintf(buf, n, "-");
}

static void am_toast(am_ui_t *ui, const char *msg)
{
    snprintf(ui->toast, sizeof ui->toast, "%s", msg);
    ui->toast_until = (long)(time(NULL) * 1000) + 2600;
}

/* ----------------------------------------------------- layout rects ----- */

static am_rect_t am_rail_rect(const am_settings_t *s)
{
    am_rect_t r;
    r.w = AM_RAIL_W;
    r.h = AM_COL_H;
    r.y = AM_TOP_Y;
    r.x = s->menu_side ? (AM_FRAME_W - AM_EDGE_MGN - AM_RAIL_W) : AM_EDGE_MGN;
    return r;
}

static am_rect_t am_sub_rect(const am_settings_t *s)
{
    am_rect_t rail = am_rail_rect(s);
    am_rect_t r;
    r.w = AM_SUB_W;
    r.h = AM_COL_H;
    r.y = AM_TOP_Y;
    r.x = s->menu_side ? (rail.x - AM_COL_GAP - AM_SUB_W) : (rail.x + rail.w + AM_COL_GAP);
    return r;
}

static am_rect_t am_pop_rect(const am_settings_t *s, int opt_count)
{
    am_rect_t sub = am_sub_rect(s);
    int vis = am_clampi(opt_count, 1, AM_POP_VIS);
    am_rect_t r;
    r.w = AM_POP_W;
    r.h = 62 + vis * 46 + 46;
    if (r.h > AM_COL_H) r.h = AM_COL_H;
    r.y = AM_TOP_Y + (AM_COL_H - r.h) / 2;
    r.x = s->menu_side ? (sub.x - AM_COL_GAP - AM_POP_W) : (sub.x + sub.w + AM_COL_GAP);
    return r;
}

static am_rect_t am_grid_rect(const am_settings_t *s)
{
    am_rect_t r;
    r.w = 1120;
    r.h = 680;
    r.y = AM_TOP_Y;
    r.x = s->menu_side ? (AM_FRAME_W - AM_EDGE_MGN - r.w) : AM_EDGE_MGN;
    return r;
}

static am_rect_t am_union_rect(am_rect_t a, am_rect_t b)
{
    int x0 = a.x < b.x ? a.x : b.x;
    int y0 = a.y < b.y ? a.y : b.y;
    int x1 = (a.x + a.w) > (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    int y1 = (a.y + a.h) > (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    am_rect_t u = { x0, y0, x1 - x0, y1 - y0 };
    return u;
}

/* Exact screen bounding box of the currently visible cascade state (with shadow pad). */
static am_rect_t am_effective_cascade_rect(const am_settings_t *s,
                                           const am_ui_t *ui, int theme_count)
{
    am_rect_t r;
    if (ui->channel_panel || ui->stats || ui->clip_panel) {
        r = am_grid_rect(s);
    } else {
        r = am_rail_rect(s);
        if (ui->depth >= AM_DEPTH_SUB)
            r = am_union_rect(r, am_sub_rect(s));
        if (ui->depth >= AM_DEPTH_PICK) {
            int cnt = 0;
            const int *rows = am_cat_rows(ui->cat, &cnt);
            int sel = am_clampi(ui->sub_row[am_clampi(ui->cat, 0, AM_CAT_COUNT - 1)], 0, cnt - 1);
            int opt_n = am_pick_count(rows[sel], theme_count);
            if (opt_n > 0) r = am_union_rect(r, am_pop_rect(s, opt_n));
        }
    }
    r.x -= AM_SHAD_PAD;
    r.y -= AM_SHAD_PAD;
    r.w += 2 * AM_SHAD_PAD;
    r.h += 2 * AM_SHAD_PAD;
    if (r.x < 0) { r.w += r.x; r.x = 0; }
    if (r.y < 0) { r.h += r.y; r.y = 0; }
    if (r.x + r.w > AM_FRAME_W) r.w = AM_FRAME_W - r.x;
    if (r.y + r.h > AM_FRAME_H) r.h = AM_FRAME_H - r.y;
    return r;
}

static int am_same_rect(const am_rect_t *a, const am_rect_t *b)
{
    return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h;
}

static void am_cell_rect(int x, int y, int w, int band, int ch, am_rect_t *out)
{
    int cw = (w - 92) / 8;
    out->x = x + 72 + ch * cw;
    out->y = y + 78 + band * 44;
    out->w = cw - 6;
    out->h = 44 - 6;
}

/* ----------------------------------------------------- cascade drawing -- */

static void am_draw_glass_box(uint32_t *fb, int stride, am_rect_t r,
                              const am_theme_t *t, int alpha, uint32_t rim_col,
                              int hdr_h)
{
    uint32_t hdr_tint = am_mix_rgb(t->ground, t->accent, 34);
    uint32_t rim_hi   = am_mix_rgb(rim_col, 0xFFFFFFFFu, 52);
    am_shadow_rect(fb, stride, r.x, r.y, r.w, r.h, 10);
    am_round_blend_rect(fb, stride, r.x, r.y, r.w, r.h, 10, t->ground, alpha);
    if (hdr_h > 0)
        am_round_blend_rect(fb, stride, r.x + 2, r.y + 2, r.w - 4, hdr_h, 8, hdr_tint,
                            am_clampi(alpha + 10, 0, 255));
    am_round_frame_rect(fb, stride, r.x, r.y, r.w, r.h, 10, 1, rim_col);
    am_blend_rect(fb, stride, r.x + 12, r.y + 1, r.w - 24, 1, rim_hi, 84);
    if (hdr_h > 0)
        am_blend_rect(fb, stride, r.x + 16, r.y + hdr_h + 2, r.w - 32, 1, t->line, 190);
}

static int am_thumb_load(am_thumb_t *th, int clip)
{
    char p[256];
    unsigned char h[AM_THM_HDR];
    snprintf(p, sizeof p, "%s/%04d.thm", g_thumb_dir, clip);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    int ok = fread(h, 1, sizeof h, f) == sizeof h &&
             h[0] == 'T' && h[1] == 'H' && h[2] == 'M' && h[3] == '1' &&
             (h[4] | (h[5] << 8)) == AM_THM_W && (h[6] | (h[7] << 8)) == AM_THM_H &&
             fread(th->px, sizeof th->px[0], AM_THM_W * AM_THM_H, f) == (size_t)(AM_THM_W * AM_THM_H);
    fclose(f);
    if (!ok) return 0;
    th->dur_ms = (unsigned)h[12] | ((unsigned)h[13] << 8) | ((unsigned)h[14] << 16) | ((unsigned)h[15] << 24);
    th->ok = 1;
    return 1;
}

/* Bring the preview cache in line with the page that holds clip index `sel`.
 * Returns how many previews this call loaded. */
static int am_thumbs_sync(int sel)
{
    int n = g_play_clip_n;
    int first = (am_clampi(sel, 0, n > 0 ? n - 1 : 0) / AM_CLIP_PAGE) * AM_CLIP_PAGE;
    int loaded = 0, missing = 0;
    for (int i = 0; i < AM_CLIP_PAGE; i++) {
        int clip = (first + i < n) ? g_play_clips[first + i] : 0;
        am_thumb_t *th = &g_thumbs[i];
        if (th->clip != clip) { th->clip = clip; th->ok = 0; th->dur_ms = 0; }
        if (clip && !th->ok) {
            if (am_thumb_load(th, clip)) loaded++;
            else missing++;
        }
    }
    g_thumbs_missing = missing;
    return loaded;
}

/* Open the recordings gallery (g_play_clips[] must be fresh and not empty). */
static void am_open_clip_gallery(am_ui_t *ui)
{
    for (int i = 0; i < AM_CLIP_PAGE; i++) g_thumbs[i].clip = 0;   /* reload from disk */
    ui->clip_sel = am_clampi(g_play_sel_idx, 0, g_play_clip_n > 0 ? g_play_clip_n - 1 : 0);
    ui->clip_panel = 1;
    ui->clip_menu = 0;             /* always open the gallery without a stale dropdown */
    am_thumbs_sync(ui->clip_sel);
}

static void am_draw_clip_gallery(uint32_t *fb, int stride, const am_theme_t *t,
                                 const am_settings_t *s, const am_ui_t *ui)
{
    am_rect_t r = am_grid_rect(s);
    int alpha = am_clampi(t->bg_alpha + s->brightness, 150, 250);
    am_draw_glass_box(fb, stride, r, t, alpha, t->border, 58);

    am_text(fb, stride, r.x + 24, r.y + 22, "RECORDINGS", 2, t->text);
    const char *hint = "ARROWS MOVE   OK OPTIONS   BACK RETURN";
    am_text(fb, stride, r.x + r.w - 24 - am_text_w(hint, 1), r.y + 26, hint, 1, t->quiet);

    int n = g_play_clip_n;
    int sel = am_clampi(ui->clip_sel, 0, n > 0 ? n - 1 : 0);
    int first = (sel / AM_CLIP_PAGE) * AM_CLIP_PAGE;
    const int gap = 24, pitch_y = AM_THM_H + 38;
    int x0 = r.x + (r.w - (AM_CLIP_COLS * AM_THM_W + (AM_CLIP_COLS - 1) * gap)) / 2;
    int y0 = r.y + 78;
    for (int i = 0; i < AM_CLIP_PAGE && first + i < n; i++) {
        int clip = g_play_clips[first + i];
        int cx = x0 + (i % AM_CLIP_COLS) * (AM_THM_W + gap);
        int cy = y0 + (i / AM_CLIP_COLS) * pitch_y;
        const am_thumb_t *th = &g_thumbs[i];
        int have = th->ok && th->clip == clip;
        int is_sel = (first + i == sel);
        if (have) {
            for (int y = 0; y < AM_THM_H; y++) {
                if (cy + y < 0 || cy + y >= AM_FRAME_H) continue;
                uint32_t *d = fb + (long)(cy + y) * stride + cx;
                const uint16_t *sp = th->px + y * AM_THM_W;
                for (int x = 0; x < AM_THM_W; x++) {
                    if (cx + x < 0 || cx + x >= AM_FRAME_W) continue;
                    uint32_t v = sp[x];
                    uint32_t r5 = v >> 11, g6 = (v >> 5) & 63u, b5 = v & 31u;
                    d[x] = 0xFF000000u | (((r5 << 3) | (r5 >> 2)) << 16) |
                           (((g6 << 2) | (g6 >> 4)) << 8) | ((b5 << 3) | (b5 >> 2));
                }
            }
        } else {
            const char *ph = "NO PREVIEW";
            am_round_blend_rect(fb, stride, cx, cy, AM_THM_W, AM_THM_H, 5, t->line, 96);
            am_text(fb, stride, cx + (AM_THM_W - am_text_w(ph, 1)) / 2, cy + AM_THM_H / 2 - 4,
                    ph, 1, t->quiet);
        }
        if (is_sel)
            am_round_frame_rect(fb, stride, cx - 5, cy - 5, AM_THM_W + 10, AM_THM_H + 10, 6, 3, t->accent);
        else
            am_round_frame_rect(fb, stride, cx - 1, cy - 1, AM_THM_W + 2, AM_THM_H + 2, 2, 1, t->line);
        char lab[24], dur[16];
        snprintf(lab, sizeof lab, "CLIP %04d", clip);
        if (have && th->dur_ms) {
            unsigned sec = (th->dur_ms + 500u) / 1000u;
            snprintf(dur, sizeof dur, "%u:%02u", sec / 60u, sec % 60u);
        } else {
            snprintf(dur, sizeof dur, "--:--");
        }
        am_text(fb, stride, cx, cy + AM_THM_H + 10, lab, 2, is_sel ? t->text : t->data);
        am_text(fb, stride, cx + AM_THM_W - am_text_w(dur, 2), cy + AM_THM_H + 10, dur, 2,
                is_sel ? t->accent : t->quiet);
    }
    am_blend_rect(fb, stride, r.x + 20, r.y + r.h - 56, r.w - 40, 1, t->line, 180);
    int pages = (n + AM_CLIP_PAGE - 1) / AM_CLIP_PAGE;
    char foot[96];
    snprintf(foot, sizeof foot, "CLIP %04d    %d OF %d    PAGE %d/%d",
             n > 0 ? g_play_clips[sel] : 0, n > 0 ? sel + 1 : 0, n,
             sel / AM_CLIP_PAGE + 1, pages > 0 ? pages : 1);
    am_text(fb, stride, r.x + 26, r.y + r.h - 36, foot, 2, t->data);

    if (ui->clip_menu) {
        int bw = 280, bh2 = 172;
        int bx = r.x + (r.w - bw) / 2;
        int by2 = r.y + (r.h - bh2) / 2;
        am_rect_t mb = { .x = bx, .y = by2, .w = bw, .h = bh2 };
        am_draw_glass_box(fb, stride, mb, t, am_clampi(t->bg_alpha + 50, 190, 255), t->accent, 64);
        char ttl[24];
        snprintf(ttl, sizeof ttl, "CLIP %04d", n > 0 ? g_play_clips[sel] : 0);
        am_text(fb, stride, bx + 22, by2 + 20, ttl, 2, t->text);
        static const char *opt[3] = { "OPEN", "DELETE", "CANCEL" };
        for (int o = 0; o < 3; o++) {
            int oy = by2 + 56 + o * 34;
            int on = (o == ui->clip_menu_sel);
            if (on) am_round_blend_rect(fb, stride, bx + 14, oy - 6, bw - 28, 30, 6, t->accent, 96);
            am_text(fb, stride, bx + 30, oy, opt[o], 2,
                    on ? t->text : (o == 1 ? t->data : t->quiet));
        }
        const char *mh = "UP/DOWN   OK SELECT   BACK CANCEL";
        am_text(fb, stride, bx + (bw - am_text_w(mh, 1)) / 2, by2 + bh2 - 22, mh, 1, t->quiet);
    }
}

static void am_draw_channel_grid(uint32_t *fb, int stride, const am_theme_t *t,
                                 const am_settings_t *s, const am_status_t *st,
                                 const am_ui_t *ui)
{
    am_rect_t r = am_grid_rect(s);
    int alpha = am_clampi(t->bg_alpha + s->brightness, 150, 250);
    am_draw_glass_box(fb, stride, r, t, alpha, t->border, 58);

    am_text(fb, stride, r.x + 24, r.y + 22, "CHANNEL GRID (11X8)", 2, t->text);
    const char *hint = "ARROWS MOVE   OK TUNE   BACK RETURN";
    am_text(fb, stride, r.x + r.w - 24 - am_text_w(hint, 1), r.y + 26, hint, 1, t->quiet);

    for (int b = 0; b < 11; b++) {
        int ry = r.y + 78 + b * 44;
        int sel_b = (b == ui->chan_band);
        am_text(fb, stride, r.x + 26, ry + 11, AM_BANDS[b], 2,
                sel_b ? t->accent : t->quiet);
        for (int c = 0; c < 8; c++) {
            am_rect_t cr;
            am_cell_rect(r.x, r.y, r.w, b, c, &cr);
            int sel = sel_b && (c == ui->chan_ch);
            int cur = (b == s->band && c == s->channel);
            int found = am_scan_found(st, b, c);
            if (sel) {
                am_round_blend_rect(fb, stride, cr.x, cr.y, cr.w, cr.h, 5, t->accent, 96);
                am_round_frame_rect(fb, stride, cr.x, cr.y, cr.w, cr.h, 5, 2, t->accent);
            } else if (cur) {
                am_round_blend_rect(fb, stride, cr.x, cr.y, cr.w, cr.h, 5, t->data, 44);
                am_round_frame_rect(fb, stride, cr.x, cr.y, cr.w, cr.h, 5, 1, t->data);
            } else {
                am_round_blend_rect(fb, stride, cr.x, cr.y, cr.w, cr.h, 5, t->line, 72);
            }
            char v[16];
            snprintf(v, sizeof v, "%d", AM_BAND_FREQ[b][c]);
            am_text(fb, stride, cr.x + (cr.w - am_text_w(v, 2)) / 2,
                    cr.y + 11, v, 2, sel ? t->text : (cur ? t->accent : t->data));
            if (found)
                am_rect(fb, stride, cr.x + 10, cr.y + cr.h - 4, cr.w - 20, 2, t->accent);
        }
    }
    am_blend_rect(fb, stride, r.x + 20, r.y + r.h - 56, r.w - 40, 1, t->line, 180);
    char foot[128];
    snprintf(foot, sizeof foot, "SELECTED: %s%d (%s)  %d MHZ    ACTIVE: %s%d  %d MHZ",
             AM_BANDS[ui->chan_band], ui->chan_ch + 1, AM_BAND_FULL[ui->chan_band],
             AM_BAND_FREQ[ui->chan_band][ui->chan_ch],
             AM_BANDS[s->band], s->channel + 1, s->freq_mhz);
    am_text(fb, stride, r.x + 26, r.y + r.h - 36, foot, 2, t->data);
}

static void am_draw_stats_card(uint32_t *fb, int stride, const am_theme_t *t,
                               const am_settings_t *s, const am_status_t *st)
{
    am_rect_t r = am_grid_rect(s);
    int alpha = am_clampi(t->bg_alpha + s->brightness, 150, 250);
    am_draw_glass_box(fb, stride, r, t, alpha, t->border, 58);

    am_text(fb, stride, r.x + 24, r.y + 22, "djAI LIVE TELEMETRY", 2, t->text);
    const char *hint = "BACK RETURN";
    am_text(fb, stride, r.x + r.w - 24 - am_text_w(hint, 1), r.y + 26, hint, 1, t->quiet);

    const char *labels[] = {
        "RF MODE", "LINK", "SIGNAL", "SPARROW2 DIE",
        "TEMP", "FRAMES", "UPTIME", "INTERNAL LOGS"
    };
    char buf[96];
    int ry = r.y + 84;
    for (int i = 0; i < 8; i++) {
        switch (i) {
        case 0: snprintf(buf, sizeof buf, "%s (%s%d %dM)", s->mode ? "ANALOG FPV" : "DJI O4 DIGITAL",
                         AM_BANDS[s->band], s->channel + 1, s->freq_mhz); break;
        case 1: snprintf(buf, sizeof buf, "%s", st->link ? "LOCKED" : "STANDBY"); break;
        case 2:
            if (st->link) snprintf(buf, sizeof buf, "%d DBM", st->signal_db);
            else snprintf(buf, sizeof buf, "NO LINK");
            break;
        case 3: snprintf(buf, sizeof buf, "%s", st->die); break;
        case 4: snprintf(buf, sizeof buf, "%d C", st->temp_c); break;
        case 5: snprintf(buf, sizeof buf, "%d", st->frames); break;
        case 6: snprintf(buf, sizeof buf, "%d S", st->uptime_s); break;
        default:
            if (st->log_scanned) am_fmt_bytes(st->log_bytes, buf, sizeof buf);
            else snprintf(buf, sizeof buf, "UNSCANNED");
            break;
        }
        if ((i & 1) == 1)
            am_round_blend_rect(fb, stride, r.x + 24, ry - 6, r.w - 48, 42, 6, t->line, 56);
        am_text(fb, stride, r.x + 42, ry + 6, labels[i], 2, t->quiet);
        am_text(fb, stride, r.x + r.w - 42 - am_text_w(buf, 2), ry + 6, buf, 2, t->data);
        ry += 48;
    }

    am_blend_rect(fb, stride, r.x + 24, ry + 14, r.w - 48, 1, t->line, 180);
    am_text(fb, stride, r.x + 42, ry + 30, "PIPELINE STAGES", 2, t->quiet);
    const char *stages[5] = { "RF", "DFE", "DEMOD", "DECODE", "DISPLAY" };
    const char *state[5];
    state[0] = st->link ? "RX" : "-";
    state[1] = st->signal_db > -90 ? "OK" : "-";
    state[2] = st->frames > 0 ? "OK" : "-";
    state[3] = st->frames > 0 ? "OK" : "-";
    state[4] = "OK";
    for (int i = 0; i < 5; i++) {
        int sx = r.x + 42 + i * 204;
        am_round_blend_rect(fb, stride, sx, ry + 64, 184, 72, 8, t->line, 90);
        am_text(fb, stride, sx + 18, ry + 78, stages[i], 2, t->data);
        am_text(fb, stride, sx + 18, ry + 108, state[i], 2,
                state[i][0] == '-' ? t->quiet : t->accent);
    }
}

static void am_draw_cascade(uint32_t *fb, int stride, const am_theme_t *t,
                            const am_settings_t *s, const am_status_t *st,
                            const am_ui_t *ui, int theme_count)
{
    const int base_alpha = am_clampi(t->bg_alpha + s->brightness, 150, 250);
    const int is_right = s->menu_side ? 1 : 0;
    const uint32_t sub_tint = am_mix_rgb(t->ground, t->line, 48);
    const char *chev = is_right ? "<" : ">";

    /* ---- Column 1: Parent Category Rail (always visible; dimmed when depth > 0) ---- */
    am_rect_t rail = am_rail_rect(s);
    int rail_focused = (ui->depth == AM_DEPTH_RAIL);
    int rail_alpha = rail_focused ? base_alpha : am_clampi(base_alpha - 36, 140, 230);
    am_draw_glass_box(fb, stride, rail, t, rail_alpha,
                      rail_focused ? t->border : t->line, 58);

    am_text(fb, stride, rail.x + 22, rail.y + 21, "djAI", 2, t->text);
    {
        const char *ver = "v" AM_VERSION;
        int vw = am_text_w(ver, 1) + 20;
        am_draw_pill(fb, stride, rail.x + rail.w - 20 - vw, rail.y + 17, 24,
                     ver, 1, t->accent, 42, t->border, t->text);
    }

    int cy = rail.y + 74;
    for (int i = 0; i < AM_CAT_COUNT; i++) {
        int active = (i == ui->cat);
        int rh = 96;
        if (active) {
            am_round_blend_rect(fb, stride, rail.x + 14, cy, rail.w - 28, rh - 8, 8,
                                t->accent, rail_focused ? 62 : 36);
            am_round_frame_rect(fb, stride, rail.x + 14, cy, rail.w - 28, rh - 8, 8, 1,
                                rail_focused ? t->accent : t->border);
        } else {
            am_round_blend_rect(fb, stride, rail.x + 14, cy, rail.w - 28, rh - 8, 6,
                                sub_tint, 56);
        }
        uint32_t lbl_col = active ? t->text : (rail_focused ? t->quiet : am_mix_rgb(t->quiet, t->ground, 80));
        am_text(fb, stride, rail.x + 26, cy + 16, AM_CAT_NAMES[i], 2, lbl_col);

        char badge[48];
        am_cat_badge(i, s, st, badge, sizeof badge);
        uint32_t bcol = active ? t->accent : t->data;
        if (!rail_focused && !active) bcol = am_mix_rgb(bcol, t->ground, 96);
        am_text_clipped(fb, stride, rail.x + 26, cy + 48, badge, 2, bcol, rail.w - 72);

        am_text(fb, stride, rail.x + rail.w - 34, cy + 32, chev, 2,
                active ? t->accent : t->quiet);
        cy += rh;
    }

    /* Rail Footer: live RSSI strip + control hint */
    am_blend_rect(fb, stride, rail.x + 16, rail.y + rail.h - 104, rail.w - 32, 1, t->line, 180);
    if (st->link || s->mode) {
        uint32_t rcol = am_rssi_color(st->signal_db, t);
        am_draw_bars(fb, stride, rail.x + 22, rail.y + rail.h - 90, st->signal_db, rcol, t->line);
        char db[32];
        snprintf(db, sizeof db, "%d DBM", st->signal_db);
        am_text(fb, stride, rail.x + 86, rail.y + rail.h - 82, db, 2, rcol);
        char chs[24];
        snprintf(chs, sizeof chs, "%s%d", AM_BANDS[s->band], s->channel + 1);
        am_text(fb, stride, rail.x + rail.w - 24 - am_text_w(chs, 2),
                rail.y + rail.h - 82, chs, 2, t->data);
    } else {
        am_text(fb, stride, rail.x + 22, rail.y + rail.h - 82, "DJI O4 DIGITAL", 2, t->data);
    }
    am_blend_rect(fb, stride, rail.x + 16, rail.y + rail.h - 44, rail.w - 32, 1, t->line, 150);
    am_text(fb, stride, rail.x + 22, rail.y + rail.h - 28,
            rail_focused ? "UP/DN CAT  OK OPEN  BACK EXIT" : "BACK RETURNS TO RAIL",
            1, t->quiet);

    /* ---- Column 2: Attached Submenu Drawer (depth >= SUB) ---- */
    if (ui->depth < AM_DEPTH_SUB) return;

    am_rect_t sub = am_sub_rect(s);
    int sub_focused = (ui->depth == AM_DEPTH_SUB);
    int sub_alpha = sub_focused ? base_alpha : am_clampi(base_alpha - 28, 150, 232);
    am_draw_glass_box(fb, stride, sub, t, sub_alpha,
                      sub_focused ? t->border : t->line, 58);

    am_text(fb, stride, sub.x + 24, sub.y + 21, AM_CAT_NAMES[ui->cat], 2, t->text);
    char cat_b[48];
    am_cat_badge(ui->cat, s, st, cat_b, sizeof cat_b);
    int cbw = am_text_w(cat_b, 1) + 22;
    am_draw_pill(fb, stride, sub.x + sub.w - 20 - cbw, sub.y + 17, 26,
                 cat_b, 1, t->accent, 42, t->border, t->text);

    int count = 0;
    const int *rows = am_cat_rows(ui->cat, &count);
    int sel = am_clampi(ui->sub_row[ui->cat], 0, count - 1);
    int first = (sel >= AM_SUB_VIS) ? (sel - AM_SUB_VIS + 1) : 0;

    int ry = sub.y + 72;
    const int rowh = 56;
    for (int i = first; i < count && i < first + AM_SUB_VIS; i++) {
        int id = rows[i];
        am_row_meta_t m = am_row_meta(id, s, st);
        int srow = (i == sel);
        uint32_t hi = m.warn_accent ? 0xFFFFB830u : t->accent;

        if (srow) {
            am_round_blend_rect(fb, stride, sub.x + 16, ry, sub.w - 32, rowh - 6, 7,
                                hi, sub_focused ? 58 : 34);
            am_round_frame_rect(fb, stride, sub.x + 16, ry, sub.w - 32, rowh - 6, 7, 1,
                                sub_focused ? am_mix_rgb(t->border, hi, 140) : t->line);
        } else if ((i & 1) == 1) {
            am_round_blend_rect(fb, stride, sub.x + 16, ry, sub.w - 32, rowh - 6, 5, sub_tint, 54);
        }

        uint32_t lcol = srow ? t->text : (m.warn_accent ? 0xFFFFB830u : t->quiet);
        am_text(fb, stride, sub.x + 28, ry + 18, m.label, 2, lcol);

        char val[64];
        am_row_value(id, s, st, ui, val, sizeof val);
        int rx_end = sub.x + sub.w - 28;

        if (m.kind == AM_RK_TOGGLE) {
            int on = am_row_toggle_state(id, s);
            int pw = am_text_w(val, 2) + 28;
            uint32_t pbg  = on ? t->accent : t->line;
            uint32_t prim = on ? t->accent : t->quiet;
            uint32_t ptxt = on ? t->text   : t->quiet;
            am_draw_pill(fb, stride, rx_end - pw, ry + 10, 30, val, 2,
                         pbg, on ? (srow ? 132 : 84) : 110, prim, ptxt);
        } else if (m.kind == AM_RK_CHOICE) {
            int lbl_end = sub.x + 28 + am_text_w(m.label, 2) + 18;
            int max_vw = rx_end - 22 - lbl_end;
            int vw = am_text_w(val, 2);
            if (max_vw > 24 && vw > max_vw) vw = (max_vw / 12) * 12;
            int vx = rx_end - 22 - vw;
            am_text_clipped(fb, stride, vx, ry + 18, val, 2, srow ? t->accent : t->data, vw);
            am_text(fb, stride, rx_end - 14, ry + 18, chev, 2, srow ? t->text : t->quiet);

            if (id == R_CHANNEL) {
                /* Compact 8-dot channel activity strip to the left of readout */
                int dots_x = vx - 122;
                if (dots_x > sub.x + 150) {
                    for (int c = 0; c < 8; c++) {
                        int found = am_scan_found(st, s->band, c);
                        int is_ch = (c == s->channel);
                        uint32_t dc = is_ch ? t->accent : (found ? t->data : t->line);
                        int dh = is_ch ? 18 : (found ? 12 : 8);
                        am_round_blend_rect(fb, stride, dots_x + c * 14,
                                            ry + 25 - dh / 2, 9, dh, 2, dc,
                                            is_ch ? 245 : (found ? 200 : 120));
                    }
                }
            } else if (id == R_GAIN) {
                int sl_x = vx - 134;
                if (sl_x > sub.x + 150) {
                    am_draw_slider(fb, stride, sl_x, ry + 20, 112, 10,
                                   s->gain == 0 ? 5 : s->gain, 10,
                                   s->gain == 0 ? t->data : t->accent, t->line);
                }
            }
        } else if (m.kind == AM_RK_SLIDER) {
            char sv[24];
            snprintf(sv, sizeof sv, "< %s >", val);
            int vw = am_text_w(sv, 2);
            int vx = rx_end - vw;
            am_text(fb, stride, vx, ry + 18, sv, 2, srow ? t->accent : t->data);
            int sl_w = 132;
            int sl_x = vx - sl_w - 16;
            if (sl_x > sub.x + 28 + am_text_w(m.label, 2) + 12) {
                am_draw_slider(fb, stride, sl_x, ry + 20, sl_w, 10,
                               s->sound_vol, 100,
                               s->sound_vol > 0 ? (srow ? t->accent : t->data) : t->quiet,
                               t->line);
            }
        } else if (m.kind == AM_RK_ACTION) {
            int pw = am_text_w(val, 2) + 28;
            uint32_t pcol = m.warn_accent ? 0xFFFFB830u : (srow ? t->accent : t->data);
            am_draw_pill(fb, stride, rx_end - pw, ry + 10, 30, val, 2,
                         pcol, srow ? 92 : 44, pcol, srow ? t->text : pcol);
        } else {
            int vw = am_text_w(val, 2);
            am_text(fb, stride, rx_end - vw, ry + 18, val, 2, t->quiet);
        }
        ry += rowh;
    }

    if (first > 0)
        am_text(fb, stride, sub.x + sub.w - 26, sub.y + 66, "^", 1, t->accent);
    if (first + AM_SUB_VIS < count)
        am_text(fb, stride, sub.x + sub.w - 26, sub.y + sub.h - 60, "V", 1, t->accent);

    /* Submenu Footer: live toast or navigation hint */
    am_blend_rect(fb, stride, sub.x + 18, sub.y + sub.h - 46, sub.w - 36, 1, t->line, 180);
    if (ui->toast[0]) {
        am_draw_pill(fb, stride, sub.x + 22, sub.y + sub.h - 38, 28, ui->toast, 1,
                     t->accent, 54, t->accent, t->text);
    } else {
        am_row_meta_t sel_m = am_row_meta(rows[sel], s, st);
        const char *fhint = (sel_m.kind == AM_RK_SLIDER)
            ? "L/R ADJUST VOLUME   OK PICKER   BACK PARENT"
            : "UP/DN ROW   OK TOGGLE/PICK   BACK PARENT";
        am_text(fb, stride, sub.x + 24, sub.y + sub.h - 28, fhint, 1, t->quiet);
    }

    /* ---- Column 3: Compact Radio-List Picker Popover (depth == PICK) ---- */
    if (ui->depth < AM_DEPTH_PICK) return;

    int active_id = rows[sel];
    int opt_n = am_pick_count(active_id, theme_count);
    if (opt_n <= 0) return;

    am_rect_t pop = am_pop_rect(s, opt_n);
    am_draw_glass_box(fb, stride, pop, t, am_clampi(base_alpha + 14, 180, 252),
                      t->accent, 52);

    am_row_meta_t pm = am_row_meta(active_id, s, st);
    char phdr[64];
    snprintf(phdr, sizeof phdr, "SELECT %s", pm.label);
    am_text_clipped(fb, stride, pop.x + 20, pop.y + 19, phdr, 2, t->accent, pop.w - 40);

    int cur_val = am_pick_current(active_id, s);
    int psel = am_clampi(ui->pick_idx, 0, opt_n - 1);
    int pfirst = (psel >= AM_POP_VIS) ? (psel - AM_POP_VIS + 1) : 0;

    int py = pop.y + 62;
    const int prowh = 46;
    for (int i = pfirst; i < opt_n && i < pfirst + AM_POP_VIS; i++) {
        int foc = (i == psel);
        int chosen = (i == cur_val);
        if (foc) {
            am_round_blend_rect(fb, stride, pop.x + 14, py, pop.w - 28, prowh - 4, 6, t->accent, 64);
            am_round_frame_rect(fb, stride, pop.x + 14, py, pop.w - 28, prowh - 4, 6, 1, t->accent);
        }
        char olbl[64];
        uint32_t swatch = 0u;
        am_pick_label(active_id, i, s, st, olbl, sizeof olbl, &swatch);
        int tx = pop.x + 24;
        if (swatch) {
            am_round_blend_rect(fb, stride, tx, py + 14, 14, 14, 4, swatch, 255);
            am_round_frame_rect(fb, stride, tx, py + 14, 14, 14, 4, 1, t->text);
            tx += 24;
        }
        am_text_clipped(fb, stride, tx, py + 14, olbl, 2, foc ? t->text : t->quiet,
                        pop.w - (tx - pop.x) - 44);

        /* Radio indicator dot on right */
        int dx = pop.x + pop.w - 36;
        if (chosen) {
            am_round_blend_rect(fb, stride, dx, py + 14, 14, 14, 7, t->accent, 255);
        } else {
            am_round_frame_rect(fb, stride, dx, py + 14, 14, 14, 7, 1, t->line);
        }
        py += prowh;
    }

    if (pfirst > 0)
        am_text(fb, stride, pop.x + pop.w - 22, pop.y + 56, "^", 1, t->accent);
    if (pfirst + AM_POP_VIS < opt_n)
        am_text(fb, stride, pop.x + pop.w - 22, pop.y + pop.h - 46, "V", 1, t->accent);

    am_blend_rect(fb, stride, pop.x + 16, pop.y + pop.h - 36, pop.w - 32, 1, t->line, 180);
    am_text(fb, stride, pop.x + 20, pop.y + pop.h - 24, "OK APPLY    BACK CANCEL", 1, t->quiet);
}

static void am_draw(uint32_t *fb, int stride, const am_theme_t *t,
                    const am_settings_t *s, const am_status_t *st,
                    const am_ui_t *ui, const am_image_t *bg, long now_ms)
{
    (void)bg; (void)now_ms;
    if (ui->clip_panel) {
        am_draw_clip_gallery(fb, stride, t, s, ui);
        return;
    }
    if (ui->channel_panel) {
        am_draw_channel_grid(fb, stride, t, s, st, ui);
        return;
    }
    if (ui->stats) {
        am_draw_stats_card(fb, stride, t, s, st);
        return;
    }
    am_draw_cascade(fb, stride, t, s, st, ui, g_theme_count);
}

/* ----------------------------------------------------- input engine ----- */

/* Apply selected Column 3 picker option into settings. */
static int am_apply_pick(int row_id, int idx, am_ui_t *ui, am_settings_t *s,
                         int theme_count)
{
    int cnt = am_pick_count(row_id, theme_count);
    if (cnt <= 0) return AM_RES_NONE;
    idx = am_clampi(idx, 0, cnt - 1);

    switch (row_id) {
    case R_BAND:
        s->band = idx;
        s->freq_mhz = AM_BAND_FREQ[s->band][s->channel];
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, AM_BAND_FULL[s->band]);
        return AM_RES_APPLY;
    case R_CHANNEL:
        s->channel = idx;
        s->freq_mhz = AM_BAND_FREQ[s->band][s->channel];
        ui->dirty = 1; ui->backend_dirty = 1;
        {
            char msg[48];
            snprintf(msg, sizeof msg, "TUNED %s%d (%d MHZ)",
                     AM_BANDS[s->band], s->channel + 1, s->freq_mhz);
            am_toast(ui, msg);
        }
        return AM_RES_APPLY;
    case R_VIDEO_MODE:
        s->video_mode = idx;
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, idx == 1 ? "FAST B/W" : (idx == 2 ? "RAW COLOR" : "QUALITY COLOR"));
        return AM_RES_APPLY;
    case R_DEINTERLACE: {
        static const char *const dt[4] = {
            "DEINTERLACE: BOB",
            "DEINTERLACE: ELA",
            "DEINTERLACE: WEAVE",
            "DEINTERLACE: ADAPTIVE"
        };
        s->deinterlace = am_clampi(idx, 0, 3);
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, dt[s->deinterlace]);
        return AM_RES_APPLY;
    }
    case R_ASPECT:
        s->aspect = idx;
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, idx == 1 ? "ASPECT 16:9" : (idx == 2 ? "ASPECT ZOOM" : "ASPECT 4:3"));
        return AM_RES_APPLY;
    case R_OLED_HZ:
        s->oled_hz_mode = am_clampi(idx, 0, 2);
        ui->dirty = 1; ui->qol_dirty = 1;
        am_toast(ui, s->oled_hz_mode == 0 ? "OLED: 60HZ ECO (LOW POWER)"
                   : (s->oled_hz_mode == 1 ? "OLED: 100HZ LOW-LATENCY"
                                           : "OLED: 100HZ VSYNC GENLOCK"));
        return AM_RES_APPLY;
    case R_ANTENNA: {
        static const char *const at[6] = {
            "ANTENNA: AUTO", "ANTENNA: ANT2", "ANTENNA: ANT3", "ANTENNA: RX0",
            "ANTENNA: RX1", "DIVERSITY (BEST OF 4)"
        };
        int val = am_ant_pick_val(idx);
        s->antenna = am_clampi(val, 0, 5);
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, at[s->antenna]);
        return AM_RES_APPLY;
    }
    case R_ANT_HUD: {
        static const char *const aht[3] = {
            "4:3 ANTENNA HUD: OFF", "4:3 ANTENNA HUD: LEFT", "4:3 ANTENNA HUD: RIGHT"
        };
        s->ant_hud = am_clampi(idx, 0, 2);
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, aht[s->ant_hud]);
        return AM_RES_APPLY;
    }
    case R_GAIN:
        s->gain = idx;
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, idx == 0 ? "RX GAIN: AUTO" : "RX GAIN SET");
        return AM_RES_APPLY;
    case R_STANDARD:
        s->standard = idx;
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, idx == 1 ? "NTSC" : (idx == 2 ? "PAL" : "AUTO TV STD"));
        return AM_RES_APPLY;
    case R_FINE:
        s->fine_tune = (idx == 0) ? 99 : (idx - 4);
        ui->dirty = 1; ui->backend_dirty = 1;
        am_toast(ui, idx == 0 ? "FINE TUNE: AUTO" : "FINE TUNE SET");
        return AM_RES_APPLY;
    case R_VOL_SLIDER:
        s->sound_vol = am_clampi(idx * 10, 0, 100);
        ui->dirty = 1; ui->qol_dirty = 1;
        ui->preview_pack = s->sound_pack;
        ui->preview_vol  = s->sound_vol;
        {
            char msg[40];
            if (s->sound_vol == 0) snprintf(msg, sizeof msg, "BUZZER VOLUME: MUTED");
            else snprintf(msg, sizeof msg, "BUZZER VOLUME: %d%%", s->sound_vol);
            am_toast(ui, msg);
        }
        return AM_RES_APPLY;
    case R_SOUND_PACK:
        s->sound_pack = am_clampi(idx, 0, 5);
        ui->dirty = 1; ui->qol_dirty = 1;
        ui->preview_pack = s->sound_pack;
        ui->preview_vol  = s->sound_vol > 0 ? s->sound_vol : 80;
        am_toast(ui, AM_SOUND_PACK_NAMES[s->sound_pack]);
        return AM_RES_APPLY;
    case R_HIDE_CAL:
        s->hide_cam_cal = am_clampi(idx, 0, 2);
        ui->dirty = 1; ui->qol_dirty = 1;
        am_toast(ui, s->hide_cam_cal == 1 ? "O4 CAM CAL: AUTO HIDE (15S)"
                   : (s->hide_cam_cal == 2 ? "O4 CAM CAL: ALWAYS HIDDEN"
                                           : "O4 CAM CAL: STOCK SHOW"));
        return AM_RES_APPLY;
    case R_THEME:
        s->theme_idx = idx;
        if (idx < g_theme_count)
            snprintf(s->theme, sizeof s->theme, "%s", g_theme_names[idx]);
        ui->dirty = 1;
        am_toast(ui, "THEME APPLIED");
        return AM_RES_APPLY;
    case R_HOME_BG:
        snprintf(s->home_bg, sizeof s->home_bg, "%s",
                 (idx < g_bg_count) ? g_bg_names[idx] : "stock");
        ui->dirty = 1; ui->qol_dirty = 1;
        am_toast(ui, "HOME WALLPAPER SAVED (NEXT UI START)");
        return AM_RES_APPLY;
    case R_IDLE_BG:
        snprintf(s->idle_bg, sizeof s->idle_bg, "%s",
                 (idx < g_bg_count) ? g_bg_names[idx] : "stock");
        ui->dirty = 1; ui->qol_dirty = 1;
        am_toast(ui, "SCREENSAVER UPDATED");
        return AM_RES_APPLY;
    case R_BRIGHT:
        s->brightness = AM_BRIGHT_OPTS[am_clampi(idx, 0, 6)];
        ui->dirty = 1;
        am_toast(ui, "GLASS OPACITY SAVED");
        return AM_RES_APPLY;
    }
    return AM_RES_NONE;
}

/* Pure 4-button input handler (Goggles 3 physical keys: 108=UP, 103=DOWN,
 * 28=OK, 158/1=BACK). 105/106 (LEFT/RIGHT) are ignored in cascade navigation
 * and only active inside the 2D 11x8 Channel Grid. */
int am_input(am_ui_t *ui, am_settings_t *s, am_status_t *st, int key,
             long now_ms, int theme_count)
{
    ui->action[0] = 0;
    ui->tick_kind = 0;
    if (ui->scan_running && now_ms > ui->scan_start + 8000)
        ui->scan_running = 0;

    /* ---- BACK / ESC (158 / 1) ---- */
    if (key == 158 || key == 1) {
        ui->tick_kind = 3;
        if (ui->stats) {
            ui->stats = 0;
            return AM_RES_NONE;
        }
        if (ui->clip_panel) {
            if (ui->clip_menu) { ui->clip_menu = 0; return AM_RES_NONE; }
            ui->clip_panel = 0;
            return AM_RES_NONE;
        }
        if (ui->channel_panel) {
            ui->channel_panel = 0;
            return AM_RES_NONE;
        }
        if (ui->depth == AM_DEPTH_PICK) {
            int cnt = 0;
            const int *rows = am_cat_rows(ui->cat, &cnt);
            int id = rows[am_clampi(ui->sub_row[ui->cat], 0, cnt - 1)];
            ui->depth = AM_DEPTH_SUB;
            if (id == R_THEME && s->theme_idx != ui->pick_orig_theme) {
                s->theme_idx = ui->pick_orig_theme;
                s->theme[0] = 0;
                return AM_RES_THEME_PREV;
            }
            return AM_RES_NONE;
        }
        if (ui->depth == AM_DEPTH_SUB) {
            ui->depth = AM_DEPTH_RAIL;
            return AM_RES_NONE;
        }
        return AM_RES_CLOSE;
    }

    /* ---- Recordings gallery overlay (4x3 thumbnails per page) ---- */
    if (ui->clip_panel) {
        int n = g_play_clip_n;
        if (n <= 0) { ui->clip_panel = 0; ui->clip_menu = 0; return AM_RES_NONE; }
        int sel = am_clampi(ui->clip_sel, 0, n - 1);
        if (ui->clip_menu) {
            /* Per-clip dropdown: 0=Open 1=Delete 2=Cancel. OK on Open = "second click plays". */
            if (key == 108)      { ui->clip_menu_sel = (ui->clip_menu_sel + 2) % 3; ui->tick_kind = 1; }
            else if (key == 103) { ui->clip_menu_sel = (ui->clip_menu_sel + 1) % 3; ui->tick_kind = 1; }
            else if (key == 28) {
                if (ui->clip_menu_sel == 0) {            /* Open / Play */
                    g_play_sel_idx = sel; ui->clip_sel = sel;
                    ui->clip_panel = 0; ui->clip_menu = 0; ui->tick_kind = 2;
                    snprintf(ui->action, sizeof ui->action, "play %d", g_play_clips[sel]);
                    am_toast(ui, "PLAYING RECORDING...");
                    return AM_RES_APPLY_CLOSE;
                } else if (ui->clip_menu_sel == 1) {     /* Delete */
                    snprintf(ui->action, sizeof ui->action, "play-del %d", g_play_clips[sel]);
                    for (int k = sel; k < n - 1; k++) g_play_clips[k] = g_play_clips[k + 1];
                    g_play_clip_n = n - 1;
                    ui->clip_menu = 0; ui->tick_kind = 2;
                    am_toast(ui, "RECORDING DELETED");
                    if (g_play_clip_n <= 0) { ui->clip_panel = 0; g_play_sel_idx = 0; ui->clip_sel = 0; }
                    else {
                        if (sel >= g_play_clip_n) sel = g_play_clip_n - 1;
                        ui->clip_sel = sel; g_play_sel_idx = sel; am_thumbs_sync(sel);
                    }
                    return AM_RES_APPLY;                 /* send play-del, keep gallery open */
                } else {                                 /* Cancel */
                    ui->clip_menu = 0; ui->tick_kind = 3;
                }
            }
            ui->clip_sel = sel;
            return AM_RES_NONE;
        }
        if (key == 106)      { sel = (sel + n - 1) % n; ui->tick_kind = 1; }
        else if (key == 105) { sel = (sel + 1) % n;     ui->tick_kind = 1; }
        else if (key == 108) { if (sel >= AM_CLIP_COLS) sel -= AM_CLIP_COLS; ui->tick_kind = 1; }
        else if (key == 103) {
            if (sel + AM_CLIP_COLS < n) sel += AM_CLIP_COLS;
            else if (sel / AM_CLIP_COLS < (n - 1) / AM_CLIP_COLS) sel = n - 1; /* short last row */
            ui->tick_kind = 1;
        } else if (key == 28) {
            g_play_sel_idx = sel;
            ui->clip_sel = sel;
            ui->clip_menu = 1; ui->clip_menu_sel = 0;    /* OK opens the per-clip dropdown */
            ui->tick_kind = 2;
            return AM_RES_NONE;
        }
        ui->clip_sel = sel;
        am_thumbs_sync(sel);
        return AM_RES_NONE;
    }

    /* ---- 2D 11x8 Channel Grid overlay ---- */
    if (ui->channel_panel) {
        if (key == 108)      { ui->chan_band = (ui->chan_band + 10) % 11; ui->tick_kind = 1; }
        else if (key == 103) { ui->chan_band = (ui->chan_band + 1) % 11;  ui->tick_kind = 1; }
        else if (key == 106) { ui->chan_ch = (ui->chan_ch + 7) % 8;       ui->tick_kind = 1; }
        else if (key == 105) { ui->chan_ch = (ui->chan_ch + 1) % 8;       ui->tick_kind = 1; }
        else if (key == 28) {
            s->band = ui->chan_band;
            s->channel = ui->chan_ch;
            s->freq_mhz = AM_BAND_FREQ[s->band][s->channel];
            ui->channel_panel = 0;
            ui->dirty = 1;
            ui->backend_dirty = 1;
            ui->tick_kind = 2;
            am_toast(ui, "CHANNEL TUNED");
            return AM_RES_APPLY;
        }
        return AM_RES_NONE;
    }
    if (ui->stats) return AM_RES_NONE;

    /* LEFT/RIGHT (106=LEFT, 105=RIGHT on G3) ignored everywhere in cascade
     * EXCEPT inline on AM_RK_SLIDER rows (e.g. BUZZER VOLUME)! */
    if (key == 105 || key == 106) {
        if (ui->depth == AM_DEPTH_SUB) {
            int cnt = 0;
            const int *rows_lr = am_cat_rows(ui->cat, &cnt);
            int sel_lr = am_clampi(ui->sub_row[ui->cat], 0, cnt - 1);
            if (rows_lr[sel_lr] == R_VOL_SLIDER) {
                int step = (key == 105) ? 10 : -10; /* 105=RIGHT (+), 106=LEFT (-) */
                int nv = am_clampi(s->sound_vol + step, 0, 100);
                if (nv != s->sound_vol) {
                    s->sound_vol = nv;
                    ui->dirty = 1;
                    ui->qol_dirty = 1;
                    ui->preview_pack = s->sound_pack;
                    ui->preview_vol  = s->sound_vol;
                    char msg[40];
                    if (s->sound_vol == 0) snprintf(msg, sizeof msg, "BUZZER VOLUME: MUTED");
                    else snprintf(msg, sizeof msg, "BUZZER VOLUME: %d%%", s->sound_vol);
                    am_toast(ui, msg);
                    return AM_RES_APPLY;
                }
            }
        }
        return AM_RES_NONE;
    }

    /* ---- Depth 0: Parent Category Rail ---- */
    if (ui->depth == AM_DEPTH_RAIL) {
        if (key == 108) {
            ui->cat = (ui->cat + AM_CAT_COUNT - 1) % AM_CAT_COUNT;
            ui->tick_kind = 1;
        } else if (key == 103) {
            ui->cat = (ui->cat + 1) % AM_CAT_COUNT;
            ui->tick_kind = 1;
        } else if (key == 28) {
            ui->depth = AM_DEPTH_SUB;
            ui->tick_kind = 2;
            if (ui->cat == AM_CAT_SYSTEM && !st->log_scanned)
                return AM_RES_SCAN_LOGS;
        }
        return AM_RES_NONE;
    }

    int count = 0;
    const int *rows = am_cat_rows(ui->cat, &count);
    int sel = am_clampi(ui->sub_row[ui->cat], 0, count - 1);
    int id = rows[sel];

    /* ---- Depth 1: Attached Submenu Drawer ---- */
    if (ui->depth == AM_DEPTH_SUB) {
        if (key == 108) {
            ui->sub_row[ui->cat] = (sel + count - 1) % count;
            ui->tick_kind = 1;
            return AM_RES_NONE;
        }
        if (key == 103) {
            ui->sub_row[ui->cat] = (sel + 1) % count;
            ui->tick_kind = 1;
            return AM_RES_NONE;
        }
        if (key == 28) {
            am_row_meta_t m = am_row_meta(id, s, st);
            ui->tick_kind = 2;
            if (m.kind == AM_RK_INFO) {
                am_toast(ui, "INFO ONLY");
                return AM_RES_NONE;
            }
            if (m.kind == AM_RK_CHOICE || m.kind == AM_RK_SLIDER) {
                int opt_n = am_pick_count(id, theme_count);
                if (opt_n <= 0) return AM_RES_NONE;
                ui->pick_idx = am_pick_current(id, s);
                if (id == R_THEME) ui->pick_orig_theme = s->theme_idx;
                ui->depth = AM_DEPTH_PICK;
                return AM_RES_NONE;
            }
            if (m.kind == AM_RK_TOGGLE) {
                switch (id) {
                case R_TOP_BAR:
                    s->banner ^= 1;
                    ui->dirty = 1; ui->backend_dirty = 1;
                    am_toast(ui, s->banner ? "TOP INFO BAR: SHOWN" : "TOP INFO BAR: HIDDEN");
                    return AM_RES_APPLY;
                case R_DJI_BEEPS:
                    s->dji_menu_beeps ^= 1;
                    ui->dirty = 1; ui->qol_dirty = 1;
                    am_toast(ui, s->dji_menu_beeps ? "DJI MENU BEEPS: ON" : "DJI MENU BEEPS: MUTED");
                    return AM_RES_APPLY;
                case R_DJI_WARNS:
                    s->dji_warnings ^= 1;
                    ui->dirty = 1; ui->qol_dirty = 1;
                    am_toast(ui, s->dji_warnings ? "DJI WARNINGS: ON" : "DJI WARNINGS: MUTED");
                    return AM_RES_APPLY;
                case R_ODJI_BEEPS:
                    s->odji_menu_beeps ^= 1;
                    ui->dirty = 1; ui->qol_dirty = 1;
                    am_toast(ui, s->odji_menu_beeps ? "djAI BEEPS: ON" : "djAI BEEPS: MUTED");
                    return AM_RES_APPLY;
                case R_NIGHT_STOCK:
                    s->night_stock_ui ^= 1;
                    ui->dirty = 1; ui->qol_dirty = 1;
                    am_toast(ui, s->night_stock_ui ? "STOCK DJI UI: NIGHT GREEN" : "STOCK DJI UI: NORMAL");
                    return AM_RES_APPLY;
                case R_MENU_SIDE:
                    s->menu_side ^= 1;
                    ui->dirty = 1;
                    am_toast(ui, s->menu_side ? "DOCKED TO RIGHT EDGE" : "DOCKED TO LEFT EDGE");
                    return AM_RES_APPLY;
                case R_STARTUP:
                    s->startup ^= 1;
                    ui->dirty = 1;
                    am_toast(ui, s->startup ? "STARTUP: REMEMBER MODE" : "STARTUP: ALWAYS DIGITAL");
                    return AM_RES_APPLY;
                }
                return AM_RES_NONE;
            }
            /* Actions */
            switch (id) {
            case R_MODE:
                if (st->armed) { am_toast(ui, "REFUSED: AIRCRAFT ARMED"); return AM_RES_NONE; }
                s->mode ^= 1;
                ui->dirty = 1;
                if (s->mode) {
                    ui->backend_dirty = 1;
                    am_toast(ui, "STARTING ANALOG FPV...");
                    return AM_RES_APPLY_CLOSE;
                } else {
                    snprintf(ui->action, sizeof ui->action, "set-mode digital");
                    am_toast(ui, "REVERTING TO DJI O4...");
                    return AM_RES_APPLY_CLOSE;
                }
            case R_DVR_REC:
                if (!s->mode) {
                    am_toast(ui, "START ANALOG FPV TO RECORD");
                    return AM_RES_NONE;
                }
                snprintf(ui->action, sizeof ui->action, "record-toggle");
                am_toast(ui, st->recording ? "DVR STOPPED (SAVED AVI)" : "DVR RECORDING TO SD...");
                return AM_RES_APPLY;
            case R_PLAY_CLIP:
                am_refresh_clips();
                if (g_play_clip_n <= 0) { am_toast(ui, "NO RECORDINGS ON SD"); return AM_RES_NONE; }
                am_open_clip_gallery(ui);
                return AM_RES_NONE;
            case R_PLAY_STOP:
                snprintf(ui->action, sizeof ui->action, "play-stop");
                am_toast(ui, "PLAYBACK STOPPED");
                return AM_RES_APPLY_CLOSE;
            case R_SEARCH:
                ui->scan_running = 1;
                ui->scan_start = now_ms;
                snprintf(ui->action, sizeof ui->action, "search %s",
                         s->scan_bands ? "common" : "all");
                am_toast(ui, "SCANNING 5.8 GHZ...");
                return AM_RES_APPLY;
            case R_CH_GRID:
                ui->channel_panel = 1;
                ui->chan_band = s->band;
                ui->chan_ch = s->channel;
                return AM_RES_NONE;
            case R_SILENT_PRESET:
                s->dji_menu_beeps = 0;
                s->dji_warnings = 1;
                s->odji_menu_beeps = 0;
                ui->dirty = 1; ui->qol_dirty = 1;
                am_toast(ui, "UI BEEPS MUTED - WARNINGS KEPT");
                return AM_RES_APPLY;
            case R_CLEAN_LOGS:
                am_toast(ui, "CLEANING INTERNAL LOGS...");
                return AM_RES_CLEAN_LOGS;
            case R_RESCAN_LOGS:
                am_toast(ui, "SCANNING INTERNAL LOGS...");
                return AM_RES_SCAN_LOGS;
            case R_STATS:
                ui->stats = 1;
                return AM_RES_NONE;
            case R_DIAG:
                snprintf(ui->action, sizeof ui->action, "capture");
                am_toast(ui, "DIAGNOSTIC CAPTURE QUEUED");
                return AM_RES_APPLY;
            }
        }
        return AM_RES_NONE;
    }

    /* ---- Depth 2: Column 3 Radio Picker ---- */
    if (ui->depth == AM_DEPTH_PICK) {
        int opt_n = am_pick_count(id, theme_count);
        if (opt_n <= 0) { ui->depth = AM_DEPTH_SUB; return AM_RES_NONE; }
        if (key == 108 || key == 103) {
            int step = (key == 103) ? 1 : (opt_n - 1);
            ui->pick_idx = (ui->pick_idx + step) % opt_n;
            ui->tick_kind = 1;
            if (id == R_THEME) {
                s->theme_idx = ui->pick_idx;
                s->theme[0] = 0;
                return AM_RES_THEME_PREV;
            }
            if (id == R_SOUND_PACK) {
                ui->preview_pack = ui->pick_idx;
                ui->preview_vol  = s->sound_vol > 0 ? s->sound_vol : 80;
                ui->tick_kind = 0; /* preview replaces generic move tick */
                return AM_RES_SOUND_PREV;
            }
            if (id == R_VOL_SLIDER) {
                ui->preview_pack = s->sound_pack;
                ui->preview_vol  = ui->pick_idx * 10;
                ui->tick_kind = 0;
                return AM_RES_SOUND_PREV;
            }
            return AM_RES_NONE;
        }
        if (key == 28) {
            int rc = am_apply_pick(id, ui->pick_idx, ui, s, theme_count);
            ui->depth = AM_DEPTH_SUB;
            ui->tick_kind = 2;
            return rc;
        }
    }
    return AM_RES_NONE;
}

/* ------------------------------------------------ surface helpers ------- */

static void am_capture_rects(const unsigned long *surf, int nsurf, int *have,
                             uint32_t **backup, const am_rect_t *p)
{
    for (int i = 0; i < nsurf; i++) {
        if (have[i]) continue;
        uint32_t *nb = realloc(backup[i], (size_t)p->w * p->h * 4);
        if (!nb) continue;
        backup[i] = nb;
        uint32_t *fb = (uint32_t *)surf[i];
        for (int j = 0; j < p->h; j++)
            memcpy(backup[i] + (long)j * p->w,
                   fb + (long)(p->y + j) * AM_FRAME_W + p->x,
                   (size_t)p->w * 4);
        have[i] = 1;
    }
}

static void am_restore_rects(const unsigned long *surf, int nsurf, int *have,
                             uint32_t **backup, const am_rect_t *p)
{
    for (int i = 0; i < nsurf; i++) {
        if (!have[i]) continue;
        uint32_t *fb = (uint32_t *)surf[i];
        for (int j = 0; j < p->h; j++)
            memcpy(fb + (long)(p->y + j) * AM_FRAME_W + p->x,
                   backup[i] + (long)j * p->w, (size_t)p->w * 4);
        have[i] = 0;
    }
}

static void am_blit_rect(uint32_t *canvas, const unsigned long *surf, int nsurf,
                         const int *have, const am_rect_t *p)
{
    size_t row = (size_t)p->w * sizeof(uint32_t);
    for (int i = 0; i < nsurf; i++) {
        if (!have[i]) continue;
        uint32_t *fb = (uint32_t *)surf[i];
        for (int j = 0; j < p->h; j++)
            memcpy(fb + (long)(p->y + j) * AM_FRAME_W + p->x,
                   canvas + (long)(p->y + j) * AM_FRAME_W + p->x, row);
    }
}

/* Exact-idempotent (f(f(x)) == f(x) bit-for-bit!) phosphor Night-Green filter
 * for DJI's stock ARGB8888 UI & flight OSD plane:
 *   - Leaves alpha==0 pixels untouched (live O4 video plane shows through clean)
 *   - Leaves bright red/amber critical warnings untouched
 *   - Maps every other UI/OSD pixel to (R=36*M/256, G=M, B=52*M/256), where
 *     M=max(R,G,B), so partial Embedded Wizard dirty-rect redraws never drift. */
static inline uint32_t am_night_tint_pixel(uint32_t px)
{
    uint32_t a = px >> 24;
    if (a == 0u) return px;
    uint32_t r = (px >> 16) & 0xffu;
    uint32_t g = (px >> 8)  & 0xffu;
    uint32_t b =  px        & 0xffu;
    if (r > 160u && r > g + 55u && r > b + 55u) return px;
    uint32_t m = r > g ? r : g;
    if (b > m) m = b;
    uint32_t nr = (m * 36u) >> 8;
    uint32_t nb = (m * 52u) >> 8;
    return (a << 24) | (nr << 16) | (m << 8) | nb;
}

static void am_night_tint_surface(uint32_t *fb, int w, int h)
{
    if (!fb || w <= 0 || h <= 0) return;
    long total = (long)w * (long)h;
    long i = 0;
#ifdef __ARM_NEON
    uint8x8_t v_zero = vdup_n_u8(0u);
    uint8x8_t v_r36  = vdup_n_u8(36u);
    uint8x8_t v_b52  = vdup_n_u8(52u);
    uint8x8_t v_160  = vdup_n_u8(160u);
    uint8x8_t v_55   = vdup_n_u8(55u);
    for (; i + 8 <= total; i += 8) {
        uint8x8x4_t p = vld4_u8((const uint8_t *)(fb + i));
        /* ARGB8888 little-endian memory order: [0]=B, [1]=G, [2]=R, [3]=A */
        uint8x8_t b = p.val[0], g = p.val[1], r = p.val[2], a = p.val[3];
        uint8x8_t nz_a = vcgt_u8(a, v_zero);
        uint8x8_t warn = vand_u8(vcgt_u8(r, v_160),
                                 vand_u8(vcgt_u8(r, vqadd_u8(g, v_55)),
                                         vcgt_u8(r, vqadd_u8(b, v_55))));
        uint8x8_t apply = vbic_u8(nz_a, warn);
        uint8x8_t m = vmax_u8(vmax_u8(r, g), b);
        uint8x8_t nr = vshrn_n_u16(vmull_u8(m, v_r36), 8);
        uint8x8_t nb = vshrn_n_u16(vmull_u8(m, v_b52), 8);
        p.val[0] = vbsl_u8(apply, nb, b);
        p.val[1] = vbsl_u8(apply, m,  g);
        p.val[2] = vbsl_u8(apply, nr, r);
        vst4_u8((uint8_t *)(fb + i), p);
    }
#endif
    for (; i < total; i++) fb[i] = am_night_tint_pixel(fb[i]);
}

int am_maps_find(const char *text, unsigned long *out, int max)
{
    const unsigned long want = (unsigned long)AM_FRAME_W * AM_FRAME_H * 4;
    int count = 0;
    const char *p = text;
    while (p && *p && count < max) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[1024];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        char *dash = strchr(line, '-');
        if (dash) {
            unsigned long start = strtoul(line, NULL, 16);
            unsigned long end = strtoul(dash + 1, NULL, 16);
            if (start && end > start && (end - start) == want &&
                strstr(line, "dmabuf")) {
                int dup = 0;
                for (int i = 0; i < count; i++)
                    if (out[i] == start) { dup = 1; break; }
                if (!dup) out[count++] = start;
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    return count;
}

/* ------------------------------------------------------------- runtime -- */

#ifndef ODJI_ANALOG_TEST

#include <pthread.h>
#include <dlfcn.h>
#include <linux/input.h>
#include <sys/ioctl.h>

static volatile int g_run;
static pthread_t g_thread;
static unsigned long g_surf[AM_MAX_SURF];
static int g_nsurf;
static uint32_t *g_backup[AM_MAX_SURF];
static int g_have[AM_MAX_SURF];
static uint32_t *g_canvas;
static am_theme_t g_theme;
static am_settings_t g_set;
static am_status_t g_st;
static am_ui_t g_ui;
static am_image_t g_bg;
static volatile int g_on;
static int g_pre_push_registered;
static int (*g_repush)(void);
static int (*g_sound_tick)(int);
static int (*g_sound_preview)(int, int, int);
static void (*g_oled_reload)(void);

static void am_detect_oled_100hz(void)
{
    int (*has_fn)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_has_100hz");
    if (has_fn) {
        g_has_oled_100hz = has_fn() ? 1 : 0;
        return;
    }
#ifdef __ANDROID__
    char dev[PROP_VALUE_MAX] = {0};
    if (__system_property_get("ro.product.device", dev) > 0 &&
        strcmp(dev, "e3t_zv902") == 0) {
        g_has_oled_100hz = 1;
        return;
    }
#endif
    g_has_oled_100hz = 0;
}
static long g_last_render, g_last_repush, g_last_scan, g_last_theme, g_last_status;
static am_rect_t g_panel;
static int g_panel_valid;
static time_t g_theme_mtime;
static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile unsigned long g_menu_rev = 1;
static unsigned long g_layer_rev = 0;
static am_rect_t g_layer_rect = {0, 0, 0, 0};

static void am_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(AM_LOG_FILE, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static long am_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int am_read_file(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t got = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[got] = 0;
    return (int)got;
}

static void am_write_atomic(const char *path, const char *content)
{
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    int ok = fputs(content, f) >= 0 && fflush(f) == 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok) { unlink(tmp); return; }
    if (rename(tmp, path) != 0) unlink(tmp);
}

static void am_write_conf(void)
{
    char buf[1536];
    am_settings_format(buf, sizeof buf, &g_set);
    am_write_atomic(AM_CONF_FILE, buf);
}

static void am_sync_qol_files(void)
{
    /* 1. Granular buzzer/alert audio policy + PWM volume + sound pack -> mod_sounds.so */
    char sbuf[160];
    snprintf(sbuf, sizeof sbuf, "menu=%d\nwarn=%d\nodji=%d\nvol=%d\npack=%d\n",
             g_set.dji_menu_beeps, g_set.dji_warnings, g_set.odji_menu_beeps,
             g_set.sound_vol, g_set.sound_pack);
    am_write_atomic(AM_SOUNDS_FILE, sbuf);

    /* 2. O4 Camera Calibration live-view banner policy -> mod_cal_hide.so */
    const char *cmode = (g_set.hide_cam_cal == 2) ? "always\n"
                      : (g_set.hide_cam_cal == 1) ? "auto=15\n"
                                                  : "off\n";
    am_write_atomic(AM_CAL_MODE, cmode);
    unlink(AM_CAL_FLAG);

    /* 3. System-wide Stock DJI UI/OSD Night Green tint flag */
    if (g_set.night_stock_ui) {
        int fd = open(AM_NIGHT_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) close(fd);
    } else {
        unlink(AM_NIGHT_FLAG);
    }

    /* 4. Custom home & screensaver wallpaper config -> mod_background.so */
    char bgbuf[384];
    char hline[160], iline[160];
    if (!g_set.home_bg[0] || !strcmp(g_set.home_bg, "stock"))
        snprintf(hline, sizeof hline, "home=stock");
    else
        snprintf(hline, sizeof hline, "home=%s/%s", AM_BG_DIR, g_set.home_bg);
    if (!g_set.idle_bg[0] || !strcmp(g_set.idle_bg, "stock"))
        snprintf(iline, sizeof iline, "idle=stock");
    else
        snprintf(iline, sizeof iline, "idle=%s/%s", AM_BG_DIR, g_set.idle_bg);
    snprintf(bgbuf, sizeof bgbuf, "%s\n%s\n", hline, iline);
    am_write_atomic(AM_BG_CONF, bgbuf);

    /* 5. G3-only OLED refresh / VSync Genlock setting -> mod_display_hook.so */
    if (g_has_oled_100hz) {
        char obuf[32];
        snprintf(obuf, sizeof obuf, "mode=%d\n", am_clampi(g_set.oled_hz_mode, 0, 2));
        am_write_atomic(AM_OLED_HZ_FILE, obuf);
        if (!g_oled_reload)
            g_oled_reload = (void (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_reload_oled_mode");
        if (g_oled_reload) g_oled_reload();
    }
}

static void am_append_cmd(const char *fmt, ...)
{
    struct stat st;
    if (stat(AM_CMD_FILE, &st) == 0 && st.st_size > 64 * 1024) {
        char old[256];
        snprintf(old, sizeof old, "%s.1", AM_CMD_FILE);
        rename(AM_CMD_FILE, old);
    }
    FILE *f = fopen(AM_CMD_FILE, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* Ask the daemon for a fresh clip list and wait for it (it replaces playlist.txt in one
 * step). The old list is removed first, so a clip recorded a moment ago is not missed. */
static void am_refresh_clips(void)
{
    int nn = 0;
    unlink(AM_DIR "/playlist.txt");
    am_append_cmd("play-list");
    for (int tries = 0; tries < 200; tries++) {
        FILE *f = fopen(AM_DIR "/playlist.txt", "r");
        if (f) {
            int v;
            while (nn < 256 && fscanf(f, "%d", &v) == 1) g_play_clips[nn++] = v;
            fclose(f);
            break;
        }
        usleep(5000);
    }
    /* Newest first: higher AnalG3N_NNNN numbers are more recent, so sort
     * descending -> the latest recordings sit at the top of the gallery. */
    for (int a = 0; a < nn - 1; a++)
        for (int b = a + 1; b < nn; b++)
            if (g_play_clips[b] > g_play_clips[a]) {
                int t = g_play_clips[a]; g_play_clips[a] = g_play_clips[b]; g_play_clips[b] = t;
            }
    g_play_clip_n = nn;
    if (g_play_sel_idx >= g_play_clip_n) g_play_sel_idx = g_play_clip_n > 0 ? g_play_clip_n - 1 : 0;
}

static void am_apply_actions(void)
{
    if (g_set.mode)
        am_append_cmd("set-mode analog band %s ch %d freq %d",
                      AM_BANDS[g_set.band], g_set.channel + 1, g_set.freq_mhz);
    else
        am_append_cmd("set-mode digital");
    am_append_cmd("set-standard %d", g_set.standard);
    am_append_cmd("set-vmode %d", g_set.video_mode);
    am_append_cmd("set-deinterlace %d", g_set.deinterlace);
    am_append_cmd("set-aspect %d", g_set.aspect);
    am_append_cmd("set-antenna %d", g_set.antenna);
    am_append_cmd("set-banner %d", g_set.banner ? 1 : 0);
    am_append_cmd("set-ant-hud %d", am_clampi(g_set.ant_hud, 0, 2));
    am_append_cmd("set-finetune %d", g_set.fine_tune == 99 ? 0 : g_set.fine_tune);
    am_append_cmd("set-gain %d", g_set.gain);
}

static int am_cmp_name(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void am_scan_themes(void)
{
    g_theme_count = 0;
    DIR *d = opendir(AM_THEME_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && g_theme_count < 16) {
            if (e->d_name[0] == '.') continue;
            char p[256];
            snprintf(p, sizeof p, "%s/%s/theme.json", AM_THEME_DIR, e->d_name);
            if (access(p, F_OK) == 0)
                snprintf(g_theme_names[g_theme_count++],
                         sizeof g_theme_names[0], "%s", e->d_name);
        }
        closedir(d);
    }
    if (g_theme_count == 0) {
        snprintf(g_theme_names[0], sizeof g_theme_names[0], "%s", AM_DEFAULT_THEME);
        g_theme_count = 1;
    }
    qsort(g_theme_names, (size_t)g_theme_count, sizeof g_theme_names[0], am_cmp_name);
    for (int i = 0; i < g_theme_count; i++) {
        char p[256], json[4096];
        snprintf(p, sizeof p, "%s/%s/theme.json", AM_THEME_DIR, g_theme_names[i]);
        am_theme_t tmp;
        am_theme_defaults(&tmp);
        if (am_read_file(p, json, sizeof json) > 0) am_theme_parse(json, &tmp);
        g_theme_swatches[i] = tmp.accent;
    }
    int idx = -1;
    for (int i = 0; i < g_theme_count; i++)
        if (!strcmp(g_theme_names[i], g_set.theme)) { idx = i; break; }
    if (idx < 0) {
        idx = 0;
        snprintf(g_set.theme, sizeof g_set.theme, "%s", g_theme_names[0]);
    }
    g_set.theme_idx = idx;
}

static int am_scan_backgrounds(void)
{
    g_bg_count = 0;
    snprintf(g_bg_names[g_bg_count++], sizeof g_bg_names[0], "stock");
    DIR *d = opendir(AM_BG_DIR);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && g_bg_count < AM_MAX_BGS) {
        if (e->d_name[0] == '.') continue;
        if (!lc_ends_with_ci(e->d_name, ".jpg") && !lc_ends_with_ci(e->d_name, ".jpeg"))
            continue;
        snprintf(g_bg_names[g_bg_count++], sizeof g_bg_names[0], "%s", e->d_name);
    }
    closedir(d);
    if (g_bg_count > 2)
        qsort(&g_bg_names[1], (size_t)(g_bg_count - 1), sizeof g_bg_names[0], am_cmp_name);
    int healed = 0;
    if (strcmp(g_set.home_bg, "stock") != 0) {
        int found = 0, def_found = 0;
        for (int i = 1; i < g_bg_count; i++) {
            if (!strcmp(g_bg_names[i], g_set.home_bg)) found = 1;
            if (!strcmp(g_bg_names[i], AM_DEFAULT_BG)) def_found = 1;
        }
        if (!found && def_found) {
            snprintf(g_set.home_bg, sizeof g_set.home_bg, "%s", AM_DEFAULT_BG);
            healed = 1;
        }
    }
    if (strcmp(g_set.idle_bg, "stock") != 0) {
        int found = 0;
        for (int i = 1; i < g_bg_count; i++)
            if (!strcmp(g_bg_names[i], g_set.idle_bg)) found = 1;
        if (!found) {
            snprintf(g_set.idle_bg, sizeof g_set.idle_bg, "stock");
            healed = 1;
        }
    }
    return healed;
}

static void am_load_theme(int idx)
{
    idx = am_clampi(idx, 0, g_theme_count > 0 ? g_theme_count - 1 : 0);
    char path[256], json[8192];
    snprintf(path, sizeof path, "%s/%s/theme.json", AM_THEME_DIR, g_theme_names[idx]);
    if (am_read_file(path, json, sizeof json) < 0) {
        am_theme_defaults(&g_theme);
        return;
    }
    am_theme_parse(json, &g_theme);
    snprintf(g_set.theme, sizeof g_set.theme, "%s", g_theme_names[idx]);
    g_set.theme_idx = idx;
    struct stat st;
    g_theme_mtime = stat(path, &st) == 0 ? st.st_mtime : 0;
}

static void *am_log_job_thread(void *arg)
{
    int do_clean = (int)(intptr_t)arg;
    lc_stats_t res;
    if (do_clean) lc_clean_dirs(LC_DEFAULT_DIRS, &res);
    else          lc_scan_dirs(LC_DEFAULT_DIRS, &res);

    lc_stats_t after = res;
    if (do_clean) lc_scan_dirs(LC_DEFAULT_DIRS, &after);

    pthread_mutex_lock(&g_state_mtx);
    g_st.log_files   = after.files;
    g_st.log_bytes   = after.bytes;
    g_st.log_scanned = 1;
    if (do_clean) {
        char sz[24], msg[80];
        am_fmt_bytes(res.bytes, sz, sizeof sz);
        if (res.files > 0)
            snprintf(msg, sizeof msg, "FREED %s (%lu FILES) - SD SAFE", sz, res.files);
        else
            snprintf(msg, sizeof msg, "INTERNAL LOGS ALREADY CLEAN");
        am_toast(&g_ui, msg);
        am_log("log-clean: removed=%lu bytes=%llu remaining=%llu",
               res.files, (unsigned long long)res.bytes, (unsigned long long)after.bytes);
    } else {
        char sz[24], msg[80];
        am_fmt_bytes(after.bytes, sz, sizeof sz);
        snprintf(msg, sizeof msg, "INTERNAL LOGS: %s (%lu FILES)", sz, after.files);
        am_toast(&g_ui, msg);
    }
    g_menu_rev++;
    pthread_mutex_unlock(&g_state_mtx);
    return NULL;
}

static void am_spawn_log_job(int do_clean)
{
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, am_log_job_thread, (void *)(intptr_t)do_clean) != 0)
        am_log("failed to spawn log job thread");
    pthread_attr_destroy(&attr);
}

static void am_handle_result(int r)
{
    if (r == AM_RES_SOUND_PREV) {
        if (g_sound_preview && g_ui.preview_vol > 0)
            g_sound_preview(g_ui.preview_pack, g_ui.preview_vol, 1);
        return;
    }
    if (g_ui.tick_kind && g_sound_tick && !(r == AM_RES_APPLY && g_ui.preview_vol > 0)) {
        int k = g_ui.tick_kind - 1; /* 0 move, 1 confirm, 2 back */
        g_sound_tick(k);
    }
    if (r == AM_RES_CLOSE) {
        unlink(AM_FLAG_ON);
        am_log("back -> close");
    } else if (r == AM_RES_THEME_PREV) {
        pthread_mutex_lock(&g_state_mtx);
        am_load_theme(g_set.theme_idx);
        g_menu_rev++;
        pthread_mutex_unlock(&g_state_mtx);
    } else if (r == AM_RES_APPLY || r == AM_RES_APPLY_CLOSE) {
        am_write_conf();
        if (g_ui.qol_dirty) {
            am_sync_qol_files();
            g_ui.qol_dirty = 0;
            if (g_ui.preview_vol > 0 && g_sound_preview) {
                g_sound_preview(g_ui.preview_pack, g_ui.preview_vol, 1);
                g_ui.preview_vol = 0;
            }
            if (g_repush) g_repush();
        }
        if (g_ui.action[0]) {
            am_append_cmd("%s", g_ui.action);
            g_ui.action[0] = 0;
        }
        if (g_ui.backend_dirty) {
            am_apply_actions();
            g_ui.backend_dirty = 0;
        }
        if (r == AM_RES_APPLY_CLOSE) {
            unlink(AM_FLAG_ON);
            am_log("apply -> close");
        }
    } else if (r == AM_RES_CLEAN_LOGS) {
        am_spawn_log_job(1);
    } else if (r == AM_RES_SCAN_LOGS) {
        am_spawn_log_job(0);
    }
}

static int am_scan_maps(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    size_t cap = 1 << 20, off = 0;
    char *buf = malloc(cap);
    if (!buf) { fclose(f); return 0; }
    for (;;) {
        if (off + 65536 > cap) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) break;
            buf = nb; cap *= 2;
        }
        size_t got = fread(buf + off, 1, 65536, f);
        off += got;
        if (got < 65536) break;
    }
    fclose(f);
    buf[off < cap ? off : cap - 1] = 0;
    g_nsurf = am_maps_find(buf, g_surf, AM_MAX_SURF);
    free(buf);
    return g_nsurf;
}

static void am_drop_backups(void)
{
    for (int i = 0; i < AM_MAX_SURF; i++) {
        free(g_backup[i]);
        g_backup[i] = NULL;
        g_have[i] = 0;
    }
    g_panel_valid = 0;
}

static void am_blit(void)
{
    if (!g_canvas || !g_on || g_nsurf <= 0 || !g_panel_valid) return;
    am_blit_rect(g_canvas, g_surf, g_nsurf, g_have, &g_panel);
}

static int am_live_analog_active(void)
{
    return (access("/tmp/odji-sdr-shm.bin", F_OK) == 0 ||
            access("/tmp/odji-sdr-canvas.bin", F_OK) == 0);
}

ODJI_MOD_API_EXPORT unsigned long odji_analog_menu_version(void)
{
    return g_on ? g_menu_rev : 0UL;
}

/* Pre-renders cascade into cached RGBA g_canvas ONLY when g_menu_rev changes,
 * then composites only the active bounding rect onto caller's cached RAM
 * framebuffer using branchless ARM64 NEON. */
ODJI_MOD_API_EXPORT int odji_analog_menu_composite_rect(uint32_t *fb, int stride,
                                                        int *out_x, int *out_y,
                                                        int *out_w, int *out_h)
{
    if (!fb || stride < AM_FRAME_W || !g_on || !g_canvas) return 0;
    pthread_mutex_lock(&g_state_mtx);
    if (!g_on) {
        pthread_mutex_unlock(&g_state_mtx);
        return 0;
    }
    unsigned long rev = g_menu_rev;
    if (g_layer_rev != rev) {
        am_rect_t r = am_effective_cascade_rect(&g_set, &g_ui, g_theme_count);
        if (g_layer_rect.w > 0 && g_layer_rect.h > 0) {
            int oy0 = g_layer_rect.y < 0 ? 0 : g_layer_rect.y;
            int oy1 = g_layer_rect.y + g_layer_rect.h > AM_FRAME_H ? AM_FRAME_H : g_layer_rect.y + g_layer_rect.h;
            int ox0 = g_layer_rect.x < 0 ? 0 : g_layer_rect.x;
            int ox1 = g_layer_rect.x + g_layer_rect.w > AM_FRAME_W ? AM_FRAME_W : g_layer_rect.x + g_layer_rect.w;
            if (ox1 > ox0) {
                for (int py = oy0; py < oy1; py++)
                    memset(g_canvas + (long)py * AM_FRAME_W + ox0, 0, (size_t)(ox1 - ox0) * 4u);
            }
        }
        for (int py = r.y; py < r.y + r.h; py++)
            memset(g_canvas + (long)py * AM_FRAME_W + r.x, 0, (size_t)r.w * 4u);
        am_draw(g_canvas, AM_FRAME_W, &g_theme, &g_set, &g_st, &g_ui, &g_bg, am_now_ms());
        g_layer_rect = r;
        g_layer_rev = rev;
    }
    am_rect_t r = g_layer_rect;
    int x0 = r.x < 0 ? 0 : r.x;
    int y0 = r.y < 0 ? 0 : r.y;
    int x1 = r.x + r.w > AM_FRAME_W ? AM_FRAME_W : r.x + r.w;
    int y1 = r.y + r.h > AM_FRAME_H ? AM_FRAME_H : r.y + r.h;
    if (out_x) *out_x = x0;
    if (out_y) *out_y = y0;
    if (out_w) *out_w = x1 - x0;
    if (out_h) *out_h = y1 - y0;
    for (int py = y0; py < y1; py++) {
        const uint32_t *src = g_canvas + (long)py * AM_FRAME_W;
        uint32_t *dst = fb + (long)py * stride;
        int px = x0;
#ifdef __ARM_NEON
        uint8x8_t v255_8 = vdup_n_u8(255u);
        uint16x8_t v255_16 = vdupq_n_u16(255u);
        for (; px + 8 <= x1; px += 8) {
            uint8x8x4_t s = vld4_u8((const uint8_t *)(src + px));
            uint8x8x4_t d = vld4_u8((const uint8_t *)(dst + px));
            uint8x8_t a  = s.val[3];
            uint8x8_t ia = vsub_u8(v255_8, a);
            uint8x8x4_t o;
            o.val[0] = vshrn_n_u16(vmlal_u8(vmlal_u8(v255_16, s.val[0], a), d.val[0], ia), 8);
            o.val[1] = vshrn_n_u16(vmlal_u8(vmlal_u8(v255_16, s.val[1], a), d.val[1], ia), 8);
            o.val[2] = vshrn_n_u16(vmlal_u8(vmlal_u8(v255_16, s.val[2], a), d.val[2], ia), 8);
            o.val[3] = v255_8;
            vst4_u8((uint8_t *)(dst + px), o);
        }
#endif
        for (; px < x1; px++) {
            uint32_t sv = src[px];
            uint32_t a = sv >> 24;
            uint32_t a256 = a + (a >> 7);
            uint32_t ia = 256u - a256;
            uint32_t d = dst[px];
            uint32_t rb = (((sv & 0x00ff00ffu) * a256 + (d & 0x00ff00ffu) * ia) >> 8) & 0x00ff00ffu;
            uint32_t g  = (((sv & 0x0000ff00u) * a256 + (d & 0x0000ff00u) * ia) >> 8) & 0x0000ff00u;
            dst[px] = 0xff000000u | rb | g;
        }
    }
    pthread_mutex_unlock(&g_state_mtx);
    return 1;
}

ODJI_MOD_API_EXPORT int odji_analog_menu_composite(uint32_t *fb, int stride)
{
    return odji_analog_menu_composite_rect(fb, stride, NULL, NULL, NULL, NULL);
}

static void am_pre_push(void)
{
    if (am_live_analog_active()) return;
    if (g_set.night_stock_ui && g_nsurf > 0) {
        for (int i = 0; i < g_nsurf; i++) {
            am_night_tint_surface((uint32_t *)g_surf[i], AM_FRAME_W, AM_FRAME_H);
        }
    }
    am_blit();
}

static int am_register_pre_push(void)
{
    typedef void (*set_fn)(void (*)(void));
    set_fn set = (set_fn)dlsym(RTLD_DEFAULT, "odji_display_hook_set_pre_push");
    if (!set) return -1;
    set(am_pre_push);
    g_repush = (int (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_repush");
    g_sound_tick = (int (*)(int))dlsym(RTLD_DEFAULT, "odji_sounds_menu_tick");
    g_sound_preview = (int (*)(int, int, int))dlsym(RTLD_DEFAULT, "odji_sounds_preview");
    g_oled_reload = (void (*)(void))dlsym(RTLD_DEFAULT, "odji_display_hook_reload_oled_mode");
    am_detect_oled_100hz();
    g_pre_push_registered = 1;
    am_log("pre-push hook registered (sound_tick=%p preview=%p oled_100hz=%d)",
           (void *)g_sound_tick, (void *)g_sound_preview, g_has_oled_100hz);
    return 0;
}

static void am_restore_all(const am_rect_t *p)
{
    am_restore_rects(g_surf, g_nsurf, g_have, g_backup, p);
}

static void am_capture_all(const am_rect_t *p)
{
    am_capture_rects(g_surf, g_nsurf, g_have, g_backup, p);
}

static unsigned long g_paint_rev = 0;

static void am_paint(int on, int was_on)
{
    if (am_live_analog_active()) {
        if (g_panel_valid) g_panel_valid = 0;
        g_paint_rev = 0;
        return;
    }
    pthread_mutex_lock(&g_state_mtx);
    am_rect_t p = am_effective_cascade_rect(&g_set, &g_ui, g_theme_count);
    if (on && g_nsurf > 0) {
        long now = am_now_ms();
        if (g_panel_valid && !am_same_rect(&g_panel, &p)) {
            am_restore_all(&g_panel);
            g_panel_valid = 0;
            g_paint_rev = 0;
        }
        if (!g_panel_valid) {
            g_panel = p;
            g_panel_valid = 1;
            g_paint_rev = 0;
        }
        am_capture_all(&g_panel);
        unsigned long rev = g_menu_rev;
        if (g_canvas && g_paint_rev != rev) {
            for (int j = 0; j < g_panel.h; j++) {
                uint32_t *row = g_canvas + (long)(g_panel.y + j) * AM_FRAME_W + g_panel.x;
                if (g_have[0] && g_backup[0])
                    memcpy(row, g_backup[0] + (long)j * g_panel.w, (size_t)g_panel.w * 4u);
                else
                    for (int i = 0; i < g_panel.w; i++) row[i] = 0xFF000000u;
            }
            am_draw(g_canvas, AM_FRAME_W, &g_theme, &g_set, &g_st, &g_ui, &g_bg, now);
            g_last_render = now;
            g_paint_rev = rev;
            g_layer_rev = 0;
            am_blit();
            if (g_repush) {
                g_repush();
                g_last_repush = now;
            }
        } else if (g_canvas && !g_pre_push_registered && now - g_last_render > 200) {
            am_blit();
            g_last_render = now;
        }
    } else if (!on && was_on) {
        if (g_panel_valid) {
            am_restore_all(&g_panel);
            g_panel_valid = 0;
        }
        g_paint_rev = 0;
        if (g_repush) g_repush();
    }
    pthread_mutex_unlock(&g_state_mtx);
}

static void *am_worker(void *arg)
{
    (void)arg;
    am_log("AnalG3N cascade worker start");
    int was_on = 0, fd0 = -1, fd2 = -1, fd3 = -1;
    long opened_ms = 0;
    while (g_run) {
        long ms = am_now_ms();
        if (ms - g_last_scan > 2000) {
            g_nsurf = am_scan_maps();
            g_last_scan = ms;
            if (!g_pre_push_registered) am_register_pre_push();
            if (!g_sound_tick)
                g_sound_tick = (int (*)(int))dlsym(RTLD_DEFAULT, "odji_sounds_menu_tick");
            if (!g_sound_preview)
                g_sound_preview = (int (*)(int, int, int))dlsym(RTLD_DEFAULT, "odji_sounds_preview");
        }
        int on = access(AM_FLAG_ON, F_OK) == 0;
        if (!on) g_on = 0;
        if (on && !was_on) {
            pthread_mutex_lock(&g_state_mtx);
            char buf[2048];
            if (am_read_file(AM_CONF_FILE, buf, sizeof buf) > 0)
                am_settings_parse(buf, &g_set);
            if (am_read_file(AM_STATUS, buf, sizeof buf) > 0)
                am_status_parse(buf, &g_st);
            int live_analog = am_live_analog_active();
            g_set.mode = live_analog ? 1 : 0;
            am_scan_themes();
            am_scan_backgrounds();
            am_load_theme(g_set.theme_idx);
            /* Live Analog mode: open directly inside ANALOG FPV submenu (with
             * parent rail visible & highlighted). Digital mode: open on Rail! */
            g_ui.cat = AM_CAT_ANALOG;
            g_ui.depth = live_analog ? AM_DEPTH_SUB : AM_DEPTH_RAIL;
            g_ui.channel_panel = 0;
            g_ui.clip_panel = 0;
            g_ui.stats = 0;
            g_ui.toast[0] = 0;
            if (access(AM_FLAG_GALLERY, F_OK) == 0) {
                /* sdr-view: BACK while a clip was playing -> straight back into the gallery */
                unlink(AM_FLAG_GALLERY);
                am_refresh_clips();
                if (g_play_clip_n > 0) {
                    g_ui.depth = AM_DEPTH_SUB;
                    am_open_clip_gallery(&g_ui);
                }
            }
            g_menu_rev++;
            g_on = 1;
            pthread_mutex_unlock(&g_state_mtx);
            opened_ms = ms;
            if (fd0 < 0) fd0 = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
            if (fd2 < 0) fd2 = open("/dev/input/event2", O_RDONLY | O_NONBLOCK);
            if (fd3 < 0) fd3 = open("/dev/input/event3", O_RDONLY | O_NONBLOCK);
            for (int k = 0; k < 3; k++) {
                int f = (k == 0) ? fd0 : (k == 1 ? fd2 : fd3);
                if (f < 0) continue;
                char junk[64];
                while (syscall(SYS_read, f, junk, sizeof junk) > 0) {}
            }
            am_log("menu open: theme=%s mode=%d depth=%d", g_theme.name, g_set.mode, g_ui.depth);
        }
        if (on && ms - g_last_status > 1000) {
            char sbuf[2048];
            if (am_read_file(AM_STATUS, sbuf, sizeof sbuf) > 0) {
                am_status_t next_st = g_st;
                am_status_parse(sbuf, &next_st);
                if (next_st.link != g_st.link ||
                    next_st.armed != g_st.armed ||
                    next_st.recording != g_st.recording ||
                    next_st.signal_db != g_st.signal_db ||
                    next_st.temp_c != g_st.temp_c ||
                    strcmp(next_st.scan_mask, g_st.scan_mask) != 0 ||
                    (g_ui.stats && next_st.frames != g_st.frames)) {
                    pthread_mutex_lock(&g_state_mtx);
                    g_st = next_st;
                    g_menu_rev++;
                    pthread_mutex_unlock(&g_state_mtx);
                }
            }
            g_last_status = ms;
        }
        if (on && ms - g_last_theme > 2000) {
            g_last_theme = ms;
            char p[256];
            snprintf(p, sizeof p, "%s/%s/theme.json", AM_THEME_DIR,
                     g_theme_names[am_clampi(g_set.theme_idx, 0, g_theme_count - 1)]);
            struct stat stt;
            if (stat(p, &stt) == 0 && stt.st_mtime != g_theme_mtime) {
                pthread_mutex_lock(&g_state_mtx);
                am_load_theme(g_set.theme_idx);
                g_menu_rev++;
                pthread_mutex_unlock(&g_state_mtx);
            }
        }
        if (on && g_ui.toast[0] && ms > g_ui.toast_until) {
            pthread_mutex_lock(&g_state_mtx);
            g_ui.toast[0] = 0;
            g_menu_rev++;
            pthread_mutex_unlock(&g_state_mtx);
        }
        if (on && g_ui.scan_running && ms > g_ui.scan_start + 8000) {
            pthread_mutex_lock(&g_state_mtx);
            g_ui.scan_running = 0;
            g_menu_rev++;
            pthread_mutex_unlock(&g_state_mtx);
        }
        if (on && g_ui.clip_panel && g_thumbs_missing > 0 && ms - g_last_thumb_poll > 300) {
            g_last_thumb_poll = ms;
            pthread_mutex_lock(&g_state_mtx);
            if (am_thumbs_sync(g_ui.clip_sel) > 0) g_menu_rev++;
            pthread_mutex_unlock(&g_state_mtx);
        }
        am_paint(on, was_on);
        was_on = on;

        if (on) {
            if (fd0 < 0) fd0 = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
            if (fd2 < 0) fd2 = open("/dev/input/event2", O_RDONLY | O_NONBLOCK);
            if (fd3 < 0) fd3 = open("/dev/input/event3", O_RDONLY | O_NONBLOCK);
            for (int k = 0; k < 3; k++) {
                int f = (k == 0) ? fd0 : (k == 1 ? fd2 : fd3);
                if (f < 0) continue;
                struct {
                    long sec, usec;
                    unsigned short type, code;
                    int value;
                } ev;
                while (syscall(SYS_read, f, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                    if (ev.type != 1) continue;
                    if (ev.code == 108 && (ms - opened_ms) < 400L) continue;
                    if (ev.code == 28  && (ms - opened_ms) < 280L) continue;
                    if (ev.value == 2 && !(ev.code == 103 || ev.code == 108 ||
                                           ev.code == 105 || ev.code == 106))
                        continue;
                    if (ev.value != 1 && ev.value != 2) continue;
                    pthread_mutex_lock(&g_state_mtx);
                    int r = am_input(&g_ui, &g_set, &g_st, ev.code, ms, g_theme_count);
                    g_menu_rev++;
                    pthread_mutex_unlock(&g_state_mtx);
                    am_handle_result(r);
                }
            }
        }
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    if (fd0 >= 0) close(fd0);
    if (fd2 >= 0) close(fd2);
    if (fd3 >= 0) close(fd3);
    return NULL;
}

static int am_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    g_canvas = calloc((size_t)AM_FRAME_W * AM_FRAME_H, sizeof(uint32_t));
    am_theme_defaults(&g_theme);
    am_settings_defaults(&g_set);
    am_status_defaults(&g_st);
    char buf[2048];
    int migrate_conf = 0;
    if (am_read_file(AM_CONF_FILE, buf, sizeof buf) > 0) {
        if (!am_find_key(buf, "bg_rev")) migrate_conf = 1;
        am_settings_parse(buf, &g_set);
    }
    am_scan_themes();
    if (am_scan_backgrounds()) migrate_conf = 1;
    am_load_theme(g_set.theme_idx);
    if (migrate_conf) am_write_conf();
    am_detect_oled_100hz();
    am_sync_qol_files();
    g_nsurf = am_scan_maps();
    am_log("init: AnalG3N v" AM_VERSION " themes=%d bgs=%d surfs=%d oled_100hz=%d",
           g_theme_count, g_bg_count, g_nsurf, g_has_oled_100hz);
    am_register_pre_push();
    if (!g_sound_tick)
        g_sound_tick = (int (*)(int))dlsym(RTLD_DEFAULT, "odji_sounds_menu_tick");
    if (!g_sound_preview)
        g_sound_preview = (int (*)(int, int, int))dlsym(RTLD_DEFAULT, "odji_sounds_preview");
    if (pthread_create(&g_thread, NULL, am_worker, NULL) != 0) {
        g_run = 0;
        return 1;
    }
    return 0;
}

static void am_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    pthread_join(g_thread, NULL);
    am_drop_backups();
    am_image_free(&g_bg);
    free(g_canvas);
    g_canvas = NULL;
    am_log("exit");
}

static int mod_init(void) { return am_start(); }
static void mod_exit(void) { am_stop(); }
static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb; (void)ud; (void)label;
    return 0;
}

static const odji_mod_t MOD = {
    .name = "analog-menu",
    .version = AM_VERSION,
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_register_menu,
};
ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void) { return &MOD; }
__attribute__((constructor)) static void am_ctor(void)
{
    const char *a = getenv("ODJI_ANALOG_AUTOSTART");
    if (a && a[0] == '1') am_start();
}
ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *, const char *))
{
    (void)loader_dlsym;
    return am_start();
}

#endif /* !ODJI_ANALOG_TEST */
