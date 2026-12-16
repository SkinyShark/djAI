// SPDX-License-Identifier: AGPL-3.0-or-later
/* The view's decode path (view.c clean()/block_done()/decode()/field_end()) for the daemon: the receiver's offset taken
 * out of the phases (offset.c), the decoder fed in pieces (fm_cvbs_demod.c), and each field judged clear or not
 * (video.h). Only the picture's way to the screen is the daemon's: its 640 x 360 canvas instead of the video plane. */
#include "tg_names.h"
#include "tg_view.h"
#include "fm_cvbs_demod.h"
#include "offset.h"
#include "video.h"
#include "picture.h"
#include <string.h>

#define RADIO_RATE   15360000u
#define SURE_AFTER   8                  /* fields */
#define FORGET_AFTER 45
#define PIECE        2048u              /* shorter than the vertical blanking: a field's end is seen before its lines are drawn over */

static fm_cvbs_demod_t D;
static parity_t g_parity;
static int g_lower, g_vlocked;
static int g_good, g_bad, g_at;
static unsigned g_jumps, g_steps;
static uint32_t g_hsync0;
unsigned tgv_odd_fields, tgv_lost_events, tgv_odd_after_lost; static int g_lost_recent;

void tgv_reset(void)
{
    fm_cvbs_init(&D, RADIO_RATE, 1);
    D.despike = CVBS_CLICK_IMPULSES;    /* settings.c defaults: click filter "Phase", steady black, flywheel */
    D.steady_black = 1;
    D.flywheel = 1;
    for (int a = 0; a < 4; a++) offset_forget(a);
    static int pic;
    if (!pic) { picture_init(); pic = 1; }
    memset(&g_parity, 0, sizeof g_parity); g_vlocked = 0; g_lower = 0;
    g_good = g_bad = 0;
    g_jumps = g_steps = 0;
    g_hsync0 = D.hsync_count;
}

/* Fields from the decoder to the scaler thread (view.c's P): only the decoder moves g_fwr, only the scaler g_frd */
#define FIELDS 3
static field_t g_f[FIELDS];
static unsigned g_fwr, g_frd;
unsigned tgv_late;

/* view.c field_begin(): which field comes next */
static void field_next(void)
{
    if (D.v_locked && !g_vlocked) memset(&g_parity, 0, sizeof g_parity);
    g_vlocked = D.v_locked;
    g_lower = parity_next(&g_parity, D.vs_frac);
}

/* view.c field_grow() of the whole field at its end */
static void field_hand(void)
{
    const unsigned wr = g_fwr;
    if (wr - __atomic_load_n(&g_frd, __ATOMIC_ACQUIRE) >= FIELDS) { tgv_late++; return; }
    field_t *f = &g_f[wr % FIELDS];
    f->h = D.out_h == 288 ? 288 : 240;
    f->lower = g_lower;
    memcpy(f->y, D.out_y, (size_t)f->h * FIELD_W);
    for (int p = 0; p < 2; p++) memcpy(f->c[p], D.out_c[p], (size_t)f->h * FIELD_W / 2);
    memcpy(f->noise, D.line_noise, (size_t)f->h);
    __atomic_store_n(&g_fwr, wr + 1u, __ATOMIC_RELEASE);
}

static void field_end(void (*field)(int))
{
    field_hand();
    field_next();
    { const int l = D.lines_last_field, pal = D.out_h == 288; if (pal ? (l != 312 && l != 313) : (l != 262 && l != 263)) { tgv_odd_fields++; if (g_lost_recent) tgv_odd_after_lost++; } g_lost_recent = 0; }
    const unsigned lines = D.hsync_count - g_hsync0;
    const int clear = lines > 200 && g_jumps * 100ull < g_steps * (unsigned long long)NOISE_CLEAR;
    g_jumps = g_steps = 0;
    g_hsync0 = D.hsync_count;
    g_bad = clear ? 0 : g_bad + 1;
    g_good = clear ? g_good + 1 : 0;
    if (field) field(clear);
}

int tgv_block(uint8_t *ph, int n, uint32_t lost, int gain, void (*field)(int clear))
{
    /* the radio leads the gain itself: its small steps hardly move the offset, only a large one is learnt again */
    if (gain - g_at >= 6 || g_at - gain >= 6) { g_at = gain; offset_regain(); }
    float d[2];
    offset_remove(ph, n, 0, g_good >= SURE_AFTER, d);
    if (g_bad >= FORGET_AFTER) for (int a = 0; a < 4; a++) offset_forget(a);
    g_jumps += noise_steps(ph, n); g_steps += (unsigned)n;
    int fields = 0;
    if (lost) { tgv_lost_events++; g_lost_recent = 1; }
    if (lost) {
        const int gone = fm_cvbs_skip(&D, lost);
        if (gone > 1) g_parity.n += (unsigned)(gone - 1);  /* parity_next tells the fields apart by counting them */
        if (gone > 0) { field_end(field); fields++; }
    }
    for (unsigned left = (unsigned)n, k; left; left -= k, ph += k) {
        k = left < PIECE ? left : PIECE;
        if (fm_cvbs_process_phase8(&D, ph, k) > 0) { field_end(field); fields++; }
    }
    return fields;
}

/* ---- scaler thread: view.c scaler() for a whole field ---- */
static scaler_t g_s;
static calm_t g_calm_st;
static uint8_t g_py[PIC_H][PIC_W], g_puv[PIC_H / 2][PIC_W];

unsigned tgv_waiting(void) { return __atomic_load_n(&g_fwr, __ATOMIC_ACQUIRE) - g_frd; }

int tgv_scale(void)
{
    if (!tgv_waiting()) return 0;
    field_t *f = &g_f[g_frd % FIELDS];
    picture_begin(&g_s, f);
    for (int l = 0; l < f->h; l += 8) {
        const int e = l + 8 < f->h ? l + 8 : f->h;
        field_calm(&g_calm_st, f, l, e);
        picture_across(&g_s, f, l, e);
    }
    picture_down(&g_s, f, &g_py[0][0], &g_puv[0][0], PIC_W, 0, PIC_H);
    __atomic_store_n(&g_frd, g_frd + 1u, __ATOMIC_RELEASE);
    return 1;
}

/* Rec.709 video range (picture.c's field_lines_from_argb) back to ARGB */
static inline uint32_t argb(int y, int u, int v)
{
    const int c = (y - 16) * 298, d = u - 128, e = v - 128;
    int r = (c + 459 * e + 128) >> 8, g = (c - 55 * d - 136 * e + 128) >> 8, b = (c + 541 * d + 128) >> 8;
    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
    return 0xff000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

/* the scaler's 1280 x 720 halved: 2 x 2 luma averaged, each pair's colour */
static inline uint32_t px2(int y, int x)
{
    const uint8_t *a = &g_py[2 * y][2 * x], *b = &g_py[2 * y + 1][2 * x];
    const int l = (a[0] + a[1] + b[0] + b[1] + 2) >> 2;
    return argb(l, g_puv[y][2 * x], g_puv[y][2 * x + 1]);
}

void tgv_blit(uint32_t *dst, int stride, int wide, int y0, int y1)
{
    const int x0 = wide ? 0 : 80, w = wide ? 640 : 480;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = dst + y * stride;
        for (int x = 0; x < x0; x++) row[x] = 0xff000000u;
        if (wide) for (int x = 0; x < 640; x++) row[x] = px2(y, x);
        else for (int x = 0; x < w; x++) row[x0 + x] = px2(y, (x * 4 + 1) / 3);
        for (int x = x0 + w; x < 640; x++) row[x] = 0xff000000u;
    }
}

int tgv_pal(void) { return D.out_h == 288; }
int tgv_locked(void) { return D.hsync_locked; }
int tgv_color(void) { return D.color_locked; }
uint32_t tgv_hsyncs(void) { return D.hsync_count; }
