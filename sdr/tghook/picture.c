// SPDX-License-Identifier: AGPL-3.0-or-later
#include "picture.h"
#include <math.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

/* Cubic interpolation (Catmull-Rom) with weights in 1/128. The two outer taps are never positive:
 * stored as magnitudes and subtracted with saturation, everything stays in 16 bits. */
typedef struct { uint8_t w[4]; } taps_t;

static taps_t cubic(double t) {
    double w[4] = { 0.5 * t * (1 - t) * (1 - t), 1 - 2.5 * t * t + 1.5 * t * t * t,
                    0.5 * t * (1 + 4 * t - 3 * t * t), 0.5 * t * t * (1 - t) };
    taps_t k;
    for (int i = 0; i < 4; i++) k.w[i] = (uint8_t)lround(w[i] * 128);
    int sum = k.w[1] + k.w[2] - k.w[0] - k.w[3];        /* flat areas must stay exact */
    k.w[t < 0.5 ? 1 : 2] = (uint8_t)(k.w[t < 0.5 ? 1 : 2] + 128 - sum);
    return k;
}

static inline __attribute__((unused)) uint8_t tap4(int a, int b, int c, int d, const uint8_t *w) {
    int v = (b * w[1] + c * w[2] - a * w[0] - d * w[3] + 64) >> 7;
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* Across: 16 output pixels at a time come from 16 neighbouring input pixels (11 at 4/9). */
#define GROUP 16
/* Each table is an array of its own: LD1 of four registers, and the LDP the compiler makes of neighbouring Q loads,
 * are slow on in-order cores (llvm-mca's A55 model: 8 and 6 cycles against 4 for single loads) */
#define GROUPS_MAX (PIC_W / GROUP)
typedef struct { int16_t base[GROUPS_MAX]; uint8_t idx[4][GROUPS_MAX][GROUP], w[4][GROUPS_MAX][GROUP]; } group_t;
static group_t g_luma, g_chroma;

#define PAD 16          /* edge pixels repeated on both sides of a line */

static void build_groups(group_t *g, int out, int in) {
    for (int i = 0; i < out / GROUP; i++)
        for (int k = 0; k < GROUP; k++) {
            double x = (i * GROUP + k + 0.5) * in / out - 0.5;
            int x0 = (int)floor(x);
            if (!k) g->base[i] = (int16_t)(x0 - 1);
            taps_t t = cubic(x - x0);
            for (int j = 0; j < 4; j++) {
                g->idx[j][i][k] = (uint8_t)(x0 - 1 + j - g->base[i]);
                g->w[j][i][k] = t.w[j];
            }
        }
}

void picture_init(void) {
    build_groups(&g_luma, PIC_W, FIELD_W);
    build_groups(&g_chroma, PIC_W / 2, FIELD_W / 2);
}

static void across(const uint8_t *src, int in, uint8_t *dst, const group_t *g, int groups) {
    uint8_t line[FIELD_W + 2 * PAD];
    memset(line, src[0], PAD);
    memcpy(line + PAD, src, (size_t)in);
    memset(line + PAD + in, src[in - 1], PAD);
    for (int i = 0; i < groups; i++, dst += GROUP) {
        const uint8_t *s = line + PAD + g->base[i];
#ifdef __ARM_NEON
        const uint8x16_t v = vld1q_u8(s);
        const uint8x16x4_t ix = { { vld1q_u8(g->idx[0][i]), vld1q_u8(g->idx[1][i]), vld1q_u8(g->idx[2][i]), vld1q_u8(g->idx[3][i]) } };
        const uint8x16x4_t w = { { vld1q_u8(g->w[0][i]), vld1q_u8(g->w[1][i]), vld1q_u8(g->w[2][i]), vld1q_u8(g->w[3][i]) } };
        const uint8x16_t a = vqtbl1q_u8(v, ix.val[0]), b = vqtbl1q_u8(v, ix.val[1]);
        const uint8x16_t c = vqtbl1q_u8(v, ix.val[2]), d = vqtbl1q_u8(v, ix.val[3]);
        uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(b), vget_low_u8(w.val[1])), vget_low_u8(c), vget_low_u8(w.val[2]));
        uint16x8_t hi = vmlal_high_u8(vmull_high_u8(b, w.val[1]), c, w.val[2]);
        lo = vqsubq_u16(lo, vmlal_u8(vmull_u8(vget_low_u8(a), vget_low_u8(w.val[0])), vget_low_u8(d), vget_low_u8(w.val[3])));
        hi = vqsubq_u16(hi, vmlal_high_u8(vmull_high_u8(a, w.val[0]), d, w.val[3]));
        vst1q_u8(dst, vqrshrn_high_n_u16(vqrshrn_n_u16(lo, 7), hi, 7));
#else
        for (int k = 0; k < GROUP; k++) {
            const uint8_t w[4] = { g->w[0][i][k], g->w[1][i][k], g->w[2][i][k], g->w[3][i][k] };
            dst[k] = tap4(s[g->idx[0][i][k]], s[g->idx[1][i][k]], s[g->idx[2][i][k]], s[g->idx[3][i][k]], w);
        }
#endif
    }
}

#define OSD_WHITE 225                   /* the text is brighter than nearly all of a camera's picture, */
#define OSD_BLACK 80                    /* and has a black edge in the same line */
#define OSD_SURE  16

static void find_text(scaler_t *s, int l) {
    const uint8_t *p = s->across[0][l];
    uint8_t *text = s->text[l];
    unsigned n = 0;
    int b = 0;
#ifdef __ARM_NEON
    /* pairwise max/min/sum trees keep the blocks apart and the results in vectors: per-block reductions and
     * moves to general registers cost ~40 cycles a block on an A55 */
    for (; b + 8 <= PIC_W / OSD_BLOCK; b += 8, p += 8 * OSD_BLOCK) {
        uint8x16_t x[8];
        for (int i = 0; i < 8; i++) x[i] = vld1q_u8(p + i * OSD_BLOCK);
        const uint8x16_t h4 = vpmaxq_u8(vpmaxq_u8(vpmaxq_u8(x[0], x[1]), vpmaxq_u8(x[2], x[3])), vpmaxq_u8(vpmaxq_u8(x[4], x[5]), vpmaxq_u8(x[6], x[7])));
        const uint8x16_t l4 = vpminq_u8(vpminq_u8(vpminq_u8(x[0], x[1]), vpminq_u8(x[2], x[3])), vpminq_u8(vpminq_u8(x[4], x[5]), vpminq_u8(x[6], x[7])));
        const uint8x8_t hi = vpmax_u8(vget_low_u8(h4), vget_high_u8(h4)), lo = vpmin_u8(vget_low_u8(l4), vget_high_u8(l4));
        const uint8x8_t t = vand_u8(vcge_u8(hi, vdup_n_u8(OSD_WHITE)), vcle_u8(lo, vdup_n_u8(OSD_BLACK)));
        vst1_u8(text + b, vand_u8(t, vdup_n_u8(1)));
        if (vget_lane_u64(vreinterpret_u64_u8(t), 0)) {
            const uint8x16_t w = vdupq_n_u8(OSD_WHITE);
            uint8x16_t c[8];
            for (int i = 0; i < 8; i++) c[i] = vcgeq_u8(x[i], w);       /* -1 each, summed mod 256 */
            const uint8x16_t c4 = vpaddq_u8(vpaddq_u8(vpaddq_u8(c[0], c[1]), vpaddq_u8(c[2], c[3])), vpaddq_u8(vpaddq_u8(c[4], c[5]), vpaddq_u8(c[6], c[7])));
            const uint8x8_t cnt = vreinterpret_u8_s8(vneg_s8(vreinterpret_s8_u8(vpadd_u8(vget_low_u8(c4), vget_high_u8(c4)))));
            n += vaddlv_u8(vand_u8(cnt, t));
        }
    }
#endif
    for (; b < PIC_W / OSD_BLOCK; b++, p += OSD_BLOCK) {
        uint8_t hi = 0, lo = 255, c = 0;
        for (int x = 0; x < OSD_BLOCK; x++) {
            hi = p[x] > hi ? p[x] : hi;
            lo = p[x] < lo ? p[x] : lo;
            c = (uint8_t)(c + (p[x] >= OSD_WHITE));
        }
        text[b] = hi >= OSD_WHITE && lo <= OSD_BLACK;
        n += text[b] ? c : 0;
    }
    s->white[0][l] = (uint16_t)n;
}

static void build_taps(scaler_t *s, int h);

void picture_begin(scaler_t *s, const field_t *f) {
    if (s->h == f->h && s->lower != f->lower) {
        /* not filled in yet for this field: white[0] is the last field's, white[1] the one's before */
        const uint16_t *up = s->white[s->lower ? 1 : 0], *low = s->white[s->lower ? 0 : 1];
        unsigned same = 0, higher = 0;
        for (int l = 1; l < f->h; l++) {
            same += (unsigned)(low[l] > up[l] ? low[l] - up[l] : up[l] - low[l]);
            higher += (unsigned)(low[l - 1] > up[l] ? low[l - 1] - up[l] : up[l] - low[l - 1]);
        }
        if (higher * 5 < same * 4 && s->osd < OSD_SURE) s->osd++;
        else if (same * 5 < higher * 4 && s->osd > -OSD_SURE) s->osd--;
    }
    memcpy(s->white[1], s->white[0], sizeof s->white[0]);
    if (s->taps_h != f->h) build_taps(s, f->h);
    s->h = f->h;
    s->lower = f->lower;
}

void picture_across(scaler_t *s, const field_t *f, int line0, int line1) {
    for (int l = line0; l < line1; l++) {
        across(f->y[l], FIELD_W, s->across[0][l], &g_luma, PIC_W / GROUP);
        find_text(s, l);
        for (int p = 0; p < 2; p++)
            across(f->c[p][l], FIELD_W / 2, s->across[1 + p][l], &g_chroma, PIC_W / 2 / GROUP);
    }
}

/* Where an output row lies among the field's lines: the two fields sit half a field line apart. */
static double row_pos(int h, int lower, int row, int rows) { return ((row + 0.5) * 2 * h / rows - 0.5 - (lower ? 1 : 0)) / 2; }
#define TEXT_MOVE(lower) ((lower) ? -0.25 : 0.25)       /* text_row */

static row_tap_t row_tap(int h, int lower, int row, int rows, double move) {
    const double pos = row_pos(h, lower, row, rows) + move;
    const int l0 = (int)floor(pos);
    const taps_t t = cubic(pos - l0);
    row_tap_t r = { (int16_t)l0, { t.w[0], t.w[1], t.w[2], t.w[3] } };
    return r;
}

/* The rows' filters depend only on the field's height and which field it is */
static void build_taps(scaler_t *s, int h) {
    for (int lower = 0; lower < 2; lower++) {
        for (int row = 0; row < PIC_H; row++) {
            s->luma[lower][row] = row_tap(h, lower, row, PIC_H, 0);
            s->text_taps[lower][row] = row_tap(h, lower, row, PIC_H, TEXT_MOVE(lower));
        }
        for (int row = 0; row < PIC_H / 2; row++) s->chroma[lower][row] = row_tap(h, lower, row, PIC_H / 2, 0);
        for (int from = 0; from < PIC_H; from += 2)     /* two rows share one of the colours; the second needs the later line */
            for (int osd = 0; osd < 2; osd++) {
                const double y = row_pos(h, lower, from + 1, PIC_H), c = row_pos(h, lower, from / 2, PIC_H / 2);
                const double p = fmax(osd ? fmax(y, y + TEXT_MOVE(lower)) : y, c);
                s->need[lower][osd][from / 2] = (int16_t)((int)floor(p) + 2);  /* the lowest of the filter's four lines */
            }
    }
    s->taps_h = h;
}

int picture_ready(const scaler_t *s, const field_t *f, int from, int lines) {
    if (lines >= f->h) return PIC_H;
    const int16_t *need = s->need[f->lower != 0][s->osd > 0];
    for (; from < PIC_H; from += 2)
        if (need[from / 2] >= lines) break;
    return from;
}

static taps_t row_taps(const field_t *f, const row_tap_t *t, const uint8_t *plane, const uint8_t *r[4], int *line) {
    const int l0 = t->line;
    if (line) *line = l0;
    for (int j = 0; j < 4; j++) {
        int l = l0 - 1 + j;
        r[j] = plane + (size_t)(l < 0 ? 0 : l >= f->h ? f->h - 1 : l) * PIC_W;
    }
    taps_t k = { { t->w[0], t->w[1], t->w[2], t->w[3] } };
    return k;
}

#ifdef __ARM_NEON
typedef struct { uint8x16_t w[4]; } vtaps_t;
static inline vtaps_t vtaps(taps_t t) {
    return (vtaps_t){ { vdupq_n_u8(t.w[0]), vdupq_n_u8(t.w[1]), vdupq_n_u8(t.w[2]), vdupq_n_u8(t.w[3]) } };
}
static inline uint8x16_t down16v(uint8x16_t a, uint8x16_t b, uint8x16_t c, uint8x16_t d, const vtaps_t *t) {
    uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(b), vget_low_u8(t->w[1])), vget_low_u8(c), vget_low_u8(t->w[2]));
    uint16x8_t hi = vmlal_high_u8(vmull_high_u8(b, t->w[1]), c, t->w[2]);
    lo = vqsubq_u16(lo, vmlal_u8(vmull_u8(vget_low_u8(a), vget_low_u8(t->w[0])), vget_low_u8(d), vget_low_u8(t->w[3])));
    hi = vqsubq_u16(hi, vmlal_high_u8(vmull_high_u8(a, t->w[0]), d, t->w[3]));
    return vqrshrn_high_n_u16(vqrshrn_n_u16(lo, 7), hi, 7);
}
static inline uint8x16_t down16(const uint8_t *const r[4], int x, const vtaps_t *t) {
    return down16v(vld1q_u8(r[0] + x), vld1q_u8(r[1] + x), vld1q_u8(r[2] + x), vld1q_u8(r[3] + x), t);
}
/* k rows from the same four lines (3.75 or 4.5 rows a line): the lines are loaded once for all of them */
static inline __attribute__((always_inline)) void down_rows(const uint8_t *const r[4], const vtaps_t *v, uint8_t *const *o, int k) {
    for (int x = 0; x < PIC_W; x += 16) {
        const uint8x16_t a = vld1q_u8(r[0] + x), b = vld1q_u8(r[1] + x), c = vld1q_u8(r[2] + x), d = vld1q_u8(r[3] + x);
#ifdef __clang__
#pragma clang loop unroll(full)
#endif
        for (int j = 0; j < k; j++) vst1q_u8(o[j] + x, down16v(a, b, c, d, &v[j]));
    }
}
static inline __attribute__((always_inline)) void down_rows_uv(const uint8_t *const r[4], const uint8_t *const q[4], const vtaps_t *v,
                                                                uint8_t *const *o, int k) {
    for (int x = 0; x < PIC_W / 2; x += 16) {
        const uint8x16_t a = vld1q_u8(r[0] + x), b = vld1q_u8(r[1] + x), c = vld1q_u8(r[2] + x), d = vld1q_u8(r[3] + x);
        const uint8x16_t e = vld1q_u8(q[0] + x), g = vld1q_u8(q[1] + x), h = vld1q_u8(q[2] + x), i = vld1q_u8(q[3] + x);
#ifdef __clang__
#pragma clang loop unroll(full)
#endif
        for (int j = 0; j < k; j++) {
            const uint8x16x2_t z = { { down16v(a, b, c, d, &v[j]), down16v(e, g, h, i, &v[j]) } };
            vst2q_u8(o[j] + 2 * x, z);
        }
    }
}
#endif

/* The blocks with text near a field line, and the row's blocks among them once more, with a whole line between the
 * fields instead of half a one: a quarter up in one and down in the other, so that the text stays where it is on
 * average. */
typedef struct { int line, n; uint16_t x[PIC_W / OSD_BLOCK]; } text_blocks_t;

static void text_blocks(const scaler_t *s, const field_t *f, int line, text_blocks_t *t) {
    enum { N = PIC_W / OSD_BLOCK };
    uint8_t near[N + 2] = { 0 };            /* with a margin, for the black edge */
    for (int l = line - 1 < 0 ? 0 : line - 1; l <= line + 2 && l < f->h; l++)
        for (int b = 0; b < N; b++) near[b + 1] |= s->text[l][b];
    t->line = line;
    t->n = 0;
    for (int b = 0; b < N; b++)
        if (near[b] | near[b + 1] | near[b + 2]) t->x[t->n++] = (uint16_t)(b * OSD_BLOCK);
}

static void text_row(const scaler_t *s, const field_t *f, int row, const text_blocks_t *t, uint8_t *o) {
    const uint8_t *q[4];
    const taps_t k = row_taps(f, &s->text_taps[f->lower != 0][row], s->across[0][0], q, NULL);
#ifdef __ARM_NEON
    const vtaps_t v = vtaps(k);
#endif
    for (int i = 0; i < t->n; i++) {
        const int x = t->x[i];
#ifdef __ARM_NEON
        vst1q_u8(o + x, down16(q, x, &v));
#else
        for (int j = x; j < x + OSD_BLOCK; j++) o[j] = tap4(q[0][j], q[1][j], q[2][j], q[3][j], k.w);
#endif
    }
}

#define ROWS_MAX 3                      /* that share their lines, at a time: 16 taps and 4 lines would not fit in the registers */
void picture_down(const scaler_t *s, const field_t *f, uint8_t *y, uint8_t *uv, int stride, int row0, int row1) {
    const uint8_t *r[4], *q[4];
    text_blocks_t text = { .line = -FIELD_H };
    const int lower = f->lower != 0;
    for (int row = row0, k; row < row1; row += k) {
        const row_tap_t *rt = &s->luma[lower][row];
        for (k = 1; k < ROWS_MAX && row + k < row1 && rt[k].line == rt[0].line; k++) {}
        int line;
        taps_t t[ROWS_MAX];
        uint8_t *o[ROWS_MAX];
        for (int j = 0; j < k; j++) {
            t[j] = row_taps(f, &rt[j], s->across[0][0], r, &line);
            o[j] = y + (size_t)(row + j) * stride;
        }
#ifdef __ARM_NEON
        vtaps_t v[ROWS_MAX];
        for (int j = 0; j < k; j++) v[j] = vtaps(t[j]);
        switch (k) {
        case 1: down_rows(r, v, o, 1); break;
        case 2: down_rows(r, v, o, 2); break;
        default: down_rows(r, v, o, 3); break;
        }
#else
        for (int j = 0; j < k; j++)
            for (int x = 0; x < PIC_W; x++) o[j][x] = tap4(r[0][x], r[1][x], r[2][x], r[3][x], t[j].w);
#endif
        if (s->osd <= 0) continue;
        if (text.line != line) text_blocks(s, f, line, &text);
        if (text.n)
            for (int j = 0; j < k; j++) text_row(s, f, row + j, &text, o[j]);
    }
    for (int row = row0 / 2, k; row < row1 / 2; row += k) {
        const row_tap_t *rt = &s->chroma[lower][row];
        for (k = 1; k < 2 && row + k < row1 / 2 && rt[k].line == rt[0].line; k++) {}
        taps_t t[2];
        uint8_t *o[2];
        for (int j = 0; j < k; j++) {
            t[j] = row_taps(f, &rt[j], s->across[1][0], r, NULL);
            row_taps(f, &rt[j], s->across[2][0], q, NULL);
            o[j] = uv + (size_t)(row + j) * stride;
        }
#ifdef __ARM_NEON
        vtaps_t v[2];
        for (int j = 0; j < k; j++) v[j] = vtaps(t[j]);
        switch (k) {
        case 1: down_rows_uv(r, q, v, o, 1); break;
        default: down_rows_uv(r, q, v, o, 2); break;
        }
#else
        for (int j = 0; j < k; j++)
            for (int x = 0; x < PIC_W / 2; x++) {
                o[j][2 * x]     = tap4(r[0][x], r[1][x], r[2][x], r[3][x], t[j].w);
                o[j][2 * x + 1] = tap4(q[0][x], q[1][x], q[2][x], q[3][x], t[j].w);
            }
#endif
    }
}

/* Full-range RGB to Rec.709 video range. */
void field_lines_from_argb(field_t *f, const uint32_t *argb, int line0, int line1) {
    for (int l = line0; l < line1; l++) {
        const uint8_t *p = (const uint8_t *)(argb + (size_t)l * FIELD_W);       /* B G R A */
        uint8_t *y = f->y[l], *cb = f->c[0][l], *cr = f->c[1][l];
        int x = 0;
#ifdef __ARM_NEON
        for (; x < FIELD_W; x += 16) {
            const uint8x16x4_t v = vld4q_u8(p + 4 * x);
            const uint8x16_t b = v.val[0], g = v.val[1], r = v.val[2];
            uint16x8_t lo = vmull_u8(vget_low_u8(r), vdup_n_u8(47)), hi = vmull_high_u8(r, vdupq_n_u8(47));
            lo = vmlal_u8(lo, vget_low_u8(g), vdup_n_u8(157)); hi = vmlal_high_u8(hi, g, vdupq_n_u8(157));
            lo = vmlal_u8(lo, vget_low_u8(b), vdup_n_u8(16));  hi = vmlal_high_u8(hi, b, vdupq_n_u8(16));
            vst1q_u8(y + x, vaddq_u8(vrshrn_high_n_u16(vrshrn_n_u16(lo, 8), hi, 8), vdupq_n_u8(16)));
            /* pairs averaged; 112 * 255 fits 16 bits signed */
            const int16x8_t b2 = vreinterpretq_s16_u16(vrshrq_n_u16(vpaddlq_u8(b), 1));
            const int16x8_t g2 = vreinterpretq_s16_u16(vrshrq_n_u16(vpaddlq_u8(g), 1));
            const int16x8_t r2 = vreinterpretq_s16_u16(vrshrq_n_u16(vpaddlq_u8(r), 1));
            const int16x8_t u = vmlaq_n_s16(vmlaq_n_s16(vmulq_n_s16(b2, 112), g2, -86), r2, -26);
            const int16x8_t w = vmlaq_n_s16(vmlaq_n_s16(vmulq_n_s16(r2, 112), g2, -102), b2, -10);
            vst1_u8(cb + x / 2, vreinterpret_u8_s8(veor_s8(vrshrn_n_s16(u, 8), vdup_n_s8(-128))));
            vst1_u8(cr + x / 2, vreinterpret_u8_s8(veor_s8(vrshrn_n_s16(w, 8), vdup_n_s8(-128))));
        }
#endif
        for (; x < FIELD_W; x += 2) {
            const uint8_t *a = p + 4 * x, *e = a + 4;
            y[x]     = (uint8_t)(16 + ((47 * a[2] + 157 * a[1] + 16 * a[0] + 128) >> 8));
            y[x + 1] = (uint8_t)(16 + ((47 * e[2] + 157 * e[1] + 16 * e[0] + 128) >> 8));
            int b = (a[0] + e[0] + 1) >> 1, g = (a[1] + e[1] + 1) >> 1, r = (a[2] + e[2] + 1) >> 1;
            cb[x / 2] = (uint8_t)(128 + ((112 * b - 86 * g - 26 * r + 128) >> 8));
            cr[x / 2] = (uint8_t)(128 + ((112 * r - 102 * g - 10 * b + 128) >> 8));
        }
    }
}

static int vote(int v, int up) { v += up ? 1 : -1; return v > 12 ? 12 : v < -12 ? -12 : v; }

int parity_next(parity_t *p, float frac) {
    /* The decoder reports the sync once it has lasted 13.5 of a line's 64 us: 0.21 of a line when
     * it began with the line, 0.71 when in its middle. The beam is then half a line further up. */
    const int lower = frac < 0.46f || frac > 0.96f;
    const int odd = p->n++ & 1;
    p->alternating = vote(p->alternating, lower ^ odd);
    p->constant = vote(p->constant, lower);
    const int a = p->alternating < 0 ? -p->alternating : p->alternating;
    const int c = p->constant < 0 ? -p->constant : p->constant;
    return a >= c ? (p->alternating > 0) ^ odd : p->constant > 0;
}

/* ---- grain ---- */
#define CALM_REACH 12           /* mean difference over 5 pixels from which on nothing is mixed */
#define CALM_MAX   160          /* of 256: the most that comes from the frame before (halves the grain) */

static void calm(uint8_t *p, uint8_t *old, int n) {
    int x = 0;
#ifdef __ARM_NEON
    /* The differences stay in registers, a window over 16 pixels and a vector either side, the edge ones repeated
     * (n is a multiple of 16). (e w + 128) >> 8 is SQRDMULH by w << 7: exact, as w << 7 <= CALM_MAX << 7 fits. */
    const uint16x8_t reach = vdupq_n_u16(CALM_REACH * 8), top = vdupq_n_u16(CALM_MAX << 7);
    uint8x16_t pv = vld1q_u8(p), ov = vld1q_u8(old);
    int16x8_t c0 = vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(ov), vget_low_u8(pv)));
    int16x8_t c1 = vreinterpretq_s16_u16(vsubl_high_u8(ov, pv));
    int16x8_t l = vdupq_laneq_s16(c0, 0);
#define CALM8(l, c, r, pb, out) do { \
        const int16x8_t m_ = vabsq_s16(vaddq_s16(vshlq_n_s16(vaddq_s16(c, vaddq_s16(vextq_s16(l, c, 7), vextq_s16(c, r, 1))), 1), \
                                                 vaddq_s16(vextq_s16(l, c, 6), vextq_s16(c, r, 2)))); \
        const uint16x8_t w_ = vminq_u16(vshlq_n_u16(vqsubq_u16(reach, vreinterpretq_u16_s16(m_)), 9), top); \
        out = vaddw_u8(vreinterpretq_u16_s16(vqrdmulhq_s16(c, vreinterpretq_s16_u16(w_))), pb); } while (0)
    for (;; x += 16) {
        int16x8_t r0, r1;
        uint8x16_t pn = pv, on = ov;
        const int last = x + 16 >= n;
        if (!last) {
            pn = vld1q_u8(p + x + 16);
            on = vld1q_u8(old + x + 16);
            r0 = vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(on), vget_low_u8(pn)));
            r1 = vreinterpretq_s16_u16(vsubl_high_u8(on, pn));
        } else r0 = r1 = vdupq_laneq_s16(c1, 7);
        uint16x8_t o0, o1;
        CALM8(l, c0, c1, vget_low_u8(pv), o0);
        CALM8(c0, c1, r0, vget_high_u8(pv), o1);
        const uint8x16_t o = vqmovun_high_s16(vqmovun_s16(vreinterpretq_s16_u16(o0)), vreinterpretq_s16_u16(o1));
        vst1q_u8(p + x, o);
        vst1q_u8(old + x, o);
        if (last) break;
        l = c1; c0 = r0; c1 = r1; pv = pn; ov = on;
    }
#undef CALM8
#else
    int16_t d[FIELD_W + 16];
    int16_t *e = d + 8;
    for (int i = 0; i < n; i++) e[i] = (int16_t)(old[i] - p[i]);
    for (int i = 1; i <= 8; i++) { e[-i] = e[0]; e[n - 1 + i] = e[n - 1]; }
    for (; x < n; x++) {
        int m = 2 * e[x] + 2 * (e[x - 1] + e[x + 1]) + e[x - 2] + e[x + 2];         /* 8 x the mean */
        m = m < 0 ? -m : m;
        int w = m < CALM_REACH * 8 ? (CALM_REACH * 8 - m) * 4 : 0;
        w = w > CALM_MAX ? CALM_MAX : w;
        p[x] = old[x] = (uint8_t)(p[x] + ((e[x] * w + 128) >> 8));
    }
#endif
}

int g_calm = 1;
int g_hold_lost = 1;

void field_calm(calm_t *m, field_t *f, int line0, int line1) {
    const int k = f->lower != 0;
    if (m->h != f->h) {                 /* first field, or another standard: nothing to mix with */
        memset(m, 0, sizeof *m);
        memset(m->held, HOLD_MAX, sizeof m->held);
        m->h = f->h;
    }
    const int lost_ok = __atomic_load_n(&g_hold_lost, __ATOMIC_RELAXED);
    for (int l = line0; l < line1; l++) {
        const int torn = f->noise[l] >= (m->burst ? BURST_GOES_ON : BURST_BEGIN);
        const int after = m->burst;     /* the line after a burst still has it: the comb filter uses two */
        m->burst = torn;
        m->torn += (torn ? 256 : 0) - (m->torn >> 8);
        if ((torn || after) && m->held[k][l] < HOLD_MAX && (m->torn < BURST_LINES * 256 || (lost_ok && f->noise[l] >= LOST_NOISE))) {
            m->held[k][l]++;
            memcpy(f->y[l], m->y[k][l], FIELD_W);
            for (int p = 0; p < 2; p++) memcpy(f->c[p][l], m->c[k][p][l], FIELD_W / 2);
            continue;
        }
        if (!torn) m->held[k][l] = 0;
        if (!__atomic_load_n(&g_calm, __ATOMIC_RELAXED)) {
            memcpy(m->y[k][l], f->y[l], FIELD_W);
            for (int p = 0; p < 2; p++) memcpy(m->c[k][p][l], f->c[p][l], FIELD_W / 2);
            continue;
        }
        calm(f->y[l], m->y[k][l], FIELD_W);
        for (int p = 0; p < 2; p++) calm(f->c[p][l], m->c[k][p][l], FIELD_W / 2);
    }
}
