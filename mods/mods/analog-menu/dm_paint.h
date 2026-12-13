/*
 * dm_paint.h — how the djAI menu looks.
 *
 * One window of glass over the picture. No boxes, no badges. A single mark
 * carries everything: the gill, a short slanted stroke.
 *   one gill      the cursor
 *   three gills   a switch
 *   a row         a level (signal, volume, how solid the window is, channels)
 *
 * Everything is drawn into a 1920 x 1080 canvas of 0xAARRGGBB pixels that
 * starts out empty; the caller lays the canvas over the picture.
 *
 * License: MIT.
 */
#ifndef DM_PAINT_H
#define DM_PAINT_H

#include <stdint.h>
#include "dm_core.h"
#include "dm_glyphs.h"

#define DM_SCREEN_W 1920
#define DM_SCREEN_H 1080

/* the window, and the sidebar inside it */
#define DM_WIN_X 160
#define DM_WIN_Y 70
#define DM_WIN_W 1600
#define DM_WIN_H 940
/* The dark veil reaches a little past the window; over the live picture only this
 * part of the screen is ours (the picture stays visible around it). */
#define DM_VEIL_X (DM_WIN_X - 60)
#define DM_VEIL_Y (DM_WIN_Y - 40)
#define DM_VEIL_W (DM_WIN_W + 120)
#define DM_VEIL_H (DM_WIN_H + 80)
#define DM_SIDE_W 400
#define DM_ROW_H 76
#define DM_LIST_H 62
#define DM_LIST_ROWS 11
#define DM_CLIP_ROWS 11

typedef struct { uint32_t ground, ink, soft, mark; } dm_tint_t;

/* One look: a night veil over our own wallpaper. Only the accent colour is yours to
 * pick (Look > Colours); the names are in dm_core.h. */
#define DM_GROUND 0x040607u
#define DM_INK    0xF1F6EEu
#define DM_SOFT   0x99A39Bu
static const uint32_t DM_ACCENT[DM_ACCENT_N] = {
    0xC6FF34,   /* Lime */
    0xFF7A1A,   /* Orange */
    0xFFD23F,   /* Yellow */
    0xF4F7F9,   /* White */
    0xB48CFF,   /* Violet */
};
#define DM_AMBER 0xFFB347u
#define DM_RED   0xFF5A5Au

/* ------------------------------------------------------------- pixels ---- */

/* Lay colour rgb with strength a (0..255) over one canvas pixel. */
static inline void dm_dot(uint32_t *d, uint32_t rgb, unsigned a)
{
    unsigned da = *d >> 24;
    if (a == 0) return;
    if (a >= 255 || da == 0) { *d = ((a > 255 ? 255u : a) << 24) | (rgb & 0xFFFFFFu); return; }
    unsigned keep = da * (255 - a) / 255;          /* what is left of the old pixel */
    unsigned oa = a + keep;
    unsigned r = (((rgb >> 16) & 255) * a + ((*d >> 16) & 255) * keep) / oa;
    unsigned g = (((rgb >> 8) & 255) * a + ((*d >> 8) & 255) * keep) / oa;
    unsigned b = ((rgb & 255) * a + (*d & 255) * keep) / oa;
    *d = (oa << 24) | (r << 16) | (g << 8) | b;
}

static void dm_box(uint32_t *cv, int x, int y, int w, int h, uint32_t rgb, int a)
{
    int x1 = x + w > DM_SCREEN_W ? DM_SCREEN_W : x + w;
    int y1 = y + h > DM_SCREEN_H ? DM_SCREEN_H : y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (a <= 0) return;
    for (int py = y; py < y1; py++) {
        uint32_t *row = cv + (long)py * DM_SCREEN_W;
        for (int px = x; px < x1; px++) dm_dot(&row[px], rgb, (unsigned)a);
    }
}

/* A box with round corners (radius r), edges softened over one pixel.
 * round: 1 = left corners, 2 = right corners, 3 = all four. */
static void dm_pane_on(uint32_t *cv, int x, int y, int w, int h, int r, uint32_t rgb, int a,
                       int round)
{
    for (int j = 0; j < h; j++) {
        int inset = 0;
        int dy = j < r ? r - j : (j >= h - r ? j - (h - r - 1) : 0);
        if (dy > 0) {
            /* how far the circle has pulled the edge in on this line */
            int dx = 0;
            while ((r - dx) * (r - dx) + dy * dy > r * r && dx < r) dx++;
            inset = dx;
        }
        int li = (round & 1) ? inset : 0, ri = (round & 2) ? inset : 0;
        dm_box(cv, x + li, y + j, w - li - ri, 1, rgb, a);
        if (li > 0) dm_box(cv, x + li - 1, y + j, 1, 1, rgb, a / 2);
        if (ri > 0) dm_box(cv, x + w - ri, y + j, 1, 1, rgb, a / 2);
    }
}

static void dm_pane(uint32_t *cv, int x, int y, int w, int h, int r, uint32_t rgb, int a)
{
    dm_pane_on(cv, x, y, w, h, r, rgb, a, 3);
}


/* The outline of a round-cornered box, t pixels thick. */

static void dm_disc(uint32_t *cv, int cx, int cy, int r, uint32_t rgb)
{
    dm_pane(cv, cx - r, cy - r, 2 * r, 2 * r, r, rgb, 255);
}

/* ---------------------------------------------------------------- text ---- */

/* The next letter of a UTF-8 string, and its glyph: printable ASCII and Latin-1
 * (accents, umlauts); anything else shows as '?'. */
static const dm_glyph_t *dm_next_glyph(const dm_face_t *f, const char **sp)
{
    const unsigned char *s = (const unsigned char *)*sp;
    unsigned cp = *s++;
    if (cp >= 0xC0 && cp < 0xE0 && (*s & 0xC0) == 0x80) cp = (cp & 0x1F) << 6 | (*s++ & 0x3F);
    else if (cp >= 0x80) {                         /* longer or broken sequences: skip them whole */
        while ((*s & 0xC0) == 0x80) s++;
        cp = '?';
    }
    *sp = (const char *)s;
    int at = cp >= 32 && cp <= 126 ? (int)cp - 32 : cp >= 160 && cp <= 255 ? 95 + (int)cp - 160 : '?' - 32;
    return &f->glyph[at];
}

static int dm_text_w_raw(int face, const char *s)
{
    const dm_face_t *f = &DM_FACE[face];
    int w = 0;
    while (*s) w += dm_next_glyph(f, &s)->step;
    return w;
}

/* How wide a text is, in the language shown (see dm_lang.h). */
static int dm_text_w(int face, const char *s) { return dm_text_w_raw(face, dm_tr(s)); }

static void dm_stamp(uint32_t *cv, int x, int y, const unsigned char *cover, int w, int h,
                     uint32_t rgb, int strength)
{
    for (int j = 0; j < h; j++) {
        int py = y + j;
        if (py < 0 || py >= DM_SCREEN_H) continue;
        uint32_t *row = cv + (long)py * DM_SCREEN_W;
        for (int i = 0; i < w; i++) {
            int px = x + i;
            unsigned a = cover[j * w + i];
            if (a && px >= 0 && px < DM_SCREEN_W)
                dm_dot(&row[px], rgb, a * (unsigned)strength / 255);
        }
    }
}

/* Mix two colours: t = 0 gives a, t = 255 gives b. */
static uint32_t dm_mix(uint32_t a, uint32_t b, int t)
{
    if (t <= 0) return a;
    if (t >= 255) return b;
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    int r = ar + (br - ar) * t / 255;
    int g = ag + (bg - ag) * t / 255;
    int bl = ab + (bb - ab) * t / 255;
    return (uint32_t)((r << 16) | (g << 8) | bl);
}

/* y is the top of a capital letter. A soft dark copy underneath keeps the
 * letters readable when the window is mostly glass. */
static int g_dm_shade;      /* 0..255, set once per frame from the opacity */

static void dm_text_raw(uint32_t *cv, int x, int y, int face, const char *s, uint32_t rgb)
{
    const dm_face_t *f = &DM_FACE[face];
    for (int pass = g_dm_shade > 0 ? 0 : 1; pass < 2; pass++) {
        int pen = x;
        for (const char *p = s; *p; ) {
            const dm_glyph_t *g = dm_next_glyph(f, &p);
            if (g->w) {
                if (pass == 0)
                    dm_stamp(cv, pen + g->dx + 1, y + g->dy + 2, f->cover + g->at, g->w, g->h,
                             0x000000, g_dm_shade);
                else
                    dm_stamp(cv, pen + g->dx, y + g->dy, f->cover + g->at, g->w, g->h, rgb, 255);
            }
            pen += g->step;
        }
    }
}

/* Dark letters on a bright fill: no shadow under them. */
/* A text in the language shown: the English text is looked up in dm_lang.h. */
static void dm_text(uint32_t *cv, int x, int y, int face, const char *s, uint32_t rgb)
{
    dm_text_raw(cv, x, y, face, dm_tr(s), rgb);
}

static void dm_text_flat(uint32_t *cv, int x, int y, int face, const char *s, uint32_t rgb)
{
    int keep = g_dm_shade;
    g_dm_shade = 0;
    dm_text(cv, x, y, face, s, rgb);
    g_dm_shade = keep;
}

static void dm_text_right(uint32_t *cv, int right, int y, int face, const char *s, uint32_t rgb)
{
    s = dm_tr(s);
    dm_text_raw(cv, right - dm_text_w_raw(face, s), y, face, s, rgb);
}

/* ---------------------------------------------------------------- gills ---- */

/* One gill: w wide, h tall, leaning to the right. */
static void dm_gill(uint32_t *cv, int x, int y, int w, int h, uint32_t rgb, int a)
{
    for (int j = 0; j < h; j++)
        dm_box(cv, x + (h - 1 - j) / 3, y + j, w, 1, rgb, a);
}

/* n gills in a row; the first "lit" are bright. rise: each one taller than the last. */
static void dm_gills(uint32_t *cv, int x, int y, int n, int lit, int w, int h, int gap,
                     int rise, uint32_t on, uint32_t off)
{
    for (int i = 0; i < n; i++) {
        int gh = rise ? h * (i + 2) / (n + 1) : h;
        dm_gill(cv, x + i * (w + gap), y + h - gh, w, gh, i < lit ? on : off,
                i < lit ? 255 : 110);
    }
}

/* --------------------------------------------------------------- looks ---- */

/* A bar that leans like the gills: both ends cut at the same slant. */
static void dm_slant(uint32_t *cv, int x, int y, int w, int h, uint32_t rgb, int a)
{
    int lean = h / 3;
    for (int j = 0; j < h; j++)
        dm_box(cv, x + (h - 1 - j) / 3, y + j, w - lean, 1, rgb, a);
}

/* No sheet at all: a dark veil, even all the way across, with soft edges only in its
 * outer 60 pixels (callers make it a little larger than the window, so every word sits
 * on the full dark). */
static void dm_veil(uint32_t *cv, int x, int y, int w, int h, uint32_t rgb, int a)
{
    const int edge = 60;
    for (int j = 0; j < h; j++) {
        int ey = j < edge ? j * 255 / edge : (h - 1 - j < edge ? (h - 1 - j) * 255 / edge : 255);
        for (int i = 0; i < w; i += 4) {
            int ex = i < edge ? i * 255 / edge : (w - 1 - i < edge ? (w - 1 - i) * 255 / edge : 255);
            int k = a * ex / 255 * ey / 255;
            dm_box(cv, x + i, y + j, 4, 1, rgb, k);
        }
    }
}

/* Small line icons for what the DJI screen showed: a battery that fills, an SD card. */
static void dm_icon_battery(uint32_t *cv, int x, int y, int pct, uint32_t line, uint32_t fill)
{
    const int w = 40, h = 22, t = 3;
    dm_box(cv, x, y, w, t, line, 255);
    dm_box(cv, x, y + h - t, w, t, line, 255);
    dm_box(cv, x, y, t, h, line, 255);
    dm_box(cv, x + w - t, y, t, h, line, 255);
    dm_box(cv, x + w, y + 7, 4, h - 14, line, 255);             /* the knob */
    int inner = w - 2 * t - 4;
    int lit = inner * (pct < 0 ? 0 : pct > 100 ? 100 : pct) / 100;
    if (pct > 0 && lit < 3) lit = 3;
    dm_box(cv, x + t + 2, y + t + 2, lit, h - 2 * t - 4, fill, 255);
}

static void dm_icon_sd(uint32_t *cv, int x, int y, uint32_t line)
{
    const int w = 24, h = 30, t = 3, cut = 9;
    dm_box(cv, x, y + cut, t, h - cut, line, 255);              /* left */
    dm_box(cv, x, y + h - t, w, t, line, 255);                  /* bottom */
    dm_box(cv, x + w - t, y, t, h, line, 255);                  /* right */
    dm_box(cv, x + cut, y, w - cut, t, line, 255);              /* top */
    for (int i = 0; i <= cut; i++)                              /* the cut corner */
        dm_box(cv, x + i, y + cut - i, t, t, line, 255);
    for (int k = 0; k < 3; k++)                                 /* the contacts */
        dm_box(cv, x + 10 + k * 4, y + 6, 2, 7, line, 255);
}

/* The cursor: a leaning bar behind the line. Fainter while the keys work elsewhere. */
static void dm_cursor(uint32_t *cv, int x, int y, int w, int h, uint32_t rgb, int awake)
{
    dm_slant(cv, x, y, w, h, rgb, awake ? 105 : 45);
}

static int dm_signal_steps(int dbm) { return dm_limit((dbm + 92) / 9, 0, 5); }

/* ------------------------------------------------------------- the parts -- */

typedef struct {
    uint32_t *cv;
    const dm_cfg_t *c;
    const dm_status_t *s;
    const dm_ui_t *u;
    const dm_env_t *env;
    dm_tint_t t;
    int sx;                 /* left edge of the sidebar */
    int px, pw;             /* the page: left edge and width */
} dm_view_t;

static void dm_sidebar(const dm_view_t *v)
{
    uint32_t *cv = v->cv;
    int y = DM_WIN_Y;
    int awake = !v->u->inside && v->u->view == V_PAGES;

    /* the wordmark, exactly as on the banner */
    dm_stamp(cv, v->sx + 50, y + 44, DM_MARK, DM_MARK_W, DM_MARK_H, v->t.ink, 255);

    /* the chosen page: a solid fill in the mark colour, dark letters on it */
    for (int p = 0; p <= DM_PAGE_N; p++) {
        int home = p == DM_HOME;
        int ry = home ? y + DM_WIN_H - 112 : y + 166 + p * 78;
        int here = p == v->u->page;
        uint32_t fill = home && v->c->analog ? DM_AMBER : v->t.mark;
        if (home) dm_box(cv, v->sx + 40, ry - 24, DM_SIDE_W - 80, 1, v->t.soft, 90);
        if (here) {
            dm_slant(cv, v->sx + 20, ry, DM_SIDE_W - 40, 68, fill, awake ? 255 : 185);
            dm_text_flat(cv, v->sx + 50, ry + 23, DM_M, dm_page_name(p, v->c), v->t.ground);
        } else {
            dm_text(cv, v->sx + 50, ry + 23, DM_M, dm_page_name(p, v->c),
                    home && v->c->analog ? DM_AMBER : v->t.soft);
        }
        if (p == DM_RECORD && v->s->recording)
            dm_disc(cv, v->sx + DM_SIDE_W - 58, ry + 34, 9, DM_RED);
    }
}

/* The top line of a page: its name, and in plain words what the goggles do. */
static void dm_header(const dm_view_t *v, const char *title)
{
    uint32_t *cv = v->cv;
    int y = DM_WIN_Y + 52;
    int right = v->px + v->pw - 56;
    dm_text(cv, v->px + 56, y, DM_L, title, v->t.ink);

    int ready = !v->c->analog && v->c->radio;      /* switched quietly, picture still off */
    int switching = v->env->radio.state == DM_RADIO_SETUP;
    const char *state = v->env->waiting == DM_WAIT_SCREEN ? "Waiting for your computer"
                      : switching ? "Getting analog ready"
                      : v->env->waiting ? "Starting analog"
                      : v->c->analog ? (v->s->link ? "Analog live" : "Analog, no signal")
                      : ready ? "Analog ready" : "DJI O4";
    /* The bar at the top: what the DJI screen showed (it stays hidden while the menu is
     * open), right to left: goggles battery, SD card, then what the radio does. */
    char t[32];
    int x = right;
    if (v->env->battery >= 0) {
        int low = v->env->battery <= 15;
        snprintf(t, sizeof t, "%d %%", v->env->battery);
        dm_text_right(cv, x, y + 8, DM_S, t, low ? DM_AMBER : v->t.ink);
        x -= dm_text_w(DM_S, t) + 14 + 44;
        dm_icon_battery(cv, x, y + 9, v->env->battery, low ? DM_AMBER : v->t.soft, low ? DM_AMBER : v->t.mark);
        x -= 44;
    }
    /* the card: how long you can still record (amber under 10 minutes) */
    int sd_low = v->env->sd_gb < 0 || (v->env->sd_min >= 0 && v->env->sd_min < 10);
    uint32_t sd_ink = sd_low ? DM_AMBER : v->t.ink;
    if (v->env->sd_gb < 0) snprintf(t, sizeof t, "No SD card");
    else if (v->env->sd_min >= 60)
        snprintf(t, sizeof t, dm_tr("%d h %02d min left"), v->env->sd_min / 60, v->env->sd_min % 60);
    else if (v->env->sd_min >= 0) snprintf(t, sizeof t, dm_tr("%d min left"), v->env->sd_min);
    else snprintf(t, sizeof t, dm_tr("%d GB free"), v->env->sd_gb);
    dm_text_right(cv, x, y + 8, DM_S, t, sd_ink);
    x -= dm_text_w(DM_S, t) + 14 + 24;
    dm_icon_sd(cv, x, y + 5, sd_low ? DM_AMBER : v->t.soft);
    x -= 44;

    dm_text_right(cv, x, y + 8, DM_S, state, v->c->analog || ready ? v->t.ink : v->t.soft);
    x -= dm_text_w(DM_S, state) + 20;
    dm_disc(cv, x, y + 16, 7, (v->c->analog && v->s->link) || ready ? v->t.mark : v->t.soft);
    if (v->s->recording) {
        x -= 34;
        dm_text_right(cv, x, y + 8, DM_S, "Recording", DM_RED);
        dm_disc(cv, x - dm_text_w(DM_S, "Recording") - 20, y + 16, 7, DM_RED);
    }
}

static void dm_footer(const dm_view_t *v, const char *hint)
{
    int y = DM_WIN_Y + DM_WIN_H - 56;
    if (v->u->note[0]) dm_text(v->cv, v->px + 62, y, DM_S, v->u->note, v->t.mark);
    else dm_text(v->cv, v->px + 62, y, DM_S, hint, v->t.soft);
}

/* Fly page: the channel, big, with the signal beside it. */
static void dm_hero(const dm_view_t *v, int y)
{
    uint32_t *cv = v->cv;
    char big[4], mhz[16];
    snprintf(big, sizeof big, "%c%d", DM_BAND_LETTER[v->c->band], v->c->chan + 1);
    snprintf(mhz, sizeof mhz, "%d MHz", dm_mhz(v->c));
    dm_text(cv, v->px + 56, y, DM_XL, big, v->t.ink);
    int x = v->px + 56 + dm_text_w(DM_XL, big) + 34;
    dm_text(cv, x, y + 4, DM_L, mhz, v->t.ink);
    dm_text(cv, x, y + 52, DM_S, v->c->analog ? "Tuned now" : "Your last channel", v->t.soft);

    int right = v->px + v->pw - 56;
    if (v->c->analog && v->s->link) {
        char db[16];
        snprintf(db, sizeof db, "%d dBm", v->s->dbm);
        dm_gills(cv, right - 5 * 24, y, 5, dm_signal_steps(v->s->dbm), 11, 44, 13, 1,
                 v->t.mark, v->t.soft);
        dm_text_right(cv, right, y + 56, DM_S, db, v->t.soft);
    } else {
        dm_text_right(cv, right, y + 24, DM_M, v->c->analog ? "No signal" : "Analog is off",
                      v->t.soft);
    }
}

/* What stands at the right end of a line. */
static void dm_row_value(const dm_view_t *v, int item, char *out, size_t n)
{
    out[0] = 0;
    switch (item) {
    case I_GO:
        if (!v->c->analog)
            snprintf(out, n, "%c%d", DM_BAND_LETTER[v->c->band], v->c->chan + 1);
        return;
    case I_SCAN:
        snprintf(out, n, "%s", v->c->scan_all ? "88 channels" : "48 channels");
        return;
    case I_REC: case I_GRID: case I_SCREEN: case I_REMOVE:
        return;
    case I_CLIPS:
        if (v->env->clip_n > 0) snprintf(out, n, "%d", v->env->clip_n);
        return;
    case I_BAND:
        snprintf(out, n, "%s", DM_BAND_NAME[v->c->band]);
        return;
    case I_CHAN:
        snprintf(out, n, "%d", v->c->chan + 1);
        return;
    }
    dm_option(item, dm_current(item, v->c, v->s, v->env), v->c, v->env, out, n);
}

static void dm_row(const dm_view_t *v, int item, int y, int here)
{
    uint32_t *cv = v->cv;
    int kind = dm_kind(item);
    int awake = here && v->u->inside;
    int leaving = item == I_REMOVE;
    uint32_t mark = leaving ? DM_AMBER : v->t.mark;
    int left = v->px + 22, right = v->px + v->pw - 56;
    int ty = y + 24;

    if (here) dm_cursor(cv, left, y, v->pw - 44, DM_ROW_H - 8, mark, v->u->inside);
    const char *title = dm_title(item, v->c, v->s);
    dm_text(cv, left + 40, ty, DM_M, title, here ? v->t.ink : v->t.soft);
    int free_from = left + 40 + dm_text_w(DM_M, title) + 40;

    char val[64];
    dm_row_value(v, item, val, sizeof val);
    uint32_t ink = here ? v->t.ink : v->t.soft;

    if (kind == K_SWITCH) {
        int on = dm_current(item, v->c, v->s, v->env);
        dm_gills(cv, right - 3 * 17 + 9, y + 18, 3, on ? 3 : 0, 8, 32, 9, 0, v->t.mark, v->t.soft);
        dm_text_right(cv, right - 3 * 17 - 14, ty, DM_M, val, on ? ink : v->t.soft);
        return;
    }
    if (kind == K_DO) {
        dm_text_right(cv, right, ty, DM_M, ">", here ? mark : v->t.soft);
        dm_text_right(cv, right - 34, ty, DM_M, val, here ? mark : v->t.soft);
        return;
    }
    if (kind == K_NOTE) {
        dm_text_right(cv, right, ty, DM_M, val, v->t.soft);
        return;
    }

    /* a choice or a level: the value, with arrows while the cursor is on it */
    int vx = right - dm_text_w(DM_M, val) - (awake ? 34 : 0);
    dm_text(cv, vx, ty, DM_M, val, ink);
    if (awake) {
        dm_text_right(cv, right, ty, DM_M, ">", v->t.mark);
        dm_text_right(cv, vx - 16, ty, DM_M, "<", v->t.mark);
    }
    int gills_end = vx - (awake ? 34 : 0) - 34;
    if (kind == K_LEVEL) {
        int n = item == I_VOLUME ? 10 : 9;
        int lit = item == I_VOLUME ? v->c->volume / 10 : (v->c->opacity - 10) / 10;
        if (gills_end - n * 16 > free_from)
            dm_gills(cv, gills_end - n * 16, y + 20, n, lit, 7, 28, 9, 0,
                     here ? v->t.mark : v->t.ink, v->t.soft);
    } else if (item == I_CHAN && gills_end - 8 * 18 > free_from) {
        /* the band's eight channels: tall = this one, half = seen by the last scan */
        for (int ch = 0; ch < DM_CHANS; ch++) {
            int me = ch == v->c->chan, seen = dm_found(v->s, v->c->band, ch);
            int h = me ? 34 : (seen ? 22 : 10);
            dm_gill(cv, gills_end - 8 * 18 + ch * 18, y + 16 + 34 - h, 8, h,
                    me ? v->t.mark : (seen ? v->t.ink : v->t.soft), me || seen ? 255 : 110);
        }
    }
}

static const char *dm_page_hint(const dm_view_t *v, int item)
{
    if (!v->u->inside) return "Up / Down  pages      OK  open      Back  close";
    switch (dm_kind(item)) {
    case K_PICK: case K_LEVEL: return "Right  next      OK  all options      Left / Back  pages";
    case K_SWITCH:             return "OK  switch      Left / Back  pages";
    case K_NOTE:               return "Left / Back  pages";
    }
    return "OK  go      Left / Back  pages";
}

/* "Remove djAI": asked once more, then what happened. */
static void dm_remove(const dm_view_t *v)
{
    uint32_t *cv = v->cv;
    int x = v->px + 62, y = DM_WIN_Y + 190;
    dm_header(v, "Remove djAI");

    if (v->u->view == V_REMOVE) {
        dm_text(cv, x, y, DM_M, "Analog goes off and djAI no longer starts.", v->t.ink);
        dm_text(cv, x, y + 54, DM_M, "After the next restart the goggles are plain DJI O4.", v->t.ink);
        dm_text(cv, x, y + 108, DM_M, "Your clips on the SD card stay.", v->t.soft);
        static const char *const pick[2] = { "Keep djAI", "Remove djAI" };
        for (int i = 0; i < 2; i++) {
            int ry = y + 210 + i * DM_ROW_H, here = i == v->u->pick;
            if (here) dm_cursor(cv, v->px + 22, ry, v->pw - 44, DM_ROW_H - 8, i ? DM_RED : v->t.mark, 1);
            dm_text(cv, x, ry + 24, DM_M, pick[i], here ? v->t.ink : v->t.soft);
        }
        dm_footer(v, "Up / Down  choose      OK  do it      Back  keep djAI");
        return;
    }

    switch (v->env->removal) {
    case DM_RM_WORKING:
        dm_text(cv, x, y, DM_M, "Removing djAI ...", v->t.ink);
        dm_footer(v, "Please wait");
        return;
    case DM_RM_GONE:
        dm_text(cv, x, y, DM_M, "djAI is removed from the goggles.", v->t.ink);
        dm_text(cv, x, y + 54, DM_M, "Restart the goggles to finish.", v->t.soft);
        break;
    default:
        dm_text(cv, x, y, DM_M, "djAI is switched off for good.", v->t.ink);
        dm_text(cv, x, y + 54, DM_M, "Restart the goggles: they start as plain DJI O4.", v->t.ink);
        dm_text(cv, x, y + 108, DM_M, "The goggles do not let djAI delete its own files.", v->t.soft);
        dm_text(cv, x, y + 162, DM_M, "To delete them too, use Uninstall in the djAI app.", v->t.soft);
        break;
    }
    dm_footer(v, "Any key  close");
}

static void dm_page(const dm_view_t *v)
{
    int items[16];
    int page = v->u->page;
    dm_header(v, dm_page_name(page, v->c));

    if (page == DM_HOME) {
        int y = DM_WIN_Y + 190;
        if (v->c->analog) {
            dm_text(v->cv, v->px + 62, y, DM_M, "Leaves analog and shows the DJI home screen.", v->t.ink);
            dm_text(v->cv, v->px + 62, y + 54, DM_M, "Your channel stays saved.", v->t.soft);
        } else {
            dm_text(v->cv, v->px + 62, y, DM_M, "Closes this menu.", v->t.ink);
            dm_text(v->cv, v->px + 62, y + 54, DM_M, "You are on the DJI home screen already.", v->t.soft);
        }
        dm_footer(v, v->c->analog ? "OK  back to DJI O4      Up / Down  pages      Back  close"
                                  : "OK  close      Up / Down  pages      Back  close");
        return;
    }

    int n = dm_page_items(page, v->c, v->env, items);
    int at = dm_limit(v->u->row[page], 0, n - 1);
    int y = DM_WIN_Y + 150;
    int room = 9;
    if (page == DM_FLY) { dm_hero(v, y + 10); y += 150; room = 7; }
    int first = at >= room ? at - room + 1 : 0;
    for (int i = first; i < n && i < first + room; i++, y += DM_ROW_H)
        dm_row(v, items[i], y, i == at);
    if (first + room < n)
        dm_text_right(v->cv, v->px + v->pw - 56, DM_WIN_Y + DM_WIN_H - 56, DM_S, "more below", v->t.mark);
    else if (first > 0)
        dm_text_right(v->cv, v->px + v->pw - 56, DM_WIN_Y + DM_WIN_H - 56, DM_S, "more above", v->t.mark);
    dm_footer(v, dm_page_hint(v, items[at]));
}

/* All options of one item, in place of the page's lines. */
static void dm_list(const dm_view_t *v)
{
    uint32_t *cv = v->cv;
    int item = v->u->item;
    int n = dm_count(item, v->env);
    int now = dm_current(item, v->c, v->s, v->env);
    int at = dm_limit(v->u->pick, 0, n - 1);
    int first = at >= DM_LIST_ROWS ? at - DM_LIST_ROWS + 1 : 0;
    int y = DM_WIN_Y + 150;

    dm_header(v, dm_title(item, v->c, v->s));
    for (int i = first; i < n && i < first + DM_LIST_ROWS; i++, y += DM_LIST_H) {
        char word[64];
        int x = v->px + 62;
        dm_option(item, i, v->c, v->env, word, sizeof word);
        if (i == at) dm_cursor(cv, v->px + 22, y, v->pw - 44, DM_LIST_H - 6, v->t.mark, 1);
        if (item == I_TINT) {
            dm_gills(cv, x, y + 13, 3, 3, 8, 30, 6, 0, DM_ACCENT[i], DM_ACCENT[i]);
            x += 60;
        }
        dm_text(cv, x, y + 18, DM_M, word, i == at ? v->t.ink : v->t.soft);
        if (i == now) dm_text_right(cv, v->px + v->pw - 56, y + 22, DM_S, "set now", v->t.mark);
    }
    dm_footer(v, "Up / Down  choose      OK  set      Left / Back  leave as it is");
}

/* All 88 channels at once. */
static void dm_grid(const dm_view_t *v)
{
    uint32_t *cv = v->cv;
    int col0 = v->px + 250, colw = (v->pw - 250 - 56) / DM_CHANS;
    int y = DM_WIN_Y + 150;
    char t[24];

    dm_header(v, "All channels");
    for (int ch = 0; ch < DM_CHANS; ch++) {
        snprintf(t, sizeof t, "%d", ch + 1);
        dm_text_right(cv, col0 + ch * colw + colw - 20, y, DM_S, t, v->t.soft);
    }
    y += 40;
    for (int b = 0; b < DM_BANDS; b++, y += 58) {
        int row_here = b == v->u->gb;
        snprintf(t, sizeof t, "%c", DM_BAND_LETTER[b]);
        dm_text(cv, v->px + 62, y + 16, DM_M, t, row_here ? v->t.ink : v->t.soft);
        dm_text(cv, v->px + 100, y + 20, DM_S, DM_BAND_NAME[b], v->t.soft);
        for (int ch = 0; ch < DM_CHANS; ch++) {
            int x = col0 + ch * colw;
            int here = row_here && ch == v->u->gc;
            int mine = b == v->c->band && ch == v->c->chan;
            if (here) dm_cursor(cv, x, y + 2, colw - 8, 50, v->t.mark, 1);
            snprintf(t, sizeof t, "%d", DM_MHZ[b][ch]);
            dm_text_right(cv, x + colw - 20, y + 20, DM_S, t,
                          mine ? v->t.mark : (here ? v->t.ink : v->t.soft));
            if (dm_found(v->s, b, ch))        /* seen by the last scan */
                dm_gill(cv, x + colw - 14, y + 18, 5, 18, v->t.mark, 255);
        }
    }
    dm_footer(v, "Arrows  move      OK  take this channel      Back  leave      Gill = seen by the last scan");
}

static void dm_clock(unsigned ms, char *out, size_t n)
{
    unsigned sec = ms / 1000u;
    snprintf(out, n, "%u:%02u", sec / 60u, sec % 60u);
}

/* The recordings: the chosen clip's picture on the left, the list on the right. */
static void dm_clips(const dm_view_t *v)
{
    uint32_t *cv = v->cv;
    int n = v->env->clip_n;
    int x = v->px + 62, y = DM_WIN_Y + 160;
    char t[96];

    dm_header(v, "My clips");
    if (n <= 0) {
        dm_text(cv, x, y + 30, DM_M, "No clips yet.", v->t.ink);
        dm_text(cv, x, y + 84, DM_M, "Record one on the Fly page.", v->t.soft);
        dm_footer(v, "Left / Back  leave");
        return;
    }
    int at = dm_limit(v->u->clip, 0, n - 1);

    if (v->c->clip_grid && !v->u->erase) {
        /* all previews: 4 across, 3 down, the chosen one framed in the mark colour */
        int first = dm_grid_first(at, n);
        snprintf(t, sizeof t, dm_tr("%d of %d"), at + 1, n);
        dm_text_right(cv, v->px + v->pw - 56, DM_WIN_Y + 128, DM_S, t, v->t.soft);
        for (int k = 0; k < DM_GRID_N && first + k < n; k++) {
            int i = first + k;
            int tx = x + (k % DM_GRID_COLS) * (240 + 26), ty = y + (k / DM_GRID_COLS) * 197;
            int slot = (i % DM_GRID_N);                 /* the loader keeps clip i in slot i mod 12 */
            const unsigned short *th = v->env->grid_clip[slot] == v->env->clip[i] ? v->env->grid[slot] : NULL;
            if (i == at) {
                uint32_t m = v->t.mark;
                dm_box(cv, tx - 7, ty - 7, 254, 5, m, 255);
                dm_box(cv, tx - 7, ty + 137, 254, 5, m, 255);
                dm_box(cv, tx - 7, ty - 2, 5, 139, m, 255);
                dm_box(cv, tx + 242, ty - 2, 5, 139, m, 255);
            }
            if (th) {
                for (int j = 0; j < 135; j++) {
                    uint32_t *row = cv + (long)(ty + j) * DM_SCREEN_W + tx;
                    const unsigned short *src = th + j * 240;
                    for (int q = 0; q < 240; q++) {
                        unsigned p = src[q];
                        unsigned r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
                        row[q] = 0xFF000000u | ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31);
                    }
                }
            } else {
                dm_box(cv, tx, ty, 240, 135, 0x000000, 150);
                dm_text(cv, tx + 70, ty + 56, DM_S, "Preview ...", v->t.soft);
            }
            snprintf(t, sizeof t, "%04d", v->env->clip[i]);
            dm_text(cv, tx, ty + 150, DM_S, t, i == at ? v->t.ink : v->t.soft);
            if (th && v->env->grid_ms[slot]) {
                dm_clock(v->env->grid_ms[slot], t, sizeof t);
                dm_text_right(cv, tx + 240, ty + 150, DM_S, t, v->t.soft);
            }
        }
        dm_footer(v, "Arrows  choose      OK  play      Left / Back  leave");
        return;
    }

    /* 240 x 135 shown three times as large */
    if (v->env->thumb) {
        for (int j = 0; j < 405; j++) {
            uint32_t *row = cv + (long)(y + j) * DM_SCREEN_W + x;
            const unsigned short *src = v->env->thumb + (j / 3) * 240;
            for (int i = 0; i < 720; i++) {
                unsigned p = src[i / 3];
                unsigned r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
                row[i] = 0xFF000000u | ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31);
            }
        }
    } else {
        dm_box(cv, x, y, 720, 405, 0x000000, 150);
        dm_text(cv, x + 250, y + 190, DM_S, "Making the preview ...", v->t.soft);
    }
    snprintf(t, sizeof t, "Clip %04d", v->env->clip[at]);
    dm_text(cv, x, y + 440, DM_L, t, v->t.ink);
    if (v->env->thumb && v->env->thumb_ms) {
        dm_clock(v->env->thumb_ms, t, sizeof t);
        dm_text(cv, x, y + 494, DM_S, t, v->t.soft);
    }
    snprintf(t, sizeof t, dm_tr("%d of %d"), at + 1, n);
    dm_text_right(cv, x + 720, y + 448, DM_S, t, v->t.soft);

    int lx = x + 720 + 40, lw = v->px + v->pw - 34 - lx;
    int first = at >= DM_CLIP_ROWS ? at - DM_CLIP_ROWS + 1 : 0;
    for (int i = first, ry = y; i < n && i < first + DM_CLIP_ROWS; i++, ry += 54) {
        if (i == at) dm_cursor(cv, lx, ry, lw, 48, v->u->erase ? DM_RED : v->t.mark, 1);
        snprintf(t, sizeof t, "%04d", v->env->clip[i]);
        dm_text(cv, lx + 40, ry + 13, DM_M, t, i == at ? v->t.ink : v->t.soft);
    }
    if (v->u->erase) {
        snprintf(t, sizeof t, dm_tr("Delete clip %04d?   OK  yes, delete      any other key  keep"),
                 v->env->clip[at]);
        dm_text(cv, v->px + 62, DM_WIN_Y + DM_WIN_H - 56, DM_S, t, DM_RED);
    } else {
        dm_footer(v, "Up / Down  choose      OK  play      Right  delete      Left / Back  leave");
    }
}

/* -------------------------------------------- while the goggles are busy -- */

/* The radio is being switched: the big wordmark breathes, a thin line fills up. */
static void dm_radio_view(const dm_view_t *v)
{
    uint32_t *cv = v->cv;
    const dm_radio_t *r = &v->env->radio;
    int cx = DM_WIN_X + DM_WIN_W / 2;
    int my = 450;                 /* right over the wordmark in our wallpaper (centre 956, 564) */
    int working = r->state == DM_RADIO_SETUP || r->state == DM_RADIO_BACK;
    dm_stamp(cv, 956 - DM_MARK_L_W / 2, my, DM_MARK_L, DM_MARK_L_W, DM_MARK_L_H, v->t.ink,
             working ? 60 + v->env->pulse * 195 / 255 : 255);

    const char *head, *line;
    uint32_t col = v->t.ink, bar = v->t.mark;
    switch (r->state) {
    case DM_RADIO_BACK:  head = "Back to DJI O4";       line = "The radio goes back to DJI digital."; break;
    case DM_RADIO_READY: head = "Analog is ready";      line = ""; break;
    case DM_RADIO_FAIL:  head = "Analog did not start"; line = "The goggles go back to DJI O4. Try again from the menu.";
                         col = bar = DM_AMBER; break;
    default:             head = "Starting analog";      line = "One moment, the radio is still switching over."; break;
    }
    int ty = my + DM_MARK_L_H + 80;
    dm_text(cv, cx - dm_text_w(DM_L, head) / 2, ty, DM_L, head, col);
    int bw = 640, bx = cx - bw / 2, by = ty + 82;
    dm_pane(cv, bx, by, bw, 8, 4, v->t.soft, 60);
    int fill = bw * r->pct / 100;
    if (fill > 0) dm_pane(cv, bx, by, fill < 8 ? 8 : fill, 8, 4, bar, 255);
    dm_text(cv, cx - dm_text_w(DM_S, line) / 2, by + 46, DM_S, line, v->t.soft);
    if (v->env->scan_asked) {
        const char *h = v->env->stopping ? "The scan is called off" : "Back  call off the scan";
        dm_text(cv, cx - dm_text_w(DM_S, h) / 2, DM_WIN_Y + DM_WIN_H - 56, DM_S, h,
                v->env->stopping ? v->t.mark : v->t.soft);
    }
}

/* A scan is running: where it is, how far, the strongest so far, and how to stop. */
static void dm_scan_view(const dm_view_t *v)
{
    uint32_t *cv = v->cv;
    const dm_scan_t *sc = &v->env->scan;
    int x = DM_WIN_X + 90, right = DM_WIN_X + DM_WIN_W - 90;
    int y = DM_WIN_Y + 56;
    char t[64], big[4];

    dm_stamp(cv, x, y, DM_MARK, DM_MARK_W, DM_MARK_H, v->t.ink, 255);
    dm_text(cv, x + DM_MARK_W + 56, y + 16, DM_L, "Scanning",
            dm_mix(v->t.soft, v->t.ink, 60 + v->env->pulse * 195 / 255));
    if (sc->total > 0) snprintf(t, sizeof t, dm_tr("%d of %d channels"), sc->done, sc->total);
    else snprintf(t, sizeof t, "Starting");
    dm_text_right(cv, right, y + 26, DM_M, t, v->t.soft);

    int hy = y + 190;
    snprintf(big, sizeof big, "%c%d", DM_BAND_LETTER[sc->band], sc->chan + 1);
    dm_text(cv, x, hy, DM_XL, big, v->t.ink);
    int bx = x + dm_text_w(DM_XL, big) + 44;
    snprintf(t, sizeof t, "%d MHz", DM_MHZ[sc->band][sc->chan]);
    dm_text(cv, bx, hy + 6, DM_L, t, v->t.ink);
    dm_text(cv, bx, hy + 66, DM_S, DM_BAND_NAME[sc->band], v->t.soft);

    /* one gill per channel, lit as far as the scan has got */
    int n = sc->total > 0 ? sc->total : 1;
    int step = (right - x) / n, gw = step * 2 / 3;
    if (gw < 3) gw = 3;
    dm_gills(cv, x, hy + 170, n, sc->done, gw, 44, step - gw, 0, v->t.mark, v->t.soft);

    int sy = hy + 290;
    dm_text(cv, x, sy, DM_S, "Strongest so far", v->t.soft);
    if (sc->done > 0) {
        snprintf(t, sizeof t, "%c%d    %d MHz", DM_BAND_LETTER[sc->best_band], sc->best_chan + 1,
                 DM_MHZ[sc->best_band][sc->best_chan]);
        dm_text(cv, x, sy + 44, DM_L, t, v->t.ink);
        snprintf(t, sizeof t, "%d dBm", sc->best_dbm);
        dm_text_right(cv, right, sy + 54, DM_M, t, v->t.ink);
        dm_gills(cv, right - dm_text_w(DM_M, t) - 150, sy + 44, 5, dm_signal_steps(sc->best_dbm),
                 12, 40, 8, 1, v->t.mark, v->t.soft);
    }

    const char *h = v->env->stopping ? "Stopping ..."
                  : v->env->scan_from_dji ? "Back  stop scanning"
                                          : "Back  stop and keep your channel";
    dm_text(cv, x, DM_WIN_Y + DM_WIN_H - 56, DM_S, h, v->env->stopping ? v->t.mark : v->t.soft);
}

/* ------------------------------------------------------------ the window -- */

/* Clears the window's place on the canvas and draws the menu into it. */
/* The menu over the live picture (not a busy screen): only the window is covered. */
static int dm_over_video(const dm_cfg_t *c, const dm_env_t *env)
{
    (void)c;
    return env->video && env->show != DM_SHOW_RADIO && env->show != DM_SHOW_SCAN;
}

static void dm_paint(uint32_t *cv, const dm_cfg_t *c, const dm_status_t *s, const dm_ui_t *u,
                     const dm_env_t *env)
{
    dm_lang_use(c, env);
    dm_view_t v = { cv, c, s, u, env,
                    { DM_GROUND, DM_INK, DM_SOFT, DM_ACCENT[dm_limit(c->tint, 0, DM_ACCENT_N - 1)] }, 0, 0, 0 };
    int busy = env->show == DM_SHOW_RADIO || env->show == DM_SHOW_SCAN;
    int solid = busy ? 100 : dm_limit(c->opacity, 20, 100);   /* how dark the veil is */
    v.sx = c->side ? DM_WIN_X + DM_WIN_W - DM_SIDE_W : DM_WIN_X;
    v.px = c->side ? DM_WIN_X : DM_WIN_X + DM_SIDE_W;
    v.pw = DM_WIN_W - DM_SIDE_W;

    if (dm_over_video(c, env)) {
        /* Over the live picture: the picture stays visible around the window, the window
         * itself is solid dark so every word reads. */
        memset(cv, 0, (size_t)DM_SCREEN_W * DM_SCREEN_H * 4);
        g_dm_shade = 0;
        dm_veil(cv, DM_VEIL_X, DM_VEIL_Y, DM_VEIL_W, DM_VEIL_H, v.t.ground, 255);
    } else {
        /* Over the DJI home: the whole screen is ours, our wallpaper hides the DJI screen. */
        for (long i = 0; i < (long)DM_SCREEN_W * DM_SCREEN_H; i++)
            cv[i] = 0xFF000000u | (env->wall_px ? env->wall_px[i] & 0xFFFFFFu : DM_GROUND);
        g_dm_shade = (100 - solid) * 3;                   /* a shadow under the letters at the soft edges */
        int a = 255 * solid / 100;
        dm_veil(cv, DM_VEIL_X, DM_VEIL_Y, DM_VEIL_W, DM_VEIL_H, v.t.ground, a < 235 ? a : 235);
    }
    if (busy) {
        if (env->show == DM_SHOW_RADIO) dm_radio_view(&v);
        else dm_scan_view(&v);
        return;
    }
    dm_sidebar(&v);
    if (u->view == V_LIST) dm_list(&v);
    else if (u->view == V_GRID) dm_grid(&v);
    else if (u->view == V_CLIPS) dm_clips(&v);
    else if (u->view == V_REMOVE || u->view == V_REMOVED) dm_remove(&v);
    else dm_page(&v);

}

#endif /* DM_PAINT_H */
