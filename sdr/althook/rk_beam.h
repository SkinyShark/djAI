/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Beam-raced VIDEO0 stripe ring, freestanding camera/panel clock estimators,
 * integer (h, v) OLED panel timing factorization, and non-latching per-field
 * stripe deadline recovery with 30-field outlier-immune phase pacing.
 *
 * Panel timing & phase-pacing concepts informed by upstream PR #84
 * (mods/analog/view/pace.h & screen.c, AGPL-3.0-or-later).
 */
#ifndef RK_BEAM_H
#define RK_BEAM_H

#include <stdint.h>

#define RK_BEAM_WIDTH              640u
#define RK_BEAM_ROWS               8u
#define RK_BEAM_SLOTS              16u
#define RK_BEAM_PANEL_W            1920u
#define RK_BEAM_PANEL_ROWS         1080u
#define RK_BEAM_PIXEL_KHZ          237600u
#define RK_BEAM_BLANK_ROWS         16u

/* Write-window safety margins (microseconds) */
#define RK_BEAM_MIN_LEAD_US        1600u
#define RK_BEAM_ACTIVE_LEAD_US     600u
#define RK_BEAM_POST_FLUSH_LEAD_US 250u
#define RK_BEAM_MAX_START_LEAD_US  6500u
#define RK_BEAM_AFTER_US           1300u

/* Panel (h, v) factorization bounds on Goggles 3 237.6 MHz pixel clock */
#define RK_BEAM_NTSC_H_NOM         3465u
#define RK_BEAM_NTSC_V_NOM         1144u
#define RK_BEAM_V_MIN              1112u
#define RK_BEAM_V_MAX              1320u
#define RK_BEAM_SLOWER_PPM         2.0e-6

/* 30-field windowed pacing & bounded re-sync policy */
#define RK_BEAM_WINDOW_FIELDS      30u
#define RK_BEAM_AIM_LEAD_US        1600
#define RK_BEAM_HEALTHY_MIN_US     250
#define RK_BEAM_HEALTHY_MAX_US     6500
#define RK_BEAM_INIT_OK_MIN_US     600
#define RK_BEAM_INIT_OK_MAX_US     4500
#define RK_BEAM_BAD_WINDOWS_MAX    3u
#define RK_BEAM_MAX_PANEL_SYNCS    3u
#define RK_BEAM_LONG_WINDOWS       600u

/* Skew & camera rate estimator limits */
#define RK_BEAM_MAX_SKEW_PPM_X100  20000   /* +/- 200.00 ppm crystal bound */
#define RK_BEAM_MAX_WARM_PPM_X100  2500u   /* <= 25.00 ppm thermal warm-up */
#define RK_BEAM_RATE_PAIRS         60u     /* 60 two-field pairs (~2-2.4 s) */

struct rk_beam_stripe {
    uint32_t field;
    uint16_t row, height;
    int32_t vshift;                 /* field parity, quarter field lines (rk_cvbs_line.vshift) */
    uint64_t ready_us;
    uint8_t y[RK_BEAM_WIDTH * RK_BEAM_ROWS];
    uint8_t uv[RK_BEAM_WIDTH * (RK_BEAM_ROWS / 2u)];
};

/* One decoder producer and one VIDEO0 consumer. A full ring drops incoming
 * work. Bytes remain immutable until the consumer advances read. */
struct rk_beam_ring {
    uint32_t enabled, write, read, overflow, invalid_field;
    uint32_t shown, misses, reset;
    uint32_t late_stripes, panel_syncs, panel_hz_milli;
    int32_t  lead_us;
    uint32_t field_ns, warm_ppm_x100;
    int32_t  skew_ppm_x100;
    struct rk_beam_stripe stripe[RK_BEAM_SLOTS];
};

static inline double rk_beam_absd(double x)
{
    return x < 0.0 ? -x : x;
}

static inline struct rk_beam_stripe *rk_beam_reserve(struct rk_beam_ring *ring)
{
    uint32_t w = ring->write;
    if (w - __atomic_load_n(&ring->read, __ATOMIC_ACQUIRE) == RK_BEAM_SLOTS) {
        __atomic_fetch_add(&ring->overflow, 1u, __ATOMIC_RELAXED);
        return 0;
    }
    return &ring->stripe[w % RK_BEAM_SLOTS];
}

static inline void rk_beam_submit(struct rk_beam_ring *ring)
{
    __atomic_store_n(&ring->write, ring->write + 1u, __ATOMIC_RELEASE);
}

static inline const struct rk_beam_stripe *rk_beam_peek(struct rk_beam_ring *ring)
{
    uint32_t r = ring->read;
    return __atomic_load_n(&ring->write, __ATOMIC_ACQUIRE) == r ? 0 : &ring->stripe[r % RK_BEAM_SLOTS];
}

static inline void rk_beam_consume(struct rk_beam_ring *ring)
{
    __atomic_store_n(&ring->read, ring->read + 1u, __ATOMIC_RELEASE);
}

struct rk_beam_clock {
    uint64_t edge_us;
    uint32_t period_us, total_rows, blank_rows;
};

static inline int rk_beam_clock_matches(const struct rk_beam_clock *clock, unsigned height)
{
    if (height != 240u && height != 288u) return 0;
    uint32_t want = height == 288u ? 20000u : 16683u;
    return clock->edge_us && clock->total_rows >= RK_BEAM_PANEL_ROWS &&
           clock->blank_rows + RK_BEAM_PANEL_ROWS <= clock->total_rows &&
           clock->period_us + 180u >= want && clock->period_us <= want + 180u;
}

static inline uint64_t rk_beam_row_time(const struct rk_beam_clock *clock,
                                        uint64_t edge, unsigned row)
{
    return edge + (uint64_t)(clock->blank_rows + row) * clock->period_us / clock->total_rows;
}

/* Compare one fixed refresh for the entire field. Writes must fall after the
 * last affected row of the previous scan and before the first of this scan. */
static inline int rk_beam_can_write_lead(const struct rk_beam_clock *clock, uint64_t edge,
                                         uint64_t now, unsigned first, unsigned end,
                                         uint32_t min_lead_us)
{
    if (!clock->period_us || !clock->total_rows || first >= end ||
        end > RK_BEAM_PANEL_ROWS || edge < clock->period_us ||
        now < clock->edge_us || now - clock->edge_us > 2u * clock->period_us)
        return 0;
    uint64_t previous_end = rk_beam_row_time(clock, edge - clock->period_us, end);
    uint64_t deadline = rk_beam_row_time(clock, edge, first);
    return now >= previous_end + RK_BEAM_AFTER_US &&
           now + min_lead_us <= deadline;
}

static inline int rk_beam_can_write(const struct rk_beam_clock *clock, uint64_t edge,
                                    uint64_t now, unsigned first, unsigned end)
{
    return rk_beam_can_write_lead(clock, edge, now, first, end, RK_BEAM_MIN_LEAD_US);
}

static inline uint64_t rk_beam_target_window(const struct rk_beam_clock *clock, uint64_t now,
                                             unsigned first, unsigned end,
                                             uint32_t min_lead_us, uint32_t max_start_lead_us)
{
    if (now < clock->edge_us || !clock->period_us || !clock->total_rows) return 0;
    uint64_t edge = clock->edge_us + (now - clock->edge_us) / clock->period_us * clock->period_us;
    for (unsigned i = 0; i < 2; i++, edge += clock->period_us) {
        if (rk_beam_can_write_lead(clock, edge, now, first, end, min_lead_us) &&
            rk_beam_row_time(clock, edge, first) <= now + max_start_lead_us)
            return edge;
    }
    return 0;
}

static inline uint64_t rk_beam_target(const struct rk_beam_clock *clock, uint64_t now,
                                      unsigned first, unsigned end)
{
    return rk_beam_target_window(clock, now, first, end,
                                 RK_BEAM_MIN_LEAD_US, RK_BEAM_MAX_START_LEAD_US);
}

/* Microseconds from `now_us` until the panel next scans `panel_row` (0..period_us-1). */
static inline uint32_t rk_beam_wait_us(const struct rk_beam_clock *clock,
                                       unsigned panel_row, uint64_t now_us)
{
    if (!clock->period_us || !clock->total_rows || !clock->edge_us) return 0u;
    uint64_t row_off = (uint64_t)(clock->blank_rows + panel_row) * clock->period_us / clock->total_rows;
    int64_t d = (int64_t)(clock->edge_us + row_off) - (int64_t)now_us;
    int64_t T = (int64_t)clock->period_us;
    int64_t m = d % T;
    if (m < 0) m += T;
    return (uint32_t)m;
}

/* ---- 1. Radio-to-Panel Clock Skew Estimator (freestanding, zero libm) ----
 * Uses minimum arrival delay per 1 s bucket to filter USB bulk scheduling jitter,
 * banking linear-regression segments across sample discontinuities. */
struct rk_beam_skew {
    double prior_skew;
    double prior_weight;
    double sxx, sxy;
    double n, x, y, xx, xy;
    double samples_us, t0_us, bucket_us, best_late_us;
};

static inline void rk_beam_skew_init(struct rk_beam_skew *k, int32_t prior_ppm_x100)
{
    *k = (struct rk_beam_skew){0};
    k->prior_skew = (double)prior_ppm_x100 * 1.0e-8;
    k->prior_weight = 2.0;
}

static inline void rk_beam_skew_gap(struct rk_beam_skew *k)
{
    if (k->n > 1.0) {
        k->sxx += k->xx - (k->x * k->x) / k->n;
        k->sxy += k->xy - (k->x * k->y) / k->n;
    }
    k->n = k->x = k->y = k->xx = k->xy = 0.0;
    k->samples_us = 0.0;
    k->t0_us = 0.0;
}

/* Feed `dur_us` of contiguous radio samples received at monotonic `rx_us`.
 * Returns 1 once per completed 1-second bucket. */
static inline int rk_beam_skew_add(struct rk_beam_skew *k, double dur_us, double rx_us)
{
    if (dur_us <= 0.0 || rx_us <= 0.0) return 0;
    if (k->t0_us == 0.0) {
        k->t0_us = rx_us;
        k->bucket_us = rx_us;
        k->best_late_us = 1.0e18;
        k->samples_us = 0.0;
        return 0;
    }
    k->samples_us += dur_us;
    double late = rx_us - k->t0_us - k->samples_us;
    if (late < k->best_late_us) k->best_late_us = late;
    if (rx_us - k->bucket_us < 1.0e6) return 0;

    double sec = (k->bucket_us - k->t0_us) * 1.0e-6 + 0.5;
    k->n += 1.0;
    k->x += sec;
    k->y += k->best_late_us;
    k->xx += sec * sec;
    k->xy += sec * k->best_late_us;
    k->bucket_us = rx_us;
    k->best_late_us = 1.0e18;
    return 1;
}

static inline int32_t rk_beam_skew_ppm_x100(const struct rk_beam_skew *k)
{
    double sxx = k->sxx + (k->n > 1.0 ? (k->xx - (k->x * k->x) / k->n) : 0.0);
    double sxy = k->sxy + (k->n > 1.0 ? (k->xy - (k->x * k->y) / k->n) : 0.0);
    double denom = k->prior_weight + sxx;
    if (denom <= 1.0e-9) return 0;
    double skew = (k->prior_skew * k->prior_weight + sxy * 1.0e-6) / denom;
    double scaled = skew * 1.0e8;
    if (scaled > (double)RK_BEAM_MAX_SKEW_PPM_X100) return RK_BEAM_MAX_SKEW_PPM_X100;
    if (scaled < -(double)RK_BEAM_MAX_SKEW_PPM_X100) return -RK_BEAM_MAX_SKEW_PPM_X100;
    return (int32_t)(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

/* ---- 2. Two-Field Camera Cadence & Thermal Warm-Up Estimator ----
 * Measures exact 2-field pairs (625.0 lines PAL / 525.0 lines NTSC, cancelling 0.5H interlace)
 * in radio samples and predicts remaining thermal warm-up drift (TAU ~ 26 s). */
struct rk_beam_rate {
    double   pairs[RK_BEAM_RATE_PAIRS];
    double   prev_origin[2];
    uint32_t count;
    uint8_t  have_origins;
    uint8_t  is_pal;
};

static inline void rk_beam_rate_reset(struct rk_beam_rate *r)
{
    *r = (struct rk_beam_rate){0};
}

static inline int rk_beam_rate_add_field(struct rk_beam_rate *r, double origin_samples,
                                         int is_pal, uint32_t sample_rate_hz,
                                         uint32_t *out_field_ns, uint32_t *out_warm_ppm_x100)
{
    if (!sample_rate_hz) return 0;
    if (r->have_origins && r->is_pal != (uint8_t)(is_pal != 0))
        rk_beam_rate_reset(r);
    r->is_pal = (uint8_t)(is_pal != 0);

    double nom_line = (double)sample_rate_hz / (is_pal ? 15625.0 : 15734.2657);
    double nom_pair = (is_pal ? 625.0 : 525.0) * nom_line;

    if (r->have_origins >= 2u) {
        double d = origin_samples - r->prev_origin[0];
        if (rk_beam_absd(d / nom_pair - 1.0) < 0.005) {
            r->pairs[r->count % RK_BEAM_RATE_PAIRS] = d;
            r->count++;
        } else if (d < 0.0 || d > 4.0 * nom_pair) {
            /* Stream jumped across multiple missed fields: re-seed 2-field history */
            r->prev_origin[0] = origin_samples;
            r->have_origins = 1u;
            return 0;
        }
    } else {
        r->have_origins++;
    }
    r->prev_origin[0] = r->prev_origin[1];
    r->prev_origin[1] = origin_samples;

    /* Produce an estimate as soon as >= 16 pairs (~0.55 s) exist, refining up to 60 pairs */
    uint32_t n = r->count < RK_BEAM_RATE_PAIRS ? r->count : RK_BEAM_RATE_PAIRS;
    if (n < 16u) return 0;

    double sorted[RK_BEAM_RATE_PAIRS];
    uint32_t base = r->count > n ? (r->count - n) : 0u;
    for (uint32_t i = 0; i < n; i++) {
        double val = r->pairs[(base + i) % RK_BEAM_RATE_PAIRS];
        uint32_t k = i;
        while (k > 0u && sorted[k - 1u] > val) {
            sorted[k] = sorted[k - 1u];
            k--;
        }
        sorted[k] = val;
    }

    uint32_t q0 = n / 4u, q1 = (n * 3u) / 4u;
    double sum = 0.0;
    for (uint32_t i = q0; i < q1; i++) sum += sorted[i];
    double mid = sum / (double)(q1 - q0);

    /* Estimate warm-up slope once we have a full window of 60 pairs */
    double warm = 0.0;
    if (n >= RK_BEAM_RATE_PAIRS) {
        double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0, cnt = 0.0;
        for (uint32_t i = 0; i < n; i++) {
            double d = r->pairs[(base + i) % RK_BEAM_RATE_PAIRS] - mid;
            if (rk_beam_absd(d) > 8.0) continue;
            cnt += 1.0;
            sx += (double)i;
            sy += d;
            sxx += (double)i * (double)i;
            sxy += (double)i * d;
        }
        double denom = cnt * sxx - sx * sx;
        if (cnt > (double)(n / 2u) && denom > 1.0e-6) {
            double slope = (cnt * sxy - sx * sy) / denom; /* samples per field */
            double fps = is_pal ? 50.0 : 59.94;
            warm = slope * fps * 26.0 / mid;
            if (warm < 0.0) warm = 0.0;
            if (warm > (double)RK_BEAM_MAX_WARM_PPM_X100 * 1.0e-8)
                warm = (double)RK_BEAM_MAX_WARM_PPM_X100 * 1.0e-8;
        }
    }

    double field_ns_f = (mid * 0.5) * 1.0e9 / (double)sample_rate_hz;
    if (out_field_ns) *out_field_ns = (uint32_t)(field_ns_f + 0.5);
    if (out_warm_ppm_x100) *out_warm_ppm_x100 = (uint32_t)(warm * 1.0e8 + 0.5);
    return 1;
}

/* ---- 3. Integer (h, v) Panel Timing Factorization (237,600 kHz pixel clock) ----
 * Picks (h, v) with v in [1112..1320] so h * v / 237.6 us matches the camera field period
 * within a few ppm (biased +2 ppm slower so incoming scanlines drift slightly earlier rather
 * than into the active beam) while matching active vertical scan speed. */
static inline int rk_beam_choose_timing(unsigned height, uint32_t field_ns,
                                        int32_t skew_ppm_x100, uint32_t warm_ppm_x100,
                                        uint32_t *out_h, uint32_t *out_v)
{
    if (height != 240u && height != 288u) return 0;
    const int is_pal = (height == 288u);
    uint32_t min_ns = is_pal ? 19000000u : 15800000u;
    uint32_t max_ns = is_pal ? 21000000u : 17600000u;
    uint32_t nom_ns = is_pal ? 20000000u : 16683333u;
    if (field_ns < min_ns || field_ns > max_ns) field_ns = nom_ns;
    if (skew_ppm_x100 > RK_BEAM_MAX_SKEW_PPM_X100) skew_ppm_x100 = RK_BEAM_MAX_SKEW_PPM_X100;
    if (skew_ppm_x100 < -RK_BEAM_MAX_SKEW_PPM_X100) skew_ppm_x100 = -RK_BEAM_MAX_SKEW_PPM_X100;
    if (warm_ppm_x100 > RK_BEAM_MAX_WARM_PPM_X100) warm_ppm_x100 = RK_BEAM_MAX_WARM_PPM_X100;

    double field_us = (double)field_ns * 1.0e-3;
    double skew = (double)skew_ppm_x100 * 1.0e-8;
    double warm = (double)warm_ppm_x100 * 1.0e-8;
    double pixels_per_us = (double)RK_BEAM_PIXEL_KHZ * 1.0e-3; /* 237.6 px/us */
    double want_px = field_us * pixels_per_us * (1.0 + skew) * (1.0 + warm + RK_BEAM_SLOWER_PPM);
    double in_row_us = (is_pal ? (288.0 * 64.0) : (240.0 * 63.555556)) / (double)RK_BEAM_PANEL_ROWS;

    double best_cost = 1.0e30;
    uint32_t best_h = RK_BEAM_NTSC_H_NOM, best_v = RK_BEAM_NTSC_V_NOM;
    for (uint32_t v = RK_BEAM_V_MIN; v <= RK_BEAM_V_MAX; v++) {
        /* ceil(want_px / v) guarantees panel period >= want_px (never faster than camera) */
        uint32_t h = (uint32_t)(want_px / (double)v);
        if ((double)h * (double)v < want_px) h++;
        if (h <= RK_BEAM_PANEL_W + 164u || h > 65535u) continue;
        double prod = (double)h * (double)v;
        double rel_err = prod / want_px - 1.0;
        double row_diff = rk_beam_absd((double)h / pixels_per_us - in_row_us);
        double cost = rel_err * 150.0e6 + row_diff * ((double)RK_BEAM_PANEL_ROWS * 0.5);
        if (cost < best_cost) {
            best_cost = cost;
            best_h = h;
            best_v = v;
        }
    }
    if (out_h) *out_h = best_h;
    if (out_v) *out_v = best_v;
    return 1;
}

/* ---- 4. Non-Latching Per-Field Recovery & 30-Field Windowed Phase Pacer ----
 *  - A single late stripe aborts ONLY the remainder of that field (no permanent disarm!).
 *  - Phase health is evaluated every 30 fields using `least[2]` (3rd-worst field),
 *    so 1-2 isolated OS-jitter fields in a 30-field window never trigger a blink or fallback.
 *  - Requests a VSync phase alignment when 3 consecutive windows drift out of bounds,
 *    falling back to whole-field mode only after exhausting RK_BEAM_MAX_PANEL_SYNCS. */
struct rk_beam_pacer {
    int32_t  window_leads[RK_BEAM_WINDOW_FIELDS];
    uint32_t window_count;
    int32_t  cur_min_lead;
    int      cur_has_obs;
    int32_t  last_third_lead;
    uint32_t phase_shift_us;      /* desired +delta_us shift of VSync (0..period_us-1) */
    uint32_t bad_windows;
    uint32_t good_windows;
    uint32_t syncs_used;
    uint8_t  phase_aligned;       /* 1 once VSync phase is verified/locked behind stripes */
    uint8_t  need_phase_sync;     /* 1 when parent should align VSync phase by phase_shift_us */
    uint8_t  fallback_whole;      /* 1 only after RK_BEAM_MAX_PANEL_SYNCS + 3 bad windows */
};

static inline void rk_beam_pacer_init(struct rk_beam_pacer *p)
{
    *p = (struct rk_beam_pacer){0};
    p->cur_min_lead = INT32_MAX;
}

/* Reset signal/standard state (e.g. NTSC <-> PAL switch or fresh lock after signal loss) */
static inline void rk_beam_pacer_reset_signal(struct rk_beam_pacer *p)
{
    p->window_count = 0u;
    p->cur_min_lead = INT32_MAX;
    p->cur_has_obs = 0;
    p->bad_windows = 0u;
    p->good_windows = 0u;
    p->syncs_used = 0u;
    p->phase_aligned = 0u;
    p->need_phase_sync = 0u;
    p->fallback_whole = 0u;
}

static inline void rk_beam_pacer_begin_field(struct rk_beam_pacer *p)
{
    p->cur_min_lead = INT32_MAX;
    p->cur_has_obs = 0;
}

/* Record when rows starting at `panel_row` are ready at `now_us` relative to `clock`. */
static inline int32_t rk_beam_pacer_observe_row(struct rk_beam_pacer *p,
                                                const struct rk_beam_clock *clock,
                                                unsigned panel_row, uint64_t now_us)
{
    if (!clock->period_us || !clock->edge_us) return 0;
    uint32_t w = rk_beam_wait_us(clock, panel_row, now_us);
    int32_t T = (int32_t)clock->period_us;
    /* Map [0..T) onto signed lead around scanout: > 0.65*T means we just missed scanout (< 0) */
    int32_t lead = (w > (clock->period_us * 13u) / 20u) ? ((int32_t)w - T) : (int32_t)w;
    if (!p->cur_has_obs || lead < p->cur_min_lead) {
        p->cur_min_lead = lead;
        p->cur_has_obs = 1;
    }
    return lead;
}

/* Mark a field that missed a active write deadline so sustained drift is seen by the window,
 * while isolated 1-2 field hiccups are filtered out by `least[2]`. */
static inline void rk_beam_pacer_note_late_field(struct rk_beam_pacer *p, int32_t late_lead_us)
{
    if (!p->cur_has_obs || late_lead_us < p->cur_min_lead) {
        p->cur_min_lead = late_lead_us;
        p->cur_has_obs = 1;
    }
}

/* Commit a field observation into the 30-field window.
 * Returns 1 when a 30-field window completed and updated `last_third_lead` / `need_phase_sync`. */
static inline int rk_beam_pacer_finish_field(struct rk_beam_pacer *p, uint32_t period_us)
{
    if (!p->cur_has_obs || !period_us || p->need_phase_sync || p->fallback_whole) {
        p->cur_has_obs = 0;
        p->cur_min_lead = INT32_MAX;
        return 0;
    }
    p->window_leads[p->window_count++] = p->cur_min_lead;
    p->cur_has_obs = 0;
    p->cur_min_lead = INT32_MAX;
    if (p->window_count < RK_BEAM_WINDOW_FIELDS) return 0;
    p->window_count = 0u;

    int32_t T = (int32_t)period_us;
    int32_t last = p->window_leads[RK_BEAM_WINDOW_FIELDS - 1u];
    int32_t sorted[RK_BEAM_WINDOW_FIELDS];
    for (unsigned i = 0; i < RK_BEAM_WINDOW_FIELDS; i++) {
        int32_t x = p->window_leads[i];
        if (!p->phase_aligned) {
            /* Unwrap around `last` so free-running pre-lock phases near the wrap seam cluster cleanly */
            int32_t d = x - last;
            while (d > T / 2) d -= T;
            while (d < -T / 2) d += T;
            x = last + d;
        }
        unsigned k = i;
        while (k > 0u && sorted[k - 1u] > x) {
            sorted[k] = sorted[k - 1u];
            k--;
        }
        sorted[k] = x;
    }

    /* 3rd-lowest field: ignores up to 2 isolated OS-scheduling hiccups per 30-field window */
    int32_t third = sorted[2];
    p->last_third_lead = third;

    int64_t shift = ((int64_t)RK_BEAM_AIM_LEAD_US - (int64_t)third) % (int64_t)T;
    if (shift < 0) shift += (int64_t)T;

    if (!p->phase_aligned) {
        int32_t mod_third = third % T;
        if (mod_third < 0) mod_third += T;
        if (mod_third > (T * 13) / 20) mod_third -= T;
        p->last_third_lead = mod_third;
        if (mod_third >= RK_BEAM_INIT_OK_MIN_US && mod_third <= RK_BEAM_INIT_OK_MAX_US) {
            p->phase_aligned = 1u;
            p->bad_windows = 0u;
            return 1;
        }
        p->phase_shift_us = (uint32_t)shift;
        p->need_phase_sync = 1u;
        return 1;
    }

    if (third >= RK_BEAM_HEALTHY_MIN_US && third <= RK_BEAM_HEALTHY_MAX_US) {
        p->bad_windows = 0u;
        p->good_windows++;
        if (p->good_windows >= RK_BEAM_LONG_WINDOWS)
            p->syncs_used = 0u;
        return 1;
    }

    p->bad_windows++;
    if (p->bad_windows < RK_BEAM_BAD_WINDOWS_MAX) return 1;
    p->bad_windows = 0u;

    if (p->syncs_used < RK_BEAM_MAX_PANEL_SYNCS) {
        p->phase_shift_us = (uint32_t)shift;
        p->need_phase_sync = 1u;
        p->phase_aligned = 0u;
    } else {
        p->fallback_whole = 1u;
    }
    return 1;
}

static inline void rk_beam_pacer_mark_synced(struct rk_beam_pacer *p)
{
    p->need_phase_sync = 0u;
    p->phase_aligned = 1u;
    p->syncs_used++;
    p->window_count = 0u;
    p->bad_windows = 0u;
    p->good_windows = 0u;
    p->cur_has_obs = 0;
    p->cur_min_lead = INT32_MAX;
}

#endif
