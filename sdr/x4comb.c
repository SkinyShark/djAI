#include "x4comb.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ---- Four receivers combined (maximal ratio) into the FM baseband ----
 * rec: n records of int8 [I0 Q0 I1 Q1 I2 Q2 I3 Q3], as the radio's dump engine writes them for three or
 * four receivers. bb: n int8 phase steps, 127 = pi, the same contract as the radio-side discriminator.
 * Per block (float, from every 4th sample): each receiver's DC; receivers lined up to the sample (the
 * radio's start-up calibration leaves whole-sample delay differences that change from start to start,
 * measured -1..0 samples, so they are found by correlation and not assumed); powers and correlations
 * with the reference receiver, smoothed over blocks (fades are slower than a block); weights conj(c_a),
 * which turn each receiver onto the reference and weigh it by its amplitude: maximal ratio combining
 * for equal noise. The reference moves only to a receiver with twice its power, since every move turns
 * the output phase once.
 * Per sample (integer, NEON on the goggles): y = sum W_a x_a with 8-bit weights whose magnitudes add up
 * to at most 240, so y fits 16 bits with the DC terms folded in as one bias; a 7-tap low-pass at 6 MHz
 * (Hamming sinc, 0.83 at 4.2 MHz) on y; the phase step of y against the sample before. Output delayed
 * by the filter's 3 samples. */
#define X4_MAXD 2
#define X4_WSUM 240.0f
/* centre tap, then the side taps doubled: they multiply the halved sum of a pair. Q15. */
static const int16_t X4_LPQ[4] = { 25336, 10085, -3138, 486 };

void fm_cvbs_x4_reset(fm_cvbs_x4_t *s)
{
    uint8_t *p = (uint8_t *)s;
    for (uint32_t i = 0; i < sizeof(*s); i++) p[i] = 0;
    s->ref = -1;
}


/* atan(z), 0 <= z <= 1, in output codes (127 = pi): pi/4 z - z (z - 1)(0.2447 + 0.0663 z), |error| < 0.0015 rad */
#define X4_K   (127.0f / 3.14159265f)
static inline float x4_atan01_codes(float z)
{
    return z * (0.78539816f * X4_K + (1.0f - z) * (0.2447f * X4_K + 0.0663f * X4_K * z));
}
static inline int8_t x4_step(float dr, float di)
{
    const float ax = dr < 0 ? -dr : dr, ay = di < 0 ? -di : di;
    const float mx = ax > ay ? ax : ay, mn = ax > ay ? ay : ax;
    float a = x4_atan01_codes(mn / (mx > 1e-20f ? mx : 1e-20f));
    if (ay > ax) a = 63.5f - a;
    if (dr < 0) a = 127.0f - a;
    if (di < 0) a = -a;
    int v = (int)(a + (a >= 0.0f ? 0.5f : -0.5f));
    return (int8_t)(v > 127 ? 127 : (v < -127 ? -127 : v));
}

/* byte j of record k (k < 0: from the block before) */
static inline int x4_byte(const fm_cvbs_x4_t *s, const int8_t *rec, int k, int j)
{
    return k >= 0 ? rec[8 * k + j] : s->hist[8 * (4 + k) + j];
}

/* sample k of receiver r, DC removed (float, for the block statistics) */
static inline void x4_at(const fm_cvbs_x4_t *s, const int8_t *rec, int r, int k, float *re, float *im)
{
    *re = (float)x4_byte(s, rec, k, 2 * r) - s->dc_re[r];
    *im = (float)x4_byte(s, rec, k, 2 * r + 1) - s->dc_im[r];
}

/* lags of every receiver against the reference, -X4_MAXD..X4_MAXD, by the largest |correlation| */
static void x4_find_delays(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n)
{
    int lag[4] = {0, 0, 0, 0};
    for (int r = 0; r < 4; r++) {
        if (r == s->ref || s->p[r] < 1.0f) continue;
        float best = -1.0f;
        for (int d = -X4_MAXD; d <= X4_MAXD; d++) {
            float cr = 0, ci = 0, pa = 0, pb = 0;
            for (int k = 8; k + 8 < (int)n; k += 2) {
                float ar, ai, br, bi;
                x4_at(s, rec, s->ref, k, &ar, &ai);
                x4_at(s, rec, r, k + d, &br, &bi);
                cr += br * ar + bi * ai; ci += bi * ar - br * ai;
                pa += ar * ar + ai * ai; pb += br * br + bi * bi;
            }
            const float m = (cr * cr + ci * ci) / (pa * pb + 1e-9f);
            if (m > best) { best = m; lag[r] = d; }
        }
    }
    /* receiver r runs lag[r] samples behind the reference (r[k + lag] ~ ref[k]): hold back the others so
     * the latest one sets the pace, delay[r] = max(lag) - lag[r] >= 0 */
    int mx = 0;
    for (int r = 0; r < 4; r++) if (lag[r] > mx) mx = lag[r];
    for (int r = 0; r < 4; r++) s->delay[r] = mx - lag[r];
}

/* the block statistics and from them the 8-bit weights W[2r] = re, W[2r+1] = im and the bias.
 * From every 16th sample (some 190..500 a block, plenty for quantities that change over many blocks),
 * as integer sums of the raw bytes; the DC comes off the sums afterwards. */
#define X4_STAT_STEP 16
static void x4_weights(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int16_t W[8], int16_t *b_re, int16_t *b_im)
{
    const int N = (int)n, k0 = 2 * X4_MAXD;
    int32_t sr[4] = {0}, si[4] = {0}, pw[4] = {0};
    int cnt = 0;
    for (int k = k0; k < N; k += X4_STAT_STEP, cnt++) {
        const int8_t *x = rec + 8 * k;
        for (int r = 0; r < 4; r++) { const int a = x[2 * r], b = x[2 * r + 1]; sr[r] += a; si[r] += b; pw[r] += a * a + b * b; }
    }
    const float kb = s->primed ? 0.25f : 1.0f, ic = 1.0f / (float)cnt;
    for (int r = 0; r < 4; r++) {
        const float mr = (float)sr[r] * ic, mi = (float)si[r] * ic;
        s->dc_re[r] += kb * (mr - s->dc_re[r]); s->dc_im[r] += kb * (mi - s->dc_im[r]);
        const float pr = (float)pw[r] * ic - mr * mr - mi * mi;
        s->p[r] += kb * ((pr > 0 ? pr : 0) - s->p[r]);
    }
    /* reference: the strongest, moved only for twice the power */
    int best = 0;
    for (int r = 1; r < 4; r++) if (s->p[r] > s->p[best]) best = r;
    if (s->ref < 0 || s->p[best] > 2.0f * s->p[s->ref]) {
        if (s->ref >= 0 && best != s->ref) s->ref_changes++;
        s->ref = best;
        for (int r = 0; r < 4; r++) { s->c_re[r] = 0; s->c_im[r] = 0; }
        s->primed = 0;
    }
    if (s->primed == 0 || (s->primed & 255) == 0) x4_find_delays(s, rec, n);
    /* correlations with the reference on the lined-up samples: sum x_r conj(x_ref), then the DC off */
    const int R = s->ref, D = s->delay[R];
    int32_t qr[4] = {0}, qi[4] = {0}, ur[4] = {0}, ui[4] = {0}, vr = 0, vi = 0;
    int cc = 0;
    for (int k = k0; k < N; k += X4_STAT_STEP, cc++) {
        const int8_t *xa = rec + 8 * (k - D) + 2 * R;
        const int ar = xa[0], ai = xa[1];
        vr += ar; vi += ai;
        for (int r = 0; r < 4; r++) {
            const int8_t *xb = rec + 8 * (k - s->delay[r]) + 2 * r;
            const int br = xb[0], bi = xb[1];
            qr[r] += br * ar + bi * ai; qi[r] += bi * ar - br * ai;
            ur[r] += br; ui[r] += bi;
        }
    }
    float cr[4], ci[4];
    {
        const float icc = 1.0f / (float)cc, mar = (float)vr * icc, mai = (float)vi * icc;
        for (int r = 0; r < 4; r++) {
            const float mbr = (float)ur[r] * icc, mbi = (float)ui[r] * icc;
            /* E[b conj a] - E[b] conj E[a], scaled back to the old per-count convention */
            cr[r] = ((float)qr[r] * icc - (mbr * mar + mbi * mai)) * (float)cnt;
            ci[r] = ((float)qi[r] * icc - (mbi * mar - mbr * mai)) * (float)cnt;
        }
    }
    const float kc = s->primed ? 0.25f : 1.0f;
    float asum = 0.0f, amax = 0.0f;
    for (int r = 0; r < 4; r++) {
        s->c_re[r] += kc * (cr[r] / (float)cnt - s->c_re[r]);
        s->c_im[r] += kc * (ci[r] / (float)cnt - s->c_im[r]);
        s->w_re[r] = s->c_re[r]; s->w_im[r] = -s->c_im[r];        /* conj(c_r) */
        const float ar = s->w_re[r] < 0 ? -s->w_re[r] : s->w_re[r], ai = s->w_im[r] < 0 ? -s->w_im[r] : s->w_im[r];
        asum += ar + ai;
        if (ar > amax) amax = ar;
        if (ai > amax) amax = ai;
    }
    /* scale: the magnitudes add up to X4_WSUM at most, none above 127 */
    float g = 0.0f;
    if (asum > 0.0f) {
        g = X4_WSUM / asum;
        if (g * amax > 127.0f) g = 127.0f / amax;
    }
    float br = 0.0f, bi = 0.0f;
    for (int r = 0; r < 4; r++) {
        const float wr = s->w_re[r] * g, wi = s->w_im[r] * g;
        W[2 * r]     = (int16_t)(wr + (wr >= 0 ? 0.5f : -0.5f));
        W[2 * r + 1] = (int16_t)(wi + (wi >= 0 ? 0.5f : -0.5f));
        /* y = sum W (x - dc): the dc terms as one bias */
        br -= (float)W[2 * r] * s->dc_re[r] - (float)W[2 * r + 1] * s->dc_im[r];
        bi -= (float)W[2 * r] * s->dc_im[r] + (float)W[2 * r + 1] * s->dc_re[r];
    }
    if (br > 2000.0f) br = 2000.0f;
    if (br < -2000.0f) br = -2000.0f;
    if (bi > 2000.0f) bi = 2000.0f;
    if (bi < -2000.0f) bi = -2000.0f;
    *b_re = (int16_t)br; *b_im = (int16_t)bi;
}

static inline int16_t x4_qrdmulh(int16_t a, int16_t c)
{
    int32_t v = (2 * (int32_t)a * c + (1 << 15)) >> 16;
    return (int16_t)(v > 32767 ? 32767 : v);
}

static inline int16_t x4_sat16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)); }

static inline int16_t x4_lp1(const int16_t *y)    /* y[0..6], centre y[3] */
{
    int32_t v = x4_qrdmulh(y[3], X4_LPQ[0]);
    v += x4_qrdmulh((int16_t)(((int32_t)y[2] + y[4]) >> 1), X4_LPQ[1]);
    v = x4_sat16(v);
    v += x4_qrdmulh((int16_t)(((int32_t)y[1] + y[5]) >> 1), X4_LPQ[2]);
    v = x4_sat16(v);
    v += x4_qrdmulh((int16_t)(((int32_t)y[0] + y[6]) >> 1), X4_LPQ[3]);
    return x4_sat16(v);
}

/* the per-sample part, plain C: the reference for the NEON version, and its edges */
static void x4_combine_c(fm_cvbs_x4_t *s, const int8_t *rec, int k0, int k1, const int16_t W[8], int16_t b_re, int16_t b_im)
{
    for (int k = k0; k < k1; k++) {
        int32_t yr = b_re, yi = b_im;
        for (int r = 0; r < 4; r++) {
            const int kk = k - s->delay[r];
            const int xr = x4_byte(s, rec, kk, 2 * r), xi = x4_byte(s, rec, kk, 2 * r + 1);
            yr += W[2 * r] * xr - W[2 * r + 1] * xi;
            yi += W[2 * r] * xi + W[2 * r + 1] * xr;
        }
        s->y_re[6 + k] = (int16_t)yr; s->y_im[6 + k] = (int16_t)yi;
    }
}

static void x4_lp_c(fm_cvbs_x4_t *s, int j0, int j1)
{
    for (int j = j0; j < j1; j++) { s->f_re[j] = x4_lp1(s->y_re + j); s->f_im[j] = x4_lp1(s->y_im + j); }
}

static void x4_disc_c(fm_cvbs_x4_t *s, int j0, int j1, int8_t *bb)
{
    for (int j = j0; j < j1; j++) {
        const float fr = s->f_re[j], fi = s->f_im[j];
        const float pr = j ? s->f_re[j - 1] : s->fprev_re, pi = j ? s->f_im[j - 1] : s->fprev_im;
        bb[j] = x4_step(fr * pr + fi * pi, fi * pr - fr * pi);
    }
}

#if defined(__aarch64__)
static void __attribute__((unused)) x4_combine_neon(fm_cvbs_x4_t *s, const int8_t *rec, int k0, int k1, const int16_t W[8], int16_t b_re, int16_t b_im)
{
    for (int k = k0; k + 8 <= k1; k += 8) {
        int16x8_t yr = vdupq_n_s16(b_re), yi = vdupq_n_s16(b_im);
        for (int r = 0; r < 4; r++) {
            const int16x8x4_t v = vld4q_s16((const int16_t *)(const void *)(rec + 8 * (k - s->delay[r])));
            const int16x8_t p = v.val[r];
            const int16x8_t xr = vshrq_n_s16(vshlq_n_s16(p, 8), 8), xi = vshrq_n_s16(p, 8);
            yr = vmlaq_n_s16(yr, xr, W[2 * r]);
            yr = vmlsq_n_s16(yr, xi, W[2 * r + 1]);
            yi = vmlaq_n_s16(yi, xi, W[2 * r]);
            yi = vmlaq_n_s16(yi, xr, W[2 * r + 1]);
        }
        vst1q_s16(s->y_re + 6 + k, yr);
        vst1q_s16(s->y_im + 6 + k, yi);
    }
}

static void x4_combine_neon8(fm_cvbs_x4_t *s, const int8_t *rec, int k0, int k1, const int16_t W[8], int16_t b_re, int16_t b_im)
{
    int8x8_t wa[4], wb[4];
    for (int r = 0; r < 4; r++) {
        const int8_t wr = (int8_t)W[2 * r], wi = (int8_t)W[2 * r + 1];
        const int8_t a8[8] = { wr, wr, wr, wr, wr, wr, wr, wr };
        const int8_t b8[8] = { (int8_t)-wi, wi, (int8_t)-wi, wi, (int8_t)-wi, wi, (int8_t)-wi, wi };
        wa[r] = vld1_s8(a8); wb[r] = vld1_s8(b8);
    }
    const int16_t bias[8] = { b_re, b_im, b_re, b_im, b_re, b_im, b_re, b_im };
    const int16x8_t vb = vld1q_s16(bias);
    const int same = s->delay[0] == s->delay[1] && s->delay[0] == s->delay[2] && s->delay[0] == s->delay[3];
    for (int k = k0; k + 8 <= k1; k += 8) {
        int16x8_t lo = vb, hi = vb;          /* samples 0..3 and 4..7, [re im] each */
        int16x8x4_t v;
        if (same) v = vld4q_s16((const int16_t *)(const void *)(rec + 8 * (k - s->delay[0])));
        for (int r = 0; r < 4; r++) {
            if (!same) v = vld4q_s16((const int16_t *)(const void *)(rec + 8 * (k - s->delay[r])));
            const int8x16_t x = vreinterpretq_s8_s16(v.val[r]);       /* I Q I Q ... */
            const int8x16_t xs = vrev16q_s8(x);                         /* Q I Q I ... */
            lo = vmlal_s8(lo, vget_low_s8(x), wa[r]);
            hi = vmlal_high_s8(hi, x, vcombine_s8(wa[r], wa[r]));
            lo = vmlal_s8(lo, vget_low_s8(xs), wb[r]);
            hi = vmlal_high_s8(hi, xs, vcombine_s8(wb[r], wb[r]));
        }
        const int16x8x2_t u = vuzpq_s16(lo, hi);
        vst1q_s16(s->y_re + 6 + k, u.val[0]);
        vst1q_s16(s->y_im + 6 + k, u.val[1]);
    }
}

static inline int16x8_t x4_lp8(const int16_t *y)
{
    int16x8_t v = vqrdmulhq_n_s16(vld1q_s16(y + 3), X4_LPQ[0]);
    v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(y + 2), vld1q_s16(y + 4)), X4_LPQ[1]));
    v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(y + 1), vld1q_s16(y + 5)), X4_LPQ[2]));
    v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(y + 0), vld1q_s16(y + 6)), X4_LPQ[3]));
    return v;
}


static inline void x4_lp_row(const int16_t *y, int16_t *f, int j0, int j1)
{
    if (j0 + 8 > j1) return;
    int16x8_t a = vld1q_s16(y + j0);
    for (int j = j0; j + 8 <= j1; j += 8) {
        const int16x8_t b = vld1q_s16(y + j + 8);
        int16x8_t v = vqrdmulhq_n_s16(vextq_s16(a, b, 3), X4_LPQ[0]);
        v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vextq_s16(a, b, 2), vextq_s16(a, b, 4)), X4_LPQ[1]));
        v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vextq_s16(a, b, 1), vextq_s16(a, b, 5)), X4_LPQ[2]));
        v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(a, vextq_s16(a, b, 6)), X4_LPQ[3]));
        vst1q_s16(f + j, v);
        a = b;
    }
}

static void __attribute__((unused)) x4_lp_neon_old(fm_cvbs_x4_t *s, int j0, int j1)
{
    for (int j = j0; j + 8 <= j1; j += 8) {
        vst1q_s16(s->f_re + j, x4_lp8(s->y_re + j));
        vst1q_s16(s->f_im + j, x4_lp8(s->y_im + j));
    }
}

static void x4_lp_neon(fm_cvbs_x4_t *s, int j0, int j1)
{
    x4_lp_row(s->y_re, s->f_re, j0, j1);
    x4_lp_row(s->y_im, s->f_im, j0, j1);
}

static inline int32x4_t x4_disc4(int16x4_t fr16, int16x4_t fi16, int16x4_t pr16, int16x4_t pi16)
{
    const float32x4_t fr = vcvtq_f32_s32(vmovl_s16(fr16)), fi = vcvtq_f32_s32(vmovl_s16(fi16));
    const float32x4_t pr = vcvtq_f32_s32(vmovl_s16(pr16)), pi = vcvtq_f32_s32(vmovl_s16(pi16));
    const float32x4_t dr = vfmaq_f32(vmulq_f32(fr, pr), fi, pi);
    const float32x4_t di = vfmsq_f32(vmulq_f32(fi, pr), fr, pi);
    const float32x4_t ax = vabsq_f32(dr), ay = vabsq_f32(di);
    const float32x4_t mx = vmaxq_f32(vmaxq_f32(ax, ay), vdupq_n_f32(1e-20f)), mn = vminq_f32(ax, ay);
    float32x4_t rc = vrecpeq_f32(mx);
    rc = vmulq_f32(rc, vrecpsq_f32(mx, rc));
    const float32x4_t z = vmulq_f32(mn, rc);
    float32x4_t t = vfmaq_f32(vdupq_n_f32(0.2447f * X4_K), z, vdupq_n_f32(0.0663f * X4_K));
    t = vfmaq_f32(vdupq_n_f32(0.78539816f * X4_K), vsubq_f32(vdupq_n_f32(1.0f), z), t);
    float32x4_t a = vmulq_f32(z, t);
    a = vbslq_f32(vcgtq_f32(ay, ax), vsubq_f32(vdupq_n_f32(63.5f), a), a);
    a = vbslq_f32(vcltzq_f32(dr), vsubq_f32(vdupq_n_f32(127.0f), a), a);
    a = vbslq_f32(vcltzq_f32(di), vnegq_f32(a), a);
    return vcvtaq_s32_f32(a);           /* to nearest, ties away from zero: as the scalar +-0.5 */
}

static void x4_disc_neon(fm_cvbs_x4_t *s, int j0, int j1, int8_t *bb)
{
    int j = j0 > 0 ? j0 : 4;
    for (; j + 8 <= j1; j += 8) {
        const int16x8_t fr = vld1q_s16(s->f_re + j), fi = vld1q_s16(s->f_im + j);
        const int16x8_t pr = vld1q_s16(s->f_re + j - 1), pi = vld1q_s16(s->f_im + j - 1);
        const int32x4_t lo = x4_disc4(vget_low_s16(fr), vget_low_s16(fi), vget_low_s16(pr), vget_low_s16(pi));
        const int32x4_t hi = x4_disc4(vget_high_s16(fr), vget_high_s16(fi), vget_high_s16(pr), vget_high_s16(pi));
        const int16x8_t v16 = vcombine_s16(vqmovn_s32(lo), vqmovn_s32(hi));
        int8x8_t v8 = vqmovn_s16(v16);
        v8 = vmax_s8(v8, vdup_n_s8(-127));
        vst1_s8(bb + j, v8);
    }
    for (; j + 4 <= j1; j += 4) {
        const int32x4_t v = vmaxq_s32(vminq_s32(x4_disc4(vld1_s16(s->f_re + j), vld1_s16(s->f_im + j),
                                                          vld1_s16(s->f_re + j - 1), vld1_s16(s->f_im + j - 1)),
                                                vdupq_n_s32(127)), vdupq_n_s32(-127));
        const int8x8_t v8 = vmovn_s16(vcombine_s16(vmovn_s32(v), vdup_n_s16(0)));
        vst1_lane_s32((int32_t *)(void *)(bb + j), vreinterpret_s32_s8(v8), 0);
    }
}
#endif

static uint32_t x4_block(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb, int plain)
{
    int16_t W[8], b_re, b_im;
    x4_weights(s, rec, n, W, &b_re, &b_im);
    const int N = (int)n;
#if defined(__aarch64__)
    if (!plain) {
        x4_combine_c(s, rec, 0, 4, W, b_re, b_im);              /* the first samples reach into the block before */
        x4_combine_neon8(s, rec, 4, N, W, b_re, b_im);
        const int c1 = 4 + ((N - 4) & ~7);
        x4_combine_c(s, rec, c1, N, W, b_re, b_im);
        x4_lp_neon(s, 0, N);
        x4_lp_c(s, N & ~7, N);
        x4_disc_neon(s, 0, N, bb);
        x4_disc_c(s, 0, 4, bb);
        x4_disc_c(s, 4 + ((N - 4) & ~3), N, bb);
    } else
#endif
    {
        (void)plain;
        x4_combine_c(s, rec, 0, N, W, b_re, b_im);
        x4_lp_c(s, 0, N);
        x4_disc_c(s, 0, N, bb);
    }
    /* what the next block needs of this one */
    for (int t = 0; t < 6; t++) { s->y_re[t] = s->y_re[N + t]; s->y_im[t] = s->y_im[N + t]; }
    s->fprev_re = s->f_re[N - 1]; s->fprev_im = s->f_im[N - 1];
    for (int t = 0; t < 32; t++) s->hist[t] = rec[8 * (N - 4) + t];
    s->primed++;
    return n;
}

static uint32_t x4_run(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb, int plain)
{
    if (!s || !rec || !bb || n < 64u) return 0u;
    uint32_t done = 0u;
    while (done < n) {
        uint32_t m = n - done;
        if (m > X4_MAXN) m = (m >= 2u * X4_MAXN) ? X4_MAXN : m / 2u;   /* never leave a tail under 64 */
        x4_block(s, rec + 8u * done, m, bb + done, plain);
        done += m;
    }
    return n;
}

uint32_t fm_cvbs_x4_to_bb(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb) { return x4_run(s, rec, n, bb, 0); }
uint32_t fm_cvbs_x4_to_bb_plain(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb) { return x4_run(s, rec, n, bb, 1); }

/* ---- The same in two halves, for two cores ----
 * front: weights, combining and low-pass of a block (n <= X4_MAXN); writes the n filtered samples to
 * f_re/f_im + 1 and leaves f[0] to the back half. back: the phase steps, f[0] set from prev (the last
 * filtered sample of the block before), prev moved on. The halves together give what fm_cvbs_x4_to_bb
 * gives for blocks of the same length. */
uint32_t fm_cvbs_x4_front(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int16_t *f_re, int16_t *f_im)
{
    if (!s || !rec || n < 64u || n > X4_MAXN) return 0u;
    int16_t W[8], b_re, b_im;
    x4_weights(s, rec, n, W, &b_re, &b_im);
    const int N = (int)n;
#if defined(__aarch64__)
    x4_combine_c(s, rec, 0, 4, W, b_re, b_im);
    x4_combine_neon8(s, rec, 4, N, W, b_re, b_im);
    x4_combine_c(s, rec, 4 + ((N - 4) & ~7), N, W, b_re, b_im);
    x4_lp_neon(s, 0, N);
    x4_lp_c(s, N & ~7, N);
#else
    x4_combine_c(s, rec, 0, N, W, b_re, b_im);
    x4_lp_c(s, 0, N);
#endif
    for (int j = 0; j < N; j++) { f_re[1 + j] = s->f_re[j]; f_im[1 + j] = s->f_im[j]; }
    for (int t = 0; t < 6; t++) { s->y_re[t] = s->y_re[N + t]; s->y_im[t] = s->y_im[N + t]; }
    s->fprev_re = s->f_re[N - 1]; s->fprev_im = s->f_im[N - 1];
    for (int t = 0; t < 32; t++) s->hist[t] = rec[8 * (N - 4) + t];
    s->primed++;
    return n;
}

/* I/Q already combined on the radio (Re in the low half of each word, Im in the high half), low-passed with the same
 * 7 taps as the combined receivers here, into f_re/f_im from index 1, as fm_cvbs_x4_front leaves them */
uint32_t fm_cvbs_x4_split(fm_cvbs_x4_t *s, const int8_t *iq, uint32_t n, int16_t *f_re, int16_t *f_im)
{
    if (!s || !iq || n < 64u || n > X4_MAXN) return 0u;
    const int16_t *v = (const int16_t *)(const void *)iq;
    const int N = (int)n;
    int j = 0;
#if defined(__aarch64__)
    for (; j + 8 <= N; j += 8) {
        const int16x8x2_t w = vld2q_s16(v + 2 * j);
        vst1q_s16(s->y_re + 6 + j, w.val[0]);
        vst1q_s16(s->y_im + 6 + j, w.val[1]);
    }
#endif
    for (; j < N; j++) { s->y_re[6 + j] = v[2 * j]; s->y_im[6 + j] = v[2 * j + 1]; }
#if defined(__aarch64__)
    x4_lp_neon(s, 0, N);
    x4_lp_c(s, N & ~7, N);
#else
    x4_lp_c(s, 0, N);
#endif
    for (j = 0; j < N; j++) { f_re[1 + j] = s->f_re[j]; f_im[1 + j] = s->f_im[j]; }
    for (int t = 0; t < 6; t++) { s->y_re[t] = s->y_re[N + t]; s->y_im[t] = s->y_im[N + t]; }
    s->primed++;
    return n;
}

void fm_cvbs_x4_back(int16_t prev[2], int16_t *f_re, int16_t *f_im, uint32_t n, int8_t *bb)
{
    f_re[0] = prev[0]; f_im[0] = prev[1];
    uint32_t j = 0u;
#if defined(__aarch64__)
    for (; j + 8u <= n; j += 8u) {
        const int16x8_t fr = vld1q_s16(f_re + 1 + j), fi = vld1q_s16(f_im + 1 + j);
        const int16x8_t pr = vld1q_s16(f_re + j), pi = vld1q_s16(f_im + j);
        const int32x4_t lo = x4_disc4(vget_low_s16(fr), vget_low_s16(fi), vget_low_s16(pr), vget_low_s16(pi));
        const int32x4_t hi = x4_disc4(vget_high_s16(fr), vget_high_s16(fi), vget_high_s16(pr), vget_high_s16(pi));
        int8x8_t v8 = vqmovn_s16(vcombine_s16(vqmovn_s32(lo), vqmovn_s32(hi)));
        vst1_s8(bb + j, vmax_s8(v8, vdup_n_s8(-127)));
    }
#endif
    for (; j < n; j++) {
        const float fr = f_re[1 + j], fi = f_im[1 + j], pr = f_re[j], pi = f_im[j];
        bb[j] = x4_step(fr * pr + fi * pi, fi * pr - fr * pi);
    }
    prev[0] = f_re[n]; prev[1] = f_im[n];
}
