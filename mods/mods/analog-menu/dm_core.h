/*
 * dm_core.h — what the djAI menu knows, and what a key press does to it.
 *
 * No drawing and no files in here, so all of it runs on a PC in the tests.
 * The menu is a list of pages; a page is a list of items; an item is either
 * something to do, a switch, a choice from a list, or a level.
 *
 * License: MIT.
 */
#ifndef DM_CORE_H
#define DM_CORE_H

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dm_lang.h"

/* ------------------------------------------------------------- channels -- */

#define DM_BANDS 11
#define DM_ACCENT_N 5      /* accent colours to pick from (Look > Colours) */
#define DM_CHANS 8

/* Order and letters are what the receiver program expects after "band". */
static const char DM_BAND_LETTER[DM_BANDS] = { 'A','B','E','F','R','L','D','U','O','H','X' };
static const char *const DM_BAND_NAME[DM_BANDS] = {
    "Boscam A", "Boscam B", "Boscam E", "Fatshark", "Raceband", "Lowband",
    "D band", "U band", "O band", "H band", "X band"
};
static const unsigned short DM_MHZ[DM_BANDS][DM_CHANS] = {
    { 5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725 },
    { 5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866 },
    { 5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945 },
    { 5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880 },
    { 5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917 },
    { 5333, 5373, 5413, 5453, 5493, 5533, 5573, 5613 },
    { 5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621 },
    { 5325, 5348, 5371, 5394, 5417, 5440, 5463, 5486 },
    { 5474, 5492, 5510, 5528, 5546, 5564, 5582, 5600 },
    { 5653, 5703, 5753, 5803, 5853, 5903, 5953, 6003 },
    { 4990, 5020, 5050, 5080, 5110, 5140, 5170, 5200 }
};

static int dm_limit(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* ------------------------------------------------------------- settings -- */

#define DM_WALL_DEFAULT "djai_sharkskin.jpg"

typedef struct {
    /* shared with the receiver program and the boot script */
    int analog;            /* 1 = analog is (or was last) on */
    int band, chan;        /* 0-based */
    int vmode;             /* 0 colour, 1 fast black and white, 2 raw colour */
    int wide;              /* 0 = 4:3, 1 = 16:9 */
    int antenna;           /* receiver value: 0 auto, 1 left, 2 right, 5 both */
    int standard;          /* 0 auto, 1 NTSC, 2 PAL */
    int fine;              /* -2 .. +2 */
    int infobar;           /* line of text at the top of the picture */
    int osd_rec;           /* 1 = the info line and REC go into clips and the shared picture too */
    int ant_hud;           /* 0 off, 1 left, 2 right */
    int startup;           /* 0 = DJI O4, 1 = like last time */
    int lang;              /* 0 = like DJI, else 1 + DM_LANG_ */
    int share;             /* DM_SHARE_: how the picture is shared; not saved, read back from
                            * what really runs (a power cycle never opens a hotspot by itself) */
    /* ours */
    int gain;              /* 0 auto, 1 low, 2 medium, 3 high, 4 max */
    int scan_all;          /* 0 = the 48 usual channels, 1 = all 88 */
    int auto_rec;
    int clip_grid;         /* My clips: 0 = a list with one preview, 1 = all previews */
    int oled;              /* Goggles 3 screen: 0 = 60 Hz, 1 = 100 Hz, 2 = 100 Hz synced */
    int beep_menu, beep_dji, warn_dji;
    int volume;            /* 0 .. 100 */
    int tone;              /* 0 .. 5 */
    int opacity;           /* 20 .. 100 */
    int tint;              /* accent colour, see DM_ACCENT in dm_paint.h */
    int side;              /* 0 = sidebar left, 1 = right */
    int cal_banner;        /* O4 calibration notice: 0 show, 1 hide after 15 s, 2 never show */
    char wall_home[64], wall_idle[64];
    int radio;             /* not saved: the radio is switched to analog (picture on or not) */
} dm_cfg_t;

typedef struct {
    const char *key;
    size_t at;
    int lo, hi, start;
} dm_field_t;

#define DM_F(key, member, lo, hi, start) { key, offsetof(dm_cfg_t, member), lo, hi, start }
static const dm_field_t DM_FIELDS[] = {
    DM_F("mode",            analog,     0, 1, 0),
    DM_F("channel",         chan,       0, 7, 0),
    DM_F("video_mode",      vmode,      0, 2, 0),
    DM_F("aspect",          wide,       0, 1, 0),
    DM_F("antenna",         antenna,    0, 5, 0),
    DM_F("standard",        standard,   0, 2, 0),
    DM_F("finetune",        fine,      -2, 2, 0),
    DM_F("banner",          infobar,    0, 1, 1),
    DM_F("osd_rec",         osd_rec,    0, 1, 0),
    DM_F("ant_hud",         ant_hud,    0, 2, 0),
    DM_F("startup",         startup,    0, 1, 0),
    DM_F("menu_lang",       lang,       0, DM_LANG_N, 0),
    DM_F("gain",            gain,       0, 4, 0),
    DM_F("scan_bands",      scan_all,   0, 1, 0),
    DM_F("auto_rec",        auto_rec,   0, 1, 0),
    DM_F("clip_view",       clip_grid,  0, 1, 0),
    DM_F("oled_hz_mode",    oled,       0, 2, 1),   /* fixed 100 Hz: the synced mode retimes the panel every few seconds, bars in the analog picture */
    DM_F("odji_menu_beeps", beep_menu,  0, 1, 1),
    DM_F("dji_menu_beeps",  beep_dji,   0, 1, 1),
    DM_F("dji_warnings",    warn_dji,   0, 1, 1),
    DM_F("sound_vol",       volume,     0, 100, 60),
    DM_F("sound_pack",      tone,       0, 5, 1),
    DM_F("menu_opacity",    opacity,    20, 100, 90),
    DM_F("menu_tint",       tint,       0, DM_ACCENT_N - 1, 0),
    DM_F("menu_side",       side,       0, 1, 0),
    DM_F("hide_cam_cal",    cal_banner, 0, 2, 1),
};
#define DM_FIELD_N ((int)(sizeof DM_FIELDS / sizeof DM_FIELDS[0]))

static int *dm_field_ptr(dm_cfg_t *c, const dm_field_t *f) { return (int *)((char *)c + f->at); }

static void dm_cfg_reset(dm_cfg_t *c)
{
    memset(c, 0, sizeof *c);
    for (int i = 0; i < DM_FIELD_N; i++) *dm_field_ptr(c, &DM_FIELDS[i]) = DM_FIELDS[i].start;
    c->band = 4;                       /* Raceband 1 */
    snprintf(c->wall_home, sizeof c->wall_home, "%s", DM_WALL_DEFAULT);
    snprintf(c->wall_idle, sizeof c->wall_idle, "%s", DM_WALL_DEFAULT);
}

static int dm_mhz(const dm_cfg_t *c) { return DM_MHZ[c->band][c->chan]; }

/* Walk "key=value" lines. Returns the start of the next line, or NULL at the end. */
static const char *dm_next_line(const char *p, char *key, size_t kn, char *val, size_t vn)
{
    while (*p == '\n' || *p == '\r' || *p == ' ') p++;
    if (!*p) return NULL;
    size_t k = 0, v = 0;
    while (*p && *p != '=' && *p != '\n') { if (k + 1 < kn) key[k++] = *p; p++; }
    key[k] = 0;
    if (*p == '=') {
        p++;
        while (*p && *p != '\n' && *p != '\r') { if (v + 1 < vn) val[v++] = *p; p++; }
    }
    val[v] = 0;
    return p;
}

/* A wallpaper is a plain file name; anything else falls back to ours. */
static void dm_take_wall(char *dst, size_t n, const char *v)
{
    if (!v[0] || strchr(v, '/') || !strcmp(v, "stock")) v = DM_WALL_DEFAULT;
    snprintf(dst, n, "%s", v);
}

static void dm_cfg_read(const char *text, dm_cfg_t *c)
{
    char key[32], val[96];
    const char *p = text;
    int mhz = 0;
    while ((p = dm_next_line(p, key, sizeof key, val, sizeof val)) != NULL) {
        if (!strcmp(key, "freq_mhz")) { mhz = atoi(val); continue; }
        if (!strcmp(key, "band")) {
            for (int b = 0; b < DM_BANDS; b++)
                if (DM_BAND_LETTER[b] == val[0]) c->band = b;
            continue;
        }
        if (!strcmp(key, "home_bg")) { dm_take_wall(c->wall_home, sizeof c->wall_home, val); continue; }
        if (!strcmp(key, "idle_bg")) { dm_take_wall(c->wall_idle, sizeof c->wall_idle, val); continue; }
        for (int i = 0; i < DM_FIELD_N; i++) {
            const dm_field_t *f = &DM_FIELDS[i];
            if (strcmp(key, f->key)) continue;
            char *end = NULL;
            long n = strtol(val, &end, 10);
            if (end != val && n >= f->lo && n <= f->hi) *dm_field_ptr(c, f) = (int)n;
            break;
        }
    }
    /* The receiver tunes to freq_mhz when it is there, so the menu does too:
     * same band first, then any band. */
    if (mhz && dm_mhz(c) != mhz) {
        int hit = 0;
        for (int k = 0; k < DM_CHANS && !hit; k++)
            if (DM_MHZ[c->band][k] == mhz) { c->chan = k; hit = 1; }
        for (int b = 0; b < DM_BANDS && !hit; b++)
            for (int k = 0; k < DM_CHANS && !hit; k++)
                if (DM_MHZ[b][k] == mhz) { c->band = b; c->chan = k; hit = 1; }
    }
    c->opacity -= c->opacity % 10;
    c->volume -= c->volume % 10;
    if (c->antenna == 3 || c->antenna == 4) c->antenna = 0;
}

static int dm_cfg_write(char *out, size_t n, const dm_cfg_t *c)
{
    dm_cfg_t copy = *c;
    int len = snprintf(out, n, "band=%c\nfreq_mhz=%d\n", DM_BAND_LETTER[c->band], dm_mhz(c));
    for (int i = 0; i < DM_FIELD_N && (size_t)len < n; i++)
        len += snprintf(out + len, n - (size_t)len, "%s=%d\n", DM_FIELDS[i].key,
                        *dm_field_ptr(&copy, &DM_FIELDS[i]));
    if ((size_t)len < n)
        len += snprintf(out + len, n - (size_t)len, "home_bg=%s\nidle_bg=%s\nbg_rev=3\n",
                        c->wall_home, c->wall_idle);
    return len;
}

/* --------------------------------------------------------------- status -- */

/* What the receiver program reports once a second. */
typedef struct {
    int link;              /* a picture signal is there */
    int dbm;
    int recording;
    int bw;                /* receiver bandwidth in MHz: 10 or 20 */
    int scans;             /* counts finished scans, -1 = not reported */
    int radio;             /* the radio is switched to analog */
    int scan_band, scan_chan;
    unsigned char found[DM_BANDS];   /* one bit per channel the last scan saw */
} dm_status_t;

static void dm_status_reset(dm_status_t *s)
{
    memset(s, 0, sizeof *s);
    s->dbm = -99;
    s->bw = 20;
    s->scans = -1;
    s->scan_band = s->scan_chan = -1;
}

static int dm_hex(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static void dm_status_read(const char *text, dm_status_t *s)
{
    char key[32], val[96];
    const char *p = text;
    while ((p = dm_next_line(p, key, sizeof key, val, sizeof val)) != NULL) {
        int n = atoi(val);
        if (!strcmp(key, "link")) s->link = n != 0;
        else if (!strcmp(key, "signal_db")) s->dbm = n;
        else if (!strcmp(key, "recording")) s->recording = n != 0;
        else if (!strcmp(key, "rx_bw_mhz")) s->bw = n == 10 ? 10 : 20;
        else if (!strcmp(key, "scan_seq")) s->scans = n;
        else if (!strcmp(key, "radio_analog")) s->radio = n != 0;
        else if (!strcmp(key, "tuned_band")) s->scan_band = n;
        else if (!strcmp(key, "tuned_ch")) s->scan_chan = n;
        else if (!strcmp(key, "scan_mask")) {
            /* 22 hex digits; the last digit holds band 0, channels 0-3 */
            size_t len = strlen(val);
            memset(s->found, 0, sizeof s->found);
            for (size_t i = 0; i < len && i < 2 * DM_BANDS; i++) {
                int h = dm_hex(val[len - 1 - i]);
                if (h > 0) s->found[i / 2] |= (unsigned char)(h << (4 * (i % 2)));
            }
        }
    }
}

static int dm_found(const dm_status_t *s, int band, int chan)
{
    return (s->found[band] >> chan) & 1;
}

/* ---------------------------------------------------------------- items -- */

enum {
    DM_FLY, DM_RECORD, DM_VIDEO, DM_PICTURE, DM_SOUND, DM_LOOK, DM_SYSTEM,
    DM_PAGE_N,
    DM_HOME = DM_PAGE_N        /* the last line of the sidebar */
};
static const char *const DM_PAGE_NAME[DM_PAGE_N] = {
    "Fly", "Record", "Video", "Picture", "Sound", "Look", "System"
};

/* Sharing the analog picture: where it goes. */
enum { DM_SHARE_OFF, DM_SHARE_CABLE, DM_SHARE_HOTSPOT, DM_SHARE_JOIN, DM_SHARE_N };
static const char *const DM_SHARE_WORD[DM_SHARE_N] = { "off", "cable", "hotspot", "join" };

enum {
    I_GO, I_SCAN, I_REC, I_BAND, I_CHAN, I_GRID,
    I_AUTOREC, I_OSDREC, I_CLIPS, I_CLIPVIEW,
    I_SCREEN, I_SHARE, I_WATCH, I_HOTSPOT,
    I_VMODE, I_ASPECT, I_ANTENNA, I_GAIN, I_STANDARD, I_BW, I_FINE, I_SCANSET,
    I_INFOBAR, I_ANTHUD, I_OLED,
    I_BEEP_MENU, I_BEEP_DJI, I_WARN_DJI, I_VOLUME, I_TONE,
    I_OPACITY, I_TINT, I_WALL_HOME, I_WALL_IDLE, I_SIDE,
    I_LANG, I_STARTUP, I_CALBANNER, I_REMOVE, I_ABOUT
};

enum { K_DO, K_SWITCH, K_PICK, K_LEVEL, K_NOTE };

#define DM_WALL_MAX 16
#define DM_CLIP_MAX 256
/* My clips as all previews: 4 across, 3 down, scrolled a row at a time. */
#define DM_GRID_COLS 4
#define DM_GRID_ROWS 3
#define DM_GRID_N (DM_GRID_COLS * DM_GRID_ROWS)

/* The radio: what the receiver program is doing with it right now. */
enum { DM_RADIO_IDLE, DM_RADIO_SETUP, DM_RADIO_BACK, DM_RADIO_READY, DM_RADIO_FAIL };
typedef struct {
    int state;                         /* DM_RADIO_ */
    int pct;                           /* 0 .. 100 */
} dm_radio_t;

/* A running channel scan. */
typedef struct {
    int on;
    int done, total;                   /* channels looked at, of how many */
    int band, chan;                    /* the one being looked at */
    int best_band, best_chan, best_dbm;
} dm_scan_t;

/* What the open menu waits for. */
enum { DM_WAIT_NONE, DM_WAIT_PICTURE, DM_WAIT_SCREEN };

/* What the window shows. */
enum { DM_SHOW_NONE, DM_SHOW_MENU, DM_SHOW_RADIO, DM_SHOW_SCAN };

/* Things only the goggles can tell: found at run time, faked in the tests. */
typedef struct {
    int has_oled;                      /* Goggles 3 screen with 100 Hz */
    int wall_n;
    char wall[DM_WALL_MAX][64];
    int clip_n;
    int clip[DM_CLIP_MAX];             /* clip numbers, newest first */
    const unsigned short *thumb;       /* 240 x 135 RGB565 of the chosen clip, or NULL */
    unsigned thumb_ms;                 /* its length */
    int grid_clip[DM_GRID_N];          /* all previews: the clip number each slot holds */
    const unsigned short *grid[DM_GRID_N];   /* ... its preview, NULL while not made yet */
    unsigned grid_ms[DM_GRID_N];       /* ... and its length */
    int removal;                       /* see DM_RM_ */
    dm_radio_t radio;
    dm_scan_t scan;
    int show;                          /* DM_SHOW_ */
    int pulse;                         /* 0 .. 255, the breathing of the big wordmark */
    int scan_asked;                    /* a scan was started from the menu and is not over */
    int scan_from_dji;                 /* ... from the DJI home: stopping it goes back there */
    int stopping;                      /* Back was pressed, the scan is being stopped */
    const uint32_t *wall_px;           /* the home wallpaper, 1920 x 1080, or NULL */
    int sd_gb;                         /* free on the SD card, -1 = no card */
    int sd_min;                        /* ... as minutes of recording, -1 = not known */
    int battery;                       /* goggles battery in %, -1 = not known */
    int dji_lang;                      /* the language set in DJI O4, as DM_LANG_ */
    struct {                           /* sharing as it really runs (share.state, cast.state) */
        int mode;                      /* DM_SHARE_ */
        int busy;                      /* being switched right now */
        int viewers;
        int port;                      /* where the picture server listens (80: no need to type it) */
        char ip[40], ssid[40], psk[24], error[40];
    } share;
    int video;                         /* the analog picture really runs */
    int waiting;                       /* see DM_WAIT_: the menu stays open meanwhile, no extra screen */
    int app;                           /* the djAI app on the computer is there (cable) and listens */
} dm_env_t;

/* The receiver's radio file: "STATE|PCT|LINE1|LINE2". Returns 1 if it says something. */
static int dm_radio_read(const char *text, dm_radio_t *r)
{
    char state[16];
    int n = 0;
    r->state = DM_RADIO_IDLE;
    r->pct = 0;
    while (text[n] && text[n] != '|' && n < (int)sizeof state - 1) { state[n] = text[n]; n++; }
    state[n] = 0;
    if (text[n] != '|') return 0;
    const char *rest = text + n + 1;
    r->pct = dm_limit(atoi(rest), 0, 100);
    if (!strcmp(state, "SETUP")) r->state = DM_RADIO_SETUP;
    else if (!strcmp(state, "REVERT")) r->state = DM_RADIO_BACK;
    else if (!strcmp(state, "ERROR")) r->state = DM_RADIO_FAIL;
    else if (!strcmp(state, "DONE")) r->state = strstr(rest, "STOCK") ? DM_RADIO_BACK : DM_RADIO_READY;
    else return 0;
    if (r->state == DM_RADIO_READY) r->pct = 100;
    return 1;
}

/* The scan file: "done total band chan best_band best_chan best_dbm". */
static int dm_scan_read(const char *text, dm_scan_t *sc)
{
    int v[7];
    memset(sc, 0, sizeof *sc);
    if (sscanf(text, "%d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) != 7)
        return 0;
    if (v[1] <= 0 || v[1] > DM_BANDS * DM_CHANS) return 0;
    sc->on = 1;
    sc->done = dm_limit(v[0], 0, v[1]);
    sc->total = v[1];
    sc->band = dm_limit(v[2], 0, DM_BANDS - 1);
    sc->chan = dm_limit(v[3], 0, DM_CHANS - 1);
    sc->best_band = dm_limit(v[4], 0, DM_BANDS - 1);
    sc->best_chan = dm_limit(v[5], 0, DM_CHANS - 1);
    sc->best_dbm = dm_limit(v[6], -120, 0);
    return 1;
}

/* How far "Remove djAI" has got. */
enum { DM_RM_NONE, DM_RM_WORKING, DM_RM_GONE, DM_RM_OFF };

/* The name of a sidebar line. The last one leaves analog, so it says so while the
 * radio is analog (DJI O4 digital needs it switched back). */
static const char *dm_page_name(int page, const dm_cfg_t *c)
{
    if (page == DM_HOME) return c->analog || c->radio ? "Back to DJI O4" : "DJI O4 home";
    return DM_PAGE_NAME[page];
}

/* The lines of a page. Leaving analog is only in the sidebar, so "Start analog"
 * shows only while analog is off. */
static int dm_page_items(int page, const dm_cfg_t *c, const dm_env_t *env, int *out)
{
    static const int fly[]     = { I_GO, I_SCAN, I_REC, I_BAND, I_CHAN, I_GRID, -1 };
    static const int record[]  = { I_REC, I_AUTOREC, I_OSDREC, I_CLIPS, I_CLIPVIEW, -1 };
    static const int video[]   = { I_SCREEN, I_SHARE, I_WATCH, I_HOTSPOT, -1 };
    static const int picture[] = { I_VMODE, I_ASPECT, I_ANTENNA, I_GAIN, I_STANDARD, I_BW,
                                   I_FINE, I_SCANSET, I_INFOBAR, I_ANTHUD, I_OLED, -1 };
    static const int sound[]   = { I_BEEP_MENU, I_VOLUME, I_TONE, I_BEEP_DJI, I_WARN_DJI, -1 };
    static const int look[]    = { I_OPACITY, I_TINT, I_WALL_HOME, I_WALL_IDLE, I_SIDE, -1 };
    static const int sys[]     = { I_LANG, I_STARTUP, I_CALBANNER, I_REMOVE, I_ABOUT, -1 };
    static const int *const all[DM_PAGE_N] = { fly, record, video, picture, sound, look, sys };
    int n = 0;
    if (page < 0 || page >= DM_PAGE_N) return 0;
    for (const int *p = all[page]; *p >= 0; p++) {
        if (*p == I_OLED && !env->has_oled) continue;
        if (*p == I_WATCH && !c->share && !env->share.mode) continue;
        if (*p == I_HOTSPOT && (env->share.mode != DM_SHARE_HOTSPOT || !env->share.ssid[0])) continue;
        out[n++] = *p;
    }
    return n;
}

static int dm_kind(int item)
{
    switch (item) {
    case I_GO: case I_SCAN: case I_REC: case I_GRID: case I_SCREEN: case I_CLIPS: case I_REMOVE:
        return K_DO;
    case I_AUTOREC: case I_OSDREC: case I_INFOBAR: case I_BEEP_MENU: case I_BEEP_DJI: case I_WARN_DJI:
        return K_SWITCH;
    case I_VOLUME: case I_OPACITY: return K_LEVEL;
    case I_ABOUT: case I_WATCH: case I_HOTSPOT: return K_NOTE;
    default: return K_PICK;
    }
}

static const char *dm_title(int item, const dm_cfg_t *c, const dm_status_t *s)
{
    switch (item) {
    case I_GO:        return c->analog ? "Back to the picture" : "Start analog";
    case I_SCAN:      return "Scan and lock";
    case I_REC:       return s->recording ? "Stop recording" : "Record now";
    case I_BAND:      return "Band";
    case I_CHAN:      return "Channel";
    case I_GRID:      return "All channels";
    case I_SCREEN:    return "Computer screen";
    case I_AUTOREC:   return "Record by itself";
    case I_CLIPS:     return "My clips";
    case I_CLIPVIEW:  return "My clips shown as";
    case I_VMODE:     return "Picture mode";
    case I_ASPECT:    return "Shape";
    case I_ANTENNA:   return "Antenna";
    case I_GAIN:      return "Receiver gain";
    case I_STANDARD:  return "TV standard";
    case I_BW:        return "Receiver width";
    case I_FINE:      return "Fine tune";
    case I_SCANSET:   return "Scan covers";
    case I_INFOBAR:   return "Info line on top";
    case I_OSDREC:    return "Info line in clips";
    case I_ANTHUD:    return "Antenna display";
    case I_OLED:      return "Screen refresh";
    case I_BEEP_MENU: return "Menu beeps";
    case I_BEEP_DJI:  return "DJI beeps";
    case I_WARN_DJI:  return "DJI warning tones";
    case I_VOLUME:    return "Volume";
    case I_TONE:      return "Beep sound";
    case I_OPACITY:   return "Window on home";
    case I_TINT:      return "Colours";
    case I_WALL_HOME: return "Home wallpaper";
    case I_WALL_IDLE: return "Idle wallpaper";
    case I_SIDE:      return "Sidebar";
    case I_LANG:      return "Language";
    case I_STARTUP:   return "After power on";
    case I_CALBANNER: return "O4 calibration notice";
    case I_REMOVE:    return "Remove djAI";
    case I_ABOUT:     return "djAI menu";
    case I_SHARE:     return "Share my picture";
    case I_WATCH:     return "Watch it at";
    case I_HOTSPOT:   return "WiFi name and password";
    }
    return "";
}

static const int DM_ANT_VALUE[4] = { 0, 5, 1, 2 };

/* The language the menu shows: the one chosen, or the one DJI O4 is set to. */
static void dm_lang_use(const dm_cfg_t *c, const dm_env_t *env)
{
    g_dm_lang = c->lang > 0 && c->lang <= DM_LANG_N ? c->lang - 1
              : env->dji_lang >= 0 && env->dji_lang < DM_LANG_N ? env->dji_lang : DM_LANG_EN;
}

/* How many options an item has. */
static int dm_count(int item, const dm_env_t *env)
{
    switch (item) {
    case I_BAND:      return DM_BANDS;
    case I_CHAN:      return DM_CHANS;
    case I_VMODE:     return 3;
    case I_ANTENNA:   return 4;
    case I_GAIN:      return 5;
    case I_STANDARD:  return 3;
    case I_FINE:      return 5;
    case I_ANTHUD:    return 3;
    case I_OLED:      return 3;
    case I_TONE:      return 6;
    case I_TINT:      return DM_ACCENT_N;
    case I_CALBANNER: return 3;
    case I_LANG:      return DM_LANG_N + 1;
    case I_VOLUME:    return 11;
    case I_OPACITY:   return 9;
    case I_WALL_HOME: case I_WALL_IDLE: return env->wall_n > 0 ? env->wall_n : 1;
    case I_ABOUT:     return 1;
    case I_SHARE:     return DM_SHARE_N;
    case I_WATCH: case I_HOTSPOT: return 1;
    default:          return 2;
    }
}

static int dm_wall_index(const dm_env_t *env, const char *name)
{
    for (int i = 0; i < env->wall_n; i++)
        if (!strcmp(env->wall[i], name)) return i;
    return 0;
}

/* All previews: the first clip on screen, so that the chosen one is always shown. */
static int dm_grid_first(int at, int n)
{
    int row = at / DM_GRID_COLS, rows = (n + DM_GRID_COLS - 1) / DM_GRID_COLS;
    int top = row - (DM_GRID_ROWS - 1);
    if (top > rows - DM_GRID_ROWS) top = rows - DM_GRID_ROWS;
    if (top < 0) top = 0;
    if (row < top) top = row;
    return top * DM_GRID_COLS;
}

/* Which option is set right now. */
static int dm_current(int item, const dm_cfg_t *c, const dm_status_t *s, const dm_env_t *env)
{
    switch (item) {
    case I_BAND:      return c->band;
    case I_CHAN:      return c->chan;
    case I_AUTOREC:   return c->auto_rec;
    case I_CLIPVIEW:  return c->clip_grid;
    case I_VMODE:     return c->vmode;
    case I_ASPECT:    return c->wide;
    case I_ANTENNA:
        for (int i = 0; i < 4; i++) if (DM_ANT_VALUE[i] == c->antenna) return i;
        return 0;
    case I_GAIN:      return c->gain;
    case I_STANDARD:  return c->standard;
    case I_BW:        return s->bw == 10 ? 0 : 1;
    case I_FINE:      return c->fine + 2;
    case I_SCANSET:   return c->scan_all;
    case I_INFOBAR:   return c->infobar;
    case I_OSDREC:    return c->osd_rec;
    case I_ANTHUD:    return c->ant_hud;
    case I_OLED:      return c->oled;
    case I_BEEP_MENU: return c->beep_menu;
    case I_BEEP_DJI:  return c->beep_dji;
    case I_WARN_DJI:  return c->warn_dji;
    case I_VOLUME:    return c->volume / 10;
    case I_TONE:      return c->tone;
    case I_OPACITY:   return (c->opacity - 20) / 10;
    case I_TINT:      return c->tint;
    case I_WALL_HOME: return dm_wall_index(env, c->wall_home);
    case I_WALL_IDLE: return dm_wall_index(env, c->wall_idle);
    case I_SIDE:      return c->side;
    case I_LANG:      return c->lang;
    case I_SHARE:     return c->share;
    case I_STARTUP:   return c->startup;
    case I_CALBANNER: return c->cal_banner;
    }
    return 0;
}

static const char *const DM_TINT_NAME[DM_ACCENT_N] = { "Lime", "Orange", "Yellow", "White", "Violet" };

/* "djai_sharkskin_3d.jpg" -> "Sharkskin 3d" */
static void dm_wall_title(const char *file, char *out, size_t n)
{
    const char *p = file;
    if (!strncmp(p, "djai_", 5)) p += 5;
    size_t o = 0;
    for (; *p && *p != '.' && o + 1 < n; p++)
        out[o++] = (*p == '_' || *p == '-') ? ' ' : *p;
    out[o] = 0;
    if (out[0] >= 'a' && out[0] <= 'z') out[0] = (char)(out[0] - 'a' + 'A');
}

/* The words for option number "at" of an item. */
static void dm_option(int item, int at, const dm_cfg_t *c, const dm_env_t *env,
                      char *out, size_t n)
{
    static const char *const onoff[2]   = { "Off", "On" };
    static const char *const vmode[3]   = { "Colour", "Fast black and white", "Raw colour" };
    static const char *const shape[2]   = { "4:3", "16:9 wide" };
    static const char *const antenna[4] = { "Automatic", "Both together", "Left only", "Right only" };
    static const char *const gain[5]    = { "Automatic", "Low", "Medium", "High", "Maximum" };
    static const char *const tv[3]      = { "Automatic", "NTSC", "PAL" };
    static const char *const bw[2]      = { "10 MHz", "20 MHz" };
    static const char *const scan[2]    = { "48 usual channels", "All 88 channels" };
    static const char *const hud[3]     = { "Off", "Left", "Right" };
    static const char *const oled[3]    = { "60 Hz", "100 Hz", "100 Hz in step with the camera" };
    static const char *const tone[6]    = { "DJI", "Tick", "Chime", "Blip", "Pip", "Chirp" };
    static const char *const side[2]    = { "Left", "Right" };
    static const char *const start[2]   = { "DJI O4", "Like last time" };
    static const char *const cal[3]     = { "Show", "Hide after 15 s", "Never show" };
    static const char *const rec[2]     = { "No, by hand", "Yes, when a signal is there" };
    static const char *const clipv[2]   = { "List", "All previews" };
    const char *w = NULL;
    switch (item) {
    case I_BAND:
        snprintf(out, n, "%c  %s", DM_BAND_LETTER[at], DM_BAND_NAME[at]);
        return;
    case I_CHAN:
        snprintf(out, n, "%d  %d MHz", at + 1, DM_MHZ[c->band][at]);
        return;
    case I_FINE:
        if (at == 2) snprintf(out, n, "None");
        else snprintf(out, n, "%+d MHz", at - 2);
        return;
    case I_VOLUME:
        if (at == 0) snprintf(out, n, "Silent");
        else snprintf(out, n, "%d %%", at * 10);
        return;
    case I_OPACITY:
        snprintf(out, n, at == 8 ? "Solid" : "%d %%", 20 + at * 10);
        return;
    case I_WALL_HOME: case I_WALL_IDLE:
        if (env->wall_n > 0) dm_wall_title(env->wall[at], out, n);
        else snprintf(out, n, "Sharkskin");
        return;
    case I_ABOUT:     snprintf(out, n, "Version 2"); return;
    case I_SHARE: {
        static const char *const w[DM_SHARE_N] = { "Off", "Through the cable", "Own WiFi hotspot", "My WiFi network" };
        snprintf(out, n, "%s", w[dm_limit(at, 0, DM_SHARE_N - 1)]);
        return;
    }
    case I_WATCH:
        if (c->share != env->share.mode || env->share.busy)
            snprintf(out, n, "%s", dm_tr(c->share ? "Starting ..." : "Switching off ..."));
        else if (env->share.mode == DM_SHARE_CABLE)
            snprintf(out, n, "%s", dm_tr("the djAI app on your computer"));
        else {
            char at[56];
            if (env->share.port && env->share.port != 80) snprintf(at, sizeof at, "%s:%d", env->share.ip, env->share.port);
            else snprintf(at, sizeof at, "%s", env->share.ip[0] ? env->share.ip : "-");
            if (env->share.viewers > 0) snprintf(out, n, dm_tr("%s, %d watching"), at, env->share.viewers);
            else snprintf(out, n, "%s", at);
        }
        return;
    case I_HOTSPOT:   snprintf(out, n, "%s    %s", env->share.ssid, env->share.psk); return;
    case I_LANG:                      /* each language by its own name */
        if (at == 0) snprintf(out, n, "%s (%s)", dm_tr("Like DJI"), DM_LANG_NAME[env->dji_lang]);
        else snprintf(out, n, "%s", DM_LANG_NAME[at - 1]);
        return;
    case I_AUTOREC:   w = rec[at]; break;
    case I_CLIPVIEW:  w = clipv[at]; break;
    case I_VMODE:     w = vmode[at]; break;
    case I_ASPECT:    w = shape[at]; break;
    case I_ANTENNA:   w = antenna[at]; break;
    case I_GAIN:      w = gain[at]; break;
    case I_STANDARD:  w = tv[at]; break;
    case I_BW:        w = bw[at]; break;
    case I_SCANSET:   w = scan[at]; break;
    case I_ANTHUD:    w = hud[at]; break;
    case I_OLED:      w = oled[at]; break;
    case I_TONE:      w = tone[at]; break;
    case I_TINT:      w = DM_TINT_NAME[at]; break;
    case I_SIDE:      w = side[at]; break;
    case I_STARTUP:   w = start[at]; break;
    case I_CALBANNER: w = cal[at]; break;
    default:          w = onoff[at ? 1 : 0]; break;
    }
    snprintf(out, n, "%s", w);
}

/* ------------------------------------------------------------- the menu -- */

enum { V_PAGES, V_LIST, V_GRID, V_CLIPS, V_REMOVE, V_REMOVED };
enum { DM_UP, DM_DOWN, DM_LEFT, DM_RIGHT, DM_OK, DM_BACK };

/* What the caller has to do after a key. */
#define FX_SAVE      1     /* write the settings file */
#define FX_FILES     2     /* write the small files other parts read (sound, wallpaper, ...) */
#define FX_CLOSE     4     /* close the menu */
#define FX_CLIPS     8     /* read the list of clips again */
#define FX_HAND_REC  16    /* recording was started or stopped by hand */
#define FX_HEAR      32    /* play the chosen beep once */
#define FX_REMOVE    64    /* take djAI off the goggles */
#define FX_SCREEN    128   /* ask the djAI app on the computer to send its screen */
#define FX_SHARE     256   /* share the picture as c->share says (applied a moment later) */

#define DM_CMD_MAX 6

typedef struct {
    int page;                    /* DM_FLY .. DM_SYSTEM, or DM_HOME */
    int inside;                  /* 0 = in the sidebar, 1 = in the page */
    int row[DM_PAGE_N];
    int view;
    int item;                    /* V_LIST: the item whose options are shown */
    int pick;                    /* V_LIST: cursor */
    int gb, gc;                  /* V_GRID: cursor */
    int clip, erase;             /* V_CLIPS: cursor, and "OK now deletes" */
    char note[72];               /* one line of feedback at the bottom */
    long note_until;
    int beep;                    /* 1 moved, 2 confirmed, 3 went back */
    int fx;
    int cmd_n;
    char cmd[DM_CMD_MAX][72];    /* lines for the receiver program */
} dm_ui_t;

static void dm_send(dm_ui_t *u, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

#include <stdarg.h>
static void dm_send(dm_ui_t *u, const char *fmt, ...)
{
    if (u->cmd_n >= DM_CMD_MAX) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(u->cmd[u->cmd_n++], sizeof u->cmd[0], fmt, ap);
    va_end(ap);
}

static void dm_say(dm_ui_t *u, long now, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
static void dm_say(dm_ui_t *u, long now, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(u->note, sizeof u->note, dm_tr(fmt), ap);   /* in the language shown */
    va_end(ap);
    u->note_until = now + 2600;
}

static void dm_tune(dm_ui_t *u, const dm_cfg_t *c)
{
    dm_send(u, "set-mode analog band %c ch %d freq %d",
            DM_BAND_LETTER[c->band], c->chan + 1, dm_mhz(c));
}

static const char *const DM_GAIN_WORD[5] = { "auto", "low", "med", "high", "max" };

/* The menu was just opened: go where the next press is most likely wanted. */
static void dm_open(dm_ui_t *u, const dm_cfg_t *c, const dm_env_t *env, int show_clips)
{
    memset(u, 0, sizeof *u);
    u->page = DM_FLY;
    /* From the DJI home the cursor starts in the sidebar, on Fly; over the live picture
     * it starts in the page, on Back to the picture. */
    u->inside = c->analog ? 1 : 0;
    u->row[DM_FLY] = 0;                          /* Back to the picture / Start analog */
    if (show_clips && env->clip_n > 0) {
        u->page = DM_RECORD;
        u->row[DM_RECORD] = 2;
        u->view = V_CLIPS;
        u->inside = 1;
    }
}

/* Put option "at" of an item into the settings and tell whoever needs to know. */
static void dm_choose(int item, int at, dm_cfg_t *c, dm_status_t *s, const dm_env_t *env,
                      dm_ui_t *u)
{
    at = dm_limit(at, 0, dm_count(item, env) - 1);
    u->fx |= FX_SAVE;
    switch (item) {
    case I_BAND:      c->band = at; if (c->analog) dm_tune(u, c); break;
    case I_CHAN:      c->chan = at; if (c->analog) dm_tune(u, c); break;
    case I_AUTOREC:   c->auto_rec = at; break;
    case I_CLIPVIEW:  c->clip_grid = at; break;
    case I_VMODE:     c->vmode = at;    dm_send(u, "set-vmode %d", at); break;
    case I_ASPECT:    c->wide = at;     dm_send(u, "set-aspect %d", at); break;
    case I_ANTENNA:   c->antenna = DM_ANT_VALUE[at]; dm_send(u, "set-antenna %d", c->antenna); break;
    case I_GAIN:      c->gain = at; if (c->analog) dm_send(u, "set-gain %s", DM_GAIN_WORD[at]); break;
    case I_STANDARD:  c->standard = at; dm_send(u, "set-standard %d", at); break;
    case I_BW:        s->bw = at ? 20 : 10; dm_send(u, "set-rxbw %d", s->bw); break;
    case I_FINE:      c->fine = at - 2; dm_send(u, "set-finetune %d", c->fine); break;
    case I_SCANSET:   c->scan_all = at; break;
    case I_INFOBAR:   c->infobar = at;  dm_send(u, "set-banner %d", at); break;
    case I_OSDREC:    c->osd_rec = at;  dm_send(u, "set-osd-rec %d", at); break;
    case I_ANTHUD:    c->ant_hud = at;  dm_send(u, "set-ant-hud %d", at); break;
    case I_OLED:      c->oled = at;       u->fx |= FX_FILES; break;
    case I_BEEP_MENU: c->beep_menu = at;  u->fx |= FX_FILES; break;
    case I_BEEP_DJI:  c->beep_dji = at;   u->fx |= FX_FILES; break;
    case I_WARN_DJI:  c->warn_dji = at;   u->fx |= FX_FILES; break;
    case I_VOLUME:    c->volume = at * 10; u->fx |= FX_FILES | FX_HEAR; break;
    case I_TONE:      c->tone = at;       u->fx |= FX_FILES | FX_HEAR; break;
    case I_OPACITY:   c->opacity = 20 + at * 10; break;
    case I_TINT:      c->tint = at; break;
    case I_WALL_HOME:
        if (env->wall_n > 0) snprintf(c->wall_home, sizeof c->wall_home, "%s", env->wall[at]);
        u->fx |= FX_FILES;
        break;
    case I_WALL_IDLE:
        if (env->wall_n > 0) snprintf(c->wall_idle, sizeof c->wall_idle, "%s", env->wall[at]);
        u->fx |= FX_FILES;
        break;
    case I_SIDE:      c->side = at; break;
    case I_LANG:      c->lang = at; dm_lang_use(c, env); break;
    case I_SHARE:     c->share = at; u->fx = (u->fx & ~FX_SAVE) | FX_SHARE; break;
    case I_STARTUP:   c->startup = at; break;
    case I_CALBANNER: c->cal_banner = at; u->fx |= FX_FILES; break;
    default:          u->fx &= ~FX_SAVE; break;
    }
}

/* Leave analog (if it is on) and close: the DJI home screen is what remains. */
static void dm_go_home(dm_cfg_t *c, dm_ui_t *u)
{
    if (c->analog || c->radio) {
        c->analog = 0;
        c->radio = 0;
        dm_send(u, "set-mode digital");
        u->fx |= FX_SAVE;
    }
    u->fx |= FX_CLOSE;
}

static void dm_do(int item, dm_cfg_t *c, const dm_status_t *s, const dm_env_t *env, dm_ui_t *u, long now)
{
    switch (item) {
    case I_GO:
        if (c->analog) { u->fx |= FX_CLOSE; break; }   /* the picture runs: just get out of its way */
        c->analog = 1;
        dm_tune(u, c);
        dm_send(u, "set-gain %s", DM_GAIN_WORD[c->gain]);
        u->fx |= FX_SAVE | FX_CLOSE;
        break;
    case I_SCREEN:
        /* The computer screen needs the goggles' own picture path: analog ends first
         * (the radio goes back to DJI O4), then the djAI app on the computer is asked.
         * Without the app nobody would answer: say so and keep the picture. */
        if (!env->app) {
            dm_say(u, now, "Open the djAI app on your computer (USB cable), then try again.");
            u->note_until = now + 10000;
            break;
        }
        dm_go_home(c, u);
        u->fx |= FX_SCREEN;
        break;
    case I_SCAN:
        c->analog = 1;
        dm_send(u, "search %s", c->scan_all ? "all" : "common");
        u->fx |= FX_SAVE | FX_CLOSE;
        break;
    case I_REC:
        if (!c->analog) { dm_say(u, now, "Start analog first, then record."); break; }
        dm_send(u, "record-toggle");
        u->fx |= FX_HAND_REC;
        if (s->recording) dm_say(u, now, "Recording stopped and saved.");
        else u->fx |= FX_CLOSE;              /* recording: out of the way, go fly */
        break;
    case I_GRID:
        u->view = V_GRID;
        u->gb = c->band;
        u->gc = c->chan;
        break;
    case I_CLIPS:
        u->view = V_CLIPS;
        u->clip = 0;
        u->erase = 0;
        u->fx |= FX_CLIPS;
        break;
    case I_REMOVE:
        u->view = V_REMOVE;
        u->pick = 0;                         /* the cursor starts on "Keep djAI" */
        break;
    }
}

/* One key press. Returns the FX_ bits; lines for the receiver are in u->cmd. */
static int dm_key(dm_ui_t *u, dm_cfg_t *c, dm_status_t *s, const dm_env_t *env, int key, long now)
{
    int items[16];
    u->fx = 0;
    u->cmd_n = 0;
    u->beep = key == DM_BACK ? 3 : (key == DM_OK ? 2 : 1);

    if (u->view == V_REMOVE) {               /* asked once more, Keep is the default */
        if (key == DM_UP || key == DM_DOWN) u->pick = !u->pick;
        else if (key == DM_BACK || key == DM_LEFT) u->view = V_PAGES;
        else if (key == DM_OK) {
            if (u->pick == 1) { u->view = V_REMOVED; u->fx |= FX_REMOVE; }
            else u->view = V_PAGES;
        }
        return u->fx;
    }
    if (u->view == V_REMOVED) {              /* the result; any key closes once it is done */
        if (env->removal != DM_RM_WORKING) u->fx |= FX_CLOSE;
        return u->fx;
    }

    if (u->view == V_LIST) {
        int n = dm_count(u->item, env);
        if (key == DM_UP)        u->pick = dm_limit(u->pick - 1, 0, n - 1);
        else if (key == DM_DOWN) u->pick = dm_limit(u->pick + 1, 0, n - 1);
        else if (key == DM_OK)   { dm_choose(u->item, u->pick, c, s, env, u); u->view = V_PAGES; }
        else if (key == DM_BACK || key == DM_LEFT) u->view = V_PAGES;   /* the stick left: back */
        return u->fx;
    }

    if (u->view == V_GRID) {
        if (key == DM_UP)         u->gb = dm_limit(u->gb - 1, 0, DM_BANDS - 1);
        else if (key == DM_DOWN)  u->gb = dm_limit(u->gb + 1, 0, DM_BANDS - 1);
        else if (key == DM_LEFT && u->gc == 0) u->view = V_PAGES;      /* past the first column: back */
        else if (key == DM_LEFT)  u->gc--;
        else if (key == DM_RIGHT) u->gc = dm_limit(u->gc + 1, 0, DM_CHANS - 1);
        else if (key == DM_BACK)  u->view = V_PAGES;
        else if (key == DM_OK) {
            c->band = u->gb;
            c->chan = u->gc;
            u->fx |= FX_SAVE;
            u->view = V_PAGES;
            if (c->analog) { dm_tune(u, c); u->fx |= FX_CLOSE; }
            else dm_say(u, now, "%c%d is now your channel.", DM_BAND_LETTER[c->band], c->chan + 1);
        }
        return u->fx;
    }

    if (u->view == V_CLIPS && c->clip_grid && !u->erase) {
        int n = env->clip_n, at = dm_limit(u->clip, 0, n > 0 ? n - 1 : 0);
        if (key == DM_UP && at >= DM_GRID_COLS) at -= DM_GRID_COLS;
        else if (key == DM_DOWN && at + DM_GRID_COLS < n) at += DM_GRID_COLS;
        else if (key == DM_DOWN && at / DM_GRID_COLS < (n - 1) / DM_GRID_COLS) at = n - 1;
        else if (key == DM_LEFT && at % DM_GRID_COLS == 0) u->view = V_PAGES;   /* past the first: back */
        else if (key == DM_LEFT) at--;
        else if (key == DM_RIGHT && at + 1 < n && (at + 1) % DM_GRID_COLS != 0) at++;
        else if (key == DM_BACK) u->view = V_PAGES;
        else if (key == DM_OK && n > 0) {
            dm_send(u, "play %d", env->clip[at]);
            u->fx |= FX_CLOSE;
        }
        u->clip = at;
        return u->fx;
    }

    if (u->view == V_CLIPS) {
        int n = env->clip_n;
        if (u->erase) {
            if (key == DM_OK && n > 0) {
                dm_send(u, "play-del %d", env->clip[dm_limit(u->clip, 0, n - 1)]);
                u->fx |= FX_CLIPS;
                dm_say(u, now, "Clip deleted.");
            }
            u->erase = 0;
            return u->fx;
        }
        if (key == DM_UP)         u->clip = dm_limit(u->clip - 1, 0, n > 0 ? n - 1 : 0);
        else if (key == DM_DOWN)  u->clip = dm_limit(u->clip + 1, 0, n > 0 ? n - 1 : 0);
        else if (key == DM_RIGHT) u->erase = n > 0;
        else if (key == DM_BACK || key == DM_LEFT) u->view = V_PAGES;
        else if (key == DM_OK && n > 0) {
            dm_send(u, "play %d", env->clip[dm_limit(u->clip, 0, n - 1)]);
            u->fx |= FX_CLOSE;
        }
        return u->fx;
    }

    if (!u->inside) {                          /* in the sidebar */
        /* the list wraps round: Up from Fly is the way back to DJI O4 */
        if (key == DM_UP)        u->page = (u->page + DM_HOME) % (DM_HOME + 1);
        else if (key == DM_DOWN) u->page = (u->page + 1) % (DM_HOME + 1);
        else if (key == DM_BACK) u->fx |= FX_CLOSE;
        else if (key == DM_LEFT) {}            /* already at the top: the stick does not close the menu */
        else if (u->page == DM_HOME) { if (key == DM_OK) dm_go_home(c, u); }
        else u->inside = 1;                    /* OK or RIGHT: into the page */
        return u->fx;
    }

    int n = dm_page_items(u->page, c, env, items);
    int *row = &u->row[u->page];
    *row = dm_limit(*row, 0, n - 1);
    int item = items[*row];
    int kind = dm_kind(item);

    if (key == DM_UP)        *row = dm_limit(*row - 1, 0, n - 1);
    else if (key == DM_DOWN) *row = dm_limit(*row + 1, 0, n - 1);
    else if (key == DM_BACK || key == DM_LEFT) u->inside = 0;     /* the stick left: back to the pages */
    else if (key == DM_RIGHT) {
        /* the next value in place: a choice goes round, a level stops at its top
         * (OK shows all values, to go down) */
        int was = dm_current(item, c, s, env), n2 = dm_count(item, env);
        if (kind == K_PICK) {
            int to = n2 > 0 ? (was + 1) % n2 : was;
            if (to != was) dm_choose(item, to, c, s, env, u);
        } else if (kind == K_LEVEL) {
            int to = dm_limit(was + 1, 0, n2 - 1);
            if (to != was) dm_choose(item, to, c, s, env, u);
        } else if (kind == K_SWITCH) {
            dm_choose(item, !was, c, s, env, u);
        }
    } else if (key == DM_OK) {
        if (kind == K_DO) dm_do(item, c, s, env, u, now);
        else if (kind == K_SWITCH) dm_choose(item, !dm_current(item, c, s, env), c, s, env, u);
        else if (kind == K_PICK || kind == K_LEVEL) {
            u->view = V_LIST;
            u->item = item;
            u->pick = dm_current(item, c, s, env);
        }
    }
    return u->fx;
}

/* ----------------------------------------------- things that run by themselves -- */

/* Auto record, called once a second while analog is live.
 * Starts when a signal has been there for 3 s, stops when it has been gone
 * for 8 s. A recording the pilot started or stopped by hand is left alone
 * until the signal has gone away once. Returns +1 start, -1 stop, 0 nothing. */
typedef struct { long seen, lost; int ours, hands_off; } dm_autorec_t;

static int dm_autorec(dm_autorec_t *a, int enabled, const dm_status_t *s, long now)
{
    if (!enabled) { memset(a, 0, sizeof *a); return 0; }
    if (s->link) {
        a->lost = 0;
        if (!a->seen) a->seen = now;
        if (!s->recording && !a->ours && !a->hands_off && now - a->seen >= 3000) {
            a->ours = 1;
            return 1;
        }
        return 0;
    }
    a->seen = 0;
    if (!a->lost) a->lost = now;
    if (now - a->lost < 8000) return 0;
    int stop = a->ours && s->recording && !a->hands_off;
    a->ours = a->hands_off = 0;
    return stop ? -1 : 0;
}

/* A scan has finished when the counter moved: take over the channel it found. */
static int dm_scan_done(int *seen, const dm_status_t *s, dm_cfg_t *c)
{
    if (s->scans < 0) return 0;
    int moved = *seen >= 0 && s->scans != *seen;
    *seen = s->scans;
    if (!moved || s->scan_band < 0 || s->scan_band >= DM_BANDS ||
        s->scan_chan < 0 || s->scan_chan >= DM_CHANS)
        return 0;
    c->band = s->scan_band;
    c->chan = s->scan_chan;
    c->analog = 1;
    return 1;
}

#endif /* DM_CORE_H */
