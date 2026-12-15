/*
 * fm_cvbs_demod.c — Real-time Analog FPV (NTSC / PAL) FM-CVBS demodulator
 *
 * Self-contained C99 implementation designed for 5.8 GHz analog FPV SDR I/Q
 * streams (30.72 / 15.36 / 7.68 MSPS). Supports:
 *   - Envelope-gated FM click blanking for low-SNR threshold extension
 *   - LM1881-style sync separator + matched-filter flywheel fallback
 *   - Phase-preserving free-run holdover (eliminates horizontal tear on missed syncs)
 *   - Continuous-clock subcarrier burst PLL with crystal-drift tracking &
 *     zero-phase chroma filtering (holds color across full 240/288-line fields)
 */

#include "fm_cvbs_demod.h"
#include "dj_watermark.h"

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define CVBS_HAS_NEON 1
#else
#define CVBS_HAS_NEON 0
#endif

/* Optional phase timers for the offline benchmark (sdr/tools/bench_strip.c); compiled out otherwise. */
#ifdef FMCVBS_PROF
extern uint64_t fmcvbs_prof_now_ns(void);
uint64_t fmcvbs_prof_acc[8];
#define PROF_T(v)         uint64_t v = fmcvbs_prof_now_ns()
#define PROF_ADD(i, a, b) (fmcvbs_prof_acc[i] += (b) - (a))
#else
#define PROF_T(v)         do { } while (0)
#define PROF_ADD(i, a, b) do { } while (0)
#endif


#define PI_F          3.14159265358979323846f
#define TWO_PI_F      6.28318530717958647692f
#define INV_TWO_PI_F  0.15915494309189533577f
#define HALF_PI_F     1.57079632679489661923f
#define TWO_PI_D      6.283185307179586476925286766559

/* Zero-libm freestanding math helpers (ARM64 fsqrt / Newton-Raphson, exact double trig) */
static inline float fast_sqrtf(float x)
{
    if (x <= 0.0f) return 0.0f;
#if defined(__aarch64__)
    float r;
    __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
    return r;
#else
    union { float f; uint32_t u; } v = { x };
    v.u = 0x5f3759dfu - (v.u >> 1);
    float inv = v.f;
    inv = inv * (1.5f - 0.5f * x * inv * inv);
    inv = inv * (1.5f - 0.5f * x * inv * inv);
    return x * inv;
#endif
}

static inline double wrap_2pi_d(double x)
{
    const double inv_2pi = 0.15915494309189533576888376337251;
    int64_t k = (int64_t)(x * inv_2pi);
    x -= (double)k * TWO_PI_D;
    if (x < 0.0) x += TWO_PI_D;
    else if (x >= TWO_PI_D) x -= TWO_PI_D;
    return x;
}

/* High-accuracy freestanding sin/cos in double (< 1e-7 err, used only on 38-sample burst) */
static inline double fs_sin_d(double x)
{
    x = wrap_2pi_d(x);
    if (x > 3.14159265358979323846) x -= TWO_PI_D;
    int neg = 0;
    if (x < 0.0) { x = -x; neg = 1; }
    if (x > 1.57079632679489661923) x = 3.14159265358979323846 - x;
    double x2 = x * x;
    double r = x * (1.0 + x2 * (-1.0/6.0 + x2 * (1.0/120.0 + x2 * (-1.0/5040.0 + x2 * (1.0/362880.0)))));
    return neg ? -r : r;
}

static inline double fs_cos_d(double x)
{
    return fs_sin_d(x + 1.57079632679489661923);
}

static inline float fs_hypot_f(double a, double b)
{
    return fast_sqrtf((float)(a * a + b * b));
}


/* Fast rational atan2 approximation: max error < 0.004 rad, zero libm calls */
static inline float fast_atan2f(float y, float x)
{
    float ax = x < 0.0f ? -x : x;
    float ay = y < 0.0f ? -y : y;
    float mn = ax < ay ? ax : ay;
    float mx = ax > ay ? ax : ay;
    if (mx < 1e-12f) return 0.0f;
    float a = mn / mx;
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = HALF_PI_F - r;
    if (x < 0.0f) r = PI_F - r;
    if (y < 0.0f) r = -r;
    return r;
}

/* O(1) fast sin/cos approximation via Bhaskara/parabolic polynomial for chroma LO */
static inline float fast_sinf(float x)
{
    float k = (float)(int)(x * INV_TWO_PI_F + (x >= 0.0f ? 0.5f : -0.5f));
    x -= k * TWO_PI_F;
    const float B = 4.0f / PI_F;
    const float C = -4.0f / (PI_F * PI_F);
    float y = B * x + C * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static inline float fast_cosf(float x)
{
    return fast_sinf(x + HALF_PI_F);
}

static inline int clamp_u8(float v)
{
    int iv = (int)(v + 0.5f);
    if (iv < 0) return 0;
    if (iv > 255) return 255;
    return iv;
}

static const fm_cvbs_demod_t *s_prev_owner = (const fm_cvbs_demod_t *)0;
static int s_prev_valid_h = 0; /* v8.0 static-only zero-ghosting TNR state */

static int s_pq_default_get(void);
void fm_cvbs_init(fm_cvbs_demod_t *d, uint32_t sample_rate_hz, int enable_color)
{
    uint8_t *p = (uint8_t *)d;
    for (uint32_t i = 0; i < sizeof(*d); i++) p[i] = 0;
    if (d == s_prev_owner) s_prev_valid_h = 0;

    if (sample_rate_hz == 0) sample_rate_hz = 15360000u;
    d->sample_rate_hz = sample_rate_hz;
    d->enable_color   = enable_color;
    d->force_std      = CVBS_STD_AUTO;
    d->video_mode     = enable_color ? CVBS_VMODE_QUALITY : CVBS_VMODE_FAST_BW;
    d->detected_std   = CVBS_STD_NTSC;
    d->out_h          = 240;
    d->vsync_track = 1;   /* predictive field-sync tracking on by default */
    d->pq_mode     = s_pq_default_get();

    /* Nominal NTSC line period = 63.5555 us */
    d->nom_line_samples = (float)sample_rate_hz / 15734.2657f;

    /* 1-pole baseband video LPF (~6.2 MHz when fs >= 15M to preserve 3.58/4.43 MHz chroma,
     * or 0.38 * fs for lower rates like 7.68 MSPS) */
    float fc = (float)sample_rate_hz * 0.42f;
    if (fc > 6400000.0f) fc = 6400000.0f;
    float rc = 1.0f / (TWO_PI_F * fc);
    float dt = 1.0f / (float)sample_rate_hz;
    d->lpf_alpha = dt / (rc + dt);

    /* Dedicated ~450 kHz LM1881-style sync-separator LPF (crushes FM noise clicks!) */
    float rc_s = 1.0f / (TWO_PI_F * 450000.0f);
    d->sync_lpf_alpha = dt / (rc_s + dt);

    d->sync_level  = -1.0f;
    d->white_level =  1.0f;
    d->clr_sat     = -1.0f;
    d->level_init  =  0.0f;
    d->line_pos    =  0.0f;
    d->cur_line    =  0;
}

void fm_cvbs_set_standard(fm_cvbs_demod_t *d, cvbs_std_t std)
{
    if (!d) return;
    d->force_std = std;
    if (d == s_prev_owner) s_prev_valid_h = 0;
    const float fs = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    if (std == CVBS_STD_PAL) {
        d->detected_std     = CVBS_STD_PAL;
        d->nom_line_samples = fs / 15625.0f;
        d->out_h            = 288;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    } else if (std == CVBS_STD_NTSC) {
        d->detected_std     = CVBS_STD_NTSC;
        d->nom_line_samples = fs / 15734.2657f;
        d->out_h            = 240;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    } else {
        d->std_burst_votes = 0;
        d->burst_ntsc_acc  = 0.0f;
        d->burst_pal_acc   = 0.0f;
        d->meas_line_votes = 0;
        d->meas_line_samples = 0.0f;
    }
}

void fm_cvbs_set_video_mode(fm_cvbs_demod_t *d, cvbs_vmode_t mode)
{
    if (!d) return;
    d->video_mode = mode;
    d->enable_color = (mode != CVBS_VMODE_FAST_BW) ? 1 : 0;
    d->pal_prev_valid = 0;
    if (d == s_prev_owner) s_prev_valid_h = 0;
}

void fm_cvbs_set_parfor(fm_cvbs_demod_t *d, fm_cvbs_parfor_fn parfor)
{
    if (!d) return;
    d->parfor = parfor;
}

static inline float median3f(float a, float b, float c)
{
    if (a > b) { float t = a; a = b; b = t; }
    if (b > c) { float t = b; b = c; c = t; }
    if (a > b) { b = a; }
    return b;
}

/* Outlier-gated 3-tap median FM click despiker:
 * 0.0% modification on clean FM video; suppresses 1-sample +/-pi clipping/threshold clicks. */
static inline float despike_bb_sample(fm_cvbs_demod_t *d, float bb)
{
    if (!d->bb_win_init) {
        d->bb_s0 = bb;
        d->bb_s1 = bb;
        d->bb_win_init = 1;
        return bb;
    }
    float s0 = d->bb_s0;
    float s1 = d->bb_s1;
    float s2 = bb;
    d->bb_s0 = s1;
    d->bb_s1 = s2;

    float m = median3f(s0, s1, s2);
    float diff = s1 - m;
    if (diff < 0.0f) diff = -diff;
    if (diff > 1.45f) {
        d->click_rate = 0.998f * d->click_rate + 0.002f;
        return m;
    }
    d->click_rate *= 0.998f;
    return s1;
}

/* Render one completed scanline from d->line_buf[0 .. d->line_len-1] into d->fb */
static void decode_scanline(fm_cvbs_demod_t *d)
{
    const float fs = (float)d->sample_rate_hz;
    /* Honor explicit force_std even if caller wrote d->force_std directly */
    if (d->force_std == CVBS_STD_PAL && d->detected_std != CVBS_STD_PAL) {
        d->detected_std     = CVBS_STD_PAL;
        d->nom_line_samples = fs / 15625.0f;
        d->out_h            = 288;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    } else if (d->force_std == CVBS_STD_NTSC && d->detected_std != CVBS_STD_NTSC) {
        d->detected_std     = CVBS_STD_NTSC;
        d->nom_line_samples = fs / 15734.2657f;
        d->out_h            = 240;
        d->chroma_pll_init  = 0;
        d->chroma_active    = 0;
        d->pal_prev_valid   = 0;
    }

    const int is_pal = (d->detected_std == CVBS_STD_PAL);
    const int first_active = is_pal ? 23 : 20;
    const int active_h     = is_pal ? 288 : 240;
    d->out_h = active_h;

    int y = d->cur_line - first_active;
    if (d->line_len < 64) return;

    const float us_to_s = fs * 1e-6f;

    /* Standard video line geometry (measured from H-sync falling edge = 0 us):
     *   Sync tip:     0.0 ..  4.7 us
     *   Back porch:   4.7 ..  9.4 us  (color burst ~5.3 .. 7.8 us)
     *   Active video: 9.75 .. 62.15 us (NTSC) / 10.6 .. 62.6 us (PAL)
     */
    int bp_s0 = (int)(5.0f * us_to_s);
    int bp_s1 = (int)(8.8f * us_to_s);
    int st_s0 = (int)(0.8f * us_to_s);
    int st_s1 = (int)(3.9f * us_to_s);
    if (bp_s1 >= d->line_len) bp_s1 = d->line_len - 1;
    if (st_s1 >= d->line_len) st_s1 = d->line_len - 1;

    /* Per-line DC clamping using clean 450 kHz sync_buf[] for sync-tip and
     * outlier-clamped line_buf[] for back-porch (kills horizontal dark/bright streaking). */
    float glob_span_pre = d->white_level - d->sync_level;
    if (glob_span_pre < 0.05f) glob_span_pre = 0.05f;
    float clamp_lo = d->sync_level - 0.25f * glob_span_pre;
    float clamp_hi = d->white_level + 0.25f * glob_span_pre;

    float sync_avg = 0.0f;
    int sync_n = 0;
    for (int i = st_s0; i < st_s1; i++) {
        float sv = d->sync_buf[i];
        if (sv < clamp_lo) sv = clamp_lo;
        if (sv > clamp_hi) sv = clamp_hi;
        sync_avg += sv;
        sync_n++;
    }
    if (sync_n > 0) sync_avg /= (float)sync_n;
    else sync_avg = d->sync_level;

    float blank_avg = 0.0f;
    int blank_n = 0;
    for (int i = bp_s0; i < bp_s1; i++) {
        float bv = d->line_buf[i];
        if (bv < clamp_lo) bv = clamp_lo;
        if (bv > clamp_hi) bv = clamp_hi;
        blank_avg += bv;
        blank_n++;
    }
    if (blank_n > 0) blank_avg /= (float)blank_n;
    else blank_avg = sync_avg + 0.286f * (d->white_level - d->sync_level);

    /* Sync pulse height = 0.2857 of full composite swing (40 IRE / 140 IRE).
     * Blend per-line sync height with smoothed sync height & global envelope for noise immunity. */
    float line_sync_h = blank_avg - sync_avg;
    float glob_span   = glob_span_pre;
    float video_span = (d->smoothed_sync_h > 0.02f)
                           ? (d->smoothed_sync_h * 2.5f)
                           : (glob_span * 0.7143f);

    int sync_height_valid = (line_sync_h > glob_span * 0.12f && line_sync_h < glob_span * 0.50f);
    if (sync_height_valid) {
        if (d->smoothed_sync_h <= 0.0f) {
            d->smoothed_sync_h = line_sync_h;
            d->smoothed_blank  = blank_avg;
        } else {
            d->smoothed_sync_h = 0.85f * d->smoothed_sync_h + 0.15f * line_sync_h;
            d->smoothed_blank  = 0.72f * d->smoothed_blank  + 0.28f * blank_avg;
            /* Gently dampen line-to-line black-level jitter on noisy/clipped captures */
            blank_avg = 0.65f * blank_avg + 0.35f * d->smoothed_blank;
        }
        /* 40 IRE sync -> 100 IRE white = 2.5 * sync_h */
        video_span = 0.45f * (line_sync_h * 2.5f) + 0.55f * (d->smoothed_sync_h * 2.5f);
        /* Anchor sync_thr_locked at exact 50% sync-to-blanking midpoint (20 IRE, scene-invariant) */
        if (d->hsync_locked) {
            float mid = 0.5f * (sync_avg + blank_avg);
            d->sync_thr_locked = (d->sync_thr_locked == 0.0f)
                                     ? mid
                                     : (0.78f * d->sync_thr_locked + 0.22f * mid);
        }
    } else if (d->smoothed_sync_h > 0.02f) {
        /* Marginal/free-run line: fall back toward smoothed back-porch clamp */
        blank_avg = 0.25f * blank_avg + 0.75f * d->smoothed_blank;
    }
    if (video_span < 0.04f) video_span = 0.04f;
    float inv_video_span = 1.0f / video_span;

    /* Continuous-clock quadrature color burst PLL (runs on every line including VBI
     * so phase is already rock-solid by line 20 and holds across the full field!).
     * Automatically distinguishes PAL (4.43 MHz) vs NTSC (3.58 MHz) in the first few lines. */
    int use_chroma = 0;
    float chroma_sat = 0.0f;
    float ref_c = 1.0f, ref_s = 0.0f;

    if (d->force_std == CVBS_STD_AUTO && d->std_burst_votes < 8 && sync_height_valid &&
        d->enable_color && fs >= 10000000.0f && bp_s1 > bp_s0 + 12) {
        int cb0 = (int)(5.3f * us_to_s);
        int cb1 = (int)(7.8f * us_to_s);
        if (cb1 > d->line_len - 1) cb1 = d->line_len - 1;
        if (cb1 - cb0 > 8) {
            const double w_n = TWO_PI_D * 3579545.454545 / (double)d->sample_rate_hz;
            const double w_p = TWO_PI_D * 4433618.75     / (double)d->sample_rate_hz;
            float dnc = (float)fs_cos_d(w_n), dns = (float)fs_sin_d(w_n);
            float dpc = (float)fs_cos_d(w_p), dps = (float)fs_sin_d(w_p);
            float cn_re = (float)fs_cos_d(w_n * (double)cb0), cn_im = (float)fs_sin_d(w_n * (double)cb0);
            float cp_re = (float)fs_cos_d(w_p * (double)cb0), cp_im = (float)fs_sin_d(w_p * (double)cb0);
            float nc = 0.0f, ns_ = 0.0f, pc = 0.0f, ps = 0.0f;
            int cn = 0;
            for (int i = cb0; i < cb1; i++) {
                float v = (d->line_buf[i] - blank_avg) * inv_video_span;
                nc  += v * cn_re; ns_ += v * cn_im;
                pc  += v * cp_re; ps  += v * cp_im;
                float tnr = cn_re * dnc - cn_im * dns;
                cn_im = cn_re * dns + cn_im * dnc; cn_re = tnr;
                float tpr = cp_re * dpc - cp_im * dps;
                cp_im = cp_re * dps + cp_im * dpc; cp_re = tpr;
                cn++;
            }
            float an = 2.0f * fast_sqrtf(nc * nc + ns_ * ns_) / (float)cn;
            float ap = 2.0f * fast_sqrtf(pc * pc + ps  * ps)  / (float)cn;
            d->burst_ntsc_acc += an;
            d->burst_pal_acc  += ap;
            d->std_burst_votes++;
            if (d->std_burst_votes >= 5) {
                float mean_p = d->burst_pal_acc  / (float)d->std_burst_votes;
                float mean_n = d->burst_ntsc_acc / (float)d->std_burst_votes;
                if (mean_p > mean_n * 1.28f && mean_p > 0.026f) {
                    if (d->detected_std != CVBS_STD_PAL) {
                        d->detected_std     = CVBS_STD_PAL;
                        d->nom_line_samples = fs / 15625.0f;
                        d->out_h            = 288;
                        d->chroma_pll_init  = 0;
                        d->chroma_active    = 0;
                        d->pal_prev_valid   = 0;
                    }
                    d->std_burst_votes = 8;
                } else if (mean_n > mean_p * 1.28f && mean_n > 0.026f) {
                    if (d->detected_std != CVBS_STD_NTSC) {
                        d->detected_std     = CVBS_STD_NTSC;
                        d->nom_line_samples = fs / 15734.2657f;
                        d->out_h            = 240;
                        d->chroma_pll_init  = 0;
                        d->chroma_active    = 0;
                        d->pal_prev_valid   = 0;
                    }
                    d->std_burst_votes = 8;
                } else if (d->std_burst_votes >= 8) {
                    /* Ambiguous/noisy burst: reset window so H-period or cleaner lines can decide */
                    d->std_burst_votes = 0;
                    d->burst_ntsc_acc  = 0.0f;
                    d->burst_pal_acc   = 0.0f;
                }
            }
        }
    }

    /* H-line period discriminator (15625 Hz PAL vs 15734.26 Hz NTSC = 6.83 samples/line @ 15.36 MSPS):
     * immune to RF clipping and works even on monochrome or noisy-burst signals! */
    if (d->force_std == CVBS_STD_AUTO && d->meas_line_votes >= 14) {
        const float pal_n  = fs / 15625.0f;
        const float ntsc_n = fs / 15734.2657f;
        const float mid_n  = 0.5f * (pal_n + ntsc_n);
        const float margin = 0.22f * (pal_n - ntsc_n);
        if (d->meas_line_samples > mid_n + margin && d->detected_std != CVBS_STD_PAL) {
            d->detected_std     = CVBS_STD_PAL;
            d->nom_line_samples = pal_n;
            d->out_h            = 288;
            d->chroma_pll_init  = 0;
            d->chroma_active    = 0;
            d->pal_prev_valid   = 0;
            d->std_burst_votes  = 8;
        } else if (d->meas_line_samples < mid_n - margin && d->detected_std != CVBS_STD_NTSC) {
            d->detected_std     = CVBS_STD_NTSC;
            d->nom_line_samples = ntsc_n;
            d->out_h            = 240;
            d->chroma_pll_init  = 0;
            d->chroma_active    = 0;
            d->pal_prev_valid   = 0;
            d->std_burst_votes  = 8;
        }
    }

    const int is_pal_now = (d->detected_std == CVBS_STD_PAL);
    const int active_h_now = is_pal_now ? 288 : 240;
    const int first_act_now = is_pal_now ? 23 : 20;
    d->out_h = active_h_now;
    y = d->cur_line - first_act_now;

    const double fsc_d = is_pal_now ? 4433618.75 : 3579545.454545;
    const double w_sc_d = TWO_PI_D * fsc_d / (double)d->sample_rate_hz;
    const float  w_sc   = (float)w_sc_d;
    const double ph_base_d = wrap_2pi_d(w_sc_d * (double)d->line_start_idx);
    int pal_v_sign = (d->pal_v_sign == -1) ? -1 : 1;

    if (d->enable_color && fs >= 10000000.0f && bp_s1 > bp_s0 + 12) {
        int cb0 = (int)(5.3f * us_to_s);
        int cb1 = (int)(7.8f * us_to_s);
        if (cb1 > d->line_len - 1) cb1 = d->line_len - 1;
        float acc_c = 0.0f, acc_s = 0.0f;
        int cn = 0;
        double ph0 = wrap_2pi_d(ph_base_d + w_sc_d * (double)cb0);
        float c_osc = (float)fs_cos_d(ph0), s_osc = (float)fs_sin_d(ph0);
        float c_stp = (float)fs_cos_d(w_sc_d), s_stp = (float)fs_sin_d(w_sc_d);
        for (int i = cb0; i < cb1; i++) {
            float v = (d->line_buf[i] - blank_avg) * inv_video_span;
            acc_c += v * c_osc;
            acc_s += v * s_osc;
            float nc_ = c_osc * c_stp - s_osc * s_stp;
            s_osc = c_osc * s_stp + s_osc * c_stp;
            c_osc = nc_;
            cn++;
        }
        if (cn > 8) {
            /* 2 * mean(v * exp(-j * ph)) = (c_re, c_im) */
            float c_re = (2.0f * acc_c) / (float)cn;
            float c_im = (-2.0f * acc_s) / (float)cn;
            float amp  = fast_sqrtf(c_re * c_re + c_im * c_im);
            d->last_burst_amp = amp * amp;

            if (amp > 0.022f && amp < 0.65f) {
                if (!d->chroma_pll_init) {
                    d->chroma_pll_c    = c_re;
                    d->chroma_pll_s    = c_im;
                    d->chroma_inst_amp = amp;
                    d->chroma_fsc_dphi = 0.0f;
                    d->pal_prev_bc     = c_re;
                    d->pal_prev_bs     = c_im;
                    d->pal_v_sign      = 1;
                    d->chroma_pll_init = 1;
                } else if (is_pal_now && d->chroma_pll_init == 1) {
                    /* Instant 2-line PAL acquire: consecutive PAL bursts swing by +-90 deg + dphi. */
                    float dth = fast_atan2f(c_im * d->pal_prev_bc - c_re * d->pal_prev_bs,
                                            c_re * d->pal_prev_bc + c_im * d->pal_prev_bs);
                    pal_v_sign = (dth >= 0.0f) ? 1 : -1;
                    d->pal_v_sign = pal_v_sign;
                    float est_dphi = dth - (pal_v_sign > 0 ? HALF_PI_F : -HALF_PI_F);
                    if (est_dphi >  0.25f) est_dphi =  0.25f;
                    if (est_dphi < -0.25f) est_dphi = -0.25f;
                    d->chroma_fsc_dphi = est_dphi;
                    const float inv_s2 = 0.70710678f;
                    float u_re = (pal_v_sign > 0) ? (inv_s2 * (c_re + c_im)) : (inv_s2 * (c_re - c_im));
                    float u_im = (pal_v_sign > 0) ? (inv_s2 * (c_im - c_re)) : (inv_s2 * (c_im + c_re));
                    d->chroma_pll_c    = u_re;
                    d->chroma_pll_s    = u_im;
                    d->chroma_inst_amp = 0.5f * (d->chroma_inst_amp + amp);
                    d->pal_prev_bc     = c_re;
                    d->pal_prev_bs     = c_im;
                    d->chroma_pll_init = 2;
                } else {
                    d->chroma_inst_amp = 0.80f * d->chroma_inst_amp + 0.20f * amp;
                    /* Advance PLL phasor by tracked crystal drift (rad/line) */
                    float cd = fast_cosf(d->chroma_fsc_dphi);
                    float sd = fast_sinf(d->chroma_fsc_dphi);
                    float rot_c = d->chroma_pll_c * cd - d->chroma_pll_s * sd;
                    float rot_s = d->chroma_pll_c * sd + d->chroma_pll_s * cd;

                    float u_re = c_re;
                    float u_im = c_im;
                    if (is_pal_now) {
                        /* PAL swinging burst alternates +-45 deg around -U (180 deg).
                         * Detect V-switch sign from cross product with PLL -U axis and
                         * un-swing by -+45 deg so PLL coherently integrates -U. */
                        float cross = rot_c * c_im - rot_s * c_re;
                        pal_v_sign = (cross >= 0.0f) ? 1 : -1;
                        d->pal_v_sign = pal_v_sign;
                        const float inv_s2 = 0.70710678f;
                        if (pal_v_sign > 0) {
                            /* rotate by -45 deg */
                            u_re = inv_s2 * (c_re + c_im);
                            u_im = inv_s2 * (c_im - c_re);
                        } else {
                            /* rotate by +45 deg */
                            u_re = inv_s2 * (c_re - c_im);
                            u_im = inv_s2 * (c_im + c_re);
                        }
                        d->pal_prev_bc = c_re;
                        d->pal_prev_bs = c_im;
                    }

                    float err = fast_atan2f(u_im * rot_c - u_re * rot_s,
                                            u_re * rot_c + u_im * rot_s);
                    float abs_err = err < 0.0f ? -err : err;

                    if (abs_err > 1.6f && amp > 0.055f) {
                        /* Sudden phase jump (e.g. DMA overrun skip): fast re-acquire */
                        d->chroma_pll_c = 0.45f * rot_c + 0.55f * u_re;
                        d->chroma_pll_s = 0.45f * rot_s + 0.55f * u_im;
                    } else {
                        if (abs_err < 1.0f) {
                            d->chroma_fsc_dphi += 0.08f * err;
                            if (d->chroma_fsc_dphi >  0.25f) d->chroma_fsc_dphi =  0.25f;
                            if (d->chroma_fsc_dphi < -0.25f) d->chroma_fsc_dphi = -0.25f;
                        }
                        /* Coherent IIR integration across ~5 lines (+7 dB burst SNR) */
                        d->chroma_pll_c = 0.78f * rot_c + 0.22f * u_re;
                        d->chroma_pll_s = 0.78f * rot_s + 0.22f * u_im;
                    }
                }
            } else if (d->chroma_pll_init) {
                /* Coast smoothly across noisy or VBI lines without dropping hue */
                float cd = fast_cosf(d->chroma_fsc_dphi);
                float sd = fast_sinf(d->chroma_fsc_dphi);
                float rot_c = d->chroma_pll_c * cd - d->chroma_pll_s * sd;
                float rot_s = d->chroma_pll_c * sd + d->chroma_pll_s * cd;
                d->chroma_pll_c = 0.93f * rot_c;
                d->chroma_pll_s = 0.93f * rot_s;
                if (is_pal_now) {
                    pal_v_sign = -pal_v_sign;
                    d->pal_v_sign = pal_v_sign;
                }
            }

            if (d->chroma_pll_init) {
                float pll_amp = fast_sqrtf(d->chroma_pll_c * d->chroma_pll_c +
                                      d->chroma_pll_s * d->chroma_pll_s);
                /* Phase coherence |E[c]| / E[|c|]: real burst >0.55, white noise ~0.25-0.38.
                 * Never kill color when real coherent burst is present (b_coh >= 0.55);
                 * only tighten gate when click_rate is very high (>8%) AND coherence is weak. */
                float b_coh = pll_amp / (d->chroma_inst_amp + 1e-5f);
                float coh_on  = (d->click_rate > 0.08f) ? 0.62f : 0.46f;
                float coh_off = (d->click_rate > 0.08f) ? 0.48f : 0.34f;
                float amp_on  = (d->click_rate > 0.08f) ? 0.036f : 0.022f;
                /* Hysteretic color killer gated by BOTH amplitude AND inter-line phase coherence */
                if (!d->chroma_active && pll_amp > amp_on && b_coh > coh_on) d->chroma_active = 1;
                else if (d->chroma_active && (pll_amp < 0.015f || b_coh < coh_off)) d->chroma_active = 0;

                /* Mute chroma on unlocked / noisy lines to prevent false rainbow confetti */
                if (d->chroma_active && pll_amp > 1e-5f && sync_height_valid && d->missed_hsync <= 2) {
                    float inv_p = 1.0f / pll_amp;
                    /* Burst is at 180 deg (-U axis), so ref = -pll / |pll| */
                    ref_c = -d->chroma_pll_c * inv_p;
                    ref_s = -d->chroma_pll_s * inv_p;
                    chroma_sat = (pll_amp - 0.015f) / 0.024f;
                    if (chroma_sat > 1.0f) chroma_sat = 1.0f;
                    if (chroma_sat < 0.0f) chroma_sat = 0.0f;
                    /* Only attenuate chroma if coherence is weak under severe clipping */
                    if (d->click_rate > 0.08f && b_coh < 0.65f) {
                        float att = 1.0f - (d->click_rate - 0.08f) * 4.0f;
                        if (att < 0.25f) att = 0.25f;
                        chroma_sat *= att;
                    }
                    if (chroma_sat > 0.05f) {
                        use_chroma = 1;
                        d->color_locked = 1;
                    } else {
                        d->color_locked = 0;
                    }
                } else {
                    d->color_locked = 0;
                }
            }
        }
    }

    if (y < 0 || y >= active_h_now) return;
    if (use_chroma) d->color_lines_count++;

    /* Subtle sub-sample falling-edge refinement on clean lines (reduces H-jitter < 0.25 px) */
    float fine_off = 0.0f;
    if (sync_height_valid && d->missed_hsync == 0) {
        float mid = 0.5f * (sync_avg + blank_avg);
        int srch = (int)(1.8f * us_to_s);
        if (srch > d->line_len - 2) srch = d->line_len - 2;
        for (int i = 0; i < srch; i++) {
            float a = d->sync_buf[i];
            float b = d->sync_buf[i + 1];
            if (a >= mid && b < mid) {
                float frac = (a - mid) / (a - b + 1e-6f);
                /* Nominal sync_buf delay is ~0.35 us */
                float off = ((float)i + frac) - 0.35f * us_to_s;
                float lim = 0.65f * us_to_s;
                if (off >  lim) off =  lim;
                if (off < -lim) off = -lim;
                fine_off = off;
                break;
            }
        }
    }

    const float act_start = (is_pal_now ? 10.6f : 9.75f) * us_to_s + fine_off;
    const float act_dur   = (is_pal_now ? 52.0f : 52.4f) * us_to_s;
    const float step      = act_dur / (float)CVBS_OUT_W;

    /* Exact fractional half-subcarrier-cycle offset for clean zero-dot-crawl comb notch */
    const float sc_half_f = 0.5f * fs / (float)fsc_d;
    const int   sc_margin = (int)sc_half_f + 2;

    uint32_t *row = &d->fb[y * CVBS_OUT_W];

    const float *const lb = d->line_buf;
    const int max_idx = d->line_len - 2;
    const float min_fpos = (float)sc_margin;
    const float max_fpos = (float)(d->line_len - sc_margin - 2);

    if (use_chroma) {
        float y_arr[CVBS_OUT_W];
        float u_pad[CVBS_OUT_W + 6];
        float v_pad[CVBS_OUT_W + 6];
        float *const u_raw = u_pad + 3;
        float *const v_raw = v_pad + 3;
        /* Automatic Color Control (ACC): normalize chroma gain by measured burst amplitude
         * (nominal 0.15 of 100-IRE span) to compensate for RF/video filter rolloff at 4.43 MHz. */
        float pll_amp_now = fast_sqrtf(d->chroma_pll_c * d->chroma_pll_c +
                                  d->chroma_pll_s * d->chroma_pll_s);
        float acc_mul = (pll_amp_now > 0.025f) ? (0.15f / pll_amp_now) : 1.0f;
        if (acc_mul < 0.85f) acc_mul = 0.85f;
        if (acc_mul > 2.40f) acc_mul = 2.40f;
        const float c_gain = 2.35f * chroma_sat * (is_pal_now ? acc_mul : 1.0f);
        const float w_sc_eff = w_sc + d->chroma_fsc_dphi / d->nom_line_samples;
        const float cb_mid   = 6.55f * us_to_s;
        /* Pre-rotate oscillator by conj(ref) and fold c_gain * 0.5f * inv_video_span once per line! */
        const double dph_px = (double)w_sc_eff * (double)step;
        const float osc_dc = (float)fs_cos_d(dph_px);
        const float osc_ds = (float)fs_sin_d(dph_px);
        double ph_init = wrap_2pi_d(ph_base_d + w_sc_d * (double)act_start +
                                    (double)(w_sc_eff - w_sc) * (double)(act_start - cb_mid));
        float c0 = (float)fs_cos_d(ph_init);
        float s0 = (float)fs_sin_d(ph_init);
        const float v_sign_f = is_pal_now ? (-(float)pal_v_sign) : 1.0f;
        const float c_scale  = 0.5f * c_gain * inv_video_span;
        float lo_re =  (c0 * ref_c - s0 * ref_s) * c_scale;
        float lo_im = -(s0 * ref_c + c0 * ref_s) * c_scale;

        float fpos = act_start;
        for (int x = 0; x < CVBS_OUT_W; x++, fpos += step) {
            float fp0 = fpos;
            if (fp0 < min_fpos) fp0 = min_fpos;
            else if (fp0 > max_fpos) fp0 = max_fpos;

            int idx = (int)fp0;
            float frac = fp0 - (float)idx;
            float raw = lb[idx] + frac * (lb[idx + 1] - lb[idx]);

            float fp = fp0 - sc_half_f;
            int   ip = (int)fp;
            if (ip < 0) ip = 0; else if (ip > max_idx) ip = max_idx;
            float rp = lb[ip] + (fp - (float)ip) * (lb[ip + 1] - lb[ip]);

            float fn = fp0 + sc_half_f;
            int   in_ = (int)fn;
            if (in_ < 0) in_ = 0; else if (in_ > max_idx) in_ = max_idx;
            float rn = lb[in_] + (fn - (float)in_) * (lb[in_ + 1] - lb[in_]);

            float avg_pn = 0.5f * (rp + rn);
            y_arr[x] = (0.5f * (raw + avg_pn) - blank_avg) * inv_video_span;
            float c_diff = raw - avg_pn;
            u_raw[x] = c_diff * lo_re;
            v_raw[x] = c_diff * (lo_im * v_sign_f);

            float next_re = lo_re * osc_dc + lo_im * osc_ds;
            lo_im         = lo_im * osc_dc - lo_re * osc_ds;
            lo_re         = next_re;
        }

        /* O(1) zero-phase symmetric 7-tap running boxcar chroma LPF (7x faster, 0 divisions!) */
        u_pad[0] = u_pad[1] = u_pad[2] = u_raw[0];
        v_pad[0] = v_pad[1] = v_pad[2] = v_raw[0];
        u_raw[CVBS_OUT_W] = u_raw[CVBS_OUT_W + 1] = u_raw[CVBS_OUT_W + 2] = u_raw[CVBS_OUT_W - 1];
        v_raw[CVBS_OUT_W] = v_raw[CVBS_OUT_W + 1] = v_raw[CVBS_OUT_W + 2] = v_raw[CVBS_OUT_W - 1];
        float usum = u_pad[0] + u_pad[1] + u_pad[2] + u_pad[3] + u_pad[4] + u_pad[5] + u_pad[6];
        float vsum = v_pad[0] + v_pad[1] + v_pad[2] + v_pad[3] + v_pad[4] + v_pad[5] + v_pad[6];
        const float inv7 = 1.0f / 7.0f;
        const int use_pal_comb = (is_pal_now && d->pal_prev_valid) ? 1 : 0;
        float *const pu = d->pal_prev_u;
        float *const pv = d->pal_prev_v;

        for (int x = 0; x < CVBS_OUT_W; x++) {
            float uf = usum * inv7;
            float vf = vsum * inv7;
            if (x + 7 < CVBS_OUT_W + 6) {
                usum += u_pad[x + 7] - u_pad[x];
                vsum += v_pad[x + 7] - v_pad[x];
            }
            if (is_pal_now) {
                float u_out = use_pal_comb ? (0.5f * (uf + pu[x])) : uf;
                float v_out = use_pal_comb ? (0.5f * (vf + pv[x])) : vf;
                pu[x] = uf;
                pv[x] = vf;
                uf = u_out;
                vf = v_out;
            }
            float yv = y_arr[x] * 255.0f;
            float r = yv + 290.70f * vf;
            float g = yv - 100.725f * uf - 148.155f * vf;
            float b = yv + 518.16f * uf;
            row[x] = 0xff000000u |
                     ((uint32_t)clamp_u8(r) << 16) |
                     ((uint32_t)clamp_u8(g) << 8)  |
                     (uint32_t)clamp_u8(b);
        }
        if (is_pal_now) d->pal_prev_valid = 1;
    } else {
        if (is_pal_now) d->pal_prev_valid = 0;
        const float y_scale = 255.0f * inv_video_span;
        float fpos = act_start;
        for (int x = 0; x < CVBS_OUT_W; x++, fpos += step) {
            float fp0 = fpos;
            if (fp0 < min_fpos) fp0 = min_fpos;
            else if (fp0 > max_fpos) fp0 = max_fpos;

            int idx = (int)fp0;
            float frac = fp0 - (float)idx;
            float raw = lb[idx] + frac * (lb[idx + 1] - lb[idx]);

            float fp = fp0 - sc_half_f;
            int   ip = (int)fp;
            if (ip < 0) ip = 0; else if (ip > max_idx) ip = max_idx;
            float rp = lb[ip] + (fp - (float)ip) * (lb[ip + 1] - lb[ip]);

            float fn = fp0 + sc_half_f;
            int   in_ = (int)fn;
            if (in_ < 0) in_ = 0; else if (in_ > max_idx) in_ = max_idx;
            float rn = lb[in_] + (fn - (float)in_) * (lb[in_ + 1] - lb[in_]);

            float y_val = (0.5f * raw + 0.25f * (rp + rn) - blank_avg) * y_scale;
            uint32_t g8 = (uint32_t)clamp_u8(y_val);
            row[x] = 0xff000000u | (g8 << 16) | (g8 << 8) | g8;
        }
    }
}

/* Matched-filter H-sync recovery inside a narrow flywheel window around nom_line_samples.
 * Uses preceding front-porch vs sync-tip contrast (100% DC-drift immune, fits inside 1.08*nom).
 * Returns best falling-edge sample index in d->sync_buf[], or -1 if no clear pulse found. */
static int find_mf_hsync_in_window(const fm_cvbs_demod_t *d, float *out_st, float *out_fp)
{
    const float fs = (float)d->sample_rate_hz;
    const float us = fs * 1e-6f;
    const int n_fp = (int)(2.5f * us);
    const int n_st = (int)(4.0f * us);
    if (n_fp < 4 || n_st < 4) return -1;

    int nom = (int)(d->nom_line_samples + 0.5f);
    int win = (int)(d->nom_line_samples * 0.025f);
    int lo  = nom - win;
    int hi  = nom + win;
    if (lo < n_fp + 4) lo = n_fp + 4;
    if (hi + n_st >= d->line_len) hi = d->line_len - n_st - 1;
    if (hi <= lo) return -1;

    float span = d->white_level - d->sync_level;
    float min_contrast = (d->smoothed_sync_h > 0.04f)
                             ? (0.55f * d->smoothed_sync_h)
                             : (0.16f * span);
    if (min_contrast < 0.09f) min_contrast = 0.09f;

    float best_c = -1e9f, best_st = 0.0f, best_fp = 0.0f;
    int   best_i = -1;
    const float inv_fp = 1.0f / (float)n_fp;
    const float inv_st = 1.0f / (float)n_st;
    int step = (fs > 20000000.0f) ? 2 : 1;

    for (int i = lo; i <= hi; i += step) {
        float fp_sum = 0.0f, st_sum = 0.0f;
        for (int k = 1; k <= n_fp; k++) fp_sum += d->sync_buf[i - k];
        for (int k = 0; k <  n_st; k++) st_sum += d->sync_buf[i + k];
        float fp_m = fp_sum * inv_fp;
        float st_m = st_sum * inv_st;
        float c = fp_m - st_m;
        if (c > best_c) {
            best_c  = c;
            best_st = st_m;
            best_fp = fp_m;
            best_i  = i;
        }
    }
    if (best_i >= 0 && best_c >= min_contrast) {
        if (out_st) *out_st = best_st;
        if (out_fp) *out_fp = best_fp;
        return best_i;
    }
    return -1;
}

/* Core per-sample baseband processor shared by i16, i8, env, and f32 inputs */
static inline int process_baseband_sample(fm_cvbs_demod_t *d, float bb)
{
    int field_done = 0;

    /* 1-pole video LPF + dedicated LM1881-style sync-separator LPF (~450 kHz) */
    d->lpf_y    += d->lpf_alpha      * (bb - d->lpf_y);
    d->sync_lpf += d->sync_lpf_alpha * (bb - d->sync_lpf);
    float v  = d->lpf_y;
    float vs = d->sync_lpf;

    /* Adaptive envelope tracking on the clean 450 kHz sync_lpf (outlier-clamped) */
    if (d->level_init < 128.0f) {
        if (d->level_init == 0.0f) {
            d->sync_level  = vs;
            d->white_level = vs + 0.2f;
        } else {
            if (vs < d->sync_level)  d->sync_level  = vs;
            if (vs > d->white_level) d->white_level = vs;
        }
        d->level_init += 1.0f;
    } else {
        float ds = vs - d->sync_level;
        if (ds < -0.35f) ds = -0.35f;
        if (vs < d->sync_level)  d->sync_level  += 0.03f * ds;
        else                     d->sync_level  += 0.00003f * ds;

        float dw = vs - d->white_level;
        if (dw > 0.35f) dw = 0.35f;
        if (vs > d->white_level) d->white_level += 0.015f * dw;
        else                     d->white_level += 0.00002f * dw;
    }

    float span = d->white_level - d->sync_level;
    if (span < 0.08f) span = 0.08f;

    /* Sync slice threshold sits halfway between sync-tip (0.0) and blanking (0.286) = 0.145;
     * when locked, prefer the scene-brightness-invariant 50% sync/blanking plateau midpoint */
    float sync_thr = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                         ? d->sync_thr_locked
                         : (d->sync_level + 0.145f * span);

    /* Store video + sync-LPF sample into current scanline buffer */
    if (d->line_len == 0) {
        d->line_start_idx = d->sample_idx;
    }
    if (d->line_len < CVBS_LINE_BUF_N) {
        d->line_buf[d->line_len] = v;
        d->sync_buf[d->line_len] = vs;
        d->line_len++;
    }
    d->sample_idx++;

    const float fs = (float)d->sample_rate_hz;
    const int min_hsync_s = (int)(fs * 2.0e-6f);   /* >= 2.0 us -> valid H-sync */
    const int vsync_s     = (int)(fs * 13.0e-6f);  /* >= 13.0 us -> broad V-sync pulse */

    /* Leaky sync integrator tolerates FM noise clicks even at low SNR */
    if (vs < sync_thr) {
        d->sync_int += 1.0f;
        d->sync_run = (int)d->sync_int;
        if (!d->in_sync && d->sync_run >= min_hsync_s) {
            d->in_sync = 1;
            int min_phase_ok = d->hsync_locked ? (d->line_pos > d->nom_line_samples * 0.80f)
                                               : (d->line_pos > d->nom_line_samples * 0.55f);
            if (min_phase_ok) {
                int lead = d->sync_run + (int)(fs * 0.35e-6f);
                int trim = d->line_len - lead;
                /* Measure true spacing from previous H-sync falling edge */
                float spacing = d->line_pos - (float)lead;
                int periodic_ok = (spacing >= d->nom_line_samples * 0.92f &&
                                   spacing <= d->nom_line_samples * 1.08f);
                if (trim > 0) d->line_len = trim;
                if (d->hsync_locked) {
                    decode_scanline(d);
                }

                int keep = lead;
                if (keep > CVBS_LINE_BUF_N) keep = CVBS_LINE_BUF_N;
                if (trim > 0 && trim + keep <= CVBS_LINE_BUF_N) {
                    for (int k = 0; k < keep; k++) {
                        d->line_buf[k] = d->line_buf[trim + k];
                        d->sync_buf[k] = d->sync_buf[trim + k];
                    }
                    d->line_start_idx += (uint64_t)trim;
                } else {
                    for (int k = 0; k < keep; k++) {
                        d->line_buf[k] = d->sync_level;
                        d->sync_buf[k] = d->sync_level;
                    }
                    d->line_start_idx = d->sample_idx - (uint64_t)keep;
                }
                d->line_len = keep;
                d->line_pos = (float)keep;
                d->cur_line++;
                if (d->hsync_locked) {
                    d->hsync_count++;
                    d->missed_hsync = 0;
                    /* Track true H-line period (for rock-solid PAL vs NTSC H-rate detection) */
                    float pal_n  = fs / 15625.0f;
                    float ntsc_n = fs / 15734.2657f;
                    if (spacing >= ntsc_n * 0.985f && spacing <= pal_n * 1.015f) {
                        if (d->meas_line_votes == 0) {
                            d->meas_line_samples = spacing;
                        } else {
                            d->meas_line_samples = 0.90f * d->meas_line_samples + 0.10f * spacing;
                        }
                        if (d->meas_line_votes < 1000) d->meas_line_votes++;
                    }
                } else if (periodic_ok) {
                    d->hsync_consec++;
                    if (d->hsync_consec >= 2) {
                        d->hsync_locked = 1;
                        d->hsync_count += 2u;
                        d->missed_hsync = 0;
                    }
                } else {
                    /* First edge candidate: anchor line_pos and wait for 1H-spaced confirmation */
                    d->hsync_consec = 0;
                }
                if (d->vsync_cooldown > 0) d->vsync_cooldown--;
            }
        }
        /* Broad V-sync pulse detection (>= 13.0 us continuous sync) */
        if (d->sync_run >= vsync_s && d->vsync_cooldown == 0) {
            /* Predicted-cadence gate: once the field length is locked, a broad pulse that
             * arrives well before the predicted field end is a noise burst, not a real
             * field boundary -- ignore it, so a mid-field click cannot restart the field
             * and tear the top of the picture. Pulses at/after the prediction are taken. */
            int vs_accept = 1;
            if (d->vsync_track && d->field_locked &&
                d->cur_line < d->field_len_lock - 3) {
                vs_accept = 0;
                d->vsync_cooldown = 8;   /* step past this pulse without re-counting it */
                /* Several early pulses that agree mean the field phase truly moved: give
                 * up the lock and re-acquire rather than fight a stale prediction. */
                if (++d->field_out_votes >= 3) {
                    d->field_locked     = 0;
                    d->field_lock_votes = 0;
                    d->field_out_votes  = 0;
                    d->prev_field_lines = 0;
                    vs_accept = 1;
                }
            }
            if (vs_accept) {
                d->field_out_votes = 0;
                d->field_missed    = 0;
                d->vsync_count++;
                /* Field-length lock: two consecutive fields of nearly equal, plausible
                 * length lock the predicted cadence onto that length (interlace floor). */
                int lf = d->cur_line;
                if (lf > 200 && lf < 350) {
                    if (d->prev_field_lines > 0 &&
                        lf >= d->prev_field_lines - 1 && lf <= d->prev_field_lines + 1) {
                        if (++d->field_lock_votes >= 2) {
                            d->field_locked   = 1;
                            d->field_len_lock = (lf < d->prev_field_lines)
                                                    ? lf : d->prev_field_lines;
                        }
                    } else {
                        d->field_lock_votes = 0;
                    }
                    d->prev_field_lines = lf;
                }
                d->lines_last_field = d->cur_line;
                if (d->force_std == CVBS_STD_AUTO && d->cur_line > 200 && d->cur_line < 350) {
                    if (d->cur_line > 285) {
                        d->detected_std = CVBS_STD_PAL;
                        d->nom_line_samples = fs / 15625.0f;
                        d->out_h = 288;
                    } else {
                        d->detected_std = CVBS_STD_NTSC;
                        d->nom_line_samples = fs / 15734.2657f;
                        d->out_h = 240;
                    }
                }
                if (d->cur_line > 100) {
                    d->frames_completed++;
                    field_done = 1;
                }
                d->cur_line = 0;
                d->vsync_cooldown = 180;
            }
        }
    } else {
        d->sync_int -= 2.0f;
        if (d->sync_int <= 0.0f) {
            d->sync_int = 0.0f;
            d->in_sync = 0;
            d->sync_run = 0;
        }
    }

    /* Flywheel free-run with matched-filter recovery & phase-preserving tail copy */
    d->line_pos += 1.0f;
    if (d->line_pos >= d->nom_line_samples * 1.08f) {
        int trim = (int)(d->nom_line_samples + 0.5f);
        int mf_hit = -1;
        float mf_st = 0.0f, mf_fp = 0.0f;
        if (d->hsync_locked) {
            mf_hit = find_mf_hsync_in_window(d, &mf_st, &mf_fp);
            if (mf_hit > 0) {
                trim = mf_hit;
            }
        }

        int orig_len = d->line_len;
        if (trim > 0 && trim < orig_len) {
            d->line_len = trim;
        }
        if (d->hsync_locked) {
            decode_scanline(d);
        }

        /* Preserve exact tail samples so next line stays horizontally aligned (zero tear!) */
        int keep = orig_len - trim;
        if (keep < 0) keep = 0;
        if (keep > CVBS_LINE_BUF_N) keep = CVBS_LINE_BUF_N;
        if (trim > 0 && keep > 0 && trim + keep <= CVBS_LINE_BUF_N) {
            for (int k = 0; k < keep; k++) {
                d->line_buf[k] = d->line_buf[trim + k];
                d->sync_buf[k] = d->sync_buf[trim + k];
            }
            d->line_start_idx += (uint64_t)trim;
            d->line_len = keep;
            d->line_pos = (float)keep;
        } else {
            d->line_len = 0;
            d->line_pos -= d->nom_line_samples;
            d->line_start_idx = d->sample_idx;
        }

        d->cur_line++;
        if (mf_hit > 0) {
            /* Re-anchor slicer threshold on DC-drift-immune matched-filter sync hit */
            float mid = 0.5f * (mf_st + mf_fp);
            d->sync_thr_locked = (d->sync_thr_locked == 0.0f)
                                     ? mid
                                     : (0.65f * d->sync_thr_locked + 0.35f * mid);
            d->sync_level = 0.70f * d->sync_level + 0.30f * mf_st;
            d->hsync_count++;
            d->hsync_mf_recovered++;
            d->missed_hsync = 0;
        } else {
            d->missed_hsync++;
            if (d->missed_hsync == 4 || d->missed_hsync == 10) {
                /* Fast carrier-jump recovery: re-seed envelope & contrast tracker */
                d->sync_level = vs;
                d->white_level = vs + 0.25f;
                d->sync_thr_locked = 0.0f;
                d->smoothed_sync_h = 0.0f;
            }
            if (d->missed_hsync >= 18) {
                d->hsync_locked = 0;
                d->hsync_consec = 0;
                d->sync_thr_locked = 0.0f;
            }
        }
        if (d->vsync_cooldown > 0) d->vsync_cooldown--;
        /* Reaching the predicted field end with no in-window V-sync: substitute the
         * prediction (free-run) so the field still ends on time; repeated misses mean the
         * locked length is wrong, so re-acquire. Without a lock, fall back to the std cap. */
        int field_cap = (d->vsync_track && d->field_locked)
                            ? (d->field_len_lock + 3)
                            : (d->detected_std == CVBS_STD_PAL ? 313 : 263);
        if (d->cur_line >= field_cap) {
            if (d->vsync_track && d->field_locked && ++d->field_missed >= 3) {
                d->field_locked     = 0;
                d->field_lock_votes = 0;
                d->prev_field_lines = 0;
            }
            d->cur_line = 0;
            d->frames_completed++;
            field_done = 1;
        }
    }

    return field_done;
}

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

static float x4_atan2(float y, float x)          /* |error| < 1e-4 rad */
{
    const float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    const float mx = ax > ay ? ax : ay, mn = ax > ay ? ay : ax;
    const float z = mn / (mx > 1e-20f ? mx : 1e-20f), z2 = z * z;
    float a = z * (0.9998660f + z2 * (-0.3302995f + z2 * (0.1801410f + z2 * (-0.0851330f + z2 * 0.0208351f))));
    if (ay > ax) a = 1.57079633f - a;
    if (x < 0) a = 3.14159265f - a;
    return y < 0 ? -a : a;
}

static inline int8_t x4_step(float dr, float di)
{
    const float a = x4_atan2(di, dr) * (127.0f / 3.14159265f);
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
static void x4_combine_neon(fm_cvbs_x4_t *s, const int8_t *rec, int k0, int k1, const int16_t W[8], int16_t b_re, int16_t b_im)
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

static inline int16x8_t x4_lp8(const int16_t *y)
{
    int16x8_t v = vqrdmulhq_n_s16(vld1q_s16(y + 3), X4_LPQ[0]);
    v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(y + 2), vld1q_s16(y + 4)), X4_LPQ[1]));
    v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(y + 1), vld1q_s16(y + 5)), X4_LPQ[2]));
    v = vqaddq_s16(v, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(y + 0), vld1q_s16(y + 6)), X4_LPQ[3]));
    return v;
}

static inline float32x4_t x4_atan2_4(float32x4_t y, float32x4_t x)
{
    const float32x4_t ax = vabsq_f32(x), ay = vabsq_f32(y);
    const float32x4_t mx = vmaxq_f32(ax, ay), mn = vminq_f32(ax, ay);
    const float32x4_t m = vmaxq_f32(mx, vdupq_n_f32(1e-20f));
    float32x4_t rc = vrecpeq_f32(m);
    rc = vmulq_f32(rc, vrecpsq_f32(m, rc));
    rc = vmulq_f32(rc, vrecpsq_f32(m, rc));
    const float32x4_t z = vmulq_f32(mn, rc), z2 = vmulq_f32(z, z);
    float32x4_t a = vdupq_n_f32(0.0208351f);
    a = vaddq_f32(vmulq_f32(a, z2), vdupq_n_f32(-0.0851330f));
    a = vaddq_f32(vmulq_f32(a, z2), vdupq_n_f32(0.1801410f));
    a = vaddq_f32(vmulq_f32(a, z2), vdupq_n_f32(-0.3302995f));
    a = vaddq_f32(vmulq_f32(a, z2), vdupq_n_f32(0.9998660f));
    a = vmulq_f32(a, z);
    a = vbslq_f32(vcgtq_f32(ay, ax), vsubq_f32(vdupq_n_f32(1.57079633f), a), a);
    a = vbslq_f32(vcltq_f32(x, vdupq_n_f32(0.0f)), vsubq_f32(vdupq_n_f32(3.14159265f), a), a);
    return vbslq_f32(vcltq_f32(y, vdupq_n_f32(0.0f)), vnegq_f32(a), a);
}

static void x4_lp_neon(fm_cvbs_x4_t *s, int j0, int j1)
{
    for (int j = j0; j + 8 <= j1; j += 8) {
        vst1q_s16(s->f_re + j, x4_lp8(s->y_re + j));
        vst1q_s16(s->f_im + j, x4_lp8(s->y_im + j));
    }
}

static void x4_disc_neon(fm_cvbs_x4_t *s, int j0, int j1, int8_t *bb)
{
    const float32x4_t K = vdupq_n_f32(127.0f / 3.14159265f), H = vdupq_n_f32(0.5f);
    for (int j = j0 > 0 ? j0 : 4; j + 4 <= j1; j += 4) {
        const float32x4_t fr = vcvtq_f32_s32(vmovl_s16(vld1_s16(s->f_re + j))), fi = vcvtq_f32_s32(vmovl_s16(vld1_s16(s->f_im + j)));
        const float32x4_t pr = vcvtq_f32_s32(vmovl_s16(vld1_s16(s->f_re + j - 1))), pi = vcvtq_f32_s32(vmovl_s16(vld1_s16(s->f_im + j - 1)));
        const float32x4_t dr = vaddq_f32(vmulq_f32(fr, pr), vmulq_f32(fi, pi));
        const float32x4_t di = vsubq_f32(vmulq_f32(fi, pr), vmulq_f32(fr, pi));
        float32x4_t a = vmulq_f32(x4_atan2_4(di, dr), K);
        a = vaddq_f32(a, vbslq_f32(vcgeq_f32(a, vdupq_n_f32(0.0f)), H, vnegq_f32(H)));
        int32x4_t v = vcvtq_s32_f32(a);
        v = vmaxq_s32(vminq_s32(v, vdupq_n_s32(127)), vdupq_n_s32(-127));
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
        x4_combine_neon(s, rec, 4, N, W, b_re, b_im);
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

void fm_cvbs_div_reset(fm_cvbs_div_t *s)
{
    s->w_re = 1.0f; s->w_im = 0.0f;
    s->p0_slow = 0.0f; s->p1_slow = 0.0f;
    s->primary = 0; s->primed = 0;
}

void fm_cvbs_div_combine_i8(fm_cvbs_div_t *s, const int8_t *a, const int8_t *b,
                            int8_t *out, uint32_t count)
{
    if (count == 0u) return;

    /* One pass over the block: per-chain power and the cross term a * conj(b),
     * which carries the chains' relative gain and phase (shared synthesiser, so
     * the difference is a single static complex factor over the block). */
    double p0 = 0.0, p1 = 0.0, cr = 0.0, ci = 0.0;
    for (uint32_t k = 0; k < count; k++) {
        float ai = (float)a[2u * k], aq = (float)a[2u * k + 1u];
        float bi = (float)b[2u * k], bq = (float)b[2u * k + 1u];
        p0 += (double)(ai * ai + aq * aq);
        p1 += (double)(bi * bi + bq * bq);
        cr += (double)(ai * bi + aq * bq);   /* Re(a * conj(b)) */
        ci += (double)(aq * bi - ai * bq);   /* Im(a * conj(b)) */
    }

    /* Smoothed per-chain power picks the reference, with hysteresis so noise on
     * the balance point does not flap the choice (the +1 floors near-silence). */
    float inv_n = 1.0f / (float)count;
    float pm0 = (float)p0 * inv_n, pm1 = (float)p1 * inv_n;
    if (!s->primed) { s->p0_slow = pm0; s->p1_slow = pm1; }
    else {
        s->p0_slow += 0.125f * (pm0 - s->p0_slow);
        s->p1_slow += 0.125f * (pm1 - s->p1_slow);
    }
    int new_primary = s->primary;
    if (s->primary == 0) { if (s->p1_slow > 1.5f * s->p0_slow + 1.0f) new_primary = 1; }
    else                 { if (s->p0_slow > 1.5f * s->p1_slow + 1.0f) new_primary = 0; }

    /* Weight aligning the secondary chain onto the primary: w = C_ref,sec / P_sec.
     * Chain 0 as primary -> w = (a*conj(b)) / P1 aligns b onto a; chain 1 as
     * primary swaps the roles, and C_{b,a} = conj(C_{a,b}). */
    float tgt_re, tgt_im;
    if (new_primary == 0) {
        float inv = 1.0f / ((float)p1 + 1.0f);
        tgt_re = (float)cr * inv; tgt_im = (float)ci * inv;
    } else {
        float inv = 1.0f / ((float)p0 + 1.0f);
        tgt_re = (float)cr * inv; tgt_im = -(float)ci * inv;
    }

    /* Seed on the first block or a reference flip, otherwise ease toward the
     * target so slow antenna fades track without per-block jumps. */
    if (!s->primed || new_primary != s->primary) {
        s->w_re = tgt_re; s->w_im = tgt_im;
    } else {
        s->w_re += 0.125f * (tgt_re - s->w_re);
        s->w_im += 0.125f * (tgt_im - s->w_im);
    }
    s->primary = new_primary;
    s->primed = 1;

    /* out = (primary + w * secondary) / (1 + |w|): unit signal gain, so a lone
     * surviving chain stays full-scale while two aligned chains average down and
     * their independent noise falls with them. Amplitude is free for the FM demod. */
    float wr = s->w_re, wi = s->w_im;
    float norm = 1.0f / (1.0f + fast_sqrtf(wr * wr + wi * wi));
    const int8_t *pri = (s->primary == 0) ? a : b;
    const int8_t *sec = (s->primary == 0) ? b : a;
    for (uint32_t k = 0; k < count; k++) {
        float pri_i = (float)pri[2u * k], pri_q = (float)pri[2u * k + 1u];
        float sec_i = (float)sec[2u * k], sec_q = (float)sec[2u * k + 1u];
        float oi = norm * (pri_i + (wr * sec_i - wi * sec_q));
        float oq = norm * (pri_q + (wr * sec_q + wi * sec_i));
        int ii = (int)(oi < 0.0f ? oi - 0.5f : oi + 0.5f);
        int iq = (int)(oq < 0.0f ? oq - 0.5f : oq + 0.5f);
        if (ii > 127) ii = 127; else if (ii < -128) ii = -128;
        if (iq > 127) iq = 127; else if (iq < -128) iq = -128;
        out[2u * k] = (int8_t)ii;
        out[2u * k + 1u] = (int8_t)iq;
    }
}

int fm_cvbs_process_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count)
{
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    float avg_m2 = d->avg_mag2;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    float dc_i = d->dc_i;
    float dc_q = d->dc_q;
    for (uint32_t n = 0; n < count; n++) {
        int32_t ci = iq[2u * n];
        int32_t cq = iq[2u * n + 1u];
        dc_i += 0.00015f * ((float)ci - dc_i);
        dc_q += 0.00015f * ((float)cq - dc_q);
        float fpi = (float)pi - dc_i, fpq = (float)pq - dc_q;
        float fci = (float)ci - dc_i, fcq = (float)cq - dc_q;
        float cross = fpi * fcq - fpq * fci;
        float dot   = fpi * fci + fpq * fcq;
        float pm2   = fpi * fpi + fpq * fpq;
        float cm2   = fci * fci + fcq * fcq;
        pi = ci;
        pq = cq;

        if (avg_m2 <= 1.0f) avg_m2 = cm2 + 1.0f;
        else                avg_m2 += 0.002f * (cm2 - avg_m2);

        float df = sign * fast_atan2f(cross, dot);

        /* Envelope-gated FM click blanker: suppress deep-fade +/-pi threshold spikes */
        float mmin = cm2 < pm2 ? cm2 : pm2;
        float thr  = 0.015f * avg_m2;
        if (mmin < thr && thr > 1.0f) {
            float g = mmin / thr;
            df = d->lpf_y + g * (df - d->lpf_y);
        }

        fields += process_baseband_sample(d, despike_bb_sample(d, df));
    }
    d->dc_i     = dc_i;
    d->dc_q     = dc_q;
    d->prev_i   = pi;
    d->prev_q   = pq;
    d->avg_mag2 = avg_m2;
    return fields;
}

int fm_cvbs_process_bb_f32(fm_cvbs_demod_t *d, const float *bb, uint32_t count)
{
    int fields = 0;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        fields += process_baseband_sample(d, sign * bb[n]);
    }
    return fields;
}


void fm_cvbs_begin_disjoint_field(fm_cvbs_demod_t *d, int start_line)
{
    if (!d) return;
    d->line_len        = 0;
    d->line_pos        = 0.0f;
    d->hsync_locked    = 0;
    d->hsync_consec    = 0;
    d->missed_hsync    = 0;
    d->sync_int        = 0.0f;
    d->sync_run        = 0;
    d->in_sync         = 0;
    d->vsync_cooldown  = 0;
    d->chroma_pll_init = 0;
    d->pal_prev_valid  = 0;
    d->bb_win_init     = 0;
    d->cur_line        = start_line >= 0 ? start_line : 0;
}

int fm_cvbs_find_vsync_end_i8(const int8_t *bb, uint32_t count, int invert_fm)
{
    if (!bb || count < 4096u) return -1;
    const int sign = invert_fm ? -1 : 1;
    int32_t mn = 32767, mx = -32768;
    int32_t lp = ((int32_t)bb[0] * sign) << 4;
    for (uint32_t i = 0; i < count; i += 8u) {
        int32_t v = ((int32_t)bb[i] * sign) << 4;
        lp += (v - lp) >> 1;
        if (i >= 32u) {
            if (lp < mn) mn = lp;
            if (lp > mx) mx = lp;
        }
    }
    int32_t span = mx - mn;
    if (span < 192) return -1;
    int32_t thr = mn + ((span * 46) >> 8); /* ~18% above min */

    lp = ((int32_t)bb[0] * sign) << 4;
    int run = 0;
    int last_broad_end = -1;
    int broad_count = 0;
    for (uint32_t i = 0; i < count; i += 8u) {
        int32_t v = ((int32_t)bb[i] * sign) << 4;
        lp += (v - lp) >> 1;
        if (lp < thr) {
            run++;
        } else {
            if (run >= 22) { /* >= 11.5 us broad V-sync pulse @ 15.36 MSPS / 8 */
                last_broad_end = (int)i;
                broad_count++;
            }
            run = 0;
        }
    }
    return (broad_count >= 2) ? last_broad_end : -1;
}

int fm_cvbs_find_vsync_end_iq8(const int8_t *iq, uint32_t count, int invert_fm)
{
    if (!iq || count < 4096u) return -1;
    const float sign = invert_fm ? -1.0f : 1.0f;
    float mn = 1e9f, mx = -1e9f, lp = 0.0f;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (i >= 128u) {
            if (lp < mn) mn = lp;
            if (lp > mx) mx = lp;
        }
    }
    float span = mx - mn;
    if (span < 0.15f) return -1;
    float thr = mn + 0.18f * span;
    lp = 0.0f;
    int run = 0, last_broad_end = -1, broad_count = 0;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (lp < thr) {
            run++;
        } else {
            if (run >= 24) {
                last_broad_end = (int)i;
                broad_count++;
            }
            run = 0;
        }
    }
    return (broad_count >= 2) ? last_broad_end : -1;
}

int fm_cvbs_find_vsync_end_iq16(const int16_t *iq, uint32_t count, int invert_fm)
{
    if (!iq || count < 4096u) return -1;
    const float sign = invert_fm ? -1.0f : 1.0f;
    float mn = 1e9f, mx = -1e9f, lp = 0.0f;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (i >= 128u) {
            if (lp < mn) mn = lp;
            if (lp > mx) mx = lp;
        }
    }
    float span = mx - mn;
    if (span < 0.15f) return -1;
    float thr = mn + 0.18f * span;
    lp = 0.0f;
    int run = 0, last_broad_end = -1, broad_count = 0;
    for (uint32_t i = 1u; i < count; i += 8u) {
        float pi = (float)iq[2u * (i - 1u)], pq = (float)iq[2u * (i - 1u) + 1u];
        float ci = (float)iq[2u * i],        cq = (float)iq[2u * i + 1u];
        float v = sign * fast_atan2f(pi * cq - pq * ci, pi * ci + pq * cq);
        lp += 0.5f * (v - lp);
        if (lp < thr) {
            run++;
        } else {
            if (run >= 24) {
                last_broad_end = (int)i;
                broad_count++;
            }
            run = 0;
        }
    }
    return (broad_count >= 2) ? last_broad_end : -1;
}

/* ---- Carrier re-centring of the int8 FM baseband ----------------------------------------
 * A sample is a phase step on a circle of 254 codes (-126..+127, 127 == pi). A carrier away
 * from the tuned frequency adds a constant to every sample, and whatever passes +/-pi folds
 * over to the other end. Taking the signal centre off on that circle equals retuning ahead
 * of the discriminator. Centre 0 passes the caller's buffer through untouched. */
#define CVBS_RC_MOD      254
#ifndef CVBS_RC_MAX
#define CVBS_RC_MAX      400000u
#endif
#define CVBS_RC_BLOCK    262144u   /* streaming path: samples per decision */
#define CVBS_RC_MIN_SEEN 12000u    /* sampled values a decision needs (16 of every 64 are sampled) */
#define CVBS_RC_HIST_CAP 8192u     /* histogram entries before the older half is forgotten */
#define CVBS_RC_ZONE     111       /* |code| from here on counts as next to the fold */
#define CVBS_RC_SNAP     12        /* a centre nearer to 0 than this is 0; smallest move */
#ifndef CVBS_RC_SYNC_NOM
#define CVBS_RC_SYNC_NOM (-65)     /* sync-tip code of a carrier on the tuned frequency */
#endif
static int8_t s_rc_buf[CVBS_RC_MAX] __attribute__((aligned(16)));

static inline int rc_wrap(int x)
{
    while (x > 127)  x -= CVBS_RC_MOD;
    while (x < -126) x += CVBS_RC_MOD;
    return x;
}

static inline int rc_bin(int v) { return (v < 0) ? v + CVBS_RC_MOD : v; }

static void rc_shift_plain(const int8_t *in, int8_t *out, uint32_t count, int c)
{
    for (uint32_t k = 0u; k < count; k++) {
        int t = (int)in[k] - c;
        if (t > 127) t -= CVBS_RC_MOD; else if (t < -126) t += CVBS_RC_MOD;
        out[k] = (int8_t)t;
    }
}

/* out[k] = in[k] - c on the 254-code circle; c in -126..127 */
static void rc_shift_i8(const int8_t *in, int8_t *out, uint32_t count, int c)
{
    uint32_t k = 0u;
#if CVBS_HAS_NEON && defined(__aarch64__)
    /* 254 == -2 (mod 256): the fold-over correction is +/-2 on the wrapped byte difference */
    const int8x16_t v_c = vdupq_n_s8((int8_t)c);
    if (c > 0) {
        const int8x16_t v_lim = vdupq_n_s8((int8_t)(c - 126));
        const int8x16_t v_fix = vdupq_n_s8(-2);
        for (; k + 16u <= count; k += 16u) {
            int8x16_t v = vld1q_s8(in + k);
            int8x16_t m = vreinterpretq_s8_u8(vcltq_s8(v, v_lim));
            vst1q_s8(out + k, vaddq_s8(vsubq_s8(v, v_c), vandq_s8(m, v_fix)));
        }
    } else {
        const int8x16_t v_lim = vdupq_n_s8((int8_t)(127 + c));
        const int8x16_t v_fix = vdupq_n_s8(2);
        for (; k + 16u <= count; k += 16u) {
            int8x16_t v = vld1q_s8(in + k);
            int8x16_t m = vreinterpretq_s8_u8(vcgtq_s8(v, v_lim));
            vst1q_s8(out + k, vaddq_s8(vsubq_s8(v, v_c), vandq_s8(m, v_fix)));
        }
    }
#endif
    rc_shift_plain(in + k, out + k, count - k, c);
}

static inline uint32_t rc_zone16(const int8_t *p)
{
#if CVBS_HAS_NEON && defined(__aarch64__)
    uint8x16_t m = vcgeq_s8(vabsq_s8(vld1q_s8(p)), vdupq_n_s8(CVBS_RC_ZONE));
    return (uint32_t)vaddvq_u8(vshrq_n_u8(m, 7));
#else
    uint32_t z = 0u;
    for (int j = 0; j < 16; j++) {
        int v = p[j];
        if (v != -128 && (v >= CVBS_RC_ZONE || v <= -CVBS_RC_ZONE)) z++;
    }
    return z;
#endif
}

/* Sample 16 of every 64 values: count those next to the fold (returned for this buffer and
 * added to the running count), and put one into the histogram. */
static uint32_t rc_scan(fm_cvbs_demod_t *d, const int8_t *w, uint32_t count)
{
    uint32_t zone = 0u, blocks = 0u;
    for (uint32_t i = 0u; i + 16u <= count; i += 64u) {
        zone += rc_zone16(w + i);
        d->rc_hist[rc_bin(rc_wrap((int)w[i]))]++;
        blocks++;
    }
    d->rc_zone   += zone;
    d->rc_seen   += blocks * 16u;
    d->rc_hist_n += blocks;
    if (d->rc_hist_n >= CVBS_RC_HIST_CAP) {
        uint32_t n = 0u;
        for (int u = 0; u < CVBS_RC_MOD; u++) { d->rc_hist[u] >>= 1; n += d->rc_hist[u]; }
        d->rc_hist_n = n;
    }
    return zone;
}

/* The same count for a fold moved by `move` codes */
static uint32_t rc_zone_at(const int8_t *w, uint32_t count, int move)
{
    int8_t t[16];
    uint32_t zone = 0u;
    for (uint32_t i = 0u; i + 16u <= count; i += 64u) {
        rc_shift_i8(w + i, t, 16u, move);
        zone += rc_zone16(t);
    }
    return zone;
}

/* Evaluate what was scanned since the last decision; w is the buffer just scanned and zone_w
 * its own count. Updates the offset estimate and returns the centre to use from now on: the
 * current one, unless the fold is busy and this buffer shows a place at least four times emptier. */
static int rc_decide(fm_cvbs_demod_t *d, const int8_t *w, uint32_t count, uint32_t zone_w)
{
    const uint32_t *h = d->rc_hist;
    const uint32_t n = d->rc_hist_n;
    const int cur = d->rc_centre;
    int pick = cur;

    if (n >= 1024u) {
        /* Sync tip: 2nd percentile counted up from the fold. It does not move with the picture. */
        uint32_t acc = 0u, lim = n / 50u;
        int t = 0;
        for (; t < CVBS_RC_MOD - 1; t++) {
            acc += h[rc_bin(-126 + t)];
            if (acc > lim) break;
        }
        d->rc_tip          = rc_wrap(-126 + t + cur);
        d->rc_offset_codes = rc_wrap(d->rc_tip - (CVBS_RC_SYNC_NOM));
        const uint32_t fs  = d->sample_rate_hz ? d->sample_rate_hz : 15360000u;
        d->rc_offset_khz   = (int)(((int64_t)d->rc_offset_codes * (int64_t)fs) / (CVBS_RC_MOD * 1000));
        d->rc_valid        = 1;
    }

    if (n >= 1024u && zone_w >= 4u && d->rc_zone > d->rc_seen / 8192u + 3u) {
        /* s[u]: mass within 16 codes of a fold placed above code u; t[u]: s smoothed, so that
         * the minimum sits in the middle of the empty arc rather than at its edge. */
        uint32_t s[CVBS_RC_MOD], t[CVBS_RC_MOD];
        uint32_t run = 0u;
        for (int k = -15; k <= 16; k++) run += h[(k + CVBS_RC_MOD) % CVBS_RC_MOD];
        for (int u = 0; u < CVBS_RC_MOD; u++) {
            s[u] = run;
            run += h[(u + 17) % CVBS_RC_MOD];
            run -= h[(u - 15 + CVBS_RC_MOD) % CVBS_RC_MOD];
        }
        run = 0u;
        for (int k = -24; k <= 24; k++) run += s[(k + CVBS_RC_MOD) % CVBS_RC_MOD];
        uint32_t t_min = 0xffffffffu;
        for (int u = 0; u < CVBS_RC_MOD; u++) {
            t[u] = run;
            if (run < t_min) t_min = run;
            run += s[(u + 25) % CVBS_RC_MOD];
            run -= s[(u - 24 + CVBS_RC_MOD) % CVBS_RC_MOD];
        }
        /* middle of the longest run of near-minimum positions */
        const uint32_t tol = t_min + n / 1024u;
        int best_len = 0, best_end = 0, len = 0;
        for (int u = 0; u < 2 * CVBS_RC_MOD; u++) {
            if (t[u % CVBS_RC_MOD] <= tol) {
                if (len < CVBS_RC_MOD) len++;
                if (len > best_len) { best_len = len; best_end = u; }
            } else {
                len = 0;
            }
        }
        const int u_new = ((best_end - best_len / 2) % CVBS_RC_MOD + CVBS_RC_MOD) % CVBS_RC_MOD;
        const int code  = (u_new <= 127) ? u_new : u_new - CVBS_RC_MOD;
        int c_new = rc_wrap(cur + rc_wrap(code - 127));
        if (c_new > -CVBS_RC_SNAP && c_new < CVBS_RC_SNAP) c_new = 0;
        const int move = rc_wrap(c_new - cur);
        if ((move >= CVBS_RC_SNAP || move <= -CVBS_RC_SNAP) &&
            rc_zone_at(w, count, move) * 4u < zone_w) pick = c_new;
    }

    d->rc_zone   = 0u;
    d->rc_seen   = 0u;
    return pick;
}

static inline float rc_wrapf(float x, float half)
{
    while (x > half)  x -= 2.0f * half;
    while (x < -half) x += 2.0f * half;
    return x;
}

/* Change the centre and carry every remembered absolute level along, so that the decoders see
 * the same signal as before, only moved. */
static void rc_set_centre(fm_cvbs_demod_t *d, int c)
{
    const int   move = rc_wrap(c - d->rc_centre);
    const float sgn  = d->invert_fm ? -1.0f : 1.0f;
    if (move == 0) return;

    /* field / strip decoders: levels in codes */
    const float dc = -(float)move * sgn;
    d->tbc_sync_thr    = rc_wrapf(d->tbc_sync_thr + dc, 127.0f);
    d->tbc_frame_blank = rc_wrapf(d->tbc_frame_blank + dc, 127.0f);

    /* line decoder: levels in radians per sample */
    const float dr = dc * (PI_F / 127.0f);
    d->bb_s0          = rc_wrapf(d->bb_s0 + dr, PI_F);
    d->bb_s1          = rc_wrapf(d->bb_s1 + dr, PI_F);
    d->lpf_y          = rc_wrapf(d->lpf_y + dr, PI_F);
    d->sync_lpf       = rc_wrapf(d->sync_lpf + dr, PI_F);
    d->sync_level     = rc_wrapf(d->sync_level + dr, PI_F);
    d->white_level    = rc_wrapf(d->white_level + dr, PI_F);
    d->smoothed_blank = rc_wrapf(d->smoothed_blank + dr, PI_F);
    if (d->sync_thr_locked != 0.0f) {
        d->sync_thr_locked = rc_wrapf(d->sync_thr_locked + dr, PI_F);
        if (d->sync_thr_locked == 0.0f) d->sync_thr_locked = 1e-6f;
    }
    int ll = d->line_len;
    if (ll > CVBS_LINE_BUF_N) ll = CVBS_LINE_BUF_N;
    for (int k = 0; k < ll; k++) {
        d->line_buf[k] += dr;
        d->sync_buf[k] += dr;
    }

    for (int u = 0; u < CVBS_RC_MOD; u++) d->rc_hist[u] = 0u;
    d->rc_hist_n = 0u;
    d->rc_zone   = 0u;
    d->rc_seen   = 0u;
    d->rc_centre = c;
    d->rc_switches++;
}

/* The buffer a decoder should read: bb itself at centre 0, else its re-centred copy.
 * may_switch = 0 only applies the centre (a helper that must agree with the current lock). */
static const int8_t *rc_input(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count, int may_switch)
{
    if (d->rc_off) return bb;
    const int8_t *w = bb;
    if (d->rc_centre != 0) {
        if (count > CVBS_RC_MAX) return bb;
        rc_shift_i8(bb, s_rc_buf, count, d->rc_centre);
        w = s_rc_buf;
    }
    if (!may_switch) return w;
    const uint32_t zone_w = rc_scan(d, w, count);
    if (d->rc_seen >= CVBS_RC_MIN_SEEN) {
        const int c = rc_decide(d, w, count, zone_w);
        if (c != d->rc_centre && (c == 0 || count <= CVBS_RC_MAX)) {
            rc_set_centre(d, c);
            w = bb;
            if (c != 0) {
                rc_shift_i8(bb, s_rc_buf, count, c);
                w = s_rc_buf;
            }
        }
    }
    return w;
}

void fm_cvbs_set_recentre(fm_cvbs_demod_t *d, int enable)
{
    if (!d) return;
    if (!enable && d->rc_centre != 0) rc_set_centre(d, 0);
    d->rc_off = enable ? 0 : 1;
}

static int process_bb_i8_core(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count)
{
    int fields = 0;
    if (!d || !bb || count == 0u) return 0;

    /* Matches FM-S8 / ITCM LUT contract: +/-127 codes == +/-pi rad/sample */
    const float scale   = (d->invert_fm ? -1.0f : 1.0f) * (PI_F / 127.0f);
    const float lpf_a   = d->lpf_alpha;
    const float sync_a  = d->sync_lpf_alpha;
    float *const lbuf   = d->line_buf;
    float *const sbuf   = d->sync_buf;

    /* Register-hoisted hot state (eliminates 15+ struct loads/stores per sample on Cortex-A55!) */
    float lpf_y     = d->lpf_y;
    float sync_lpf  = d->sync_lpf;
    float sync_lvl  = d->sync_level;
    float white_lvl = d->white_level;
    float span      = white_lvl - sync_lvl; if (span < 0.08f) span = 0.08f;
    float sync_thr  = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                          ? d->sync_thr_locked
                          : (sync_lvl + 0.145f * span);
    float line_pos  = d->line_pos;
    float max_pos   = d->nom_line_samples * 1.08f;
    float sync_int  = d->sync_int;
    int   line_len  = d->line_len;
    int   lvl_ready = (d->level_init >= 128.0f) ? 1 : 0;
    uint64_t s_idx  = d->sample_idx;

    if (!d->bb_win_init) {
        float x0 = (float)bb[0] * scale;
        d->bb_s0 = x0;
        d->bb_s1 = x0;
        d->bb_win_init = 1;
    }
    float bb0 = d->bb_s0;
    float bb1 = d->bb_s1;
    uint32_t clicks = 0u;

    for (uint32_t n = 0; n < count; n++) {
        /* Inline branch-minimized outlier-gated 3-tap median FM click despiker */
        float x = (float)bb[n] * scale;
        float v_in = bb1;
        float avg = 0.5f * (bb0 + x);
        float d_mid = bb1 - avg;
        if (__builtin_expect(d_mid > 1.45f || d_mid < -1.45f, 0)) {
            float m = median3f(bb0, bb1, x);
            float dm = bb1 - m;
            if (dm > 1.45f || dm < -1.45f) {
                v_in = m;
                clicks++;
            }
        }
        bb0 = bb1;
        bb1 = x;

        float ny  = lpf_y    + lpf_a  * (v_in - lpf_y);
        float nvs = sync_lpf + sync_a * (v_in - sync_lpf);

        if (__builtin_expect(lvl_ready && nvs >= sync_thr && sync_int == 0.0f &&
                             (line_pos + 1.0f) < max_pos, 1)) {
            /* FAST PATH (~93% of all samples): pure ARM64 FP registers, zero struct traffic! */
            lpf_y    = ny;
            sync_lpf = nvs;
            if ((n & 7u) == 0u) {
                float ds = nvs - sync_lvl;
                if (ds < -0.35f) ds = -0.35f;
                sync_lvl += (nvs < sync_lvl ? 0.12f : 0.00024f) * ds;
                float dw = nvs - white_lvl;
                if (dw > 0.35f) dw = 0.35f;
                white_lvl += (nvs > white_lvl ? 0.08f : 0.00016f) * dw;
                if (!(d->hsync_locked && d->sync_thr_locked != 0.0f)) {
                    float sp = white_lvl - sync_lvl;
                    if (sp < 0.08f) sp = 0.08f;
                    sync_thr = sync_lvl + 0.145f * sp;
                }
            }
            if (__builtin_expect(line_len == 0, 0)) {
                d->line_start_idx = s_idx;
            }
            if (__builtin_expect(line_len < CVBS_LINE_BUF_N, 1)) {
                lbuf[line_len] = lpf_y;
                sbuf[line_len] = sync_lpf;
                line_len++;
            }
            s_idx++;
            line_pos += 1.0f;
        } else {
            /* Slow path (~7% of samples: sync pulses, flywheel edges, scanline decode) */
            d->lpf_y       = lpf_y;
            d->sync_lpf    = sync_lpf;
            d->sync_level  = sync_lvl;
            d->white_level = white_lvl;
            d->line_len    = line_len;
            d->line_pos    = line_pos;
            d->sample_idx  = s_idx;
            fields += process_baseband_sample(d, v_in);
            lpf_y     = d->lpf_y;
            sync_lpf  = d->sync_lpf;
            sync_lvl  = d->sync_level;
            white_lvl = d->white_level;
            line_len  = d->line_len;
            line_pos  = d->line_pos;
            sync_int  = d->sync_int;
            s_idx     = d->sample_idx;
            max_pos   = d->nom_line_samples * 1.08f;
            lvl_ready = (d->level_init >= 128.0f) ? 1 : 0;
            float sp  = white_lvl - sync_lvl;
            if (sp < 0.08f) sp = 0.08f;
            sync_thr  = (d->hsync_locked && d->sync_thr_locked != 0.0f)
                            ? d->sync_thr_locked
                            : (sync_lvl + 0.145f * sp);
        }
    }

    d->lpf_y       = lpf_y;
    d->sync_lpf    = sync_lpf;
    d->sync_level  = sync_lvl;
    d->white_level = white_lvl;
    d->line_len    = line_len;
    d->line_pos    = line_pos;
    d->sample_idx  = s_idx;
    d->bb_s0       = bb0;
    d->bb_s1       = bb1;
    float chunk_cr = (float)clicks / (float)count;
    d->click_rate  = 0.70f * d->click_rate + 0.30f * chunk_cr;
    return fields;
}

int fm_cvbs_process_bb_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count)
{
    if (!d || !bb || count == 0u) return 0;
    if (d->rc_off) return process_bb_i8_core(d, bb, count);

    /* One decision per block. Blocks at centre 0 are not decoded one by one but joined into a
     * single call on the caller's buffer, so an input that never folds is decoded exactly as
     * without re-centring. */
    int fields = 0;
    uint32_t off = 0u, raw0 = 0u;
    while (off < count) {
        uint32_t n = count - off;
        if (n > CVBS_RC_BLOCK) n = CVBS_RC_BLOCK;
        const int8_t *w = bb + off;
        if (d->rc_centre != 0) {
            rc_shift_i8(bb + off, s_rc_buf, n, d->rc_centre);
            w = s_rc_buf;
        }
        const uint32_t zone_w = rc_scan(d, w, n);
        if (d->rc_seen >= CVBS_RC_MIN_SEEN) {
            const int c = rc_decide(d, w, n, zone_w);
            if (c != d->rc_centre) {
                if (off > raw0) fields += process_bb_i8_core(d, bb + raw0, off - raw0);
                raw0 = off;
                rc_set_centre(d, c);
                w = bb + off;
                if (c != 0) {
                    rc_shift_i8(bb + off, s_rc_buf, n, c);
                    w = s_rc_buf;
                }
            }
        }
        if (d->rc_centre != 0) {
            fields += process_bb_i8_core(d, w, n);
            raw0 = off + n;
        }
        off += n;
    }
    if (off > raw0) fields += process_bb_i8_core(d, bb + raw0, off - raw0);
    return fields;
}

int fm_cvbs_process_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count)
{
    int fields = 0;
    int32_t pi = d->prev_i;
    int32_t pq = d->prev_q;
    float avg_m2 = d->avg_mag2;
    float dc_i = d->dc_i;
    float dc_q = d->dc_q;
    const float sign = d->invert_fm ? -1.0f : 1.0f;

    for (uint32_t n = 0; n < count; n++) {
        int32_t ci = iq[2u * n];
        int32_t cq = iq[2u * n + 1u];
        dc_i += 0.00015f * ((float)ci - dc_i);
        dc_q += 0.00015f * ((float)cq - dc_q);
        float fpi = (float)pi - dc_i, fpq = (float)pq - dc_q;
        float fci = (float)ci - dc_i, fcq = (float)cq - dc_q;
        float cross = fpi * fcq - fpq * fci;
        float dot   = fpi * fci + fpq * fcq;
        float pm2   = fpi * fpi + fpq * fpq;
        float cm2   = fci * fci + fcq * fcq;
        pi = ci;
        pq = cq;

        if (avg_m2 <= 1.0f) avg_m2 = cm2 + 1.0f;
        else                avg_m2 += 0.002f * (cm2 - avg_m2);

        float df = sign * fast_atan2f(cross, dot);

        float mmin = cm2 < pm2 ? cm2 : pm2;
        float thr  = 0.015f * avg_m2;
        if (mmin < thr && thr > 1.0f) {
            float g = mmin / thr;
            df = d->lpf_y + g * (df - d->lpf_y);
        }

        fields += process_baseband_sample(d, despike_bb_sample(d, df));
    }
    d->dc_i     = dc_i;
    d->dc_q     = dc_q;
    d->prev_i   = pi;
    d->prev_q   = pq;
    d->avg_mag2 = avg_m2;
    return fields;
}

/* ---- Textbook Global Full-Field Time-Base-Corrected (TBC) Decoder ----
 * Implements established ADV7180 / LM1881 / ld-decode analog video principles
 * over a complete disjoint 21.33 ms PAL or 17.07 ms NTSC int8 FM baseband field:
 *   1. Global 256-bin histogram sync slicing (p2 sync tip / p98 white)
 *   2. 16-tap integer boxcar sync separator (zero extra field-sized RAM!)
 *   3. Circular-phase PAL/NTSC consensus + 2-pass OLS flywheel regression
 *      t(m) = t0 + m * L_exact (tracks exact VTX crystal ppm drift!)
 *   4. LM1881 broad-pulse duty integrator V-sync (weighted centroid + wrap-around)
 *      with 20-line circular dark-VBI fallback -> exact modulo-312/262 line map
 *   5. Tight +/-14-sample sub-sample H-sync edge snap + frame-median sync height
 *   6. 280-line coherent frame color burst lock (+24 dB burst SNR, 0 B&W flicker!)
 *   7. Top-to-bottom active line render with true adjacent-line PAL delay comb
 */
#define TBC_MAX_EDGES 512
#define TBC_MAX_LINES 384
#define TBC_MAX_SEGS  4

/* Fast inline 3-tap outlier-gated despiker directly on signed int8 FM baseband */
static inline float tbc_sample_despiked(const int8_t *bb, int idx, int sign)
{
    float s0 = (float)((int)bb[idx - 1] * sign);
    float s1 = (float)((int)bb[idx]     * sign);
    float s2 = (float)((int)bb[idx + 1] * sign);
    float avg = 0.5f * (s0 + s2);
    float dm  = s1 - avg;
    if (__builtin_expect(dm > 58.0f || dm < -58.0f, 0)) {
        float m = median3f(s0, s1, s2);
        float d2 = s1 - m;
        if (d2 > 58.0f || d2 < -58.0f) return m;
    }
    return s1;
}

static inline double tbc_rem_sym(double x, double m)
{
    double k = (double)(int64_t)(x / m + (x >= 0.0 ? 0.5 : -0.5));
    double r = x - k * m;
    if (r >=  0.5 * m) r -= m;
    if (r <  -0.5 * m) r += m;
    return r;
}

static float tbc_eval_circ_R_strided(const float *edges, int n_edges, double L_cand, int step, double *out_phi)
{
    const double w = TWO_PI_D / L_cand;
    double c_sum = 0.0, s_sum = 0.0;
    int cnt = 0;
    for (int k = 0; k < n_edges; k += step) {
        double ph = wrap_2pi_d((double)edges[k] * w);
        c_sum += fs_cos_d(ph);
        s_sum += fs_sin_d(ph);
        cnt++;
    }
    if (out_phi) *out_phi = (double)fast_atan2f((float)s_sum, (float)c_sum);
    return (cnt > 0) ? (fs_hypot_f(c_sum, s_sum) / (float)cnt) : 0.0f;
}

/* Partition H-sync falling edges into phase-contiguous segments whenever a sustained
 * hardware DMA pause (e.g. Sparrow2 6.000 ms O4 TDD gate -> +254-sample phase jump) occurs. */
static int tbc_segment_edges(const float *edges, int n_edges, double L_nom,
                             int seg_s[TBC_MAX_SEGS], int seg_e[TBC_MAX_SEGS])
{
    if (n_edges <= 0) return 0;
    int n_segs = 1;
    seg_s[0] = 0;
    double anchor = (double)edges[0];

    const double tol = L_nom * 0.0265; /* ~26 samples @ 15.36 MSPS, ~13 @ 7.68 MSPS */
    const double tol_old = L_nom * 0.0285;
    for (int k = 1; k < n_edges; k++) {
        double e  = (double)edges[k];
        double df = e - anchor;
        double rem = tbc_rem_sym(df, L_nom);
        double arem = rem < 0.0 ? -rem : rem;
        if (arem < tol) {
            anchor = e;
            continue;
        }
        /* Tolerate 0.5H equalizing pulses & V-sync half-line transitions without moving anchor */
        double rem_h = tbc_rem_sym(df, 0.5 * L_nom);
        double arem_h = rem_h < 0.0 ? -rem_h : rem_h;
        if ((df > 0.43 * L_nom && df < 0.57 * L_nom) || (df > 1.45 * L_nom && arem_h < tol)) {
            continue;
        }
        /* Sustained phase discontinuity? Check next edges modulo 0.5*L_nom so 0.5H equalizing
         * and V-sync pulses immediately after a 6 ms DMA pause STILL split at the EXACT first
         * post-pause edge (never swallowing a post-pause V-sync into the pre-pause segment!). */
        if (k + 4 < n_edges && n_segs < TBC_MAX_SEGS) {
            int ok_new = 1;
            int off_old = 0;
            for (int j = 1; j <= 4; j++) {
                double dstep = (double)edges[k + j] - (double)edges[k + j - 1];
                double rj = tbc_rem_sym(dstep, 0.5 * L_nom);
                if (rj < -tol || rj > tol) { ok_new = 0; break; }
                double rold = tbc_rem_sym((double)edges[k + j] - anchor, 0.5 * L_nom);
                if (rold < -tol_old || rold > tol_old) off_old++;
            }
            if (ok_new && off_old >= 3) {
                seg_e[n_segs - 1] = k;
                seg_s[n_segs]     = k;
                n_segs++;
                anchor = e;
            }
        }
    }
    seg_e[n_segs - 1] = n_edges;
    return n_segs;
}

static float tbc_eval_segmented_R(const float *edges, int n_edges, double L_nom,
                                  int seg_s[TBC_MAX_SEGS], int seg_e[TBC_MAX_SEGS], int *out_nsegs,
                                  double seg_L[TBC_MAX_SEGS], double seg_ph[TBC_MAX_SEGS], float seg_R[TBC_MAX_SEGS])
{
    static const double ppm_offs[5] = { -0.16, -0.08, 0.0, 0.08, 0.16 };
    int ns = tbc_segment_edges(edges, n_edges, L_nom, seg_s, seg_e);
    if (out_nsegs) *out_nsegs = ns;

    float w_sum = 0.0f;
    int   e_sum = 0;
    const double ppm_scale = L_nom / 983.0;
    for (int s = 0; s < ns; s++) {
        int len = seg_e[s] - seg_s[s];
        if (seg_L)  seg_L[s]  = L_nom;
        if (seg_ph) seg_ph[s] = 0.0;
        if (seg_R)  seg_R[s]  = 0.0f;
        if (len < 18) continue;
        int step = (len > 120) ? 2 : 1;
        float best_r = -1.0f;
        double best_L = L_nom, best_ph = 0.0;
        for (int k = 0; k < 5; k++) {
            double ph = 0.0;
            double Lc = L_nom + ppm_offs[k] * ppm_scale;
            float r = tbc_eval_circ_R_strided(&edges[seg_s[s]], len, Lc, step, &ph);
            if (r > best_r) { best_r = r; best_L = Lc; best_ph = ph; }
        }
        if (seg_L)  seg_L[s]  = best_L;
        if (seg_ph) seg_ph[s] = best_ph;
        if (seg_R)  seg_R[s]  = best_r;
        w_sum += best_r * (float)len;
        e_sum += len;
    }
    return (e_sum >= 20) ? (w_sum / (float)e_sum) : 0.0f;
}

typedef struct {
    int    edge_s;
    int    edge_e;
    double bound_lo;
    double bound_hi;
    double t0;
    double L_exact;
    int    n_lines;
    float  best_R;
    float  vs_sum;
    float  vs_cent;
    int    has_vs;
    int    has_orig;
    int    vs_orig;
    float  min_dark_sum;
    int    dark_orig;
    float  duty[TBC_MAX_LINES];
} tbc_seg_t;

typedef struct {
    float lb[CVBS_LINE_BUF_N];
    float raw_tmp[CVBS_LINE_BUF_N];
    float comb_raw[2][CVBS_OUT_W];
    float comb_y1d[2][CVBS_OUT_W];
    float pal_prev_u[CVBS_OUT_W];
    float pal_prev_v[CVBS_OUT_W];
} tbc_slice_ws_t;

static tbc_slice_ws_t s_tbc_ws[4];

/* 16-byte-aligned planar Y/U/V buffers (+16 px left & right border padding for branchless NEON!) */
#define PP_PAD 16
static uint8_t  s_pp_y[CVBS_OUT_H_MAX][CVBS_OUT_W + 2 * PP_PAD] __attribute__((aligned(16)));
static uint8_t  s_pp_u[CVBS_OUT_H_MAX][CVBS_OUT_W + 2 * PP_PAD] __attribute__((aligned(16)));
static uint8_t  s_pp_v[CVBS_OUT_H_MAX][CVBS_OUT_W + 2 * PP_PAD] __attribute__((aligned(16)));
static uint8_t  s_prev_y[CVBS_OUT_H_MAX][CVBS_OUT_W] __attribute__((aligned(16)));
static uint8_t  s_prev_u[CVBS_OUT_H_MAX][CVBS_OUT_W] __attribute__((aligned(16)));
static uint8_t  s_prev_v[CVBS_OUT_H_MAX][CVBS_OUT_W] __attribute__((aligned(16)));
static uint8_t  s_clr_keep[CVBS_OUT_H_MAX];   /* row rendered grey under a colour hold: take the previous chroma */
static uint16_t s_pp_chaos[CVBS_OUT_H_MAX]; /* per-row 2D horizontal+vertical rainbow-confetti count */
static float    s_lo_cos[CVBS_OUT_W] __attribute__((aligned(16)));
static float    s_lo_sin[CVBS_OUT_W] __attribute__((aligned(16)));

#if CVBS_HAS_NEON
static inline float32x4_t neon_box7_f32(float32x4_t a, float32x4_t b, float32x4_t c, float32x4_t v_inv7)
{
    /* Balanced tree: the in-order A55 pays 4 cycles of latency per add of a serial chain */
    float32x4_t s0 = vaddq_f32(a, b);
    float32x4_t s1 = vaddq_f32(vextq_f32(a, b, 1), vextq_f32(a, b, 2));
    float32x4_t s2 = vaddq_f32(vextq_f32(a, b, 3), vextq_f32(b, c, 1));
    s0 = vaddq_f32(s0, vextq_f32(b, c, 2));
    s1 = vaddq_f32(s1, s2);
    return vmulq_f32(vaddq_f32(s0, s1), v_inv7);
}

static inline uint8x8_t neon_f32x8_to_u8(float32x4_t lo, float32x4_t hi)
{
#if defined(__aarch64__)
    int32x4_t ilo = vcvtnq_s32_f32(lo);
    int32x4_t ihi = vcvtnq_s32_f32(hi);
#else
    const float32x4_t v_half = vdupq_n_f32(0.5f);
    int32x4_t ilo = vcvtq_s32_f32(vaddq_f32(lo, v_half));
    int32x4_t ihi = vcvtq_s32_f32(vaddq_f32(hi, v_half));
#endif
    return vqmovun_s16(vcombine_s16(vqmovn_s32(ilo), vqmovn_s32(ihi)));
}
#endif

typedef struct {
    fm_cvbs_demod_t *d;
    const int8_t    *bb;
    uint32_t         count;
    int              sign, is_pal, is_quality, is_fast_bw, seg_color_ok, comb_d, max_bb_i, pal_even_vsign;
    int              y_base, y_min_valid;
    float            fs, act_start_off, act_dur, px_step, sc_half_f, osc_dc, osc_ds, cb_mid_off;
    float            c_scale, y_scale, inv_video_span, frame_blank, dphi_line, uf_unit_r, uf_unit_i;
    double           L_exact, w_sc_d, w_sc_eff_d;
    const int       *line_for_y;
    const uint8_t   *prime_only;
    const float     *t_edge, *blank_avg, *b_re, *b_im;
    const uint8_t   *line_locked, *b_ok;
    uint8_t         *row_written;
    uint32_t         slice_clr[4];
} tbc_render_ctx_t;

static void tbc_render_slice(int rel_y_start, int rel_y_end, int slice_id, void *vctx)
{
    tbc_render_ctx_t *c = (tbc_render_ctx_t *)vctx;
    int y_start = c->y_base + rel_y_start;
    int y_end   = c->y_base + rel_y_end;
    tbc_slice_ws_t *ws = &s_tbc_ws[slice_id & 3];
    fm_cvbs_demod_t *const d = c->d;
    const int8_t *const bb = c->bb;
    const int sign = c->sign, is_pal = c->is_pal, is_quality = c->is_quality, is_fast_bw = c->is_fast_bw;
    const int comb_d = c->comb_d, max_bb_i = c->max_bb_i;

    int   comb_y[2]  = { -100, -100 };
    float comb_te[2] = { 0.0f, 0.0f };
    int   pal_pv = 0;
    uint32_t clr_cnt = 0u;

    /* Start 2 lines early on non-zero slices to warm up 2D PAL comb & 1-line delay comb seamlessly! */
    int y_warm = y_start;
    if (c->seg_color_ok && y_start > c->y_min_valid) {
        y_warm = y_start - 2;
        if (y_warm < c->y_min_valid) y_warm = c->y_min_valid;
    }

    for (int y = y_warm; y < y_end; y++) {
        const int is_warmup = (y < y_start || c->prime_only[y]) ? 1 : 0;
        int m = c->line_for_y[y];
        if (m < 0) { pal_pv = 0; continue; }
        if (!is_warmup && c->row_written[y]) { pal_pv = 0; continue; }
        uint32_t *row = &d->fb[y * CVBS_OUT_W];

        const float edge_t = c->t_edge[m];
        const float ba = c->line_locked[m] ? (0.75f * c->blank_avg[m] + 0.25f * c->frame_blank) : c->frame_blank;
        const float f_act0 = edge_t + c->act_start_off;

        int w_start = (int)f_act0 - 8;
        int w_end   = (int)(f_act0 + c->act_dur) + 8;
        if (w_start < 5) w_start = 5;
        if (w_end > max_bb_i - 4) w_end = max_bb_i - 4;
        int w_len = w_end - w_start + 1;
        if (w_len < 16 || w_len >= CVBS_LINE_BUF_N - 16) { pal_pv = 0; continue; }

        float *__restrict__ const lb = ws->lb;
        if (is_quality) {
            /* Explicit 8-wide NEON FM click despike + 4-wide NEON 9-tap zero-phase 5.5 MHz Hamming-sinc FIR */
#if CVBS_HAS_NEON && defined(__aarch64__)
            /* Fixed-point path: despike and FIR run 8 samples wide in int16 (Q6 samples, Q15 taps) and
             * only the result is converted to float; about a third fewer instructions than the float
             * path on the in-order A55. Rounding error <= 0.05 input codes. */
            {
                int16_t r16[CVBS_LINE_BUF_N + 32];
                const int8_t *__restrict__ const bbs = bb + w_start - 4;
                const int n_raw = w_len + 8;
                const int16x8_t v_104 = vdupq_n_s16(104);
                int k = 0;
                for (; k + 8 <= n_raw; k += 8) {
                    int8x8_t v_l = vld1_s8(bbs + k - 1);
                    int8x8_t v_c = vld1_s8(bbs + k);
                    int8x8_t v_r = vld1_s8(bbs + k + 1);
                    int16x8_t vc2  = vshlq_n_s16(vmovl_s8(v_c), 1);
                    int16x8_t vsum = vaddl_s8(v_l, v_r);
                    uint16x8_t sp  = vcgtq_s16(vabdq_s16(vc2, vsum), v_104);
                    vst1q_s16(r16 + k, vshlq_n_s16(vbslq_s16(sp, vsum, vc2), 6));
                }
                for (; k < n_raw; k++) {
                    int c2 = 2 * (int)bbs[k], sm = (int)bbs[k - 1] + (int)bbs[k + 1];
                    int df = c2 - sm; if (df < 0) df = -df;
                    r16[k] = (int16_t)(((df > 104) ? sm : c2) * 64);
                }
                for (k = n_raw; k < n_raw + 8; k++) r16[k] = r16[n_raw - 1];
                const float scale = 0.5f * (float)sign / 64.0f;
                const float32x4_t v_scale = vdupq_n_f32(scale);
                for (k = 0; k < w_len; k += 8) {     /* may run up to 7 samples past w_len: lb has room */
                    const int16_t *p = r16 + k + 4;
                    int16x8_t acc = vqrdmulhq_n_s16(vld1q_s16(p), 23407);
                    int16x8_t t1  = vqrdmulhq_n_s16(vaddq_s16(vld1q_s16(p - 1), vld1q_s16(p + 1)),  7005);
                    int16x8_t t2  = vqrdmulhq_n_s16(vaddq_s16(vld1q_s16(p - 2), vld1q_s16(p + 2)), -2746);
                    int16x8_t t3  = vqrdmulhq_n_s16(vaddq_s16(vld1q_s16(p - 3), vld1q_s16(p + 3)),   335);
                    int16x8_t t4  = vqrdmulhq_n_s16(vaddq_s16(vld1q_s16(p - 4), vld1q_s16(p + 4)),    86);
                    acc = vaddq_s16(vaddq_s16(acc, t1), vaddq_s16(vaddq_s16(t2, t3), t4));
                    vst1q_f32(lb + k,     vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(acc))),  v_scale));
                    vst1q_f32(lb + k + 4, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(acc))), v_scale));
                }
            }
#else
            float *__restrict__ const raw_tmp = ws->raw_tmp;
            const int8_t *__restrict__ const bbs = bb + w_start - 4;
            const float fsign = (float)sign;
            const int n_raw = w_len + 8;
            int k = 0;
#if CVBS_HAS_NEON
            const int16x8_t v_104 = vdupq_n_s16(104);
            const float32x4_t v_hsign = vdupq_n_f32(0.5f * fsign);
            for (; k + 8 <= n_raw; k += 8) {
                int8x8_t v_l = vld1_s8(bbs + k - 1);
                int8x8_t v_c = vld1_s8(bbs + k);
                int8x8_t v_r = vld1_s8(bbs + k + 1);
                int16x8_t vc2  = vshlq_n_s16(vmovl_s8(v_c), 1);
                int16x8_t vsum = vaddl_s8(v_l, v_r);
                uint16x8_t sp  = vcgtq_s16(vabdq_s16(vc2, vsum), v_104);
                int16x8_t pick = vbslq_s16(sp, vsum, vc2);
                vst1q_f32(raw_tmp + k,     vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(pick))),  v_hsign));
                vst1q_f32(raw_tmp + k + 4, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(pick))), v_hsign));
            }
#endif
            for (; k < n_raw; k++) {
                float vc = (float)bbs[k] * fsign;
                float av = 0.5f * (float)((int)bbs[k - 1] + (int)bbs[k + 1]) * fsign;
                float df = vc - av;
                if (df < 0.0f) df = -df;
                raw_tmp[k] = (df > 52.0f) ? av : vc;
            }
            k = 0;
#if CVBS_HAS_NEON
            const float32x4_t vc0 = vdupq_n_f32( 0.71434f);
            const float32x4_t vc1 = vdupq_n_f32( 0.21379f);
            const float32x4_t vc2f = vdupq_n_f32(-0.08379f);
            const float32x4_t vc3 = vdupq_n_f32( 0.01022f);
            const float32x4_t vc4 = vdupq_n_f32( 0.00262f);
            /* Two partial sums per vector and two vectors per pass: four FMA chains run side by side
             * instead of one 5-deep chain (in-order A55: 4 cycles of latency per FMA) */
            for (; k + 8 <= w_len; k += 8) {
                const float *p = raw_tmp + k + 4;
                const float *q = p + 4;
                float32x4_t a0 = vmulq_f32(vc0, vld1q_f32(p));
                float32x4_t b0 = vmulq_f32(vc0, vld1q_f32(q));
                float32x4_t a1 = vmulq_f32(vc1, vaddq_f32(vld1q_f32(p - 1), vld1q_f32(p + 1)));
                float32x4_t b1 = vmulq_f32(vc1, vaddq_f32(vld1q_f32(q - 1), vld1q_f32(q + 1)));
                a0 = vfmaq_f32(a0, vc2f, vaddq_f32(vld1q_f32(p - 2), vld1q_f32(p + 2)));
                b0 = vfmaq_f32(b0, vc2f, vaddq_f32(vld1q_f32(q - 2), vld1q_f32(q + 2)));
                a1 = vfmaq_f32(a1, vc3,  vaddq_f32(vld1q_f32(p - 3), vld1q_f32(p + 3)));
                b1 = vfmaq_f32(b1, vc3,  vaddq_f32(vld1q_f32(q - 3), vld1q_f32(q + 3)));
                a0 = vfmaq_f32(a0, vc4,  vaddq_f32(vld1q_f32(p - 4), vld1q_f32(p + 4)));
                b0 = vfmaq_f32(b0, vc4,  vaddq_f32(vld1q_f32(q - 4), vld1q_f32(q + 4)));
                vst1q_f32(lb + k,     vaddq_f32(a0, a1));
                vst1q_f32(lb + k + 4, vaddq_f32(b0, b1));
            }
#endif
            for (; k < w_len; k++) {
                int j = k + 4;
                lb[k] =  0.71434f * raw_tmp[j]
                      +  0.21379f * (raw_tmp[j - 1] + raw_tmp[j + 1])
                      -  0.08379f * (raw_tmp[j - 2] + raw_tmp[j + 2])
                      +  0.01022f * (raw_tmp[j - 3] + raw_tmp[j + 3])
                      +  0.00262f * (raw_tmp[j - 4] + raw_tmp[j + 4]);
            }
#endif
        } else if (is_fast_bw) {
            /* Sparrow2 M7 already applies 4-tap [1,1,1,1]/4 anti-aliasing notch before 2:1 decimation;
             * apply crisp NEON 3-tap [0.125, 0.750, 0.125] polish so OSD text stays razor-sharp! */
            float *__restrict__ const raw_tmp = ws->raw_tmp;
            const int8_t *__restrict__ const bbs = bb + w_start - 1;
            const float fsign = (float)sign;
            const int n_raw = w_len + 2;
            int k = 0;
#if CVBS_HAS_NEON
            const int16x8_t v_104 = vdupq_n_s16(104);
            const float32x4_t v_hsign = vdupq_n_f32(0.5f * fsign);
            for (; k + 8 <= n_raw; k += 8) {
                int8x8_t v_l = vld1_s8(bbs + k - 1);
                int8x8_t v_c = vld1_s8(bbs + k);
                int8x8_t v_r = vld1_s8(bbs + k + 1);
                int16x8_t vc2  = vshlq_n_s16(vmovl_s8(v_c), 1);
                int16x8_t vsum = vaddl_s8(v_l, v_r);
                uint16x8_t sp  = vcgtq_s16(vabdq_s16(vc2, vsum), v_104);
                int16x8_t pick = vbslq_s16(sp, vsum, vc2);
                vst1q_f32(raw_tmp + k,     vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(pick))),  v_hsign));
                vst1q_f32(raw_tmp + k + 4, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(pick))), v_hsign));
            }
#endif
            for (; k < n_raw; k++) {
                float vc = (float)bbs[k] * fsign;
                float av = 0.5f * (float)((int)bbs[k - 1] + (int)bbs[k + 1]) * fsign;
                float df = vc - av;
                if (df < 0.0f) df = -df;
                raw_tmp[k] = (df > 52.0f) ? av : vc;
            }
            k = 0;
#if CVBS_HAS_NEON
            const float32x4_t v75 = vdupq_n_f32(0.750f);
            const float32x4_t v125 = vdupq_n_f32(0.125f);
            for (; k + 4 <= w_len; k += 4) {
                const float *p = raw_tmp + k + 1;
                float32x4_t acc = vmulq_f32(v75, vld1q_f32(p));
                acc = vfmaq_f32(acc, v125, vaddq_f32(vld1q_f32(p - 1), vld1q_f32(p + 1)));
                vst1q_f32(lb + k, acc);
            }
#endif
            for (; k < w_len; k++) {
                int j = k + 1;
                lb[k] = 0.750f * raw_tmp[j] + 0.125f * (raw_tmp[j - 1] + raw_tmp[j + 1]);
            }
        } else {
            const float lpf_a = d->lpf_alpha;
            float ly = tbc_sample_despiked(bb, w_start, sign);
            for (int k = 0; k < w_len; k++) {
                float v = tbc_sample_despiked(bb, w_start + k, sign);
                ly += lpf_a * (v - ly);
                lb[k] = ly;
            }
        }
        const float lb_max_f = (float)(w_len - 2);
        const float f_act0_rel = f_act0 - (float)w_start;

        if (c->seg_color_ok) {
            double th_m = wrap_2pi_d((double)m * (double)c->dphi_line);
            float cm = (float)fs_cos_d(th_m);
            float sm = (float)fs_sin_d(th_m);
            float ur = c->uf_unit_r * cm - c->uf_unit_i * sm;
            float ui = c->uf_unit_r * sm + c->uf_unit_i * cm;

            const int pal_vs = is_pal ? (((m & 1) == 0) ? c->pal_even_vsign : -c->pal_even_vsign) : 1;
            if (c->b_ok[m]) {
                float lr = c->b_re[m], li = c->b_im[m];
                if (is_pal) {
                    const float inv_s2 = 0.70710678f;
                    float tr, ti;
                    if (pal_vs > 0) { tr = inv_s2 * (lr + li); ti = inv_s2 * (li - lr); }
                    else            { tr = inv_s2 * (lr - li); ti = inv_s2 * (li + lr); }
                    lr = tr; li = ti;
                }
                float la = fast_sqrtf(lr * lr + li * li);
                if (la > 1e-5f) {
                    lr /= la; li /= la;
                    float dot = ur * lr + ui * li;
                    if (dot > 0.75f) {
                        float br = 0.75f * ur + 0.25f * lr;
                        float bi = 0.75f * ui + 0.25f * li;
                        float ba_n = fast_sqrtf(br * br + bi * bi);
                        if (ba_n > 1e-5f) { ur = br / ba_n; ui = bi / ba_n; }
                    }
                }
            }

            const float ref_c = -ur;
            const float ref_s = -ui;
            /* PAL: v_sign = -pal_vs (pal_vs > 0 <=> burst at 225 deg <=> V inverted by the encoder).
             * NTSC never switches V, i.e. every line is a "non-inverted" line -> +1 (same as the
             * full-field path). -1 here mirrored all NTSC hues about the U axis (yellow -> green,
             * red -> magenta/pink, blue -> violet, skin/wood -> green, white -> pink tint). */
            const float v_sign_f = is_pal ? (-(float)pal_vs) : 1.0f;

            double ph_init = wrap_2pi_d(c->w_sc_d * (double)f_act0 +
                                        (c->w_sc_eff_d - c->w_sc_d) * (double)(c->act_start_off - c->cb_mid_off));
            float c0 = (float)fs_cos_d(ph_init);
            float s0 = (float)fs_sin_d(ph_init);
            float lo_re =  (c0 * ref_c - s0 * ref_s) * c->c_scale;
            float lo_im = -(s0 * ref_c + c0 * ref_s) * c->c_scale;

            float y_arr[CVBS_OUT_W] __attribute__((aligned(16)));
            float u_pad[CVBS_OUT_W + 12] __attribute__((aligned(16)));
            float v_pad[CVBS_OUT_W + 12] __attribute__((aligned(16)));
            float *const u_raw = u_pad + 3;
            float *const v_raw = v_pad + 3;

            const int cslot = is_pal ? (y & 1) : 0;
            int can_comb2d = 0;
            if (is_quality && comb_y[cslot] == y - comb_d) {
                float dte = (edge_t - comb_te[cslot]) - (float)comb_d * (float)c->L_exact;
                if (dte < 0.0f) dte = -dte;
                if (dte < 0.55f) can_comb2d = 1;
            }
            float raw_pad[CVBS_OUT_W + 8];
            float *__restrict__ const raw_px = raw_pad + 4;
            const float half_px = c->sc_half_f / c->px_step;
            const int   hp_i = (int)half_px;
            const float hp_f = half_px - (float)hp_i;
            const float hp_1 = 1.0f - hp_f;
            const float fpos0 = f_act0_rel - 2.0f * c->px_step;
            const float fpos1 = fpos0 + (float)(CVBS_OUT_W + 4) * c->px_step;
            if (fpos0 >= 0.0f && fpos1 < lb_max_f) {
                uint32_t pos_q16 = (uint32_t)(fpos0 * 65536.0f);
                const uint32_t step_q16 = (uint32_t)(c->px_step * 65536.0f + 0.5f);
                const float inv_65536 = 1.0f / 65536.0f;
                int x = -2;
#if CVBS_HAS_NEON && defined(__aarch64__)
                {
                    /* 4 px per pass: scalar index math, 2-float loads, vector lerp */
                    const uint32_t st4 = step_q16 * 4u;
                    uint32_t pv4[4] = { pos_q16, pos_q16 + step_q16, pos_q16 + 2u * step_q16, pos_q16 + 3u * step_q16 };
                    uint32x4_t vpos = vld1q_u32(pv4);
                    const uint32x4_t vst = vdupq_n_u32(st4);
                    const uint32x4_t vmk = vdupq_n_u32(0xffffu);
                    uint32_t p0 = pos_q16, p1 = pos_q16 + step_q16, p2 = p1 + step_q16, p3 = p2 + step_q16;
                    for (; x + 4 <= CVBS_OUT_W + 2; x += 4) {
                        float32x4_t l01 = vcombine_f32(vld1_f32(lb + (p0 >> 16)), vld1_f32(lb + (p1 >> 16)));
                        float32x4_t l23 = vcombine_f32(vld1_f32(lb + (p2 >> 16)), vld1_f32(lb + (p3 >> 16)));
                        float32x4_t va = vuzp1q_f32(l01, l23);
                        float32x4_t vb = vuzp2q_f32(l01, l23);
                        float32x4_t fr = vcvtq_n_f32_u32(vandq_u32(vpos, vmk), 16);
                        vst1q_f32(raw_px + x, vfmaq_f32(va, fr, vsubq_f32(vb, va)));
                        vpos = vaddq_u32(vpos, vst);
                        p0 += st4; p1 += st4; p2 += st4; p3 += st4;
                    }
                    pos_q16 = p0;
                }
#endif
                for (; x < CVBS_OUT_W + 2; x++, pos_q16 += step_q16) {
                    uint32_t i0 = pos_q16 >> 16;
                    float fr = (float)(pos_q16 & 0xffffu) * inv_65536;
                    raw_px[x] = lb[i0] + fr * (lb[i0 + 1u] - lb[i0]);
                }
            } else {
                float fpos = fpos0;
                for (int x = -2; x < CVBS_OUT_W + 2; x++, fpos += c->px_step) {
                    float fp0 = fpos;
                    if (fp0 < 0.0f) fp0 = 0.0f; else if (fp0 > lb_max_f) fp0 = lb_max_f;
                    int i0 = (int)fp0;
                    raw_px[x] = lb[i0] + (fp0 - (float)i0) * (lb[i0 + 1] - lb[i0]);
                }
            }

            const float inv_vs = c->inv_video_span;
            const float lo_re0 = lo_re;
            const float lo_im0 = lo_im;
            const float lo_re0_v = lo_re0 * v_sign_f;
            const float lo_im0_v = lo_im0 * v_sign_f;
            const float *__restrict__ const lc = s_lo_cos;
            const float *__restrict__ const ls = s_lo_sin;
            /* Explicit 4-wide AArch64 NEON 1D/2D adaptive comb + quadrature chroma demodulator */
            if (is_quality) {
                float *__restrict__ const cr_buf = ws->comb_raw[cslot];
                float *__restrict__ const cy_buf = ws->comb_y1d[cslot];
                if (can_comb2d) {
                    const float inv_16 = 0.85f / 0.16f;
#if CVBS_HAS_NEON
                    const float32x4_t v_hp1    = vdupq_n_f32(hp_1);
                    const float32x4_t v_hpf    = vdupq_n_f32(hp_f);
                    const float32x4_t v_half   = vdupq_n_f32(0.5f);
                    const float32x4_t v_ba     = vdupq_n_f32(ba);
                    const float32x4_t v_inv_vs = vdupq_n_f32(inv_vs);
                    const float32x4_t v_022    = vdupq_n_f32(0.22f);
                    const float32x4_t v_inv16  = vdupq_n_f32(inv_16);
                    const float32x4_t v_zero   = vdupq_n_f32(0.0f);
                    const float32x4_t v_085    = vdupq_n_f32(0.85f);
                    const float32x4_t v_re     = vdupq_n_f32(lo_re0);
                    const float32x4_t v_im     = vdupq_n_f32(lo_im0);
                    const float32x4_t v_rev    = vdupq_n_f32(lo_re0_v);
                    const float32x4_t v_imv    = vdupq_n_f32(lo_im0_v);
                    for (int x = 0; x < CVBS_OUT_W; x += 4) {
                        float32x4_t raw    = vld1q_f32(raw_px + x);
                        float32x4_t rp     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x - hp_i)), v_hpf, vld1q_f32(raw_px + x - hp_i - 1));
                        float32x4_t rn     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x + hp_i)), v_hpf, vld1q_f32(raw_px + x + hp_i + 1));
                        float32x4_t avg_pn = vmulq_f32(v_half, vaddq_f32(rp, rn));
                        float32x4_t y_1d   = vsubq_f32(vmulq_f32(v_half, vaddq_f32(raw, avg_pn)), v_ba);
                        float32x4_t c_diff = vsubq_f32(raw, avg_pn);
                        float32x4_t raw_nb = vsubq_f32(raw, v_ba);
                        float32x4_t prev_r = vld1q_f32(cr_buf + x);
                        float32x4_t prev_y = vld1q_f32(cy_buf + x);
                        vst1q_f32(cr_buf + x, raw_nb);
                        vst1q_f32(cy_buf + x, y_1d);

                        float32x4_t dv  = vmulq_f32(vabdq_f32(y_1d, prev_y), v_inv_vs);
                        float32x4_t w2d = vminq_f32(vmaxq_f32(vmulq_f32(vsubq_f32(v_022, dv), v_inv16), v_zero), v_085);
                        float32x4_t y_2d = vmulq_f32(v_half, vaddq_f32(raw_nb, prev_r));
                        float32x4_t c_2d = vsubq_f32(raw_nb, prev_r);
                        y_1d   = vfmaq_f32(y_1d,   w2d, vsubq_f32(y_2d, y_1d));
                        c_diff = vfmaq_f32(c_diff, w2d, vsubq_f32(c_2d, c_diff));

                        float32x4_t cx = vld1q_f32(lc + x);
                        float32x4_t sx = vld1q_f32(ls + x);
                        vst1q_f32(y_arr + x, vmulq_f32(y_1d, v_inv_vs));
                        vst1q_f32(u_raw + x, vmulq_f32(c_diff, vfmaq_f32(vmulq_f32(v_re, cx),  v_im, sx)));
                        vst1q_f32(v_raw + x, vmulq_f32(c_diff, vfmsq_f32(vmulq_f32(v_imv, cx), v_rev, sx)));
                    }
#else
                    for (int x = 0; x < CVBS_OUT_W; x++) {
                        float raw    = raw_px[x];
                        float rp     = hp_1 * raw_px[x - hp_i] + hp_f * raw_px[x - hp_i - 1];
                        float rn     = hp_1 * raw_px[x + hp_i] + hp_f * raw_px[x + hp_i + 1];
                        float avg_pn = 0.5f * (rp + rn);
                        float y_1d   = 0.5f * (raw + avg_pn) - ba;
                        float c_diff = raw - avg_pn;
                        float raw_nb = raw - ba;
                        float prev_r = cr_buf[x];
                        float prev_y = cy_buf[x];
                        cr_buf[x]    = raw_nb;
                        cy_buf[x]    = y_1d;

                        float dv = (y_1d - prev_y) * inv_vs;
                        if (dv < 0.0f) dv = -dv;
                        float w2d = (dv <= 0.06f) ? 0.85f : ((dv < 0.22f) ? ((0.22f - dv) * inv_16) : 0.0f);
                        float y_2d = 0.5f * (raw_nb + prev_r);
                        float c_2d = raw_nb - prev_r;
                        y_1d   += w2d * (y_2d - y_1d);
                        c_diff += w2d * (c_2d - c_diff);

                        float cx = lc[x], sx = ls[x];
                        y_arr[x] = y_1d * inv_vs;
                        u_raw[x] = c_diff * (lo_re0   * cx + lo_im0   * sx);
                        v_raw[x] = c_diff * (lo_im0_v * cx - lo_re0_v * sx);
                    }
#endif
                } else {
#if CVBS_HAS_NEON
                    const float32x4_t v_hp1    = vdupq_n_f32(hp_1);
                    const float32x4_t v_hpf    = vdupq_n_f32(hp_f);
                    const float32x4_t v_half   = vdupq_n_f32(0.5f);
                    const float32x4_t v_ba     = vdupq_n_f32(ba);
                    const float32x4_t v_inv_vs = vdupq_n_f32(inv_vs);
                    const float32x4_t v_re     = vdupq_n_f32(lo_re0);
                    const float32x4_t v_im     = vdupq_n_f32(lo_im0);
                    const float32x4_t v_rev    = vdupq_n_f32(lo_re0_v);
                    const float32x4_t v_imv    = vdupq_n_f32(lo_im0_v);
                    for (int x = 0; x < CVBS_OUT_W; x += 4) {
                        float32x4_t raw    = vld1q_f32(raw_px + x);
                        float32x4_t rp     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x - hp_i)), v_hpf, vld1q_f32(raw_px + x - hp_i - 1));
                        float32x4_t rn     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x + hp_i)), v_hpf, vld1q_f32(raw_px + x + hp_i + 1));
                        float32x4_t avg_pn = vmulq_f32(v_half, vaddq_f32(rp, rn));
                        float32x4_t y_1d   = vsubq_f32(vmulq_f32(v_half, vaddq_f32(raw, avg_pn)), v_ba);
                        float32x4_t c_diff = vsubq_f32(raw, avg_pn);
                        vst1q_f32(cr_buf + x, vsubq_f32(raw, v_ba));
                        vst1q_f32(cy_buf + x, y_1d);
                        float32x4_t cx = vld1q_f32(lc + x);
                        float32x4_t sx = vld1q_f32(ls + x);
                        vst1q_f32(y_arr + x, vmulq_f32(y_1d, v_inv_vs));
                        vst1q_f32(u_raw + x, vmulq_f32(c_diff, vfmaq_f32(vmulq_f32(v_re, cx),  v_im, sx)));
                        vst1q_f32(v_raw + x, vmulq_f32(c_diff, vfmsq_f32(vmulq_f32(v_imv, cx), v_rev, sx)));
                    }
#else
                    for (int x = 0; x < CVBS_OUT_W; x++) {
                        float raw    = raw_px[x];
                        float rp     = hp_1 * raw_px[x - hp_i] + hp_f * raw_px[x - hp_i - 1];
                        float rn     = hp_1 * raw_px[x + hp_i] + hp_f * raw_px[x + hp_i + 1];
                        float avg_pn = 0.5f * (rp + rn);
                        float y_1d   = 0.5f * (raw + avg_pn) - ba;
                        float c_diff = raw - avg_pn;
                        cr_buf[x]    = raw - ba;
                        cy_buf[x]    = y_1d;
                        float cx = lc[x], sx = ls[x];
                        y_arr[x]     = y_1d * inv_vs;
                        u_raw[x]     = c_diff * (lo_re0   * cx + lo_im0   * sx);
                        v_raw[x]     = c_diff * (lo_im0_v * cx - lo_re0_v * sx);
                    }
#endif
                }
                comb_y[cslot]  = y;
                comb_te[cslot] = edge_t;
            } else {
#if CVBS_HAS_NEON
                const float32x4_t v_hp1    = vdupq_n_f32(hp_1);
                const float32x4_t v_hpf    = vdupq_n_f32(hp_f);
                const float32x4_t v_half   = vdupq_n_f32(0.5f);
                const float32x4_t v_ba     = vdupq_n_f32(ba);
                const float32x4_t v_inv_vs = vdupq_n_f32(inv_vs);
                const float32x4_t v_re     = vdupq_n_f32(lo_re0);
                const float32x4_t v_im     = vdupq_n_f32(lo_im0);
                const float32x4_t v_rev    = vdupq_n_f32(lo_re0_v);
                const float32x4_t v_imv    = vdupq_n_f32(lo_im0_v);
                for (int x = 0; x < CVBS_OUT_W; x += 4) {
                    float32x4_t raw    = vld1q_f32(raw_px + x);
                    float32x4_t rp     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x - hp_i)), v_hpf, vld1q_f32(raw_px + x - hp_i - 1));
                    float32x4_t rn     = vfmaq_f32(vmulq_f32(v_hp1, vld1q_f32(raw_px + x + hp_i)), v_hpf, vld1q_f32(raw_px + x + hp_i + 1));
                    float32x4_t avg_pn = vmulq_f32(v_half, vaddq_f32(rp, rn));
                    float32x4_t y_1d   = vsubq_f32(vmulq_f32(v_half, vaddq_f32(raw, avg_pn)), v_ba);
                    float32x4_t c_diff = vsubq_f32(raw, avg_pn);
                    float32x4_t cx = vld1q_f32(lc + x);
                    float32x4_t sx = vld1q_f32(ls + x);
                    vst1q_f32(y_arr + x, vmulq_f32(y_1d, v_inv_vs));
                    vst1q_f32(u_raw + x, vmulq_f32(c_diff, vfmaq_f32(vmulq_f32(v_re, cx),  v_im, sx)));
                    vst1q_f32(v_raw + x, vmulq_f32(c_diff, vfmsq_f32(vmulq_f32(v_imv, cx), v_rev, sx)));
                }
#else
                for (int x = 0; x < CVBS_OUT_W; x++) {
                    float raw    = raw_px[x];
                    float rp     = hp_1 * raw_px[x - hp_i] + hp_f * raw_px[x - hp_i - 1];
                    float rn     = hp_1 * raw_px[x + hp_i] + hp_f * raw_px[x + hp_i + 1];
                    float avg_pn = 0.5f * (rp + rn);
                    float y_1d   = 0.5f * (raw + avg_pn) - ba;
                    float c_diff = raw - avg_pn;
                    float cx = lc[x], sx = ls[x];
                    y_arr[x]     = y_1d * inv_vs;
                    u_raw[x]     = c_diff * (lo_re0   * cx + lo_im0   * sx);
                    v_raw[x]     = c_diff * (lo_im0_v * cx - lo_re0_v * sx);
                }
#endif
            }

            u_pad[0] = u_pad[1] = u_pad[2] = u_raw[0];
            v_pad[0] = v_pad[1] = v_pad[2] = v_raw[0];
            for (int e = 0; e < 9; e++) {
                u_raw[CVBS_OUT_W + e] = u_raw[CVBS_OUT_W - 1];
                v_raw[CVBS_OUT_W + e] = v_raw[CVBS_OUT_W - 1];
            }
            const float inv7 = 1.0f / 7.0f;
            const int use_pal_comb = (is_pal && pal_pv) ? 1 : 0;
            float *__restrict__ const pu = ws->pal_prev_u;
            float *__restrict__ const pv = ws->pal_prev_v;

            if (is_quality) {
                /* 8-wide NEON sliding 7-tap boxcar + PAL delay comb -> direct planar uint8 Y/U/V! */
                if (is_warmup) {
                    if (is_pal) {
#if CVBS_HAS_NEON
                        const float32x4_t v_inv7 = vdupq_n_f32(inv7);
                        float32x4_t u0 = vld1q_f32(u_pad),     u1 = vld1q_f32(u_pad + 4);
                        float32x4_t v0 = vld1q_f32(v_pad),     v1 = vld1q_f32(v_pad + 4);
                        for (int x = 0; x < CVBS_OUT_W; x += 8) {
                            float32x4_t u2 = vld1q_f32(u_pad + x + 8),  u3 = vld1q_f32(u_pad + x + 12);
                            float32x4_t v2 = vld1q_f32(v_pad + x + 8),  v3 = vld1q_f32(v_pad + x + 12);
                            vst1q_f32(pu + x,     neon_box7_f32(u0, u1, u2, v_inv7));
                            vst1q_f32(pu + x + 4, neon_box7_f32(u1, u2, u3, v_inv7));
                            vst1q_f32(pv + x,     neon_box7_f32(v0, v1, v2, v_inv7));
                            vst1q_f32(pv + x + 4, neon_box7_f32(v1, v2, v3, v_inv7));
                            u0 = u2; u1 = u3; v0 = v2; v1 = v3;
                        }
#else
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            pu[x] = (u_pad[x] + u_pad[x + 1] + u_pad[x + 2] + u_pad[x + 3] + u_pad[x + 4] + u_pad[x + 5] + u_pad[x + 6]) * inv7;
                            pv[x] = (v_pad[x] + v_pad[x + 1] + v_pad[x + 2] + v_pad[x + 3] + v_pad[x + 4] + v_pad[x + 5] + v_pad[x + 6]) * inv7;
                        }
#endif
                    }
                } else {
                    uint8_t *__restrict__ const py  = &s_pp_y[y][PP_PAD];
                    uint8_t *__restrict__ const pu8 = &s_pp_u[y][PP_PAD];
                    uint8_t *__restrict__ const pv8 = &s_pp_v[y][PP_PAD];
#if CVBS_HAS_NEON
                    const float32x4_t v_inv7 = vdupq_n_f32(inv7);
                    const float32x4_t v_half = vdupq_n_f32(0.5f);
                    const float32x4_t v_255  = vdupq_n_f32(255.0f);
                    const float32x4_t v_128  = vdupq_n_f32(128.0f);
                    const float32x4_t v_ku   = vdupq_n_f32(290.70f);
                    const float32x4_t v_kv   = vdupq_n_f32(206.00f);
                    float32x4_t u0 = vld1q_f32(u_pad), u1 = vld1q_f32(u_pad + 4);
                    float32x4_t v0 = vld1q_f32(v_pad), v1 = vld1q_f32(v_pad + 4);
                    if (use_pal_comb) {
                        for (int x = 0; x < CVBS_OUT_W; x += 8) {
                            float32x4_t u2 = vld1q_f32(u_pad + x + 8),  u3 = vld1q_f32(u_pad + x + 12);
                            float32x4_t v2 = vld1q_f32(v_pad + x + 8),  v3 = vld1q_f32(v_pad + x + 12);
                            float32x4_t uf0 = neon_box7_f32(u0, u1, u2, v_inv7);
                            float32x4_t uf1 = neon_box7_f32(u1, u2, u3, v_inv7);
                            float32x4_t vf0 = neon_box7_f32(v0, v1, v2, v_inv7);
                            float32x4_t vf1 = neon_box7_f32(v1, v2, v3, v_inv7);
                            float32x4_t uo0 = vmulq_f32(v_half, vaddq_f32(uf0, vld1q_f32(pu + x)));
                            float32x4_t uo1 = vmulq_f32(v_half, vaddq_f32(uf1, vld1q_f32(pu + x + 4)));
                            float32x4_t vo0 = vmulq_f32(v_half, vaddq_f32(vf0, vld1q_f32(pv + x)));
                            float32x4_t vo1 = vmulq_f32(v_half, vaddq_f32(vf1, vld1q_f32(pv + x + 4)));
                            vst1q_f32(pu + x, uf0); vst1q_f32(pu + x + 4, uf1);
                            vst1q_f32(pv + x, vf0); vst1q_f32(pv + x + 4, vf1);
                            vst1_u8(py  + x, neon_f32x8_to_u8(vmulq_f32(vld1q_f32(y_arr + x), v_255),
                                                              vmulq_f32(vld1q_f32(y_arr + x + 4), v_255)));
                            vst1_u8(pu8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, uo0, v_ku), vfmaq_f32(v_128, uo1, v_ku)));
                            vst1_u8(pv8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, vo0, v_kv), vfmaq_f32(v_128, vo1, v_kv)));
                            u0 = u2; u1 = u3; v0 = v2; v1 = v3;
                        }
                    } else {
                        for (int x = 0; x < CVBS_OUT_W; x += 8) {
                            float32x4_t u2 = vld1q_f32(u_pad + x + 8),  u3 = vld1q_f32(u_pad + x + 12);
                            float32x4_t v2 = vld1q_f32(v_pad + x + 8),  v3 = vld1q_f32(v_pad + x + 12);
                            float32x4_t uf0 = neon_box7_f32(u0, u1, u2, v_inv7);
                            float32x4_t uf1 = neon_box7_f32(u1, u2, u3, v_inv7);
                            float32x4_t vf0 = neon_box7_f32(v0, v1, v2, v_inv7);
                            float32x4_t vf1 = neon_box7_f32(v1, v2, v3, v_inv7);
                            if (is_pal) {
                                vst1q_f32(pu + x, uf0); vst1q_f32(pu + x + 4, uf1);
                                vst1q_f32(pv + x, vf0); vst1q_f32(pv + x + 4, vf1);
                            }
                            vst1_u8(py  + x, neon_f32x8_to_u8(vmulq_f32(vld1q_f32(y_arr + x), v_255),
                                                              vmulq_f32(vld1q_f32(y_arr + x + 4), v_255)));
                            vst1_u8(pu8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, uf0, v_ku), vfmaq_f32(v_128, uf1, v_ku)));
                            vst1_u8(pv8 + x, neon_f32x8_to_u8(vfmaq_f32(v_128, vf0, v_kv), vfmaq_f32(v_128, vf1, v_kv)));
                            u0 = u2; u1 = u3; v0 = v2; v1 = v3;
                        }
                    }
#else
                    if (use_pal_comb) {
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            float uf = (u_pad[x] + u_pad[x + 1] + u_pad[x + 2] + u_pad[x + 3] + u_pad[x + 4] + u_pad[x + 5] + u_pad[x + 6]) * inv7;
                            float vf = (v_pad[x] + v_pad[x + 1] + v_pad[x + 2] + v_pad[x + 3] + v_pad[x + 4] + v_pad[x + 5] + v_pad[x + 6]) * inv7;
                            float uo = 0.5f * (uf + pu[x]);
                            float vo = 0.5f * (vf + pv[x]);
                            pu[x] = uf; pv[x] = vf;
                            float fy = y_arr[x] * 255.0f;
                            float fu = 128.0f + uo * 290.70f;
                            float fv = 128.0f + vo * 206.00f;
                            if (fy < 0.0f) fy = 0.0f; else if (fy > 255.0f) fy = 255.0f;
                            if (fu < 0.0f) fu = 0.0f; else if (fu > 255.0f) fu = 255.0f;
                            if (fv < 0.0f) fv = 0.0f; else if (fv > 255.0f) fv = 255.0f;
                            py[x] = (uint8_t)(int)(fy + 0.5f);
                            pu8[x] = (uint8_t)(int)(fu + 0.5f);
                            pv8[x] = (uint8_t)(int)(fv + 0.5f);
                        }
                    } else {
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            float uf = (u_pad[x] + u_pad[x + 1] + u_pad[x + 2] + u_pad[x + 3] + u_pad[x + 4] + u_pad[x + 5] + u_pad[x + 6]) * inv7;
                            float vf = (v_pad[x] + v_pad[x + 1] + v_pad[x + 2] + v_pad[x + 3] + v_pad[x + 4] + v_pad[x + 5] + v_pad[x + 6]) * inv7;
                            if (is_pal) { pu[x] = uf; pv[x] = vf; }
                            float fy = y_arr[x] * 255.0f;
                            float fu = 128.0f + uf * 290.70f;
                            float fv = 128.0f + vf * 206.00f;
                            if (fy < 0.0f) fy = 0.0f; else if (fy > 255.0f) fy = 255.0f;
                            if (fu < 0.0f) fu = 0.0f; else if (fu > 255.0f) fu = 255.0f;
                            if (fv < 0.0f) fv = 0.0f; else if (fv > 255.0f) fv = 255.0f;
                            py[x] = (uint8_t)(int)(fy + 0.5f);
                            pu8[x] = (uint8_t)(int)(fu + 0.5f);
                            pv8[x] = (uint8_t)(int)(fv + 0.5f);
                        }
                    }
#endif
                }
            } else {
#if CVBS_HAS_NEON
                const float32x4_t v_inv7  = vdupq_n_f32(inv7);
                const float32x4_t v_half  = vdupq_n_f32(0.5f);
                const float32x4_t v_255   = vdupq_n_f32(255.0f);
                const float32x4_t v_krv   = vdupq_n_f32(290.70f);
                const float32x4_t v_kgu   = vdupq_n_f32(100.725f);
                const float32x4_t v_kgv   = vdupq_n_f32(148.155f);
                const float32x4_t v_kbu   = vdupq_n_f32(518.16f);
                const uint8x8_t   v_a8    = vdup_n_u8(255);
                float32x4_t u0 = vld1q_f32(u_pad), u1 = vld1q_f32(u_pad + 4);
                float32x4_t v0 = vld1q_f32(v_pad), v1 = vld1q_f32(v_pad + 4);
                for (int x = 0; x < CVBS_OUT_W; x += 8) {
                    float32x4_t u2 = vld1q_f32(u_pad + x + 8),  u3 = vld1q_f32(u_pad + x + 12);
                    float32x4_t v2 = vld1q_f32(v_pad + x + 8),  v3 = vld1q_f32(v_pad + x + 12);
                    float32x4_t uf0 = neon_box7_f32(u0, u1, u2, v_inv7);
                    float32x4_t uf1 = neon_box7_f32(u1, u2, u3, v_inv7);
                    float32x4_t vf0 = neon_box7_f32(v0, v1, v2, v_inv7);
                    float32x4_t vf1 = neon_box7_f32(v1, v2, v3, v_inv7);
                    float32x4_t uo0 = uf0, uo1 = uf1, vo0 = vf0, vo1 = vf1;
                    if (is_pal) {
                        if (use_pal_comb) {
                            uo0 = vmulq_f32(v_half, vaddq_f32(uf0, vld1q_f32(pu + x)));
                            uo1 = vmulq_f32(v_half, vaddq_f32(uf1, vld1q_f32(pu + x + 4)));
                            vo0 = vmulq_f32(v_half, vaddq_f32(vf0, vld1q_f32(pv + x)));
                            vo1 = vmulq_f32(v_half, vaddq_f32(vf1, vld1q_f32(pv + x + 4)));
                        }
                        vst1q_f32(pu + x, uf0); vst1q_f32(pu + x + 4, uf1);
                        vst1q_f32(pv + x, vf0); vst1q_f32(pv + x + 4, vf1);
                    }
                    if (!is_warmup) {
                        float32x4_t y0 = vmulq_f32(vld1q_f32(y_arr + x),     v_255);
                        float32x4_t y1 = vmulq_f32(vld1q_f32(y_arr + x + 4), v_255);
                        uint8x8x4_t bgra;
                        bgra.val[0] = neon_f32x8_to_u8(vfmaq_f32(y0, uo0, v_kbu), vfmaq_f32(y1, uo1, v_kbu));
                        bgra.val[1] = neon_f32x8_to_u8(vfmsq_f32(vfmsq_f32(y0, uo0, v_kgu), vo0, v_kgv),
                                                       vfmsq_f32(vfmsq_f32(y1, uo1, v_kgu), vo1, v_kgv));
                        bgra.val[2] = neon_f32x8_to_u8(vfmaq_f32(y0, vo0, v_krv), vfmaq_f32(y1, vo1, v_krv));
                        bgra.val[3] = v_a8;
                        vst4_u8((uint8_t *)&row[x], bgra);
                    }
                    u0 = u2; u1 = u3; v0 = v2; v1 = v3;
                }
#else
                for (int x = 0; x < CVBS_OUT_W; x++) {
                    float uf = (u_pad[x] + u_pad[x + 1] + u_pad[x + 2] + u_pad[x + 3] + u_pad[x + 4] + u_pad[x + 5] + u_pad[x + 6]) * inv7;
                    float vf = (v_pad[x] + v_pad[x + 1] + v_pad[x + 2] + v_pad[x + 3] + v_pad[x + 4] + v_pad[x + 5] + v_pad[x + 6]) * inv7;
                    if (is_pal) {
                        float u_out = use_pal_comb ? (0.5f * (uf + pu[x])) : uf;
                        float v_out = use_pal_comb ? (0.5f * (vf + pv[x])) : vf;
                        pu[x] = uf;
                        pv[x] = vf;
                        uf = u_out;
                        vf = v_out;
                    }
                    if (!is_warmup) {
                        float yv = y_arr[x] * 255.0f;
                        float r = yv + 290.70f * vf;
                        float g = yv - 100.725f * uf - 148.155f * vf;
                        float b = yv + 518.16f * uf;
                        row[x] = 0xff000000u |
                                 ((uint32_t)clamp_u8(r) << 16) |
                                 ((uint32_t)clamp_u8(g) << 8)  |
                                 (uint32_t)clamp_u8(b);
                    }
                }
#endif
            }
            if (is_pal) pal_pv = 1;
            if (!is_warmup) clr_cnt++;
        } else if (!is_warmup) {
            pal_pv = 0;
            const int direct_luma = (c->fs < 10000000.0f) ? 1 : 0;
            if (is_fast_bw && direct_luma && f_act0_rel >= 0.0f &&
                f_act0_rel + (float)CVBS_OUT_W * c->px_step < lb_max_f) {
                /* Ultra-fast Q16 fixed-point + NEON grayscale pack for 7.68 MSPS FAST B/W */
                uint32_t pos_q16 = (uint32_t)(f_act0_rel * 65536.0f);
                const uint32_t step_q16 = (uint32_t)(c->px_step * 65536.0f + 0.5f);
                const float inv_65536 = 1.0f / 65536.0f;
                const float bw_scale = c->y_scale * (255.0f / 247.0f);
                const float bw_off   = (-ba * c->y_scale - 4.0f) * (255.0f / 247.0f);
#if CVBS_HAS_NEON
                const uint8x8_t v_a8 = vdup_n_u8(255);
                const float32x4_t v_sc = vdupq_n_f32(bw_scale);
                const float32x4_t v_of = vdupq_n_f32(bw_off);
                float tmp8[8] __attribute__((aligned(16)));
                for (int x = 0; x < CVBS_OUT_W; x += 8) {
                    for (int k = 0; k < 8; k++, pos_q16 += step_q16) {
                        uint32_t i0 = pos_q16 >> 16;
                        float fr = (float)(pos_q16 & 0xffffu) * inv_65536;
                        tmp8[k] = lb[i0] + fr * (lb[i0 + 1u] - lb[i0]);
                    }
                    uint8x8_t g8 = neon_f32x8_to_u8(vfmaq_f32(v_of, vld1q_f32(tmp8),     v_sc),
                                                    vfmaq_f32(v_of, vld1q_f32(tmp8 + 4), v_sc));
                    uint8x8x4_t bgra;
                    bgra.val[0] = g8; bgra.val[1] = g8; bgra.val[2] = g8; bgra.val[3] = v_a8;
                    vst4_u8((uint8_t *)&row[x], bgra);
                }
#else
                for (int x = 0; x < CVBS_OUT_W; x++, pos_q16 += step_q16) {
                    uint32_t i0 = pos_q16 >> 16;
                    float fr = (float)(pos_q16 & 0xffffu) * inv_65536;
                    float raw = lb[i0] + fr * (lb[i0 + 1u] - lb[i0]);
                    uint8_t g8 = clamp_u8(raw * bw_scale + bw_off);
                    row[x] = 0xff000000u | ((uint32_t)g8 << 16) | ((uint32_t)g8 << 8) | (uint32_t)g8;
                }
#endif
            } else {
                float fpos = f_act0_rel;
                uint8_t *__restrict__ const py  = is_quality ? &s_pp_y[y][PP_PAD] : (uint8_t *)0;
                uint8_t *__restrict__ const pu8 = is_quality ? &s_pp_u[y][PP_PAD] : (uint8_t *)0;
                uint8_t *__restrict__ const pv8 = is_quality ? &s_pp_v[y][PP_PAD] : (uint8_t *)0;
                for (int x = 0; x < CVBS_OUT_W; x++, fpos += c->px_step) {
                    float fp0 = fpos;
                    if (fp0 < 2.0f) fp0 = 2.0f; else if (fp0 > lb_max_f - 2.0f) fp0 = lb_max_f - 2.0f;
                    int i0 = (int)fp0;
                    float raw = lb[i0] + (fp0 - (float)i0) * (lb[i0 + 1] - lb[i0]);
                    float luma;
                    if (direct_luma) {
                        luma = raw - ba;
                    } else {
                        float fp = fp0 - c->sc_half_f;
                        if (fp < 0.0f) fp = 0.0f; else if (fp > lb_max_f) fp = lb_max_f;
                        int ip = (int)fp;
                        float rp = lb[ip] + (fp - (float)ip) * (lb[ip + 1] - lb[ip]);

                        float fn = fp0 + c->sc_half_f;
                        if (fn < 0.0f) fn = 0.0f; else if (fn > lb_max_f) fn = lb_max_f;
                        int in_ = (int)fn;
                        float rn = lb[in_] + (fn - (float)in_) * (lb[in_ + 1] - lb[in_]);
                        luma = 0.5f * raw + 0.25f * (rp + rn) - ba;
                    }
                    float y_val = luma * c->y_scale;
                    if (is_fast_bw) y_val = (y_val - 4.0f) * (255.0f / 247.0f);
                    uint8_t g8 = clamp_u8(y_val);
                    if (is_quality) {
                        py[x] = g8; pu8[x] = 128u; pv8[x] = 128u;
                    } else {
                        row[x] = 0xff000000u | ((uint32_t)g8 << 16) | ((uint32_t)g8 << 8) | (uint32_t)g8;
                    }
                }
            }
        }
        if (!is_warmup) c->row_written[y] = 1u;
    }
    c->slice_clr[slice_id & 3] += clr_cnt;
}

/* 3-core parallel per-line edge snap + sync/blank measurement + raw color burst demodulator!
 * Eliminates the redundant second duty scan AND fuses edge snap + 320-line burst extraction into
 * ONE multi-core pass (~3.5x faster on E3T Quad Cortex-A55). */
typedef struct {
    const int8_t *bb;
    uint32_t      count;
    int           sign, do_burst;
    int           e_win, e_box, st0, st1, bp0, bp1, cb_off0, cb_off1;
    float         e_inv, e_maxd, sync_thr, span;
    float         c_stp, s_stp;
    double        t0, L_exact, w_sc_d;
    const float  *duty;
    float        *t_edge;
    float        *blank_avg;
    float        *line_sh;
    float        *line_nz;        /* mean |deviation| on the sync tip, the line's noise */
    uint8_t      *line_locked;
    float        *b_re_raw;
    float        *b_im_raw;
    uint8_t      *b_has;
} tbc_analyze_ctx_t;

/* 0: analyse a strip's lines on the calling thread. The work is ~0.15 ms; spread over the parfor
 * helpers it measured 0.07 ms on an idle CPU but 0.5-0.6 ms live (helper wake-up under load). */
int fmcvbs_par_analyze = 1;

static void tbc_analyze_slice(int m0, int m1, int slice_id, void *vctx)
{
    (void)slice_id;
    const tbc_analyze_ctx_t *c = (const tbc_analyze_ctx_t *)vctx;
    const int8_t *bb = c->bb;
    const int count_i = (int)c->count;
    const int sign = c->sign;
    const int e_win = c->e_win, e_box = c->e_box;
    const float e_inv = c->e_inv, e_maxd = c->e_maxd, sync_thr = c->sync_thr;
    const float sh_lo = c->span * 0.12f, sh_hi = c->span * 0.52f;
    const int st0 = c->st0, st1 = c->st1, bp0 = c->bp0, bp1 = c->bp1;
    const float inv_st = 1.0f / (float)(st1 - st0);
    const float inv_bp = 1.0f / (float)(bp1 - bp0);
    const int do_burst = c->do_burst;
    const int cb_off0 = c->cb_off0, cb_off1 = c->cb_off1;
    const float c_stp = c->c_stp, s_stp = c->s_stp;
    const double w_sc_d = c->w_sc_d;

    for (int m = m0; m < m1; m++) {
        double t_pred = c->t0 + (double)m * c->L_exact;
        int center = (int)(t_pred + 0.5);
        float dm = c->duty ? c->duty[m] : 0.0f;
        float best_edge = (float)t_pred;
        float best_dist = 1e9f;
        int found_edge = 0;

        if (dm < 0.28f && center >= (e_win + e_box + 2) && center + (e_win + e_box + 2) < count_i) {
            int p0 = center - e_win;
            int32_t acc8 = 0;
            for (int j = -e_box; j < e_box; j++) acc8 += (int)bb[p0 + j] * sign;
            float prev_b = (float)acc8 * e_inv;
            for (int k = -e_win + 1; k <= e_win; k++) {
                int p = center + k;
                acc8 += ((int)bb[p + e_box - 1] - (int)bb[p - e_box - 1]) * sign;
                float cur_b = (float)acc8 * e_inv;
                if (prev_b >= sync_thr && cur_b < sync_thr) {
                    float frac = (prev_b - sync_thr) / (prev_b - cur_b + 1e-6f);
                    float cand = (float)(p - 1) + frac - 0.5f;
                    float dist = cand - (float)t_pred;
                    if (dist < 0.0f) dist = -dist;
                    if (dist < best_dist && dist <= e_maxd) {
                        best_dist  = dist;
                        best_edge  = cand;
                        found_edge = 1;
                    }
                }
                prev_b = cur_b;
            }
        }

        int e0 = (int)(best_edge + 0.5f);
        if (e0 < 4) e0 = 4;
        if (e0 + bp1 + 4 >= count_i) e0 = count_i - bp1 - 5;

        int32_t ssum = 0, bsum = 0;
        for (int k = st0; k < st1; k++) ssum += (int)bb[e0 + k] * sign;
        for (int k = bp0; k < bp1; k++) bsum += (int)bb[e0 + k] * sign;
        float sa = (float)ssum * inv_st;
        float ba = (float)bsum * inv_bp;
        float sh = ba - sa;
        {
            /* the sync tip is flat by definition: what moves there is noise */
            float nz = 0.0f;
            for (int k = st0; k < st1; k++) { float v = (float)((int)bb[e0 + k] * sign) - sa; nz += v < 0.0f ? -v : v; }
            c->line_nz[m] = nz * inv_st;
        }

        int ok = (found_edge && sh > sh_lo && sh < sh_hi) ? 1 : 0;
        c->t_edge[m]      = ok ? best_edge : (float)t_pred;
        c->line_locked[m] = (uint8_t)ok;
        c->blank_avg[m]   = ba;
        c->line_sh[m]     = sh;
        c->b_re_raw[m]    = 0.0f;
        c->b_im_raw[m]    = 0.0f;
        c->b_has[m]       = 0u;

        if (do_burst && ok && dm < 0.25f) {
            int i0 = (int)(best_edge + (float)cb_off0 + 0.5f);
            int i1 = (int)(best_edge + (float)cb_off1 + 0.5f);
            if (i0 >= 2 && i1 < count_i - 2 && i1 - i0 >= 10) {
                double ph0 = wrap_2pi_d(w_sc_d * (double)i0);
                float co = (float)fs_cos_d(ph0);
                float so = (float)fs_sin_d(ph0);
                float ac = 0.0f, as_ = 0.0f;
                for (int i = i0; i < i1; i++) {
                    float v = (float)((int)bb[i] * sign) - ba;
                    ac  += v * co;
                    as_ += v * so;
                    float nc = co * c_stp - so * s_stp;
                    so = co * s_stp + so * c_stp;
                    co = nc;
                }
                float inv_n = 2.0f / (float)(i1 - i0);
                c->b_re_raw[m] =  ac  * inv_n;
                c->b_im_raw[m] = -as_ * inv_n;
                c->b_has[m]    = 1u;
            }
        }
    }
}

/* ---- Picture by signal quality ----
 * FM noise lands mostly in the fine detail, and a picture that is right on a clean signal shows it as
 * grain once the signal is weak; the fixed thresholds of the post-processing (an edge is anything above
 * 20 codes) then even switch its smoothing off exactly where the noise is. So the noise is measured: on
 * every locked line the mean deviation on the sync tip (flat by definition) against the video span,
 * the median of a band's lines in dB. The smoothed value falls fast (~3 fields) and rises slowly
 * (~1 s), so a fade is followed at once and a clean moment does not sharpen a noisy picture. From it
 * three levels for the post-processing, 0 on a clean signal (the picture as before, bit for bit):
 * luma smoothing, chroma blended with the rows above and below, chroma faded towards grey. */
#define PQ_LY_CLEAN  30.0f    /* dB: no luma smoothing above */
#define PQ_LY_FULL   14.0f    /* dB: the strongest at and below */
#define PQ_LC_CLEAN  30.0f
#define PQ_LC_FULL   20.0f
#define PQ_FC_CLEAN  12.0f    /* full colour above */
#define PQ_FC_FULL    6.0f    /* grey at and below */

static int pq_ramp(float snr, float clean, float full)
{
    if (snr >= clean) return 0;
    if (snr <= full) return 128;
    return (int)((clean - snr) * 128.0f / (clean - full) + 0.5f);
}

static void pq_levels(fm_cvbs_demod_t *d)
{
    if (d->pq_mode == CVBS_PQ_SHARP || !d->pq_have) {
        d->pq_ly = d->pq_lc = d->pq_fc = 0;
    } else if (d->pq_mode == CVBS_PQ_RESCUE) {
        d->pq_ly = 128; d->pq_lc = 128; d->pq_fc = 128;
    } else if (d->pq_mode == CVBS_PQ_FIXED) {
        d->pq_ly = d->pq_force[0]; d->pq_lc = d->pq_force[1]; d->pq_fc = d->pq_force[2];
    } else {
        /* steps of 1/16 with a little hysteresis: a steady signal keeps a steady picture */
        const int ly = pq_ramp(d->pq_snr_db, PQ_LY_CLEAN, PQ_LY_FULL);
        const int lc = pq_ramp(d->pq_snr_db, PQ_LC_CLEAN, PQ_LC_FULL);
        const int fc = pq_ramp(d->pq_snr_db, PQ_FC_CLEAN, PQ_FC_FULL);
        if (ly == 0 || ly - d->pq_ly > 6 || d->pq_ly - ly > 6) d->pq_ly = ly == 0 ? 0 : (ly + 4) & ~7;
        if (lc == 0 || lc - d->pq_lc > 6 || d->pq_lc - lc > 6) d->pq_lc = lc == 0 ? 0 : (lc + 4) & ~7;
        if (fc == 0 || fc - d->pq_fc > 6 || d->pq_fc - fc > 6) d->pq_fc = fc == 0 ? 0 : (fc + 4) & ~7;
        if (d->pq_ly > 128) d->pq_ly = 128;
        if (d->pq_lc > 128) d->pq_lc = 128;
        if (d->pq_fc > 128) d->pq_fc = 128;
    }
}

static float pq_db(float ratio)                  /* 20 log10(ratio), ratio > 0 */
{
    /* log2 from the float's exponent and a short series on its mantissa: < 0.01 dB error */
    union { float f; uint32_t u; } v = { ratio };
    const int e = (int)((v.u >> 23) & 255u) - 127;
    v.u = (v.u & 0x007fffffu) | 0x3f800000u;     /* 1 <= m < 2 */
    const float m = v.f, t = (m - 1.0f) / (m + 1.0f), t2 = t * t;
    const float l2 = (float)e + 2.8853901f * t * (1.0f + t2 * (0.33333333f + t2 * (0.2f + t2 * 0.14285714f)));
    return 6.0205999f * l2;
}

static void pq_measure(fm_cvbs_demod_t *d, const float *nz, const float *sh, const uint8_t *locked, int n)
{
    float r[TBC_MAX_LINES];
    int k = 0;
    for (int m = 0; m < n; m++) {
        if (!locked[m] || sh[m] <= 0.0f) continue;
        /* mean |dev| x 1.2533 = rms for Gaussian noise; the video span is 2.5 sync heights */
        const float x = nz[m] * 1.2533f / (2.5f * sh[m]);
        int p = k++;
        while (p > 0 && r[p - 1] > x) { r[p] = r[p - 1]; p--; }
        r[p] = x;
    }
    if (k < 8) return;
    const float med = r[k >> 1];
    const float snr = (med > 1e-4f) ? -pq_db(med) : 80.0f;
    d->pq_snr_last = snr;
    if (!d->pq_have) {
        d->pq_snr_db = snr;
        d->pq_have = 1;
    } else {
        /* weight by lines: ~700 lines (3 fields) going down, ~14000 (1 s) going up */
        const float a = (float)k / (snr < d->pq_snr_db ? 700.0f : 14000.0f);
        d->pq_snr_db += (snr - d->pq_snr_db) * (a > 1.0f ? 1.0f : a);
    }
    pq_levels(d);
}

static int s_pq_default = CVBS_PQ_AUTO;
void fm_cvbs_set_picture_default(cvbs_picture_t mode) { s_pq_default = (int)mode; }
static int s_pq_default_get(void) { return s_pq_default; }

void fm_cvbs_set_picture(fm_cvbs_demod_t *d, cvbs_picture_t mode)
{
    d->pq_mode = (int)mode;
    pq_levels(d);
}

/* Decode and render one phase-contiguous TBC segment (or sub-field active band [y_lo..y_hi))
 * with its OWN coherent color burst lock. Reuses seg->duty[] (0 redundant duty scans!) and
 * runs edge snap + burst demod in parallel across all cores! */
/* Bands (strips or fields) a colour lock is kept through lost bursts: 10 fields at 4 strips (0.2 s) */
#ifndef CVBS_CLR_HOLD
#define CVBS_CLR_HOLD 40
#endif

/* Lines on either side whose back porches give a line's black level */
#ifndef CVBS_BLACK_R
#define CVBS_BLACK_R 7
#endif

/* How far a band's burst coherence must stand out of noise (coherence * sqrt(burst lines)) */
#ifndef CVBS_COH_SIGMA
#define CVBS_COH_SIGMA 3.0f
#endif

static void tbc_render_segment_band(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                    int sign, int is_pal, float span, float sync_thr,
                                    const tbc_seg_t *seg, const float *opt_duty,
                                    int y_lo, int y_hi, int y_min_valid,
                                    uint8_t row_written[CVBS_OUT_H_MAX],
                                    uint32_t *io_locked, uint32_t *io_color_lines,
                                    int *io_color_ok, float *io_u_amp,
                                    float *out_frame_sync_h, float *out_frame_blank,
                                    double *io_ols_t0, double *io_ols_L)
{
    const float  fs      = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    const double fs_d    = (double)fs;
    const float  us_to_s = fs * 1e-6f;
    const int field_lines  = is_pal ? 312 : 262;
    const int first_active = is_pal ? 23  : 20;
    const int active_h     = is_pal ? 288 : 240;

    const int n_lines = seg->n_lines;
    const double t0   = seg->t0;
    const double L_exact = seg->L_exact;
    if (n_lines <= 0 || n_lines > TBC_MAX_LINES) return;

    float t_edge[TBC_MAX_LINES];
    float blank_avg[TBC_MAX_LINES];
    float line_sh[TBC_MAX_LINES];
    float line_nz[TBC_MAX_LINES];
    uint8_t line_locked[TBC_MAX_LINES];
    float b_re[TBC_MAX_LINES];
    float b_im[TBC_MAX_LINES];
    uint8_t b_ok[TBC_MAX_LINES];
    float sh_sorted[TBC_MAX_LINES];
    int   n_sh_valid = 0;
    int   n_locked   = 0;

    const int max_bb_i = (int)count - 4;
    const double fsc_d  = is_pal ? 4433618.75 : 3579545.454545;
    const double w_sc_d = TWO_PI_D * fsc_d / fs_d;
    const float  c_stp  = (float)fs_cos_d(w_sc_d);
    const float  s_stp  = (float)fs_sin_d(w_sc_d);
    const int do_burst  = (d->enable_color && d->video_mode != CVBS_VMODE_FAST_BW && fs >= 10000000.0f) ? 1 : 0;

    tbc_analyze_ctx_t actx;
    actx.bb          = bb;
    actx.count       = count;
    actx.sign        = sign;
    actx.do_burst    = do_burst;
    actx.e_win       = (fs < 10000000.0f) ? 8 : 15;
    actx.e_box       = (fs < 10000000.0f) ? 2 : 4;
    actx.e_inv       = (fs < 10000000.0f) ? 0.25f : 0.125f;
    actx.e_maxd      = (float)actx.e_win - 1.5f;
    actx.st0         = (int)(0.9f * us_to_s);
    actx.st1         = (int)(3.8f * us_to_s);
    actx.bp0         = (int)(5.2f * us_to_s);
    actx.bp1         = (int)(8.6f * us_to_s);
    actx.cb_off0     = (int)(5.3f * us_to_s);
    actx.cb_off1     = (int)(7.8f * us_to_s);
    actx.sync_thr    = sync_thr;
    actx.span        = span;
    actx.c_stp       = c_stp;
    actx.s_stp       = s_stp;
    actx.t0          = t0;
    actx.L_exact     = L_exact;
    actx.w_sc_d      = w_sc_d;
    actx.duty        = opt_duty;
    actx.t_edge      = t_edge;
    actx.blank_avg   = blank_avg;
    actx.line_sh     = line_sh;
    actx.line_nz     = line_nz;
    actx.line_locked = line_locked;
    actx.b_re_raw    = b_re;
    actx.b_im_raw    = b_im;
    actx.b_has       = b_ok;

    PROF_T(pb0);
    if (d->parfor && n_lines >= 36 && fmcvbs_par_analyze) {
        d->parfor(n_lines, tbc_analyze_slice, &actx);
    } else {
        tbc_analyze_slice(0, n_lines, 0, &actx);
    }
    PROF_T(pb1);
    PROF_ADD(2, pb0, pb1);

    float frame_blank = 0.0f;
    double s_1 = 0.0, s_m = 0.0, s_mm = 0.0, s_e = 0.0, s_me = 0.0;
    for (int m = 0; m < n_lines; m++) {
        if (!line_locked[m]) continue;
        n_locked++;
        frame_blank += blank_avg[m];
        float sh = line_sh[m];
        int pos = n_sh_valid++;
        while (pos > 0 && sh_sorted[pos - 1] > sh) {
            sh_sorted[pos] = sh_sorted[pos - 1];
            pos--;
        }
        sh_sorted[pos] = sh;
        if (io_ols_t0 || io_ols_L) {
            double mf = (double)m, ef = (double)t_edge[m];
            s_1 += 1.0; s_m += mf; s_mm += mf * mf; s_e += ef; s_me += mf * ef;
        }
    }

    if (n_locked < 12) return;
    *io_locked += (uint32_t)n_locked;
    if (d->video_mode == CVBS_VMODE_QUALITY) pq_measure(d, line_nz, line_sh, line_locked, n_lines);

    if (io_ols_t0 && io_ols_L && n_locked >= 24) {
        double denom = s_1 * s_mm - s_m * s_m;
        if (denom > 1e-6) {
            double L_fit = (s_1 * s_me - s_m * s_e) / denom;
            double t0_fit = (s_e - L_fit * s_m) / s_1;
            if (L_fit > L_exact * 0.995 && L_fit < L_exact * 1.005) {
                *io_ols_L  = L_fit;
                *io_ols_t0 = t0_fit;
            }
        }
    }

    const float frame_sync_h = (n_sh_valid >= 5) ? sh_sorted[n_sh_valid >> 1] : (span * 0.2857f);
    float frame_video_span = frame_sync_h * 2.5f;
    if (frame_video_span < 12.0f) frame_video_span = 12.0f;
    const float inv_video_span = 1.0f / frame_video_span;
    frame_blank /= (float)n_locked;
    if (out_frame_sync_h) *out_frame_sync_h = frame_sync_h;
    if (out_frame_blank)  *out_frame_blank  = frame_blank;

    int seg_color_ok = 0;
    float dphi_line  = 0.0f;
    float uf_unit_r  = 1.0f, uf_unit_i = 0.0f;
    float chroma_sat = 0.0f;
    float acc_mul    = 1.0f;
    int   pal_even_vsign = 1;
    float u_amp_seg  = 0.0f;

    if (do_burst) {
        /* Scale parallel-extracted raw bursts by inv_video_span and gate valid burst amplitudes */
        for (int m = 0; m < n_lines; m++) {
            if (!b_ok[m]) continue;
            float cr = b_re[m] * inv_video_span;
            float ci = b_im[m] * inv_video_span;
            float amp = fast_sqrtf(cr * cr + ci * ci);
            if (amp > 0.016f && amp < 0.65f) {
                b_re[m] = cr;
                b_im[m] = ci;
            } else {
                b_re[m] = 0.0f;
                b_im[m] = 0.0f;
                b_ok[m] = 0u;
            }
        }

        const int step_m = is_pal ? 2 : 1;
        float dr_sum = 0.0f, di_sum = 0.0f;
        int   d_pairs = 0;
        for (int m = step_m; m < n_lines; m++) {
            if (!b_ok[m] || !b_ok[m - step_m]) continue;
            float r0 = b_re[m - step_m], i0_ = b_im[m - step_m];
            float r1 = b_re[m],          i1_ = b_im[m];
            dr_sum += r1 * r0 + i1_ * i0_;
            di_sum += i1_ * r0 - r1 * i0_;
            d_pairs++;
        }
        if (d_pairs >= 8) {
            dphi_line = fast_atan2f(di_sum, dr_sum) / (float)step_m;
            if (dphi_line >  0.25f) dphi_line =  0.25f;
            if (dphi_line < -0.25f) dphi_line = -0.25f;
        }

        float ee_r = 0.0f, ee_i = 0.0f;
        float eo_r = 0.0f, eo_i = 0.0f;
        float amp_sum = 0.0f;
        int   n_bvalid = 0;

        for (int m = 0; m < n_lines; m++) {
            if (!b_ok[m]) continue;
            double th = wrap_2pi_d(-(double)m * (double)dphi_line);
            float cd = (float)fs_cos_d(th);
            float sd = (float)fs_sin_d(th);
            float dr = b_re[m] * cd - b_im[m] * sd;
            float di = b_re[m] * sd + b_im[m] * cd;
            if ((m & 1) == 0) { ee_r += dr; ee_i += di; }
            else              { eo_r += dr; eo_i += di; }
            amp_sum += fast_sqrtf(b_re[m] * b_re[m] + b_im[m] * b_im[m]);
            n_bvalid++;
        }

        if (n_bvalid >= 12) {
            float uf_r, uf_i;
            if (is_pal) {
                float cross = ee_r * eo_i - ee_i * eo_r;
                pal_even_vsign = (cross >= 0.0f) ? -1 : 1;
                const float inv_s2 = 0.70710678f;
                float ue_r, ue_i, uo_r, uo_i;
                if (pal_even_vsign > 0) {
                    ue_r = inv_s2 * (ee_r + ee_i); ue_i = inv_s2 * (ee_i - ee_r);
                    uo_r = inv_s2 * (eo_r - eo_i); uo_i = inv_s2 * (eo_i + eo_r);
                } else {
                    ue_r = inv_s2 * (ee_r - ee_i); ue_i = inv_s2 * (ee_i + ee_r);
                    uo_r = inv_s2 * (eo_r + eo_i); uo_i = inv_s2 * (eo_i - eo_r);
                }
                uf_r = ue_r + uo_r;
                uf_i = ue_i + uo_i;
            } else {
                uf_r = ee_r + eo_r;
                uf_i = ee_i + eo_i;
            }

            float uf_mag = fast_sqrtf(uf_r * uf_r + uf_i * uf_i);
            u_amp_seg = uf_mag / (float)n_bvalid;
            float mean_amp = amp_sum / (float)n_bvalid;
            float seg_coh = u_amp_seg / (mean_amp + 1e-5f);

            /* A short band has few burst lines, and noise alone often reaches a coherence of 0.36 over
             * them (about 1/sqrt(n)): its colour would come from a random phase, a band of false colour.
             * The coherence has to stand out of that by a margin; full strips are not affected. */
            if (u_amp_seg > 0.018f && seg_coh > 0.36f && seg_coh * fast_sqrtf((float)n_bvalid) > CVBS_COH_SIGMA &&
                uf_mag > 1e-5f) {
                seg_color_ok = 1;
                uf_unit_r = uf_r / uf_mag;
                uf_unit_i = uf_i / uf_mag;
                chroma_sat = (u_amp_seg - 0.014f) / 0.022f;
                if (chroma_sat > 1.0f) chroma_sat = 1.0f;
                if (chroma_sat < 0.0f) chroma_sat = 0.0f;
                acc_mul = (u_amp_seg > 0.025f) ? (0.15f / u_amp_seg) : 1.0f;
                if (acc_mul < 0.85f) acc_mul = 0.85f;
                if (acc_mul > 2.40f) acc_mul = 2.40f;
                /* the saturation follows over a few bands instead of stepping band by band */
                if (d->clr_sat < 0.0f) { d->clr_sat = chroma_sat; d->clr_acc = acc_mul; }
                else {
                    d->clr_sat += 0.5f * (chroma_sat - d->clr_sat);
                    d->clr_acc += 0.5f * (acc_mul - d->clr_acc);
                }
                chroma_sat = d->clr_sat;
                acc_mul    = d->clr_acc;
                *io_color_ok = 1;
                if (u_amp_seg > *io_u_amp) *io_u_amp = u_amp_seg;
            }
        }
    }

    {
        int keep = 0;
        /* hold only while the picture really is in colour: noise lets a band through now and then,
         * and holding its colour would tint a grey picture */
        if (do_burst) d->clr_hist = (d->clr_hist << 1) | (seg_color_ok ? 1u : 0u);
        const int recent = __builtin_popcount(d->clr_hist & 0xffu);
        if (seg_color_ok) d->clr_hold = CVBS_CLR_HOLD;
        else if (do_burst && d->clr_hold > 0) { d->clr_hold--; keep = (recent >= 4) ? 1 : 0; }
        for (int y = (y_lo > 0 ? y_lo : 0); y < y_hi && y < CVBS_OUT_H_MAX; y++) s_clr_keep[y] = (uint8_t)keep;
    }

    /* Map this segment's lines onto exact active rows y = 0 .. active_h-1 */
    int line_for_y[CVBS_OUT_H_MAX];
    float line_err_y[CVBS_OUT_H_MAX];
    for (int y = 0; y < active_h; y++) {
        line_for_y[y] = -1;
        line_err_y[y] = 1e9f;
    }

    for (int m = 0; m < n_lines; m++) {
        /* Reject unlocked or wildly DC-glitched lines (e.g. SPI edge / pause boundary) so we
         * NEVER overwrite crisp live video with a black horizontal bar! */
        if (!line_locked[m]) continue;
        {
            /* Interference burst (a few to a few hundred samples of FM clicks at full scale, several per
             * field on this receiver): the click blanker only removes single samples, so the line would
             * show as a dashed row. Keep the previous field's row instead. */
            const int p0 = (int)(t0 + (double)m * L_exact);
            const int p1 = p0 + (int)L_exact;
            if (p0 >= 0 && p1 <= (int)count) {
                int ext = 0;
                for (int p = p0; p < p1; p++) {
                    const int v = bb[p];
                    ext += (v > 109) | (v < -109);
                }
                if (ext >= 3) continue;
            }
        }
        if (d->hole_e > d->hole_s) {
            /* no RF data here: keep the previous field's row */
            const double ls = t0 + (double)m * L_exact;
            /* also drop the last line before the hole: the 2D comb reads the line below it, which is
             * fill, so the subcarrier would stay in its luma as a dashed line */
            if (ls + 2.05 * L_exact > (double)d->hole_s && ls - 0.10 * L_exact < (double)d->hole_e) continue;
        }
        float b_err = blank_avg[m] - frame_blank;
        if (b_err < 0.0f) b_err = -b_err;
        if (b_err > 0.75f * frame_sync_h) continue;

        int fl = (m - seg->vs_orig) % field_lines;
        if (fl < 0) fl += field_lines;
        int y = fl - first_active;
        if (y < 0 || y >= active_h) continue;
        float sh_d = line_sh[m] - frame_sync_h;
        if (sh_d < 0.0f) sh_d = -sh_d;
        float cost = sh_d;
        if (cost < line_err_y[y]) {
            line_err_y[y] = cost;
            line_for_y[y] = m;
        }
    }

    /* The first row after a gap (hole, unlocked lines) has no comb partner: 1D-only it shows as a
     * coloured dashed line in the 2D-combed picture. Decode it only to prime the comb (like the slice
     * warm-up rows) and leave the row to the gap concealment. */
    uint8_t prime_only[CVBS_OUT_H_MAX];
    for (int y = 0; y < active_h; y++) prime_only[y] = 0u;
    for (int y = (y_min_valid > 0 ? y_min_valid : 0) + 1; y < active_h; y++)
        if (line_for_y[y] >= 0 && line_for_y[y - 1] < 0) prime_only[y] = 1u;

    const float act_start_off = (is_pal ? 10.6f : 9.75f) * us_to_s;
    const float act_dur       = (is_pal ? 52.0f : 52.4f) * us_to_s;
    const float px_step       = act_dur / (float)CVBS_OUT_W;
    const float sc_half_f     = 0.5f * fs / (float)fsc_d;
    const double w_sc_eff_d   = w_sc_d + (double)dphi_line / L_exact;
    const double dph_px       = w_sc_eff_d * (double)px_step;
    const float  osc_dc       = (float)fs_cos_d(dph_px);
    const float  osc_ds       = (float)fs_sin_d(dph_px);
    if (seg_color_ok) {
        float tc = 1.0f, ts = 0.0f;
        for (int x = 0; x < CVBS_OUT_W; x++) {
            s_lo_cos[x] = tc;
            s_lo_sin[x] = ts;
            float ntc = tc * osc_dc - ts * osc_ds;
            ts        = ts * osc_dc + tc * osc_ds;
            tc        = ntc;
        }
    }
    const float  cb_mid_off   = 6.55f * us_to_s;
    const float  c_gain       = (d->video_mode == CVBS_VMODE_QUALITY ? 2.40f : 2.35f) * chroma_sat * (is_pal ? acc_mul : 1.0f);
    const float  c_scale      = 0.5f * c_gain * inv_video_span;
    const float  y_scale      = 255.0f * inv_video_span;

    d->pal_prev_valid = 0;
    tbc_render_ctx_t rctx;
    rctx.d = d; rctx.bb = bb; rctx.count = count;
    rctx.sign = sign; rctx.is_pal = is_pal;
    rctx.is_quality = (d->video_mode == CVBS_VMODE_QUALITY) ? 1 : 0;
    rctx.is_fast_bw = (d->video_mode == CVBS_VMODE_FAST_BW) ? 1 : 0;
    rctx.seg_color_ok = seg_color_ok; rctx.comb_d = is_pal ? 2 : 1;
    rctx.max_bb_i = max_bb_i; rctx.pal_even_vsign = pal_even_vsign;
    if (y_lo < 0) y_lo = 0;
    if (y_hi > active_h) y_hi = active_h;
    if (y_min_valid < 0) y_min_valid = 0;
    rctx.y_base = y_lo;
    rctx.y_min_valid = y_min_valid;
    rctx.fs = fs; rctx.act_start_off = act_start_off; rctx.act_dur = act_dur;
    rctx.px_step = px_step; rctx.sc_half_f = sc_half_f;
    rctx.osc_dc = osc_dc; rctx.osc_ds = osc_ds; rctx.cb_mid_off = cb_mid_off;
    rctx.c_scale = c_scale; rctx.y_scale = y_scale; rctx.inv_video_span = inv_video_span;
    rctx.frame_blank = frame_blank; rctx.dphi_line = dphi_line;
    rctx.uf_unit_r = uf_unit_r; rctx.uf_unit_i = uf_unit_i;
    rctx.L_exact = L_exact; rctx.w_sc_d = w_sc_d; rctx.w_sc_eff_d = w_sc_eff_d;
    rctx.prime_only = prime_only;
#ifndef CVBS_PORCH_MEDIAN
#define CVBS_PORCH_MEDIAN 1
#endif
    /* A click on a back porch moves its whole line up or down (a bright or dark stripe). The black level
     * changes slowly, so each line takes the median of the back porches of the locked lines around it. */
    float blank_med[TBC_MAX_LINES];
    if (CVBS_PORCH_MEDIAN) {
        for (int m = 0; m < n_lines; m++) {
            float v[2 * CVBS_BLACK_R + 1];
            int k = 0;
            for (int j = m - CVBS_BLACK_R; j <= m + CVBS_BLACK_R; j++) {
                if (j < 0 || j >= n_lines || !line_locked[j]) continue;
                float x = blank_avg[j];
                int p = k++;
                while (p > 0 && v[p - 1] > x) { v[p] = v[p - 1]; p--; }
                v[p] = x;
            }
            blank_med[m] = (k >= 3) ? v[k >> 1] : blank_avg[m];
        }
    }
    rctx.line_for_y = line_for_y; rctx.t_edge = t_edge; rctx.blank_avg = CVBS_PORCH_MEDIAN ? blank_med : blank_avg;
    rctx.b_re = b_re; rctx.b_im = b_im; rctx.line_locked = line_locked; rctx.b_ok = b_ok;
    rctx.row_written = row_written;
    rctx.slice_clr[0] = rctx.slice_clr[1] = rctx.slice_clr[2] = rctx.slice_clr[3] = 0u;

    int span_y = y_hi - y_lo;
    PROF_T(pb2);
    PROF_ADD(3, pb1, pb2);
    if (span_y > 0) {
        if (d->parfor && span_y >= 24) {
            d->parfor(span_y, tbc_render_slice, &rctx);
        } else {
            tbc_render_slice(0, span_y, 0, &rctx);
        }
    }
    PROF_T(pb3);
    PROF_ADD(4, pb2, pb3);
    *io_color_lines += rctx.slice_clr[0] + rctx.slice_clr[1] + rctx.slice_clr[2] + rctx.slice_clr[3];
}

/* Ultra-fast AArch64 NEON, 3-core slice-parallel planar Y/U/V post-processor for CVBS_VMODE_QUALITY:
 *   - 2D horizontal+vertical rainbow-confetti detector (zero false triggers on colorful TVs!)
 *   - Chroma-ONLY median replacement on rainbow-confetti bands (NEVER smears luma vertically!)
 *   - Selective 2D impulse/FM-sparkle median [top, left, top-left, bottom] on Y (16 px/iter NEON)
 *   - Per-pixel 1-row chroma-spike median + edge-gated 5-tap denoise on U/V (16 px/iter NEON)
 *   - Edge-preserving 5-tap cross denoise + edge-only unsharp + soft contrast on Y (16 px/iter NEON)
 *   - Single-instruction vst4q_u8 YUV->ARGB32 pack (64 bytes/iter) -> ~12x faster on E3T Cortex-A55! */
static inline int median3i(int a, int b, int c)
{
    if (a > b) { int t = a; a = b; b = t; }
    if (b > c) { int t = b; b = c; c = t; }
    if (a > b) { b = a; }
    return b;
}

static inline uint32_t median3_argb(uint32_t a, uint32_t b, uint32_t c)
{
    int r = median3i((int)((a >> 16) & 0xffu), (int)((b >> 16) & 0xffu), (int)((c >> 16) & 0xffu));
    int g = median3i((int)((a >>  8) & 0xffu), (int)((b >>  8) & 0xffu), (int)((c >>  8) & 0xffu));
    int bl = median3i((int)(a & 0xffu),        (int)(b & 0xffu),         (int)(c & 0xffu));
    return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

#if CVBS_HAS_NEON
static inline uint8x16_t neon_median3_u8(uint8x16_t a, uint8x16_t b, uint8x16_t c)
{
    uint8x16_t mn = vminq_u8(a, b);
    uint8x16_t mx = vmaxq_u8(a, b);
    return vmaxq_u8(vminq_u8(mx, c), mn);
}
#endif

static void tbc_unpack_row_argb_to_yuv(const uint32_t *src, int y)
{
    uint8_t *__restrict__ py = &s_pp_y[y][PP_PAD];
    uint8_t *__restrict__ pu = &s_pp_u[y][PP_PAD];
    uint8_t *__restrict__ pv = &s_pp_v[y][PP_PAD];
    for (int x = 0; x < CVBS_OUT_W; x++) {
        uint32_t p = src[x];
        int r = (int)((p >> 16) & 0xffu);
        int g = (int)((p >>  8) & 0xffu);
        int b = (int)( p        & 0xffu);
        int yv = (77 * r + 150 * g + 29 * b + 128) >> 8;
        int u8 = 128 + (((b - yv) * 144 + 128) >> 8);
        int v8 = 128 + (((r - yv) * 181 + 128) >> 8);
        if (yv < 0) yv = 0; else if (yv > 255) yv = 255;
        if (u8 < 0) u8 = 0; else if (u8 > 255) u8 = 255;
        if (v8 < 0) v8 = 0; else if (v8 > 255) v8 = 255;
        py[x] = (uint8_t)yv;
        pu[x] = (uint8_t)u8;
        pv[x] = (uint8_t)v8;
    }
}

typedef struct {
    fm_cvbs_demod_t *d;
    int active_h;
    int y_base;
    int pp_y_lo; /* lowest valid row in s_pp_y/u/v */
    int pp_y_hi; /* highest exclusive valid row in s_pp_y/u/v */
    int use_tnr;
    int save_tnr;
    int ly, lc, fc;   /* picture by signal quality, 0..128 each (0: as before) */
} tbc_pp_ctx_t;

/* Pass 1: Clamp 1-px NEON row borders + 16-wide NEON 2D horizontal+vertical rainbow-confetti score */
static void tbc_pp_chaos_slice(int rel_y0, int rel_y1, int slice_id, void *vctx)
{
    (void)slice_id;
    tbc_pp_ctx_t *c = (tbc_pp_ctx_t *)vctx;
    const int y0 = c->y_base + rel_y0;
    const int y1 = c->y_base + rel_y1;
    const int min_y = c->pp_y_lo;
    const int max_y = c->pp_y_hi - 1;
    for (int y = y0; y < y1; y++) {
        uint8_t *py = &s_pp_y[y][PP_PAD];
        uint8_t *pu = &s_pp_u[y][PP_PAD];
        uint8_t *pv = &s_pp_v[y][PP_PAD];
        py[-1] = py[0]; py[CVBS_OUT_W] = py[CVBS_OUT_W - 1];
        pu[-1] = pu[0]; pu[CVBS_OUT_W] = pu[CVBS_OUT_W - 1];
        pv[-1] = pv[0]; pv[CVBS_OUT_W] = pv[CVBS_OUT_W - 1];

        int ym = (y - 2 >= min_y) ? (y - 2) : min_y;
        int yp = (y + 2 <= max_y) ? (y + 2) : max_y;
        const uint8_t *puu = &s_pp_u[ym][PP_PAD], *pud = &s_pp_u[yp][PP_PAD];
        const uint8_t *pvu = &s_pp_v[ym][PP_PAD], *pvd = &s_pp_v[yp][PP_PAD];

        uint16_t chaos = 0u;
        int x = 6;
#if CVBS_HAS_NEON && defined(__aarch64__)
        const uint8x16_t v_26 = vdupq_n_u8(26);
        const uint8x16_t v_18 = vdupq_n_u8(18);
        uint16x8_t v_acc = vdupq_n_u16(0);
        for (; x + 32 <= CVBS_OUT_W - 2; x += 32) {
            uint8x16_t uc  = vld2q_u8(pu  + x).val[0];
            uint8x16_t vc  = vld2q_u8(pv  + x).val[0];
            uint8x16_t ul  = vld2q_u8(pu  + x - 6).val[0];
            uint8x16_t vl  = vld2q_u8(pv  + x - 6).val[0];
            uint8x16_t dh  = vqaddq_u8(vabdq_u8(uc, ul), vabdq_u8(vc, vl));
            uint8x16_t mh  = vcgtq_u8(dh, v_26);
            uint8x16_t uu  = vld2q_u8(puu + x).val[0];
            uint8x16_t vu  = vld2q_u8(pvu + x).val[0];
            uint8x16_t ud  = vld2q_u8(pud + x).val[0];
            uint8x16_t vd  = vld2q_u8(pvd + x).val[0];
            uint8x16_t du  = vqaddq_u8(vabdq_u8(uc, uu), vabdq_u8(vc, vu));
            uint8x16_t dd  = vqaddq_u8(vabdq_u8(uc, ud), vabdq_u8(vc, vd));
            uint8x16_t mv  = vorrq_u8(vcgtq_u8(du, v_18), vcgtq_u8(dd, v_18));
            uint8x16_t hit = vshrq_n_u8(vandq_u8(mh, mv), 7);
            v_acc = vpadalq_u8(v_acc, hit);
        }
        chaos = vaddvq_u16(v_acc);
#endif
        for (; x < CVBS_OUT_W - 2; x += 2) {
            int uc = (int)pu[x], vc = (int)pv[x];
            int dh_u = uc - (int)pu[x - 6]; if (dh_u < 0) dh_u = -dh_u;
            int dh_v = vc - (int)pv[x - 6]; if (dh_v < 0) dh_v = -dh_v;
            if (dh_u + dh_v > 26) {
                int du_u = uc - (int)puu[x]; if (du_u < 0) du_u = -du_u;
                int dv_u = vc - (int)pvu[x]; if (dv_u < 0) dv_u = -dv_u;
                int du_d = uc - (int)pud[x]; if (du_d < 0) du_d = -du_d;
                int dv_d = vc - (int)pvd[x]; if (dv_d < 0) dv_d = -dv_d;
                if ((du_u + dv_u > 18) || (du_d + dv_d > 18)) chaos++;
            }
        }
        s_pp_chaos[y] = chaos;
    }
}

#if CVBS_HAS_NEON
/* a + (b - a) * w / 128, w 0..128 */
static inline uint8x16_t pq_blend_u8(uint8x16_t a, uint8x16_t b, int w)
{
    const int16x8_t al = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(a))), ah = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(a)));
    const int16x8_t dl = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(b))), al);
    const int16x8_t dh = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(b))), ah);
    return vcombine_u8(vqmovun_s16(vaddq_s16(al, vrshrq_n_s16(vmulq_n_s16(dl, (int16_t)w), 7))),
                       vqmovun_s16(vaddq_s16(ah, vrshrq_n_s16(vmulq_n_s16(dh, (int16_t)w), 7))));
}
#endif
static inline __attribute__((unused)) int pq_blend_i(int a, int b, int w) { return a + (((b - a) * w + 64) >> 7); }

/* Pass 2: Branchless AArch64 NEON planar Y/U/V filter + chroma-only confetti eraser + YUV->ARGB32 pack */
static void tbc_pp_yuv_slice(int rel_y0, int rel_y1, int slice_id, void *vctx)
{
    (void)slice_id;
    tbc_pp_ctx_t *c = (tbc_pp_ctx_t *)vctx;
    const int y0 = c->y_base + rel_y0;
    const int y1 = c->y_base + rel_y1;
    const int min_y = c->pp_y_lo;
    const int max_y = c->pp_y_hi - 1;
    for (int y = y0; y < y1; y++) {
        int ym = (y > min_y) ? (y - 1) : min_y;
        int yp = (y < max_y) ? (y + 1) : max_y;
        const uint8_t *__restrict__ yc0 = &s_pp_y[y][PP_PAD];
        const uint8_t *__restrict__ yu0 = &s_pp_y[ym][PP_PAD];
        const uint8_t *__restrict__ yd0 = &s_pp_y[yp][PP_PAD];
        const uint8_t *__restrict__ uc0 = &s_pp_u[y][PP_PAD];
        const uint8_t *__restrict__ uu0 = &s_pp_u[ym][PP_PAD];
        const uint8_t *__restrict__ ud0 = &s_pp_u[yp][PP_PAD];
        const uint8_t *__restrict__ vc0 = &s_pp_v[y][PP_PAD];
        const uint8_t *__restrict__ vu0 = &s_pp_v[ym][PP_PAD];
        const uint8_t *__restrict__ vd0 = &s_pp_v[yp][PP_PAD];
        uint32_t *__restrict__ dst = &c->d->fb[y * CVBS_OUT_W];

        /* Multi-row wild RGB-confetti band: replace CHROMA ONLY (U & V) from nearest clean rows,
         * keeping this row's own crisp Luma Y intact -> ZERO vertical smearing on detailed scenes! */
        const int row_chaos = (s_pp_chaos[y] >= 52u) ? 1 : 0;
        int clean_up = -1, clean_dn = -1;
        if (row_chaos) {
            for (int dy = 1; dy <= 12 && y - dy >= min_y; dy++) {
                if (s_pp_chaos[y - dy] < 44u) { clean_up = y - dy; break; }
            }
            for (int dy = 1; dy <= 12 && y + dy <= max_y; dy++) {
                if (s_pp_chaos[y + dy] < 44u) { clean_dn = y + dy; break; }
            }
        }
        const uint8_t *__restrict__ u_cup = (clean_up >= 0) ? &s_pp_u[clean_up][PP_PAD] : (const uint8_t *)0;
        const uint8_t *__restrict__ v_cup = (clean_up >= 0) ? &s_pp_v[clean_up][PP_PAD] : (const uint8_t *)0;
        const uint8_t *__restrict__ u_cdn = (clean_dn >= 0) ? &s_pp_u[clean_dn][PP_PAD] : u_cup;
        const uint8_t *__restrict__ v_cdn = (clean_dn >= 0) ? &s_pp_v[clean_dn][PP_PAD] : v_cup;
        if (!u_cup && u_cdn) { u_cup = u_cdn; v_cup = v_cdn; }

        const int use_tnr  = c->use_tnr;
        const int save_tnr = c->save_tnr;
        const int pq_ly = c->ly, pq_lc = c->lc, pq_fc = c->fc, pq_lcw = (c->lc * 83) >> 7;   /* blend up to 0.65 */
        (void)pq_lcw;
        uint8_t *__restrict__ py_prev = &s_prev_y[y][0];
        uint8_t *__restrict__ pu_prev = &s_prev_u[y][0];
        uint8_t *__restrict__ pv_prev = &s_prev_v[y][0];

#if CVBS_HAS_NEON
        /* Tighten luma impulse median on RF-blip chaos rows (14 vs 26) to calm faint 2 ms luma dashes */
        const uint8x16_t v_sp_thr  = vdupq_n_u8(row_chaos ? 14 : 26);
        const uint8x16_t v_y_thr   = vdupq_n_u8(20);
        const uint8x16_t v_cs_thr  = vdupq_n_u8(20);
        const uint8x16_t v_c_thr   = vdupq_n_u8(26);
        const uint8x16_t v_tnr_y   = vdupq_n_u8(9);
        const uint8x16_t v_tnr_yc  = vdupq_n_u8(11);
        const uint8x16_t v_tnr_c   = vdupq_n_u8(12);
        const uint8x16_t v_blk     = vdupq_n_u8(3);
        const uint8x16_t v_128u    = vdupq_n_u8(128);
        const uint8x16_t v_alpha   = vdupq_n_u8(255);
        const int16x8_t  v_128s    = vdupq_n_s16(128);

        for (int x = 0; x < CVBS_OUT_W; x += 16) {
            /* 13 streams defeat the A55's hardware prefetcher: fetch the ones that are new per row */
            if ((x & 63) == 0) {
                __builtin_prefetch(yd0 + x + 192); __builtin_prefetch(ud0 + x + 192); __builtin_prefetch(vd0 + x + 192);
                __builtin_prefetch(py_prev + x + 192, 1); __builtin_prefetch(pu_prev + x + 192, 1);
                __builtin_prefetch(pv_prev + x + 192, 1);
            }
            __builtin_prefetch(dst + x + 64, 1);
            /* 1. Luma Y: selective 2D impulse median [yu, yl, yd, yul] + edge-gated 5-tap denoise + edge unsharp */
            uint8x16_t yc  = vld1q_u8(yc0 + x);
            uint8x16_t yl  = vld1q_u8(yc0 + x - 1);
            uint8x16_t yr  = vld1q_u8(yc0 + x + 1);
            uint8x16_t yu  = vld1q_u8(yu0 + x);
            uint8x16_t yd  = vld1q_u8(yd0 + x);
            uint8x16_t yul = vld1q_u8(yu0 + x - 1);

            uint8x16_t ymin = vminq_u8(vminq_u8(yu, yl), vminq_u8(yd, yul));
            uint8x16_t ymax = vmaxq_u8(vmaxq_u8(yu, yl), vmaxq_u8(yd, yul));
            uint8x16_t is_sp = vorrq_u8(vcltq_u8(yc, vqsubq_u8(ymin, v_sp_thr)),
                                        vcgtq_u8(yc, vqaddq_u8(ymax, v_sp_thr)));
            yc = vbslq_u8(is_sp, neon_median3_u8(yu, yl, yd), yc);

            uint8x16_t ml = vcltq_u8(vabdq_u8(yl, yc), v_y_thr);
            uint8x16_t mr = vcltq_u8(vabdq_u8(yr, yc), v_y_thr);
            uint8x16_t mu = vcltq_u8(vabdq_u8(yu, yc), v_y_thr);
            uint8x16_t md = vcltq_u8(vabdq_u8(yd, yc), v_y_thr);
            uint8x16_t fl = vbslq_u8(ml, yl, yc);
            uint8x16_t fr = vbslq_u8(mr, yr, yc);
            uint8x16_t fu = vbslq_u8(mu, yu, yc);
            uint8x16_t fd = vbslq_u8(md, yd, yc);
            uint8x16_t yf = vrhaddq_u8(yc, vrhaddq_u8(vrhaddq_u8(fl, fr), vrhaddq_u8(fu, fd)));

            uint8x16_t ys = yf;
            if (!row_chaos) {
                uint8x16_t edge_m  = vmvnq_u8(vandq_u8(vandq_u8(ml, mr), vandq_u8(mu, md)));
                uint8x16_t raw_avg = vrhaddq_u8(vrhaddq_u8(yl, yr), vrhaddq_u8(yu, yd));
                uint8x16_t pos_sh  = vandq_u8(vshrq_n_u8(vqsubq_u8(yf, raw_avg), 2), edge_m);
                uint8x16_t neg_sh  = vandq_u8(vshrq_n_u8(vqsubq_u8(raw_avg, yf), 2), edge_m);
                ys = vqsubq_u8(vqaddq_u8(yf, pos_sh), neg_sh);
            }
            if (pq_ly) {
                /* noisy signal: the sharpening goes first, then towards an ungated cross average */
                const uint8x16_t ybase = (pq_ly >= 64) ? yf : ys;
                const uint8x16_t ysm = vrhaddq_u8(yc, vrhaddq_u8(vrhaddq_u8(yl, yr), vrhaddq_u8(yu, yd)));
                ys = pq_blend_u8(ybase, ysm, pq_ly);
            }
            uint8x16_t y_sub = vqsubq_u8(ys, v_blk);
            uint8x16_t y_out = vqaddq_u8(y_sub, vshrq_n_u8(y_sub, 5));

            /* 2. Chroma U & V: confetti-band chroma median OR 1-row spike median + edge-gated 5-tap smooth */
            uint8x16_t u_out, v_out;
            if (row_chaos) {
                if (u_cup) {
                    u_out = neon_median3_u8(vld1q_u8(u_cup + x), vld1q_u8(u_cdn + x), vld1q_u8(u_cup + x - 1));
                    v_out = neon_median3_u8(vld1q_u8(v_cup + x), vld1q_u8(v_cdn + x), vld1q_u8(v_cup + x - 1));
                } else {
                    u_out = v_128u;
                    v_out = v_128u;
                }
            } else {
                uint8x16_t uc = vld1q_u8(uc0 + x);
                uint8x16_t ul = vld1q_u8(uc0 + x - 1);
                uint8x16_t ur = vld1q_u8(uc0 + x + 1);
                uint8x16_t uu = vld1q_u8(uu0 + x);
                uint8x16_t ud = vld1q_u8(ud0 + x);

                uint8x16_t vc = vld1q_u8(vc0 + x);
                uint8x16_t vl = vld1q_u8(vc0 + x - 1);
                uint8x16_t vr = vld1q_u8(vc0 + x + 1);
                uint8x16_t vu = vld1q_u8(vu0 + x);
                uint8x16_t vd = vld1q_u8(vd0 + x);

                uint8x16_t usp = vandq_u8(vcgtq_u8(vabdq_u8(uc, uu), v_cs_thr),
                                          vcgtq_u8(vabdq_u8(uc, ud), v_cs_thr));
                uint8x16_t vsp = vandq_u8(vcgtq_u8(vabdq_u8(vc, vu), v_cs_thr),
                                          vcgtq_u8(vabdq_u8(vc, vd), v_cs_thr));
                uint8x16_t csp = vorrq_u8(usp, vsp);
                uc = vbslq_u8(csp, neon_median3_u8(uu, ul, ud), uc);
                vc = vbslq_u8(csp, neon_median3_u8(vu, vl, vd), vc);

                uint8x16_t ufl = vbslq_u8(vcltq_u8(vabdq_u8(ul, uc), v_c_thr), ul, uc);
                uint8x16_t ufr = vbslq_u8(vcltq_u8(vabdq_u8(ur, uc), v_c_thr), ur, uc);
                uint8x16_t ufu = vbslq_u8(vcltq_u8(vabdq_u8(uu, uc), v_c_thr), uu, uc);
                uint8x16_t ufd = vbslq_u8(vcltq_u8(vabdq_u8(ud, uc), v_c_thr), ud, uc);
                u_out = vrhaddq_u8(uc, vrhaddq_u8(vrhaddq_u8(ufl, ufr), vrhaddq_u8(ufu, ufd)));

                uint8x16_t vfl = vbslq_u8(vcltq_u8(vabdq_u8(vl, vc), v_c_thr), vl, vc);
                uint8x16_t vfr = vbslq_u8(vcltq_u8(vabdq_u8(vr, vc), v_c_thr), vr, vc);
                uint8x16_t vfu = vbslq_u8(vcltq_u8(vabdq_u8(vu, vc), v_c_thr), vu, vc);
                uint8x16_t vfd = vbslq_u8(vcltq_u8(vabdq_u8(vd, vc), v_c_thr), vd, vc);
                v_out = vrhaddq_u8(vc, vrhaddq_u8(vrhaddq_u8(vfl, vfr), vrhaddq_u8(vfu, vfd)));
            }

            if (pq_lc) {
                /* noisy signal: chroma blended with the rows above and below (the colour stripes) */
                u_out = pq_blend_u8(u_out, vrhaddq_u8(vld1q_u8(uu0 + x), vld1q_u8(ud0 + x)), pq_lcw);
                v_out = pq_blend_u8(v_out, vrhaddq_u8(vld1q_u8(vu0 + x), vld1q_u8(vd0 + x)), pq_lcw);
            }
            if (pq_fc) {
                u_out = pq_blend_u8(u_out, v_128u, pq_fc);
                v_out = pq_blend_u8(v_out, v_128u, pq_fc);
            }
            /* 2b. Zero-ghosting static-only temporal NR:
             *     - Y: 75% cur / 25% prev ONLY where |cur - prev| < 9 (moving pixels = 100% live!)
             *     - U/V: 50% cur / 50% prev ONLY where luma & chroma are BOTH static (zero color trails!) */
            if (use_tnr) {
                uint8x16_t yp_v = vld1q_u8(py_prev + x);
                uint8x16_t dy_t = vabdq_u8(y_out, yp_v);
                y_out = vbslq_u8(vcltq_u8(dy_t, v_tnr_y), vrhaddq_u8(y_out, vrhaddq_u8(y_out, yp_v)), y_out);
                if (!row_chaos) {
                    uint8x16_t up_v = vld1q_u8(pu_prev + x);
                    uint8x16_t vp_v = vld1q_u8(pv_prev + x);
                    uint8x16_t st_y = vcltq_u8(dy_t, v_tnr_yc);
                    uint8x16_t st_u = vandq_u8(st_y, vcltq_u8(vabdq_u8(u_out, up_v), v_tnr_c));
                    uint8x16_t st_v = vandq_u8(st_y, vcltq_u8(vabdq_u8(v_out, vp_v), v_tnr_c));
                    u_out = vbslq_u8(st_u, vrhaddq_u8(u_out, up_v), u_out);
                    v_out = vbslq_u8(st_v, vrhaddq_u8(v_out, vp_v), v_out);
                }
            }
            if (save_tnr) {
                vst1q_u8(py_prev + x, y_out);
                vst1q_u8(pu_prev + x, u_out);
                vst1q_u8(pv_prev + x, v_out);
            }

            /* 3. Exact overflow-free Q7 YUV -> ARGB32 pack (16 pixels = 64 B via single vst4q_u8!) */
            int16x8_t y_lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y_out)));
            int16x8_t u_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(u_out))), v_128s);
            int16x8_t v_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(v_out))), v_128s);
            uint8x8_t r_lo = vqmovun_s16(vaddq_s16(y_lo, vrshrq_n_s16(vmulq_n_s16(v_lo, 181), 7)));
            uint8x8_t g_lo = vqmovun_s16(vsubq_s16(y_lo, vrshrq_n_s16(vaddq_s16(vmulq_n_s16(u_lo, 44), vmulq_n_s16(v_lo, 92)), 7)));
            uint8x8_t b_lo = vqmovun_s16(vaddq_s16(y_lo, vrshrq_n_s16(vmulq_n_s16(u_lo, 228), 7)));

            int16x8_t y_hi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y_out)));
            int16x8_t u_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(u_out))), v_128s);
            int16x8_t v_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(v_out))), v_128s);
            uint8x8_t r_hi = vqmovun_s16(vaddq_s16(y_hi, vrshrq_n_s16(vmulq_n_s16(v_hi, 181), 7)));
            uint8x8_t g_hi = vqmovun_s16(vsubq_s16(y_hi, vrshrq_n_s16(vaddq_s16(vmulq_n_s16(u_hi, 44), vmulq_n_s16(v_hi, 92)), 7)));
            uint8x8_t b_hi = vqmovun_s16(vaddq_s16(y_hi, vrshrq_n_s16(vmulq_n_s16(u_hi, 228), 7)));

            uint8x16x4_t bgra;
            bgra.val[0] = vcombine_u8(b_lo, b_hi);
            bgra.val[1] = vcombine_u8(g_lo, g_hi);
            bgra.val[2] = vcombine_u8(r_lo, r_hi);
            bgra.val[3] = v_alpha;
            vst4q_u8((uint8_t *)&dst[x], bgra);
        }
#else
        const int sp_thr_s = row_chaos ? 14 : 26;
        for (int x = 0; x < CVBS_OUT_W; x++) {
            int yc = yc0[x], yl = yc0[x - 1], yr = yc0[x + 1], yu = yu0[x], yd = yd0[x], yul = yu0[x - 1];
            int ymin = yu < yl ? yu : yl, ymax = yu > yl ? yu : yl;
            if (yd < ymin) ymin = yd; else if (yd > ymax) ymax = yd;
            if (yul < ymin) ymin = yul; else if (yul > ymax) ymax = yul;
            if (yc < ymin - sp_thr_s || yc > ymax + sp_thr_s) yc = median3i(yu, yl, yd);

            int dyl = yl - yc; if (dyl < 0) dyl = -dyl;
            int dyr = yr - yc; if (dyr < 0) dyr = -dyr;
            int dyu = yu - yc; if (dyu < 0) dyu = -dyu;
            int dyd = yd - yc; if (dyd < 0) dyd = -dyd;
            int yf = ((yc << 2) + (dyl < 20 ? yl : yc) + (dyr < 20 ? yr : yc)
                                + (dyu < 20 ? yu : yc) + (dyd < 20 ? yd : yc) + 4) >> 3;
            int ysh = (!row_chaos && (dyl >= 20 || dyr >= 20 || dyu >= 20 || dyd >= 20))
                          ? ((yf - ((yl + yr + yu + yd) >> 2)) >> 2) : 0;
            int ypq = yf + ysh;
            if (pq_ly) {
                const int ysm = (yc + ((((yl + yr + 1) >> 1) + ((yu + yd + 1) >> 1) + 1) >> 1) + 1) >> 1;
                ypq = pq_blend_i(pq_ly >= 64 ? yf : ypq, ysm, pq_ly);
            }
            int yo = ypq - 3; if (yo < 0) yo = 0;
            yo += (yo >> 5); if (yo > 255) yo = 255;

            int uo, vo;
            if (row_chaos) {
                if (u_cup) {
                    uo = median3i(u_cup[x], u_cdn[x], u_cup[x - 1]);
                    vo = median3i(v_cup[x], v_cdn[x], v_cup[x - 1]);
                } else { uo = 128; vo = 128; }
            } else {
                int uc = uc0[x], ul = uc0[x - 1], ur = uc0[x + 1], uu = uu0[x], ud = ud0[x];
                int vc = vc0[x], vl = vc0[x - 1], vr = vc0[x + 1], vu = vu0[x], vd = vd0[x];
                int duu = uc - uu; if (duu < 0) duu = -duu;
                int dud = uc - ud; if (dud < 0) dud = -dud;
                int dvu = vc - vu; if (dvu < 0) dvu = -dvu;
                int dvd = vc - vd; if (dvd < 0) dvd = -dvd;
                if ((duu > 20 && dud > 20) || (dvu > 20 && dvd > 20)) {
                    uc = median3i(uu, ul, ud);
                    vc = median3i(vu, vl, vd);
                }
                int dul = ul - uc; if (dul < 0) dul = -dul;
                int dur = ur - uc; if (dur < 0) dur = -dur;
                duu = uu - uc; if (duu < 0) duu = -duu;
                dud = ud - uc; if (dud < 0) dud = -dud;
                uo = ((uc << 2) + (dul < 26 ? ul : uc) + (dur < 26 ? ur : uc)
                                + (duu < 26 ? uu : uc) + (dud < 26 ? ud : uc) + 4) >> 3;
                int dvl = vl - vc; if (dvl < 0) dvl = -dvl;
                int dvr = vr - vc; if (dvr < 0) dvr = -dvr;
                dvu = vu - vc; if (dvu < 0) dvu = -dvu;
                dvd = vd - vc; if (dvd < 0) dvd = -dvd;
                vo = ((vc << 2) + (dvl < 26 ? vl : vc) + (dvr < 26 ? vr : vc)
                                + (dvu < 26 ? vu : vc) + (dvd < 26 ? vd : vc) + 4) >> 3;
            }
            if (pq_lc) {
                uo = pq_blend_i(uo, ((int)uu0[x] + (int)ud0[x] + 1) >> 1, pq_lcw);
                vo = pq_blend_i(vo, ((int)vu0[x] + (int)vd0[x] + 1) >> 1, pq_lcw);
            }
            if (pq_fc) { uo = pq_blend_i(uo, 128, pq_fc); vo = pq_blend_i(vo, 128, pq_fc); }
            if (use_tnr) {
                int dy_t = yo - (int)py_prev[x]; if (dy_t < 0) dy_t = -dy_t;
                if (dy_t < 9) yo = (yo * 3 + (int)py_prev[x] + 2) >> 2;
                if (!row_chaos && dy_t < 11) {
                    int du_t = uo - (int)pu_prev[x]; if (du_t < 0) du_t = -du_t;
                    int dv_t = vo - (int)pv_prev[x]; if (dv_t < 0) dv_t = -dv_t;
                    if (du_t < 12) uo = (uo + (int)pu_prev[x] + 1) >> 1;
                    if (dv_t < 12) vo = (vo + (int)pv_prev[x] + 1) >> 1;
                }
            }
            if (save_tnr) {
                py_prev[x] = (uint8_t)yo;
                pu_prev[x] = (uint8_t)uo;
                pv_prev[x] = (uint8_t)vo;
            }
            int du = uo - 128, dv = vo - 128;
            int ro = yo + ((181 * dv + 64) >> 7);
            int go = yo - ((44 * du + 92 * dv + 64) >> 7);
            int bo = yo + ((228 * du + 64) >> 7);
            if (ro < 0) ro = 0; else if (ro > 255) ro = 255;
            if (go < 0) go = 0; else if (go > 255) go = 255;
            if (bo < 0) bo = 0; else if (bo > 255) bo = 255;
            dst[x] = 0xff000000u | ((uint32_t)ro << 16) | ((uint32_t)go << 8) | (uint32_t)bo;
        }
#endif
    }
}

static void tbc_quality_postprocess_band(fm_cvbs_demod_t *d, int active_h,
                                         int out_y0, int out_y1, int pp_y_lo, int pp_y_hi)
{
    if (active_h < 4 || active_h > CVBS_OUT_H_MAX) return;
    if (out_y0 < 0) out_y0 = 0;
    if (out_y1 > active_h) out_y1 = active_h;
    if (pp_y_lo < 0) pp_y_lo = 0;
    if (pp_y_hi > active_h) pp_y_hi = active_h;
    if (out_y1 <= out_y0) return;

    if (!s_prev_owner || (d != s_prev_owner && d->frames_completed > 0u)) {
        s_prev_owner = d;
        s_prev_valid_h = 0;
    }
    int save_tnr = (d == s_prev_owner) ? 1 : 0;
    int use_tnr  = (save_tnr && d->frames_completed > 0u && s_prev_valid_h == active_h) ? 1 : 0;

    /* Colour hold: rows of a band that lost its burst under a hold take the previous picture's chroma */
    if (use_tnr) {
        for (int y = pp_y_lo; y < pp_y_hi; y++) {
            if (!s_clr_keep[y]) continue;
            for (int x = 0; x < CVBS_OUT_W; x++) {
                s_pp_u[y][PP_PAD + x] = s_prev_u[y][x];
                s_pp_v[y][PP_PAD + x] = s_prev_v[y][x];
            }
        }
    }

    /* Clamp left/right borders on overlap rows outside [out_y0..out_y1) too */
    for (int y = pp_y_lo; y < out_y0; y++) {
        uint8_t *py = &s_pp_y[y][PP_PAD], *pu = &s_pp_u[y][PP_PAD], *pv = &s_pp_v[y][PP_PAD];
        py[-1] = py[0]; py[CVBS_OUT_W] = py[CVBS_OUT_W - 1];
        pu[-1] = pu[0]; pu[CVBS_OUT_W] = pu[CVBS_OUT_W - 1];
        pv[-1] = pv[0]; pv[CVBS_OUT_W] = pv[CVBS_OUT_W - 1];
    }
    for (int y = out_y1; y < pp_y_hi; y++) {
        uint8_t *py = &s_pp_y[y][PP_PAD], *pu = &s_pp_u[y][PP_PAD], *pv = &s_pp_v[y][PP_PAD];
        py[-1] = py[0]; py[CVBS_OUT_W] = py[CVBS_OUT_W - 1];
        pu[-1] = pu[0]; pu[CVBS_OUT_W] = pu[CVBS_OUT_W - 1];
        pv[-1] = pv[0]; pv[CVBS_OUT_W] = pv[CVBS_OUT_W - 1];
    }

    tbc_pp_ctx_t pctx = { d, active_h, out_y0, pp_y_lo, pp_y_hi, use_tnr, save_tnr, d->pq_ly, d->pq_lc, d->pq_fc };
    int span = out_y1 - out_y0;
    if (d->parfor && span >= 24) {
        d->parfor(span, tbc_pp_chaos_slice, &pctx);
        d->parfor(span, tbc_pp_yuv_slice,   &pctx);
    } else {
        tbc_pp_chaos_slice(0, span, 0, &pctx);
        tbc_pp_yuv_slice(0, span, 0, &pctx);
    }
    if (save_tnr && out_y1 >= active_h) s_prev_valid_h = active_h;
}

static void tbc_quality_postprocess(fm_cvbs_demod_t *d, int active_h)
{
    tbc_quality_postprocess_band(d, active_h, 0, active_h, 0, active_h);
}

/* NTSC field parity. The broad V-sync pulses start on a line edge in one field (A) and mid-line in
 * the other (B). With the origin convention of the full-field TBC (grid-aligned; first broad pulse at
 * +4.0 lines in field A, +3.5 lines in field B, measured on live captures) consecutive field origins are
 * 263 lines apart from A to B and 262 from B to A, never 262.5: a 262.5 step puts every other field's
 * predicted H-sync grid half a line off. */
static float tbc_halfline_low(const int8_t *bb, uint32_t count, int sign, int32_t thr4,
                              double t0, double hL, int dstep)
{
    const int p0 = (int)(t0 + 0.5), n = (int)hL;
    int low = 0, tot = 0;
    if (p0 < 0) return -1.0f;
    for (int k = 0; k + 4 < n; k += dstep) {
        const int p = p0 + k;
        if (p + 4 > (int)count) break;
        int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
        if (v4 < thr4) low++;
        tot++;
    }
    return tot ? ((float)low / (float)tot) : -1.0f;
}

/* Lines from the NTSC field origin v to the next field's origin: 263 after A, 262 after B, 262.5 if unclear. */
static double tbc_ntsc_next_lines(const int8_t *bb, uint32_t count, int sign, float sync_thr,
                                  double v, double L, int dstep)
{
    const int32_t thr4 = (int32_t)(sync_thr * 4.0f);
    const float b35 = tbc_halfline_low(bb, count, sign, thr4, v + 3.5 * L, 0.5 * L, dstep);
    const float b65 = tbc_halfline_low(bb, count, sign, thr4, v + 6.5 * L, 0.5 * L, dstep);
    if (b35 > 0.5f && b65 >= 0.0f && b65 < 0.35f) return 262.0;
    if (b65 > 0.5f && b35 >= 0.0f && b35 < 0.35f) return 263.0;
    return 262.5;
}

/* Lines from the PAL field origin v to the next field's origin: the broad pulses start 2.5 lines after
 * the origin in the field followed by 312 lines and 3.0 lines after it in the one followed by 313
 * (see tbc_field_origin_from_vs), so the half lines at +2.5 and +5.0 tell them apart. 312.5 if unclear. */
static double tbc_pal_next_lines(const int8_t *bb, uint32_t count, int sign, float sync_thr,
                                 double v, double L, int dstep)
{
    const int32_t thr4 = (int32_t)(sync_thr * 4.0f);
    const float b25 = tbc_halfline_low(bb, count, sign, thr4, v + 2.5 * L, 0.5 * L, dstep);
    const float b50 = tbc_halfline_low(bb, count, sign, thr4, v + 5.0 * L, 0.5 * L, dstep);
    if (b25 > 0.5f && b50 >= 0.0f && b50 < 0.35f) return 312.0;
    if (b50 > 0.5f && b25 >= 0.0f && b25 < 0.35f) return 313.0;
    return 312.5;
}

/* H-sync phase in the blanking lines after an NTSC broad-pulse start s_vs: 0 = field A (H-syncs on
 * s_vs + k*L), 1 = field B (on s_vs + k*L + L/2), -1 = unclear or out of data (*out_diff = hits A - B). */
static int tbc_ntsc_field_b(const int8_t *bb, uint32_t count, int sign, float sync_thr, float fs,
                            double s_vs, double L, int *out_diff)
{
    const double hL = 0.5 * L;
    const int hp0 = (int)(0.9f * fs * 1e-6f), hp1 = (int)(3.8f * fs * 1e-6f);
    int hit_a = 0, hit_b = 0, n_p = 0;
    for (int k = 7; k <= 14; k++) {
        const int pa = (int)(s_vs + (double)k * L + 0.5);
        const int pb = (int)(s_vs + (double)k * L + hL + 0.5);
        if (pa < 0 || pb + hp1 + 4 >= (int)count) break;
        for (int jj = hp0; jj < hp1; jj += 2) {
            if ((float)((int)bb[pa + jj] * sign) < sync_thr) hit_a++;
            if ((float)((int)bb[pb + jj] * sign) < sync_thr) hit_b++;
            n_p++;
        }
    }
    if (out_diff) *out_diff = hit_a - hit_b;
    if (n_p > 0 && hit_a > 2 * hit_b && 3 * hit_a > n_p) return 0;
    if (n_p > 0 && hit_b > 2 * hit_a && 3 * hit_b > n_p) return 1;
    return -1;
}

/* Sample-exact start of the first broad V-sync pulse near a coarse estimate s_c (+-1 half line): the first
 * low run of >= 0.45 half lines (equalizing pulses are ~0.07 half lines). Returns -1 if none. */
static double tbc_refine_broad_start(const int8_t *bb, uint32_t count, int sign, int32_t thr4, double s_c, double hL)
{
    int p0 = (int)(s_c - hL), p1 = (int)(s_c + hL);
    if (p0 < 0) p0 = 0;
    const int need = (int)(0.45 * hL);
    int run = 0, gap = 0, run_start = -1;
    for (int p = p0; p < p1 + need && p + 4 < (int)count; p++) {
        int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
        if (v4 < thr4) {
            if (run == 0) run_start = p;
            run++;
            gap = 0;
            if (run >= need) return (double)run_start + 1.5; /* 4-sample sum crosses ~1.5 samples early */
        } else if (run > 0 && ++gap <= 3) {
            run++;                                            /* tolerate a short noise spike */
        } else {
            run = 0;
            gap = 0;
        }
        if (run == 0 && p > p1) break;
    }
    return -1.0;
}

/* Length in half-line bins of a broad-pulse run starting at h (a single dip bin inside is tolerated). */
static int tbc_broad_run_len(const float *hduty, int n_hb, int h, float *out_sum)
{
    float hsum = 0.0f;
    int len_h = 0, j = h;
    while (j < n_hb) {
        if (hduty[j] > 0.5f) { hsum += hduty[j]; len_h++; j++; }
        else if (j + 1 < n_hb && hduty[j + 1] > 0.5f && len_h < 5) { len_h++; j++; }
        else break;
    }
    if (out_sum) *out_sum = hsum;
    return len_h;
}

/* Field origin from a refined broad-pulse-run start and the field's H-sync phase (0 = H-syncs on the
 * broad start's line grid, 1 = half a line off), and the lines to the next field's origin. Both
 * standards interlace on a half line, so grid-aligned origins never step by 262.5 / 312.5: NTSC
 * alternates 263 / 262, PAL 312 / 313 (PAL offsets calibrated against the full-field origin on live
 * PAL captures, every field matched to < 0.01 line). A 312.5 step put every other PAL field's
 * H-sync grid half a line off, so none of its strips locked a line. */
static double tbc_field_origin_from_vs(int is_pal, double s_vs, double L, int field_b, double *out_next_lines)
{
    if (is_pal) {
        *out_next_lines = field_b ? 312.0 : 313.0;
        return s_vs - (field_b ? 2.5 : 3.0) * L;
    }
    *out_next_lines = field_b ? 262.0 : 263.0;
    return s_vs - (field_b ? 3.5 : 4.0) * L;
}

int fm_cvbs_find_field_origin_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                 double *out_v, double *out_next_lines, uint32_t *out_resume)
{
    if (out_resume) *out_resume = 0u;
    if (!d || !bb || !out_v || !out_next_lines || !out_resume) return -1;
    if (d->tbc_L_exact < 200.0) return -1;
    bb = rc_input(d, bb, count, 0);
    const int fo_is_pal = (d->detected_std == CVBS_STD_PAL);
    const double L     = d->tbc_L_exact, hL = 0.5 * L;
    const float  fs    = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    const int    sign  = d->invert_fm ? -1 : 1;
    const int    dstep = (fs < 10000000.0f) ? 8 : 16;
    const int32_t thr4 = (int32_t)(d->tbc_sync_thr * 4.0f);
    float hduty[1024];
    int n_hb = (int)((double)count / hL) - 1;
    if (n_hb > 1024) n_hb = 1024;
    if (n_hb < 16) return 0;
    for (int h = 0; h < n_hb; h++) hduty[h] = tbc_halfline_low(bb, count, sign, thr4, (double)h * hL, hL, dstep);
    for (int h = 2; h < n_hb; h++) {
        /* A run at the window start may be cut: needs a quiet bin among the two before it (the one right
         * before is often partly covered by the first broad pulse) */
        if (hduty[h] <= 0.5f) continue;
        const float q = (hduty[h - 1] < hduty[h - 2]) ? hduty[h - 1] : hduty[h - 2];
        if (q < 0.0f || q >= 0.35f) continue;
        int len_h = tbc_broad_run_len(hduty, n_hb, h, (float *)0);
        if (h + len_h >= n_hb) break;             /* run reaches the window end: wait for more data */
        if (len_h < 4 || len_h > 9) { h += len_h; continue; }
        const double s_vs = tbc_refine_broad_start(bb, count, sign, thr4, (double)h * hL, hL);
        if (s_vs < 0.0) { h += len_h; continue; }
        if (s_vs + 16.0 * L >= (double)count) {   /* H-phase lines not here yet */
            *out_resume = (s_vs > 2.0 * L) ? (uint32_t)(s_vs - 2.0 * L) : 0u;
            return 0;
        }
        int fb = tbc_ntsc_field_b(bb, count, sign, d->tbc_sync_thr, fs, s_vs, L, (int *)0);
        if (fb < 0) { h += len_h; continue; }
        *out_v = tbc_field_origin_from_vs(fo_is_pal, s_vs, L, fb, out_next_lines);
        return 1;
    }
    *out_resume = (count > (uint32_t)(8.0 * L)) ? (uint32_t)((double)count - 8.0 * L) : 0u;
    return 0;
}

static const int8_t *fm_cvbs_field_click_pairs(const int8_t *bb, uint32_t count);

int fm_cvbs_decode_field_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count)
{
    if (!d || !bb || count < 32768u) return 0;
    bb = rc_input(d, bb, count, 1);
    bb = fm_cvbs_field_click_pairs(bb, count);

    const float  fs      = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    const double fs_d    = (double)fs;
    const float  us_to_s = fs * 1e-6f;
    const int    sign    = d->invert_fm ? -1 : 1;

    /* 1. Global 256-bin histogram (stride 4) + quick FM click-rate estimate */
    uint32_t hist[256];
    for (int i = 0; i < 256; i++) hist[i] = 0u;
    uint32_t h_total = 0u;
    uint32_t click_hits = 0u, click_chk = 0u;
    for (uint32_t i = 4u; i + 4u < count; i += 4u) {
        int v = (int)bb[i] * sign;
        int b = v + 128;
        if (b < 0) b = 0; else if (b > 255) b = 255;
        hist[b]++;
        h_total++;
        if ((i & 4u) == 0u) {
            int vp = (int)bb[i - 1u] * sign;
            int vn = (int)bb[i + 1u] * sign;
            int dm = v - ((vp + vn) >> 1);
            if (dm > 58 || dm < -58) click_hits++;
            click_chk++;
        }
    }
    if (click_chk > 0u) {
        float cr = (float)click_hits / (float)click_chk;
        d->click_rate = 0.65f * d->click_rate + 0.35f * cr;
    }

    uint32_t t2  = (h_total * 2u)  / 100u;
    uint32_t t98 = (h_total * 98u) / 100u;
    uint32_t acc = 0u;
    float p2 = -64.0f, p98 = 64.0f;
    int got2 = 0, got98 = 0;
    for (int b = 0; b < 256; b++) {
        acc += hist[b];
        if (!got2  && acc >= t2)  { p2  = (float)(b - 128); got2  = 1; }
        if (!got98 && acc >= t98) { p98 = (float)(b - 128); got98 = 1; break; }
    }
    float span = p98 - p2;
    if (span < 18.0f) return 0;

    const float sync_thr = p2 + 0.18f * span;

    /* 2. Fast stride-4 block boxcar sync separator (4x fewer iterations on Cortex-A55!) */
    const int box_n = (fs < 10000000.0f) ? 8 : 16;
    const int32_t thr16 = (int32_t)(sync_thr * (float)box_n);
    const int min_hw = (int)(2.2f * us_to_s);
    const int max_hw = (int)(7.8f * us_to_s);

    float edges[TBC_MAX_EDGES];
    int n_edges = 0;

    if (box_n == 16) {
        int32_t blk[4];
        int32_t s16 = 0;
        for (int b = 0; b < 4; b++) {
            int p = b << 2;
            blk[b] = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
            s16 += blk[b];
        }
        int in_low = (s16 < thr16) ? 1 : 0;
        int low_start = 0;
        uint32_t bi = 0u;
        for (uint32_t i = 16u; i + 4u <= count; i += 4u) {
            int32_t b4 = ((int)bb[i] + (int)bb[i + 1u] + (int)bb[i + 2u] + (int)bb[i + 3u]) * sign;
            s16 += b4 - blk[bi];
            blk[bi] = b4;
            bi = (bi + 1u) & 3u;
            int is_low = (s16 < thr16) ? 1 : 0;
            if (__builtin_expect(is_low != in_low, 0)) {
                in_low = is_low;
                if (is_low) {
                    low_start = (int)i;
                } else {
                    int w = (int)i - low_start;
                    if (w >= min_hw && w <= max_hw && n_edges < TBC_MAX_EDGES) {
                        edges[n_edges++] = (float)(low_start - 6);
                    }
                }
            }
        }
    } else {
        int32_t b_prev = ((int)bb[0] + (int)bb[1] + (int)bb[2] + (int)bb[3]) * sign;
        int32_t b_cur  = ((int)bb[4] + (int)bb[5] + (int)bb[6] + (int)bb[7]) * sign;
        int32_t s16 = b_prev + b_cur;
        int in_low = (s16 < thr16) ? 1 : 0;
        int low_start = 0;
        for (uint32_t i = 8u; i + 4u <= count; i += 4u) {
            int32_t b4 = ((int)bb[i] + (int)bb[i + 1u] + (int)bb[i + 2u] + (int)bb[i + 3u]) * sign;
            s16 = b_cur + b4;
            b_cur = b4;
            int is_low = (s16 < thr16) ? 1 : 0;
            if (__builtin_expect(is_low != in_low, 0)) {
                in_low = is_low;
                if (is_low) {
                    low_start = (int)i;
                } else {
                    int w = (int)i - low_start;
                    if (w >= min_hw && w <= max_hw && n_edges < TBC_MAX_EDGES) {
                        edges[n_edges++] = (float)(low_start - 2);
                    }
                }
            }
        }
    }
    if (n_edges < 25) return 0;

    /* 3. Discontinuity-proof segmented circular-phase PAL vs NTSC consensus
     * Once standard is solidly locked (frames_completed >= 4), test the locked standard FIRST
     * and skip testing the opposite standard if R >= 0.72f (~2x faster!). Also caches winning
     * (L_init, ph_init, R) per segment so Step 4 skips the redundant 5x circular-phase loop! */
    const double L_pal_nom  = fs_d / 15625.0;
    const double L_ntsc_nom = fs_d / 15734.265734265734;

    int seg_sp[TBC_MAX_SEGS], seg_ep[TBC_MAX_SEGS], n_segp = 0;
    int seg_sn[TBC_MAX_SEGS], seg_en[TBC_MAX_SEGS], n_segn = 0;
    double seg_Lp[TBC_MAX_SEGS], seg_php[TBC_MAX_SEGS]; float seg_Rp[TBC_MAX_SEGS];
    double seg_Ln[TBC_MAX_SEGS], seg_phn[TBC_MAX_SEGS]; float seg_Rn[TBC_MAX_SEGS];
    float Rp = -1.0f, Rn = -1.0f;

    if (d->force_std == CVBS_STD_PAL) {
        Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
    } else if (d->force_std == CVBS_STD_NTSC) {
        Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
    } else if (d->frames_completed >= 4u && d->detected_std == CVBS_STD_PAL) {
        Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
        if (Rp < 0.72f)
            Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
    } else if (d->frames_completed >= 4u && d->detected_std == CVBS_STD_NTSC) {
        Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
        if (Rn < 0.72f)
            Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
    } else {
        Rp = tbc_eval_segmented_R(edges, n_edges, L_pal_nom, seg_sp, seg_ep, &n_segp, seg_Lp, seg_php, seg_Rp);
        Rn = tbc_eval_segmented_R(edges, n_edges, L_ntsc_nom, seg_sn, seg_en, &n_segn, seg_Ln, seg_phn, seg_Rn);
    }

    int is_pal;
    float best_R;
    int *seg_s, *seg_e, n_raw_segs;
    double *seg_L_arr, *seg_ph_arr;
    float  *seg_R_arr;
    if (d->force_std == CVBS_STD_PAL) {
        is_pal = 1; best_R = Rp; seg_s = seg_sp; seg_e = seg_ep; n_raw_segs = n_segp;
        seg_L_arr = seg_Lp; seg_ph_arr = seg_php; seg_R_arr = seg_Rp;
    } else if (d->force_std == CVBS_STD_NTSC) {
        is_pal = 0; best_R = Rn; seg_s = seg_sn; seg_e = seg_en; n_raw_segs = n_segn;
        seg_L_arr = seg_Ln; seg_ph_arr = seg_phn; seg_R_arr = seg_Rn;
    } else {
        float tie = (d->detected_std == CVBS_STD_PAL) ? 0.015f : -0.015f;
        if (Rp + tie >= Rn) {
            is_pal = 1; best_R = Rp; seg_s = seg_sp; seg_e = seg_ep; n_raw_segs = n_segp;
            seg_L_arr = seg_Lp; seg_ph_arr = seg_php; seg_R_arr = seg_Rp;
        } else {
            is_pal = 0; best_R = Rn; seg_s = seg_sn; seg_e = seg_en; n_raw_segs = n_segn;
            seg_L_arr = seg_Ln; seg_ph_arr = seg_phn; seg_R_arr = seg_Rn;
        }
    }
    if (best_R < 0.36f) return 0;

    const double L_nom     = is_pal ? L_pal_nom : L_ntsc_nom;
    const int field_lines  = is_pal ? 312 : 262;
    const int active_h     = is_pal ? 288 : 240;

    /* 4. Per-segment 2-pass OLS flywheel fit & LM1881 broad V-sync scan */
    tbc_seg_t segs[TBC_MAX_SEGS];
    int n_vsegs = 0;
    const int act_off0 = (int)(14.0f * us_to_s);
    const int act_off1 = (int)(58.0f * us_to_s);
    const int32_t thr4 = (int32_t)(sync_thr * 4.0f);

    for (int rs = 0; rs < n_raw_segs; rs++) {
        int s0 = seg_s[rs], s1 = seg_e[rs];
        int len = s1 - s0;
        if (len < 18) continue;

        float  br      = seg_R_arr[rs];
        double L_init  = seg_L_arr[rs];
        double ph_init = seg_ph_arr[rs];
        if (br < 0.40f) continue;

        double t_phase = (ph_init >= 0.0 ? ph_init : ph_init + TWO_PI_D) * L_init / TWO_PI_D;
        double t0 = t_phase;
        double L_exact = L_init;
        int n_inl = 0;

        for (int pass = 0; pass < 2; pass++) {
            double max_res = (pass == 0) ? (0.06 * L_init) : 18.0;
            double s_1 = 0.0, s_n = 0.0, s_nn = 0.0, s_e = 0.0, s_ne = 0.0;
            int cnt = 0;
            for (int k = s0; k < s1; k++) {
                double e = (double)edges[k];
                double nd = (e - t0) / L_exact;
                int ni = (nd >= 0.0) ? (int)(nd + 0.5) : (int)(nd - 0.5);
                double res = e - (t0 + (double)ni * L_exact);
                if (res < 0.0) res = -res;
                if (res < max_res) {
                    double nf = (double)ni;
                    s_1  += 1.0; s_n += nf; s_nn += nf * nf; s_e += e; s_ne += nf * e;
                    cnt++;
                }
            }
            double denom = s_1 * s_nn - s_n * s_n;
            if (cnt < 16 || denom <= 1e-6) {
                if (pass == 0) { n_inl = 0; break; }
                break;
            }
            L_exact = (s_1 * s_ne - s_n * s_e) / denom;
            t0      = (s_e - L_exact * s_n) / s_1;
            n_inl   = cnt;
        }
        if (n_inl < 16 || L_exact < L_nom * 0.985 || L_exact > L_nom * 1.015) continue;

        /* Strict segment sample bounds: NEVER straddle a hardware DMA pause!
         * Also prevent seg[rs] from swallowing a post-pause V-sync gap before edges[s1]. */
        double blo = 24.0;
        if (rs > 0) {
            double prev_end = (double)edges[s0 - 1] + 1.2 * L_exact;
            double cur_beg  = (double)edges[s0] - 16.0;
            /* If a V-sync gap (> 3 lines) sits right before edges[s0], let seg[rs] scan up to
             * 8 lines before edges[s0] (but never crossing prev_end) to catch that V-sync! */
            if (cur_beg - prev_end > 3.0 * L_exact) {
                double vs_look = (double)edges[s0] - 8.5 * L_exact;
                blo = (vs_look > prev_end) ? vs_look : prev_end;
            } else {
                blo = cur_beg;
            }
        }
        double bhi = (double)count - 24.0;
        if (rs < n_raw_segs - 1) {
            /* Stop strictly BEFORE the last pre-pause edge's active video so no rendered line
             * ever straddles the 6 ms hardware DMA pause boundary (eliminates chroma rainbow seam). */
            double lim_next = (double)edges[s1] - L_exact - 16.0;
            double lim_last = (double)edges[s1 - 1] - 16.0;
            bhi = (lim_next < lim_last) ? lim_next : lim_last;
            if (bhi < blo + 2.0 * L_exact) bhi = (double)edges[s1 - 1] + 16.0;
        }
        if (blo < 24.0) blo = 24.0;
        if (bhi > (double)count - 24.0) bhi = (double)count - 24.0;

        while (t0 < blo) t0 += L_exact;
        while (t0 - L_exact >= blo) t0 -= L_exact;
        int n_lines = (int)((bhi - t0) / L_exact);
        if (n_lines > TBC_MAX_LINES) n_lines = TBC_MAX_LINES;
        if (n_lines < 16) continue;

        tbc_seg_t *sg = &segs[n_vsegs++];
        sg->edge_s   = s0;
        sg->edge_e   = s1;
        sg->bound_lo = blo;
        sg->bound_hi = bhi;
        sg->t0       = t0;
        sg->L_exact  = L_exact;
        sg->n_lines  = n_lines;
        sg->best_R   = br;
        sg->vs_sum   = 0.0f;
        sg->vs_cent  = 0.0f;
        sg->has_vs   = 0;
        sg->has_orig = 0;
        sg->vs_orig  = 0;

        /* Fast stride-16/8 LM1881 broad-pulse duty scan stored in sg->duty[] (reused in render!) */
        float *duty = sg->duty;
        const int iL = (int)(L_exact + 0.5);
        const int dstep = (fs < 10000000.0f) ? 8 : 16;
        for (int m = 0; m < n_lines; m++) {
            int p0 = (int)(t0 + (double)m * L_exact + 0.5);
            int low_cnt = 0, tot_cnt = 0;
            for (int k = 0; k + 4 < iL && p0 + k + 4 < (int)count; k += dstep) {
                int p = p0 + k;
                int32_t v4 = ((int)bb[p] + (int)bb[p + 1] + (int)bb[p + 2] + (int)bb[p + 3]) * sign;
                if (v4 < thr4) low_cnt++;
                tot_cnt++;
            }
            duty[m] = (tot_cnt > 0) ? ((float)low_cnt / (float)tot_cnt) : 0.0f;
        }

        float best_vsum = 0.0f, best_vcent = 0.0f;
        int best_vlen = 0;
        for (int m = 0; m < n_lines; m++) {
            if (duty[m] > 0.30f) {
                float vsum = 0.0f, wsum = 0.0f;
                int len_v = 0, j = m;
                while (j < n_lines) {
                    if (duty[j] > 0.30f) {
                        vsum += duty[j]; wsum += (float)j * duty[j]; len_v++; j++;
                    } else if (j + 1 < n_lines && duty[j + 1] > 0.30f && len_v < 6) {
                        len_v++; j++;
                    } else {
                        break;
                    }
                }
                if (len_v <= 10 && vsum > best_vsum) {
                    best_vsum  = vsum;
                    best_vcent = wsum / (vsum + 1e-6f);
                    best_vlen  = len_v;
                }
                m = j;
            }
        }
        if (best_vsum >= 0.45f && best_vlen >= 1) {
            /* Center between even-field (.18) and odd-field (.82) broad-pulse duty centroids
             * so interlaced odd/even fields align to the EXACT same 0.0 px vertical line! */
            float vs_nom_cent = is_pal ? 3.50f : 4.50f;
            float orig_f = best_vcent - vs_nom_cent;
            sg->vs_sum   = best_vsum;
            sg->vs_cent  = best_vcent;
            sg->has_vs   = 1;
            sg->has_orig = 1;
            sg->vs_orig  = (orig_f >= 0.0f) ? (int)(orig_f + 0.5f) : (int)(orig_f - 0.5f);
            sg->min_dark_sum = 0.0f;
            sg->dark_orig    = 0;
        } else {
            /* Dark-VBI fallback per segment (computed ONLY when broad V-sync was not seen!) */
            float act_mean[TBC_MAX_LINES];
            for (int m = 0; m < n_lines; m++) {
                int p0 = (int)(t0 + (double)m * L_exact + 0.5);
                int32_t asum = 0; int acnt = 0;
                for (int k = act_off0; k < act_off1 && k < iL && p0 + k < (int)count; k += 16) {
                    asum += (int)bb[p0 + k] * sign;
                    acnt++;
                }
                act_mean[m] = (acnt > 0) ? ((float)asum / (float)acnt) : 0.0f;
            }
            int span_m = (n_lines < field_lines) ? n_lines : field_lines;
            int dark_w = is_pal ? 22 : 19;
            if (dark_w > span_m) dark_w = span_m;
            float min_dark = 1e9f;
            int min_start = 0;
            for (int s = 0; s < span_m; s++) {
                float acc_d = 0.0f;
                for (int k = 0; k < dark_w; k++) acc_d += act_mean[(s + k) % span_m];
                if (acc_d < min_dark) { min_dark = acc_d; min_start = s; }
            }
            sg->min_dark_sum = min_dark;
            sg->dark_orig    = min_start;
        }
    }

    if (n_vsegs == 0) return 0;

    /* Anchor primary V-sync segment; if none had broad V-sync, fall back to longest segment's dark VBI */
    int primary_s = -1;
    float best_vsum_all = 0.0f;
    for (int s = 0; s < n_vsegs; s++) {
        if (segs[s].has_vs && segs[s].vs_sum > best_vsum_all) {
            best_vsum_all = segs[s].vs_sum;
            primary_s = s;
        }
    }
    int vs_found = 0;
    if (primary_s >= 0) {
        vs_found = 1;
        d->vsync_count++;
    } else {
        int max_l = -1;
        for (int s = 0; s < n_vsegs; s++) {
            if (segs[s].n_lines > max_l) { max_l = segs[s].n_lines; primary_s = s; }
        }
        segs[primary_s].has_orig = 1;
        segs[primary_s].vs_orig  = segs[primary_s].dark_orig;
    }

    /* Propagate exact vertical origin across verified Sparrow2 6.0000 ms (92,160-sample) DMA pauses!
     * Across a 6.000 ms pause, (dt_buf + k*0.006*fs) / L_exact hits an EXACT integer within +-0.003 lines! */
    const double pause_6ms = fs_d * 0.006;
    for (int s = primary_s + 1; s < n_vsegs; s++) {
        if (segs[s].has_orig || !segs[s - 1].has_orig) continue;
        double L_avg   = 0.5 * (segs[s - 1].L_exact + segs[s].L_exact);
        double t_end_a = segs[s - 1].t0 + (double)(segs[s - 1].n_lines - 1) * segs[s - 1].L_exact;
        double dt_buf  = segs[s].t0 - t_end_a;
        for (int kp = 1; kp <= 2; kp++) {
            double dl_f = (dt_buf + (double)kp * pause_6ms) / L_avg;
            int    dl_i = (dl_f >= 0.0) ? (int)(dl_f + 0.5) : (int)(dl_f - 0.5);
            double err  = dl_f - (double)dl_i;
            if (err < 0.0) err = -err;
            if (err < 0.06) {
                int fl_b0 = (segs[s - 1].n_lines - 1 - segs[s - 1].vs_orig + dl_i) % field_lines;
                if (fl_b0 < 0) fl_b0 += field_lines;
                segs[s].vs_orig  = (-fl_b0) % field_lines;
                if (segs[s].vs_orig < 0) segs[s].vs_orig += field_lines;
                segs[s].has_orig = 1;
                break;
            }
        }
    }
    for (int s = primary_s - 1; s >= 0; s--) {
        if (segs[s].has_orig || !segs[s + 1].has_orig) continue;
        double L_avg   = 0.5 * (segs[s].L_exact + segs[s + 1].L_exact);
        double t_end_a = segs[s].t0 + (double)(segs[s].n_lines - 1) * segs[s].L_exact;
        double dt_buf  = segs[s + 1].t0 - t_end_a;
        for (int kp = 1; kp <= 2; kp++) {
            double dl_f = (dt_buf + (double)kp * pause_6ms) / L_avg;
            int    dl_i = (dl_f >= 0.0) ? (int)(dl_f + 0.5) : (int)(dl_f - 0.5);
            double err  = dl_f - (double)dl_i;
            if (err < 0.0) err = -err;
            if (err < 0.06) {
                int fl_a_last = (0 - segs[s + 1].vs_orig - dl_i) % field_lines;
                if (fl_a_last < 0) fl_a_last += field_lines;
                segs[s].vs_orig  = (segs[s].n_lines - 1 - fl_a_last) % field_lines;
                if (segs[s].vs_orig < 0) segs[s].vs_orig += field_lines;
                segs[s].has_orig = 1;
                break;
            }
        }
    }

    /* Update demod metadata */
    d->detected_std      = is_pal ? CVBS_STD_PAL : CVBS_STD_NTSC;
    d->nom_line_samples  = (float)segs[primary_s].L_exact;
    d->meas_line_samples = (float)segs[primary_s].L_exact;
    d->out_h             = active_h;

    /* 5. Render primary V-sync segment FIRST, then any verified 6.000 ms-aligned sibling segments! */
    uint8_t row_written[CVBS_OUT_H_MAX];
    for (int y = 0; y < active_h; y++) row_written[y] = 0u;

    uint32_t total_locked = 0u;
    uint32_t total_color_lines = 0u;
    int      any_color_ok = 0;
    float    max_u_amp = 0.0f;
    float    prim_sh = span * 0.2857f, prim_blank = sync_thr + 0.5f * prim_sh;

    tbc_render_segment_band(d, bb, count, sign, is_pal, span, sync_thr,
                            &segs[primary_s], segs[primary_s].duty,
                            0, active_h, 0, row_written,
                            &total_locked, &total_color_lines, &any_color_ok, &max_u_amp,
                            &prim_sh, &prim_blank, (double *)0, (double *)0);

    for (int s = 0; s < n_vsegs; s++) {
        if (s == primary_s || !segs[s].has_orig) continue;
        tbc_render_segment_band(d, bb, count, sign, is_pal, span, sync_thr,
                                &segs[s], segs[s].duty,
                                0, active_h, 0, row_written,
                                &total_locked, &total_color_lines, &any_color_ok, &max_u_amp,
                                (float *)0, (float *)0, (double *)0, (double *)0);
    }

    if (total_locked < 20u) return 0;

    /* Fill 1..3-row narrow missing gaps using causal 2D median from [top, left, bottom/top-left];
     * leave >= 4-row gaps retaining crisp previous-field pixels from d->fb[]. */
    if (d->video_mode == CVBS_VMODE_QUALITY) {
        int y = 0;
        while (y < active_h) {
            if (row_written[y]) { y++; continue; }
            int gap_s = y;
            while (y < active_h && !row_written[y]) y++;
            int gap_len = y - gap_s;
            if (gap_len <= 3) {
                const int has_top = (gap_s > 0) ? 1 : 0;
                const int has_bot = (y < active_h) ? 1 : 0;
                if (has_top || has_bot) {
                    const uint8_t *by = has_bot ? &s_pp_y[y][PP_PAD] : (const uint8_t *)0;
                    const uint8_t *bu = has_bot ? &s_pp_u[y][PP_PAD] : (const uint8_t *)0;
                    const uint8_t *bv = has_bot ? &s_pp_v[y][PP_PAD] : (const uint8_t *)0;
                    for (int gy = gap_s; gy < y; gy++) {
                        const uint8_t *ty = (gy > 0) ? &s_pp_y[gy - 1][PP_PAD] : by;
                        const uint8_t *tu = (gy > 0) ? &s_pp_u[gy - 1][PP_PAD] : bu;
                        const uint8_t *tv = (gy > 0) ? &s_pp_v[gy - 1][PP_PAD] : bv;
                        uint8_t *dy = &s_pp_y[gy][PP_PAD];
                        uint8_t *du = &s_pp_u[gy][PP_PAD];
                        uint8_t *dv = &s_pp_v[gy][PP_PAD];
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            int yt = ty[x], yl = (x > 0) ? dy[x - 1] : yt, y3 = has_bot ? by[x] : ((x > 0) ? ty[x - 1] : yt);
                            int ut = tu[x], ul = (x > 0) ? du[x - 1] : ut, u3 = has_bot ? bu[x] : ((x > 0) ? tu[x - 1] : ut);
                            int vt = tv[x], vl = (x > 0) ? dv[x - 1] : vt, v3 = has_bot ? bv[x] : ((x > 0) ? tv[x - 1] : vt);
                            dy[x] = (uint8_t)median3i(yt, yl, y3);
                            du[x] = (uint8_t)median3i(ut, ul, u3);
                            dv[x] = (uint8_t)median3i(vt, vl, v3);
                        }
                    }
                }
            } else {
                /* >= 4-row gap: unpack previous-field crisp pixels into planar Y/U/V */
                for (int gy = gap_s; gy < y; gy++) {
                    tbc_unpack_row_argb_to_yuv(&d->fb[gy * CVBS_OUT_W], gy);
                }
            }
        }
        tbc_quality_postprocess(d, active_h);
    } else {
        int y = 0;
        while (y < active_h) {
            if (row_written[y]) { y++; continue; }
            int gap_s = y;
            while (y < active_h && !row_written[y]) y++;
            int gap_len = y - gap_s;
            if (gap_len <= 3) {
                const int has_top = (gap_s > 0) ? 1 : 0;
                const int has_bot = (y < active_h) ? 1 : 0;
                if (has_top || has_bot) {
                    const uint32_t *bot_row = has_bot ? &d->fb[y * CVBS_OUT_W] : (const uint32_t *)0;
                    for (int gy = gap_s; gy < y; gy++) {
                        const uint32_t *top_row = (gy > 0) ? &d->fb[(gy - 1) * CVBS_OUT_W] : bot_row;
                        uint32_t *dst_row = &d->fb[gy * CVBS_OUT_W];
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            uint32_t pt  = top_row[x];
                            uint32_t pl  = (x > 0) ? dst_row[x - 1] : pt;
                            uint32_t p3  = has_bot ? bot_row[x] : ((x > 0) ? top_row[x - 1] : pt);
                            dst_row[x] = median3_argb(pt, pl, p3);
                        }
                    }
                }
            }
        }
    }

    d->hsync_count       += total_locked;
    d->color_lines_count += total_color_lines;
    d->color_locked       = any_color_ok;
    d->last_burst_amp     = max_u_amp * max_u_amp;
    d->frames_completed++;
    d->est_snr_db         = (float)vs_found * 10.0f + best_R * 20.0f;

    /* Export exact lock geometry for Streaming Rolling Half-Field TBC (v9.0) */
    d->tbc_L_exact        = segs[primary_s].L_exact;
    d->tbc_vsync_off      = segs[primary_s].t0 + (double)segs[primary_s].vs_orig * segs[primary_s].L_exact;
    d->tbc_sync_thr       = sync_thr;
    d->tbc_span           = span;
    d->tbc_frame_sync_h   = prim_sh;
    d->tbc_frame_blank    = prim_blank;
    d->tbc_best_R         = best_R;
    d->tbc_has_vsync      = (vs_found && n_vsegs == 1 && best_R >= 0.65f) ? 1 : 0;
    d->tbc_field_lines    = (d->detected_std == CVBS_STD_PAL)
                                ? tbc_pal_next_lines(bb, count, sign, sync_thr, d->tbc_vsync_off, d->tbc_L_exact,
                                                     (fs < 10000000.0f) ? 8 : 16)
                                : tbc_ntsc_next_lines(bb, count, sign, sync_thr, d->tbc_vsync_off, d->tbc_L_exact,
                                                      (fs < 10000000.0f) ? 8 : 16);
    return 1;
}

/* Streaming Rolling Multi-Strip Beam-Racing TBC decoder (AnalG3N v9.1):
 * Supports num_strips == 4 (quarter-field: ~5.0 ms PAL / ~4.17 ms NTSC capture wait!) and 2 (half-field).
 * Preserves full TBC burst coherence (+18 dB across 64..76 lines/strip), 2D PAL comb, zero strip seams
 * (2-line vertical overlap on top & bottom), solid black/white flash-frame immunity (anchors sync threshold
 * to measured back-porch & sync height!), and instant 1-field fallback on any 6.000 ms Sparrow2 DMA pause! */
/* Stateless outlier-gated 3-tap median FM-click declick for the int8 baseband.
 * The streaming path declicks per sample (despike_bb_sample); the strip path reads
 * the raw baseband, so this pre-pass gives it the same +/-pi impulse suppression
 * before sync and video are measured. Only an isolated sample far from the 3-tap
 * median is replaced, so clean FM video is left untouched. */
#ifndef CVBS_DECLICK_MAX
#define CVBS_DECLICK_MAX 400000u
#endif
/* Only a near-full-scale (+/-pi) excursion counts as a click; calibrated so the
 * repair is a provable 0.0% change on clean synthetic video (the sharp-edged
 * worst case), firing only on weak-link impulse noise. */
#ifndef CVBS_DECLICK_THR
#define CVBS_DECLICK_THR 100
#endif
static int8_t s_declick_buf[CVBS_DECLICK_MAX] __attribute__((aligned(16)));

/* A click of a weak FM signal throws the phase of one sample off and back: the discriminator gives a
 * step out and an equal step back on two neighbouring samples. Setting both to their mean puts that
 * phase sample midway between its neighbours, which takes the click out whole. A video edge is a step
 * one way and the colour carrier swings below the threshold, so both are left as they are. In place. */
#ifndef CVBS_PAIR_THR
#define CVBS_PAIR_THR 32
#endif
#ifndef CVBS_PAIR_MIN_RATE
#define CVBS_PAIR_MIN_RATE 4000u   /* act only from one pair in this many samples on: a weak signal */
#endif
static uint8_t s_pair_mask[CVBS_DECLICK_MAX + 8u] __attribute__((aligned(16)));

static inline int click_pair_test(const int8_t *x, uint32_t n)
{
    const int base = ((int)x[n - 1u] + (int)x[n + 2u]) >> 1;
    const int e1 = (int)x[n] - base, e2 = (int)x[n + 1u] - base;
    const int a1 = e1 < 0 ? -e1 : e1, a2 = e2 < 0 ? -e2 : e2, s = e1 + e2;
    const int as = s < 0 ? -s : s;
    return (a1 > CVBS_PAIR_THR) & (a2 > CVBS_PAIR_THR) & ((e1 ^ e2) < 0) & (as * 2 < a1 + a2);
}

/* Marks every n whose samples n and n+1 step out and back against x[n-1] and x[n+2]. */
static void click_pairs_mark(const int8_t *x, uint32_t count)
{
    uint32_t n = 1u;
    s_pair_mask[0] = 0u;
#if CVBS_HAS_NEON
    const int16x8_t thr = vdupq_n_s16(CVBS_PAIR_THR);
    const uint8x16_t one = vdupq_n_u8(1u);
    for (; n + 18u < count; n += 16u) {
        const int8x16_t xa = vld1q_s8(x + n - 1u), xb = vld1q_s8(x + n), xc = vld1q_s8(x + n + 1u), xd = vld1q_s8(x + n + 2u);
        uint8x8_t mh[2];
        for (int h = 0; h < 2; h++) {
            const int16x8_t a = h ? vmovl_high_s8(xa) : vmovl_s8(vget_low_s8(xa));
            const int16x8_t b = h ? vmovl_high_s8(xb) : vmovl_s8(vget_low_s8(xb));
            const int16x8_t c = h ? vmovl_high_s8(xc) : vmovl_s8(vget_low_s8(xc));
            const int16x8_t dd = h ? vmovl_high_s8(xd) : vmovl_s8(vget_low_s8(xd));
            const int16x8_t base = vhaddq_s16(a, dd);
            const int16x8_t e1 = vsubq_s16(b, base), e2 = vsubq_s16(c, base);
            const int16x8_t a1 = vabsq_s16(e1), a2 = vabsq_s16(e2), as = vabsq_s16(vaddq_s16(e1, e2));
            uint16x8_t m = vandq_u16(vcgtq_s16(a1, thr), vcgtq_s16(a2, thr));
            m = vandq_u16(m, vcltzq_s16(veorq_s16(e1, e2)));
            m = vandq_u16(m, vcltq_s16(vshlq_n_s16(as, 1), vaddq_s16(a1, a2)));
            mh[h] = vmovn_u16(m);
        }
        vst1q_u8(&s_pair_mask[n], vandq_u8(vcombine_u8(mh[0], mh[1]), one));
    }
#endif
    for (; n + 2u < count; n++) s_pair_mask[n] = (uint8_t)click_pair_test(x, n);
    for (n = (count > 2u ? count - 2u : 0u); n < count + 8u && n < CVBS_DECLICK_MAX + 8u; n++) s_pair_mask[n] = 0u;
}
/* a clean signal has next to none, so a sample of every eighth place decides: it is left exactly as it is */
static int click_pairs_wanted(const int8_t *x, uint32_t count)
{
    if (!CVBS_PAIR_THR || count < 4u || count > CVBS_DECLICK_MAX) return 0;
    uint32_t hits = 0u;
    for (uint32_t n = 1u; n + 2u < count; n += 8u) hits += (uint32_t)click_pair_test(x, n);
    if ((uint64_t)hits * 8u * CVBS_PAIR_MIN_RATE < (uint64_t)count) return 0;
    click_pairs_mark(x, count);
    return 1;
}
/* Sets each marked pair to its mean, from the mask click_pairs_wanted() left for these samples */
static void click_pairs_apply(int8_t *x, uint32_t count)
{
    for (uint32_t n = 0u; n + 2u < count; ) {
        uint64_t w;
        const uint8_t *mp = &s_pair_mask[n];
        w = (uint64_t)mp[0] | (uint64_t)mp[1] << 8 | (uint64_t)mp[2] << 16 | (uint64_t)mp[3] << 24 |
            (uint64_t)mp[4] << 32 | (uint64_t)mp[5] << 40 | (uint64_t)mp[6] << 48 | (uint64_t)mp[7] << 56;
        if (!w) { n += 8u; continue; }
        if (mp[0]) {
            const int mid = ((int)x[n] + (int)x[n + 1u]) >> 1;
            x[n] = (int8_t)mid;
            x[n + 1u] = (int8_t)mid;
            n += 2u;
        } else n++;
    }
}
static void fm_cvbs_click_pairs_i8(int8_t *x, uint32_t count)
{
    if (click_pairs_wanted(x, count)) click_pairs_apply(x, count);
}

/* Field path: the same click pairs out of a weak field, in a copy (the caller's samples stay as they are) */
static const int8_t *fm_cvbs_field_click_pairs(const int8_t *bb, uint32_t count)
{
    if (!click_pairs_wanted(bb, count)) return bb;
    for (uint32_t i = 0u; i < count; i++) s_declick_buf[i] = bb[i];
    click_pairs_apply(s_declick_buf, count);
    return s_declick_buf;
}

static void fm_cvbs_declick_i8(const int8_t *in, int8_t *out, uint32_t count)
{
    if (count == 0u) return;
    out[0] = in[0];
    for (uint32_t k = 1u; k + 1u < count; k++) {
        int a = in[k - 1u], b = in[k], c = in[k + 1u];
        int m = (a < b) ? ((b < c) ? b : (a < c ? c : a))
                        : ((a < c) ? a : (b < c ? c : b));
        int dv = b - m; if (dv < 0) dv = -dv;
        out[k] = (dv > CVBS_DECLICK_THR) ? (int8_t)m : (int8_t)b;
    }
    out[count - 1u] = in[count - 1u];
}

/* Row raster of the two field kinds. Measured on live PAL captures (line means of the raw baseband on
 * the grid-aligned origins, averaged per kind): the picture of the field followed by 313 lines sits
 * exactly one line later after its origin than the picture of the field followed by 312 lines. With
 * one common first line the whole picture stepped one row up and down at 25 Hz. Start that kind one
 * line later, so both kinds put the same picture row on the same output row. */
static inline int tbc_strip_row_lead(int is_pal, double field_lines)
{
    return (is_pal && field_lines > 312.5) ? 1 : 0;
}

int fm_cvbs_decode_strip_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                int strip_idx, int num_strips, double *io_vsync_rel)
{
    if (!d || !bb || !io_vsync_rel || count < 12288u) return 0;
    if ((num_strips != 2 && num_strips != 4 && num_strips != 6 && num_strips != 8) || strip_idx < 0 || strip_idx >= num_strips) return 0;
    if (d->tbc_L_exact < 200.0 || d->tbc_span < 18.0f) { d->strip_fail = 1; return 0; }
    bb = rc_input(d, bb, count, 1);
    PROF_T(ps0);

    const float  fs           = (float)(d->sample_rate_hz ? d->sample_rate_hz : 15360000u);
    const int    sign         = d->invert_fm ? -1 : 1;
    const int    is_pal       = (d->detected_std == CVBS_STD_PAL) ? 1 : 0;
    const int    field_lines  = is_pal ? 312 : 262;
    int          first_active = is_pal ? 23  : 20;   /* lines from the origin to output row 0 */
    int          row_lead     = 0;
    const int    active_h     = is_pal ? 288 : 240;
    const int    strip_h      = active_h / num_strips; /* 72 PAL / 60 NTSC (4-strip), 144/120 (2-strip) */
    const int    strip_y0     = strip_idx * strip_h;
    const int    is_last      = (strip_idx == num_strips - 1) ? 1 : 0;
    const int    strip_y1     = is_last ? active_h : ((strip_idx + 1) * strip_h);
    const double L_exact      = d->tbc_L_exact;
    const int    is_quality   = (d->video_mode == CVBS_VMODE_QUALITY) ? 1 : 0;

    /* Suppress +/-pi FM impulse clicks on the raw baseband before sync and video are
     * measured (the streaming path declicks per sample; the strip path had none). */
    if (count <= CVBS_DECLICK_MAX) {
        fm_cvbs_declick_i8(bb, s_declick_buf, count);
        fm_cvbs_click_pairs_i8(s_declick_buf, count);
        bb = s_declick_buf;
    }

    /* Quick stride-16 strip histogram + click-rate estimate.
     * Anchors span & sync_thr to measured (tbc_frame_blank, tbc_frame_sync_h) so even
     * 100% solid black or white quarter-strips (night ground / flash latency tests) NEVER lose lock! */
    uint32_t hist[256];
    for (int i = 0; i < 256; i++) hist[i] = 0u;
    uint32_t h_total = 0u, click_hits = 0u, click_chk = 0u;
    for (uint32_t i = 4u; i + 4u < count; i += 16u) {
        int v = (int)bb[i] * sign;
        int b = v + 128;
        if (b < 0) b = 0; else if (b > 255) b = 255;
        hist[b]++;
        h_total++;
        int vp = (int)bb[i - 1u] * sign;
        int vn = (int)bb[i + 1u] * sign;
        int dm = v - ((vp + vn) >> 1);
        if (dm > 58 || dm < -58) click_hits++;
        click_chk++;
    }
    if (click_chk > 0u) {
        float cr = (float)click_hits / (float)click_chk;
        d->click_rate = 0.78f * d->click_rate + 0.22f * cr;
    }
    uint32_t t2 = (h_total * 2u) / 100u, t98 = (h_total * 98u) / 100u, acc = 0u;
    float p2 = -64.0f, p98 = 64.0f;
    int got2 = 0, got98 = 0;
    for (int b = 0; b < 256; b++) {
        acc += hist[b];
        if (!got2  && acc >= t2)  { p2  = (float)(b - 128); got2  = 1; }
        if (!got98 && acc >= t98) { p98 = (float)(b - 128); got98 = 1; break; }
    }
    float sl_span = p98 - p2;
    if (sl_span < 10.0f) { d->strip_fail = 2; return 0; } /* Dead/flatline RF */

    float est_span_sh = d->tbc_frame_sync_h * 3.5f;
    if (est_span_sh < 18.0f) est_span_sh = d->tbc_span;
    float eff_sl_span = (sl_span > est_span_sh * 0.75f) ? sl_span : (est_span_sh * 0.75f);
    float span = 0.85f * d->tbc_span + 0.15f * eff_sl_span;
    /* Sync tip = blank - sync_h, span = 3.5*sync_h => sync_tip + 0.18*span == blank - 0.37*sync_h */
    float sh_thr = (d->tbc_frame_sync_h > 6.0f)
                       ? (d->tbc_frame_blank - 0.37f * d->tbc_frame_sync_h)
                       : (p2 + 0.18f * span);
    float sync_thr = 0.85f * d->tbc_sync_thr + 0.15f * sh_thr;

    double v_rel = *io_vsync_rel;
    tbc_seg_t seg;
    seg.edge_s = 0; seg.edge_e = 0;
    seg.bound_lo = 24.0; seg.bound_hi = (double)count - 24.0;
    seg.L_exact = L_exact;
    seg.best_R = d->tbc_best_R;
    seg.has_vs = 0; seg.has_orig = 1; seg.vs_sum = 0.0f; seg.vs_cent = 0.0f;
    seg.min_dark_sum = 0.0f; seg.dark_orig = 0;

    int ren_y0, ren_y1, y_min_valid, pp_y0, pp_y1, pp_lo, pp_hi;
    int need_active;
    const float *use_duty = (const float *)0;

    PROF_T(ps1);
    PROF_ADD(0, ps0, ps1);
    /* When the top strip's measured vertical sync is unreliable but the predicted origin
     * has earned trust, draw the band on that prediction instead of dropping the whole strip
     * (which flashes the top of the picture). Bounded, so a dead signal still falls back to
     * full recovery. */
    /* A hole the hook filled short moves everything after it by whole lines now and then: lines still
     * lock, but on the wrong rows. Only a measured V-sync puts the field back, so no coasting then. */
    if (d->hole_e > d->hole_s) d->hole_since_vs = 1;
    #define TOP_VS_COAST_OR_FAIL(code_, arg_)  do {                               \
            if (d->vcoast_trust >= 4 && d->vcoast_run < 2 && !d->hole_since_vs &&  \
                d->tbc_pred_field_lines > 250.0) {                                \
                v_rel = *io_vsync_rel;                                             \
                d->tbc_field_lines = d->tbc_pred_field_lines;                      \
                d->strip_pred = 1;                                                 \
                d->vcoast_run++;                                                   \
                goto top_vs_resolved;                                             \
            }                                                                      \
            d->strip_fail = (code_); d->strip_fail_arg = (arg_);                   \
            d->vcoast_trust = 0; d->vcoast_run = 0;                                \
            return 0;                                                              \
        } while (0)
    if (strip_idx == 0) {
        /* PAL's cadence is fixed (312 / 313 alternating), so it needs no learning. A caller that never
         * forecasts leaves the field at 0 (init); then the top strip continues the alternation from the
         * last measured field itself so the vertical coast still guards PAL. A forecasting caller writes
         * its prediction or -1 ("none now", e.g. after 6 predicted fields) and stays the authority. */
        if (is_pal && d->tbc_pred_field_lines == 0.0 && d->tbc_L_exact > 200.0 &&
            (d->tbc_field_lines == 312.0 || d->tbc_field_lines == 313.0))
            d->tbc_pred_field_lines = 625.0 - d->tbc_field_lines;
        /* Top Strip: scan lines [-5 .. +13] around predicted v_rel to verify & snap broad V-sync! */
        int pre_l = 5;
        int vs_meas_ok = 0;
        double scan_t0 = v_rel - (double)pre_l * L_exact;
        while (scan_t0 < 24.0) { scan_t0 += L_exact; pre_l--; }
        int n_vscan = 18;
        if (scan_t0 + (double)n_vscan * L_exact > (double)count - 24.0) { d->strip_fail = 3; return 0; }

        const int32_t thr4 = (int32_t)(sync_thr * 4.0f);
        const int dstep = (fs < 10000000.0f) ? 8 : 16;
        /* A DMA gap over the V-sync or the blanking lines after it: the origin cannot be measured, and
         * a gap that cuts the broad pulses short would move it by up to a line. The caller's flywheel
         * prediction is good to a few samples, so decode the lines outside the gap with it instead of
         * dropping the whole strip (which held the old top band in a third of all fields). */
        int vs_hidden = 0;
        d->strip_pred = 0;
        /* When a DMA gap sits over the V-sync region the origin cannot be measured, so coast on the
         * predicted cadence rather than attempt detection on corrupt samples. PAL fills in its fixed
         * cadence above, so this guards both standards (PAL's cadence is the steadier one). */
        if (d->hole_e > d->hole_s && d->tbc_pred_field_lines > 250.0 &&
            (double)d->hole_e > v_rel - 6.0 * L_exact && (double)d->hole_s < v_rel + 20.0 * L_exact)
            vs_hidden = 1;
        if (vs_hidden) {
            d->tbc_field_lines = d->tbc_pred_field_lines;
            d->strip_pred = 1;
        } else {
            /* Find the first broad V-sync pulse on a half-line grid (a prediction that is half a line off
             * still lands on half-line boundaries), then tell the two interlaced fields apart by the H-sync
             * phase in the blanking lines after it. See tbc_field_origin_from_vs. */
            const double hL = 0.5 * L_exact;
            const int n_hb = 2 * n_vscan;
            float hduty[48];
            for (int h = 0; h < n_hb; h++)
                hduty[h] = tbc_halfline_low(bb, count, sign, thr4, scan_t0 + (double)h * hL, hL, dstep);
            int best_h0 = -1;
            float best_hsum = 0.0f;
            for (int h = 0; h < n_hb; h++) {
                if (hduty[h] <= 0.5f) continue;
                float hsum;
                int len_h = tbc_broad_run_len(hduty, n_hb, h, &hsum);
                if (len_h >= 4 && len_h <= 9 && hsum > best_hsum) { best_hsum = hsum; best_h0 = h; }
                h += len_h;
            }
            if (best_h0 < 0) { TOP_VS_COAST_OR_FAIL(4, 0); }
            double s_vs = tbc_refine_broad_start(bb, count, sign, thr4, scan_t0 + (double)best_h0 * hL, hL);
            if (s_vs < 0.0) s_vs = scan_t0 + (double)best_h0 * hL;
            int hdiff = 0;
            const int field_b = tbc_ntsc_field_b(bb, count, sign, sync_thr, fs, s_vs, L_exact, &hdiff);
            if (field_b < 0) { TOP_VS_COAST_OR_FAIL(9, hdiff); }
            double next_lines = 0.0;
            const double v_new = tbc_field_origin_from_vs(is_pal, s_vs, L_exact, field_b, &next_lines);
            const double jump  = (v_new - v_rel) / L_exact;
            /* Reject wild jumps (> 4 lines) so a 6 ms DMA pause triggers full TBC recovery */
            if (jump < -4.6 || jump > 4.6) {
                TOP_VS_COAST_OR_FAIL(5, (int)(jump * 2.0));
            }
            v_rel = v_new;
            d->tbc_field_lines = next_lines;
            vs_meas_ok = 1;
        }
    top_vs_resolved:;
        /* A clean measured sync builds trust in the prediction for later coasting. */
        if (vs_meas_ok) { if (d->vcoast_trust < 8) d->vcoast_trust++; d->vcoast_run = 0; d->hole_since_vs = 0; }
        row_lead = tbc_strip_row_lead(is_pal, d->tbc_field_lines);
        first_active += row_lead;

        /* Render active lines [0 .. strip_y1 + 2] (extra 2 bottom rows for zero-seam post-proc/bilinear) */
        int last_y = is_quality ? (strip_y1 + 2) : strip_y1;
        if (last_y >= active_h) last_y = active_h - 1;
        double seg_t0 = v_rel + (double)first_active * L_exact;
        int n_l = last_y + 1;
        if (seg_t0 < 24.0 || seg_t0 + (double)n_l * L_exact > (double)count - 24.0) { d->strip_fail = 6; return 0; }

        seg.t0      = seg_t0;
        seg.n_lines = n_l;
        seg.vs_orig = -(first_active - row_lead);   /* the renderer counts rows from the common first line */
        seg.has_vs  = 1;

        ren_y0      = 0;
        ren_y1      = last_y + 1;
        y_min_valid = 0;
        pp_y0       = 0;
        pp_y1       = strip_y1 + 1; /* writes d->fb[0..strip_y1] so bilinear boundary row has exact fb[strip_y1]! */
        pp_lo       = 0;
        pp_hi       = ren_y1;
        need_active = strip_y1;
    } else {
        /* Middle or Bottom Strip: 2-line top overlap (strip_y0 - 2) + 2-line bottom overlap (if not last)
         * so 2D PAL comb & 3-tap vertical post-processing are 100% seamless across every strip boundary! */
        row_lead = tbc_strip_row_lead(is_pal, d->tbc_field_lines);
        first_active += row_lead;
        int start_y = (strip_y0 >= 2) ? (strip_y0 - 2) : 0;
        int last_y  = is_last ? (active_h - 1) : (is_quality ? (strip_y1 + 2) : strip_y1);
        if (last_y >= active_h) last_y = active_h - 1;
        double seg_t0 = v_rel + (double)(first_active + start_y) * L_exact;
        int n_l = last_y - start_y + 1;
        if (seg_t0 < 24.0 || seg_t0 + (double)n_l * L_exact > (double)count - 24.0) { d->strip_fail = 7; return 0; }

        seg.t0      = seg_t0;
        seg.n_lines = n_l;
        seg.vs_orig = -(first_active - row_lead + start_y);

        ren_y0      = is_quality ? start_y : strip_y0;
        ren_y1      = last_y + 1;
        y_min_valid = start_y;
        pp_y0       = strip_y0;
        pp_y1       = is_last ? active_h : (strip_y1 + 1);
        pp_lo       = start_y;
        pp_hi       = ren_y1;
        need_active = strip_y1 - strip_y0;
    }

    PROF_T(ps2);
    PROF_ADD(1, ps1, ps2);
    uint8_t row_written[CVBS_OUT_H_MAX];
    for (int y = 0; y < active_h; y++) row_written[y] = 0u;
    uint32_t total_locked = 0u, total_color_lines = 0u;
    int any_color_ok = 0;
    float max_u_amp = 0.0f;
    float sl_sh = d->tbc_frame_sync_h, sl_blank = d->tbc_frame_blank;
    double ols_t0 = seg.t0, ols_L = L_exact;

    tbc_render_segment_band(d, bb, count, sign, is_pal, span, sync_thr,
                            &seg, use_duty,
                            ren_y0, ren_y1, y_min_valid, row_written,
                            &total_locked, &total_color_lines, &any_color_ok, &max_u_amp,
                            &sl_sh, &sl_blank, &ols_t0, &ols_L);

    /* Require >= 65% clean H-sync lock across the strip (any 6 ms DMA pause drops below this -> full TBC!) */
    if (d->hole_e > d->hole_s) {
        /* lines inside a hole cannot lock: judge the strip on the lines that had RF data */
        int hl = 0;
        for (int m = 0; m < seg.n_lines; m++) {
            const double ls = seg.t0 + (double)m * L_exact;
            if (ls + L_exact > (double)d->hole_s && ls < (double)d->hole_e) hl++;
        }
        need_active -= hl;
        if (need_active < 6) { d->strip_fail = 8; d->strip_fail_arg = (int)total_locked; return 0; }
    }
    if ((int)total_locked < (need_active * 65) / 100) {
        /* The top strip carries the vertical-blanking lines, which never H-lock like active video,
         * so a strict 65% drops it in fields that are otherwise fine and freezes the top of the frame.
         * Once the origin has earned trust and the band is not near-dead, keep the band that was just
         * drawn on the predicted cadence instead of discarding it; a genuinely weak top (< 30% locked)
         * still hard-fails through to full recovery. */
        if (strip_idx == 0 && d->vcoast_trust >= 4 && !d->hole_since_vs && d->tbc_pred_field_lines > 250.0 &&
            (int)total_locked >= (need_active * 30) / 100) {
            d->strip_pred = 1;
        } else {
            d->strip_fail = 8; d->strip_fail_arg = (int)total_locked; return 0;
        }
    }
    PROF_T(ps3);

    /* Fill any 1..3-row isolated dropout gaps within the strip */
    if (is_quality) {
        int y = pp_lo;
        while (y < pp_hi) {
            if (row_written[y]) { y++; continue; }
            int gap_s = y;
            while (y < pp_hi && !row_written[y]) y++;
            int gap_len = y - gap_s;
            if (gap_len <= 3) {
                const int has_top = (gap_s > pp_lo) ? 1 : 0;
                const int has_bot = (y < pp_hi) ? 1 : 0;
                if (has_top || has_bot) {
                    const uint8_t *by = has_bot ? &s_pp_y[y][PP_PAD] : (const uint8_t *)0;
                    const uint8_t *bu = has_bot ? &s_pp_u[y][PP_PAD] : (const uint8_t *)0;
                    const uint8_t *bv = has_bot ? &s_pp_v[y][PP_PAD] : (const uint8_t *)0;
                    for (int gy = gap_s; gy < y; gy++) {
                        const uint8_t *ty = (gy > pp_lo) ? &s_pp_y[gy - 1][PP_PAD] : by;
                        const uint8_t *tu = (gy > pp_lo) ? &s_pp_u[gy - 1][PP_PAD] : bu;
                        const uint8_t *tv = (gy > pp_lo) ? &s_pp_v[gy - 1][PP_PAD] : bv;
                        uint8_t *dy = &s_pp_y[gy][PP_PAD];
                        uint8_t *du = &s_pp_u[gy][PP_PAD];
                        uint8_t *dv = &s_pp_v[gy][PP_PAD];
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            int yt = ty[x], yl = (x > 0) ? dy[x - 1] : yt, y3 = has_bot ? by[x] : ((x > 0) ? ty[x - 1] : yt);
                            int ut = tu[x], ul = (x > 0) ? du[x - 1] : ut, u3 = has_bot ? bu[x] : ((x > 0) ? tu[x - 1] : ut);
                            int vt = tv[x], vl = (x > 0) ? dv[x - 1] : vt, v3 = has_bot ? bv[x] : ((x > 0) ? tv[x - 1] : vt);
                            dy[x] = (uint8_t)median3i(yt, yl, y3);
                            du[x] = (uint8_t)median3i(ut, ul, u3);
                            dv[x] = (uint8_t)median3i(vt, vl, v3);
                        }
                    }
                }
            } else {
                for (int gy = gap_s; gy < y; gy++) tbc_unpack_row_argb_to_yuv(&d->fb[gy * CVBS_OUT_W], gy);
            }
        }
        PROF_T(pq0);
        tbc_quality_postprocess_band(d, active_h, pp_y0, pp_y1, pp_lo, pp_hi);
        PROF_T(pq1);
        PROF_ADD(5, pq0, pq1);
    } else {
        int y = pp_y0;
        while (y < pp_y1) {
            if (row_written[y]) { y++; continue; }
            int gap_s = y;
            while (y < pp_y1 && !row_written[y]) y++;
            if (y - gap_s <= 3) {
                const int has_top = (gap_s > pp_y0) ? 1 : 0;
                const int has_bot = (y < pp_y1) ? 1 : 0;
                if (has_top || has_bot) {
                    const uint32_t *bot_row = has_bot ? &d->fb[y * CVBS_OUT_W] : (const uint32_t *)0;
                    for (int gy = gap_s; gy < y; gy++) {
                        const uint32_t *top_row = (gy > pp_y0) ? &d->fb[(gy - 1) * CVBS_OUT_W] : bot_row;
                        uint32_t *dst_row = &d->fb[gy * CVBS_OUT_W];
                        for (int x = 0; x < CVBS_OUT_W; x++) {
                            uint32_t pt = top_row[x];
                            uint32_t pl = (x > 0) ? dst_row[x - 1] : pt;
                            uint32_t p3 = has_bot ? bot_row[x] : ((x > 0) ? top_row[x - 1] : pt);
                            dst_row[x] = median3_argb(pt, pl, p3);
                        }
                    }
                }
            }
        }
    }

    PROF_T(ps4);
    PROF_ADD(6, ps0, ps4);
    PROF_ADD(7, ps3, ps4);
    /* Refine sub-sample phase & crystal L_exact gently from OLS fit */
    double l_alpha = (num_strips >= 8) ? 0.06 : (num_strips == 6) ? 0.08 : (num_strips == 4) ? 0.12 : 0.20; /* same time constant per field */
    double new_L = (1.0 - l_alpha) * L_exact + l_alpha * ols_L;
    d->tbc_L_exact        = new_L;
    d->nom_line_samples   = (float)new_L;
    d->meas_line_samples  = (float)new_L;
    d->tbc_sync_thr       = sync_thr;
    d->tbc_span           = span;
    d->tbc_frame_sync_h   = 0.75f * d->tbc_frame_sync_h + 0.25f * sl_sh;
    d->tbc_frame_blank    = 0.75f * d->tbc_frame_blank  + 0.25f * sl_blank;
    d->out_h              = active_h;

    if (strip_idx == 0) {
        /* Exact sub-sample V-sync origin from OLS fit of active lines [0..strip_y1] */
        *io_vsync_rel = ols_t0 - (double)first_active * new_L;
        d->vsync_count++;
    } else if (is_last) {
        d->frames_completed++;
    }
    d->hsync_count       += total_locked;
    d->color_lines_count += total_color_lines;
    d->color_locked       = any_color_ok;
    if (max_u_amp > 0.0f) d->last_burst_amp = max_u_amp * max_u_amp;
    (void)field_lines;
    #undef TOP_VS_COAST_OR_FAIL
    return 1;
}

int fm_cvbs_decode_slice_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                int slice_idx, double *io_vsync_rel)
{
    return fm_cvbs_decode_strip_tbc_i8(d, bb, count, slice_idx, 2, io_vsync_rel);
}

#if !CVBS_HAS_NEON
static inline uint32_t blend_argb_q8(uint32_t a, uint32_t b, uint32_t f)
{
    uint32_t ia = 256u - f;
    uint32_t rb = (((a & 0x00ff00ffu) * ia + (b & 0x00ff00ffu) * f) >> 8) & 0x00ff00ffu;
    uint32_t g  = (((a & 0x0000ff00u) * ia + (b & 0x0000ff00u) * f) >> 8) & 0x0000ff00u;
    return 0xff000000u | rb | g;
}
#endif

typedef struct {
    const fm_cvbs_demod_t *d;
    uint32_t *dst_argb;
    int dst_stride_px;
    int aspect_16_9;
    int src_h;
    int use_bilinear;
    int y_base;
    int yoff_q8;
} blit_ctx_t;

#if CVBS_HAS_NEON
static inline uint32x4_t neon_blend_u32x4(uint32x4_t a32, uint32x4_t b32, uint8x8_t v_ia, uint8x8_t v_f)
{
    uint8x16_t a16 = vreinterpretq_u8_u32(a32);
    uint8x16_t b16 = vreinterpretq_u8_u32(b32);
    uint16x8_t lo  = vmlal_u8(vmull_u8(vget_low_u8(a16),  v_ia), vget_low_u8(b16),  v_f);
    uint16x8_t hi  = vmlal_u8(vmull_u8(vget_high_u8(a16), v_ia), vget_high_u8(b16), v_f);
    return vreinterpretq_u32_u8(vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)));
}
#endif

/* output rows at the top that stay black: the interlace shift (blit_yoff_q8) would let the first picture
 * line show in one field and not the other, a flickering line at the top edge */
#define CVBS_TOP_BLANK 3

static void blit_640x360_slice(int rel_y0, int rel_y1, int slice_id, void *vctx)
{
    (void)slice_id;
    const blit_ctx_t *c = (const blit_ctx_t *)vctx;
    const fm_cvbs_demod_t *d = c->d;
    const int src_h = c->src_h;
    const int use_bilinear = c->use_bilinear;
    const int y0 = c->y_base + rel_y0;
    const int y1 = c->y_base + rel_y1;

    if (c->aspect_16_9) {
        for (int y = y0; y < y1; y++) {
            uint32_t *__restrict__ dst = &c->dst_argb[y * c->dst_stride_px];
            if (y < CVBS_TOP_BLANK) {   /* the field shift moves the top edge by a line: keep it black */
                for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = 0xff000000u;
                continue;
            }
            if (use_bilinear) {
                int sy_i = (y * (src_h - 1) * 256) / 359 + c->yoff_q8;   /* + interlace field offset */
                if (sy_i < 0) sy_i = 0; else if (sy_i > (src_h - 1) * 256) sy_i = (src_h - 1) * 256;
                uint32_t sy_q8 = (uint32_t)sy_i;
                int sy0 = (int)(sy_q8 >> 8);
                int sy1 = (sy0 + 1 < src_h) ? (sy0 + 1) : sy0;
                uint32_t frac = sy_q8 & 0xffu;
                const uint32_t *__restrict__ s0 = &d->fb[sy0 * CVBS_OUT_W];
                const uint32_t *__restrict__ s1 = &d->fb[sy1 * CVBS_OUT_W];
                if (frac == 0u) {
                    for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = s0[x];
                } else {
#if CVBS_HAS_NEON
                    uint8x8_t v_f  = vdup_n_u8((uint8_t)frac);
                    uint8x8_t v_ia = vdup_n_u8((uint8_t)(256u - frac));
                    const uint8_t *p0 = (const uint8_t *)s0;
                    const uint8_t *p1 = (const uint8_t *)s1;
                    uint8_t *pd = (uint8_t *)dst;
                    for (int b = 0; b < CVBS_OUT_W * 4; b += 16) {
                        uint8x16_t a16 = vld1q_u8(p0 + b);
                        uint8x16_t b16 = vld1q_u8(p1 + b);
                        uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(a16),  v_ia), vget_low_u8(b16),  v_f);
                        uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(a16), v_ia), vget_high_u8(b16), v_f);
                        vst1q_u8(pd + b, vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)));
                    }
#else
                    for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = blend_argb_q8(s0[x], s1[x], frac);
#endif
                }
            } else {
                int sy = (y * src_h) / 360;
                if (sy >= src_h) sy = src_h - 1;
                const uint32_t *src = &d->fb[sy * CVBS_OUT_W];
                for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = src[x];
            }
        }
    } else {
        /* 4:3 native FPV (480x360 centered, pillarboxed at x=[0..80) & [560..640)):
         * Exact 4:3 horizontal mapping x=3k+{0,1,2} <- sx=4k+{0,1,2} via NEON vld4q_u32 -> vst3q_u32
         * (16 src px -> 12 dst px per iteration, ZERO integer divisions -> ~15x faster on Cortex-A55!) */
        const int draw_w = 480;
        const int x0     = (CVBS_OUT_W - draw_w) / 2; /* 80 */
        for (int y = y0; y < y1; y++) {
            uint32_t *__restrict__ dst = &c->dst_argb[y * c->dst_stride_px];
            if (y < CVBS_TOP_BLANK) {   /* the field shift moves the top edge by a line: keep it black */
                for (int x = 0; x < CVBS_OUT_W; x++) dst[x] = 0xff000000u;
                continue;
            }
            for (int x = 0; x < x0; x++) dst[x] = 0xff000000u;
            uint32_t *__restrict__ mid = dst + x0;
            if (use_bilinear) {
                int sy_i = (y * (src_h - 1) * 256) / 359 + c->yoff_q8;   /* + interlace field offset */
                if (sy_i < 0) sy_i = 0; else if (sy_i > (src_h - 1) * 256) sy_i = (src_h - 1) * 256;
                uint32_t sy_q8 = (uint32_t)sy_i;
                int sy0 = (int)(sy_q8 >> 8);
                int sy1 = (sy0 + 1 < src_h) ? (sy0 + 1) : sy0;
                uint32_t frac = sy_q8 & 0xffu;
                const uint32_t *__restrict__ s0 = &d->fb[sy0 * CVBS_OUT_W];
                const uint32_t *__restrict__ s1 = &d->fb[sy1 * CVBS_OUT_W];
                if (frac == 0u) {
#if CVBS_HAS_NEON
                    for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 16, dx += 12) {
                        uint32x4x4_t a = vld4q_u32(s0 + sx);
                        uint32x4x3_t o = {{ a.val[0], a.val[1], a.val[2] }};
                        vst3q_u32(mid + dx, o);
                    }
#else
                    for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 4, dx += 3) {
                        mid[dx + 0] = s0[sx + 0];
                        mid[dx + 1] = s0[sx + 1];
                        mid[dx + 2] = s0[sx + 2];
                    }
#endif
                } else {
#if CVBS_HAS_NEON
                    uint8x8_t v_f  = vdup_n_u8((uint8_t)frac);
                    uint8x8_t v_ia = vdup_n_u8((uint8_t)(256u - frac));
                    for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 16, dx += 12) {
                        uint32x4x4_t a = vld4q_u32(s0 + sx);
                        uint32x4x4_t b = vld4q_u32(s1 + sx);
                        uint32x4x3_t o = {{
                            neon_blend_u32x4(a.val[0], b.val[0], v_ia, v_f),
                            neon_blend_u32x4(a.val[1], b.val[1], v_ia, v_f),
                            neon_blend_u32x4(a.val[2], b.val[2], v_ia, v_f)
                        }};
                        vst3q_u32(mid + dx, o);
                    }
#else
                    for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 4, dx += 3) {
                        mid[dx + 0] = blend_argb_q8(s0[sx + 0], s1[sx + 0], frac);
                        mid[dx + 1] = blend_argb_q8(s0[sx + 1], s1[sx + 1], frac);
                        mid[dx + 2] = blend_argb_q8(s0[sx + 2], s1[sx + 2], frac);
                    }
#endif
                }
            } else {
                int sy = (y * src_h) / 360;
                if (sy >= src_h) sy = src_h - 1;
                const uint32_t *__restrict__ src = &d->fb[sy * CVBS_OUT_W];
#if CVBS_HAS_NEON
                for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 16, dx += 12) {
                    uint32x4x4_t a = vld4q_u32(src + sx);
                    uint32x4x3_t o = {{ a.val[0], a.val[1], a.val[2] }};
                    vst3q_u32(mid + dx, o);
                }
#else
                for (int sx = 0, dx = 0; sx < CVBS_OUT_W; sx += 4, dx += 3) {
                    mid[dx + 0] = src[sx + 0];
                    mid[dx + 1] = src[sx + 1];
                    mid[dx + 2] = src[sx + 2];
                }
#endif
            }
            for (int x = x0 + draw_w; x < CVBS_OUT_W; x++) dst[x] = 0xff000000u;
        }
    }
}

void fm_cvbs_blit_band_640x360_aspect(const fm_cvbs_demod_t *d, uint32_t *dst_argb,
                                      int dst_stride_px, int aspect_16_9,
                                      int dst_y0, int dst_y1)
{
    if (dst_y0 < 0) dst_y0 = 0;
    if (dst_y1 > 360) dst_y1 = 360;
    if (dst_y1 <= dst_y0) return;
    blit_ctx_t bctx;
    bctx.d = d;
    bctx.dst_argb = dst_argb;
    bctx.dst_stride_px = dst_stride_px;
    bctx.aspect_16_9 = aspect_16_9;
    bctx.src_h = d->out_h > 0 ? d->out_h : 240;
    bctx.use_bilinear = (d->video_mode != CVBS_VMODE_RAW_CLR) ? 1 : 0;
    bctx.y_base = dst_y0;
    bctx.yoff_q8 = d->blit_yoff_q8;
    int span = dst_y1 - dst_y0;
    if (d->parfor && span >= 24) {
        d->parfor(span, blit_640x360_slice, &bctx);
    } else {
        blit_640x360_slice(0, span, 0, &bctx);
    }
}

void fm_cvbs_blit_640x360_aspect(const fm_cvbs_demod_t *d, uint32_t *dst_argb,
                                 int dst_stride_px, int aspect_16_9)
{
    fm_cvbs_blit_band_640x360_aspect(d, dst_argb, dst_stride_px, aspect_16_9, 0, 360);
}

void fm_cvbs_blit_640x360(const fm_cvbs_demod_t *d, uint32_t *dst_argb, int dst_stride_px)
{
    fm_cvbs_blit_640x360_aspect(d, dst_argb, dst_stride_px, 1);
}

/* Upstream AP FM-S8 route compatibility alias (127 codes == pi rad/sample). */
int fm_cvbs_process_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count)
{
    return fm_cvbs_process_bb_i8(d, phase, count);
}

const char *fm_cvbs_build_tag(void) { return dj_prov_build(); }
