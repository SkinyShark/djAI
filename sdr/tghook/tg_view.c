// SPDX-License-Identifier: AGPL-3.0-or-later
/* The view's decode path (view.c clean()/block_done()/decode()/field_end()) for the daemon: the receiver's offset taken
 * out of the phases (offset.c), the decoder fed in pieces (fm_cvbs_demod.c), and each field judged clear or not
 * (video.h). Only the picture's way to the screen is the daemon's: its 640 x 360 canvas instead of the video plane. */
#include "tg_names.h"
#include "tg_view.h"
#include "fm_cvbs_demod.h"
#include "offset.h"
#include "video.h"

#define RADIO_RATE   15360000u
#define SURE_AFTER   8                  /* fields */
#define FORGET_AFTER 45
#define PIECE        2048u              /* shorter than the vertical blanking: a field's end is seen before its lines are drawn over */

static fm_cvbs_demod_t D;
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
    g_good = g_bad = 0;
    g_jumps = g_steps = 0;
    g_hsync0 = D.hsync_count;
}

static void field_end(void (*field)(int))
{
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
    if (lost && fm_cvbs_skip(&D, lost) > 0) { field_end(field); fields++; }
    for (unsigned left = (unsigned)n, k; left; left -= k, ph += k) {
        k = left < PIECE ? left : PIECE;
        if (fm_cvbs_process_phase8(&D, ph, k) > 0) { field_end(field); fields++; }
    }
    return fields;
}

/* Lines blended, columns nearest: 240 or 288 lines to 360 rows, 640 columns to 640 or 480 */
void tgv_blit(uint32_t *dst, int stride, int wide, int y0, int y1)
{
    const int h = D.out_h > 0 ? D.out_h : 240;
    const int x0 = wide ? 0 : 80, w = wide ? 640 : 480;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = dst + y * stride;
        const int p = ((2 * y + 1) * h * 128) / 360 - 128;       /* source line, Q8, at the row's centre */
        int s = p < 0 ? 0 : p >> 8;
        const unsigned f = p < 0 ? 0u : (unsigned)p & 255u;
        const uint32_t *a = D.fb + s * CVBS_OUT_W, *b = D.fb + (s + 1 < h ? s + 1 : s) * CVBS_OUT_W;
        for (int x = 0; x < x0; x++) row[x] = 0xff000000u;
        for (int x = 0; x < w; x++) {
            const int sx = (x * 640 + 320) / w;
            const uint32_t u = a[sx], v = b[sx];
            const uint32_t rb = ((u & 0xff00ffu) * (256u - f) + (v & 0xff00ffu) * f) >> 8 & 0xff00ffu;
            const uint32_t g = ((u & 0xff00u) * (256u - f) + (v & 0xff00u) * f) >> 8 & 0xff00u;
            row[x0 + x] = 0xff000000u | rb | g;
        }
        for (int x = x0 + w; x < 640; x++) row[x] = 0xff000000u;
    }
}

int tgv_pal(void) { return D.out_h == 288; }
int tgv_locked(void) { return D.hsync_locked; }
int tgv_color(void) { return D.color_locked; }
uint32_t tgv_hsyncs(void) { return D.hsync_count; }
