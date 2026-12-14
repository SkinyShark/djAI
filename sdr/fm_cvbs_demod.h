/*
 * fm_cvbs_demod.h — Freestanding Real-time Analog FPV (PAL / NTSC) FM-CVBS demodulator
 *
 * Designed for DJI Goggles N3 / G3 internal Sparrow2 SDR streams
 * (15.36 MSPS int8 FM baseband via CMD_IQ_FIELD_FM, or 30.72/15.36/7.68 MSPS int16/int8 I/Q)
 * running natively on the E3T ARM64 CPU with ZERO libc/libm dependencies.
 *
 * Features:
 *   - Direct int8 FM baseband input (fm_cvbs_process_bb_i8) for zero-copy M7-demodulated fields
 *   - Envelope-gated FM click blanker for raw I/Q inputs
 *   - Automatic PAL (4.433619 MHz, 288 active lines) vs NTSC (3.579545 MHz, 240 active lines)
 *   - 2-line instant PAL swinging-burst (+-135 deg) PLL + V-axis alternation + 1-line delay comb
 *   - Automatic Color Control (ACC) + continuous-clock subcarrier PLL + zero-phase chroma LPF
 *   - Selectable 4:3 (480x360 pillarboxed) or 16:9 (640x360 widescreen) ARGB8888 canvas blit
 */

#ifndef ODJI_FM_CVBS_DEMOD_H
#define ODJI_FM_CVBS_DEMOD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CVBS_OUT_W      640
#define CVBS_OUT_H_MAX  288   /* 240 active lines NTSC, 288 active lines PAL (single field) */
#define CVBS_LINE_BUF_N 2400  /* supports up to 30.72 MSPS PAL */

typedef enum {
    CVBS_STD_AUTO = 0,
    CVBS_STD_NTSC = 1,   /* 525i / 59.94 Hz, 15734.26 Hz H-rate, 3.579545 MHz chroma */
    CVBS_STD_PAL  = 2    /* 625i / 50.00 Hz, 15625.00 Hz H-rate, 4.433619 MHz chroma */
} cvbs_std_t;

typedef enum {
    CVBS_VMODE_QUALITY  = 0, /* Full-color + zero-phase FIR + 2D PAL/NTSC comb + edge-preserving denoise/sharpen (~31 FPS) */
    CVBS_VMODE_FAST_BW  = 1, /* 7.68 MSPS 2:1 decimated crisp B/W luma for max FPS (~39-40 FPS PAL / ~46 FPS NTSC) */
    CVBS_VMODE_RAW_CLR  = 2  /* Full-color without post-processing denoise/sharpen (~31 FPS) */
} cvbs_vmode_t;

typedef void (*fm_cvbs_slice_fn)(int y_start, int y_end, int slice_id, void *ctx);
typedef void (*fm_cvbs_parfor_fn)(int total_rows, fm_cvbs_slice_fn fn, void *ctx);

typedef struct {
    /* Configuration */
    uint32_t          sample_rate_hz;
    int               enable_color;
    int               invert_fm;
    cvbs_std_t        force_std;
    cvbs_vmode_t      video_mode;
    fm_cvbs_parfor_fn parfor;

    /* Discriminator & click-blanker state */
    int32_t  prev_i;
    int32_t  prev_q;
    float    dc_i;
    float    dc_q;
    float    avg_mag2;
    float    bb_s0;
    float    bb_s1;
    int      bb_win_init;
    float    click_rate;
    float    lpf_y;
    float    lpf_alpha;
    float    sync_lpf;
    float    sync_lpf_alpha;
    float    sync_int;

    /* Adaptive baseband level tracking */
    float    sync_level;
    float    white_level;
    float    level_init;
    float    sync_thr_locked;
    float    smoothed_blank;
    float    smoothed_sync_h;

    /* Sync detector & flywheel PLL state */
    float      nom_line_samples;
    float      meas_line_samples;
    int        meas_line_votes;
    float      line_pos;
    int        in_sync;
    int        sync_run;
    int        hsync_locked;
    int        hsync_consec;
    int        missed_hsync;
    int        vsync_armed;
    int        vsync_cooldown;
    int        cur_line;
    int        lines_last_field;
    /* Predicted vertical cadence (streaming path). Once the field length is learnt, a
     * broad pulse arriving well before the predicted field end is taken as a noise burst
     * and ignored, so a mid-field click cannot restart the field (which tears the top of
     * the picture); a missing field sync is replaced by the prediction. */
    int        vsync_track;        /* 1 = enabled */
    int        field_locked;       /* locked onto a stable field length */
    int        field_len_lock;     /* predicted lines-per-field (interlace floor) */
    int        field_lock_votes;   /* consecutive fields of consistent length */
    int        prev_field_lines;   /* previous field's line count */
    int        field_missed;       /* consecutive substituted (free-run) fields */
    int        field_out_votes;    /* consecutive early out-of-window pulses */
    /* Predicted-origin coast (strip path): when the top strip's measured vertical sync is
     * unreliable, draw the band on the caller's predicted origin instead of dropping it. */
    int        vcoast_trust;       /* consecutive clean top-strip vertical-sync reads */
    int        hole_since_vs;      /* a stream hole came after the last measured V-sync: the hook may have
                                    * filled it short, so the predicted origin is not to be trusted */
    int        vcoast_run;         /* consecutive fields drawn on the prediction */
    cvbs_std_t detected_std;

    /* Continuous-clock subcarrier burst PLL (NTSC + PAL swinging burst) */
    uint64_t sample_idx;
    uint64_t line_start_idx;
    float    chroma_pll_c;
    float    chroma_pll_s;
    float    chroma_inst_amp;
    float    chroma_fsc_dphi;
    int      chroma_pll_init;
    int      chroma_active;
    float    burst_ntsc_acc;
    float    burst_pal_acc;
    int      std_burst_votes;
    int      pal_v_sign;
    float    pal_prev_bc;
    float    pal_prev_bs;
    int      pal_prev_valid;
    float    pal_prev_u[CVBS_OUT_W];
    float    pal_prev_v[CVBS_OUT_W];

    /* Current line scratch buffer */
    float    line_buf[CVBS_LINE_BUF_N];
    float    sync_buf[CVBS_LINE_BUF_N];
    int      line_len;

    /* Output framebuffer (ARGB8888, 640 x out_h) */
    uint32_t fb[CVBS_OUT_W * CVBS_OUT_H_MAX];
    int      out_h;

    /* Telemetry / lock diagnostics */
    uint32_t hsync_count;
    uint32_t hsync_mf_recovered;
    uint32_t vsync_count;
    uint32_t frames_completed;
    uint32_t color_lines_count;
    int      color_locked;
    float    last_burst_amp;
    float    est_snr_db;

    /* Streaming rolling-TBC lock state (exported by full-field & slice TBC) */
    double   tbc_L_exact;
    int      blit_yoff_q8;        /* blit: vertical source offset in 1/256 line (interlace: -/+ 1/4 line per field) */
    int      hole_s, hole_e;      /* strip decode: sample range without RF data (hole_e <= hole_s: none) */
    double   tbc_pred_field_lines; /* strip 0, NTSC: field length the caller predicts (262/263) for a field
                                    * whose V-sync a hole hides; 0 = no prediction, the strip fails instead */
    int      strip_pred;          /* out: strip 0 took the predicted origin instead of measuring the V-sync */
    double   tbc_vsync_off;
    float    tbc_sync_thr;
    float    tbc_span;
    float    tbc_frame_sync_h;
    float    tbc_frame_blank;
    float    tbc_best_R;
    int      tbc_has_vsync;
    double   tbc_field_lines; /* lines from this field's origin to the next: NTSC 263 (field A) / 262 (B), PAL 312.5 */
    int      strip_fail;      /* why the last strip decode returned 0 (1..9, see fm_cvbs_decode_strip_tbc_i8) */
    int      strip_fail_arg;  /* detail: V-sync jump in lines (5) / locked lines (8) */

    /* Picture by signal quality (CVBS_VMODE_QUALITY; see fm_cvbs_set_picture) */
    int      pq_mode;         /* cvbs_picture_t */
    int      pq_have;         /* pq_snr_db is valid */
    float    pq_snr_db;       /* smoothed picture SNR: video span over the noise on the sync tips */
    float    pq_snr_last;     /* the last band's own measurement */
    int      pq_ly;           /* luma smoothing 0..128 (0 = the plain picture) */
    int      pq_lc;           /* chroma blend with the rows above and below 0..128 */
    int      pq_fc;           /* chroma fade towards grey 0..128 */
    int      pq_force[3];     /* CVBS_PQ_FIXED: ly, lc, fc */

    /* Colour hold (tbc_render_segment_band): a band whose burst drowns in noise shortly after a band
     * with colour keeps the colour of the previous picture on its rows instead of turning grey */
    int      clr_hold;        /* bands left that may still keep the colour */
    float    clr_sat;         /* smoothed chroma saturation 0..1 (< 0: none yet) */
    float    clr_acc;         /* smoothed burst gain correction */
    uint32_t clr_hist;        /* colour result of the last bands, newest in bit 0 */

    /* Carrier re-centring of the int8 baseband (see fm_cvbs_set_recentre) */
    int      rc_off;          /* 1 = disabled: the input is decoded as it comes */
    int      rc_centre;       /* taken off every sample, codes on the 254-code circle (0 = input untouched) */
    int      rc_valid;        /* rc_tip / rc_offset_* hold an estimate */
    int      rc_tip;          /* sync-tip code of the input as received */
    int      rc_offset_codes; /* carrier minus tuned frequency, codes (sync tip against CVBS_RC_SYNC_NOM) */
    int      rc_offset_khz;   /* the same in kHz */
    uint32_t rc_switches;     /* centre changes so far */
    uint32_t rc_zone;         /* sampled values next to the fold since the last decision */
    uint32_t rc_seen;         /* sampled values since the last decision */
    uint32_t rc_hist_n;
    uint32_t rc_hist[254];    /* sparse histogram of the re-centred input since the last decision */
} fm_cvbs_demod_t;

typedef enum {
    CVBS_PQ_AUTO   = 0,       /* smoothing and colour follow the measured SNR; plain on a clean signal */
    CVBS_PQ_SHARP  = 1,       /* never: the picture as before */
    CVBS_PQ_RESCUE = 2,       /* always the strongest */
    CVBS_PQ_FIXED  = 3        /* pq_force (tests) */
} cvbs_picture_t;
void fm_cvbs_set_picture(fm_cvbs_demod_t *d, cvbs_picture_t mode);
/* the mode fm_cvbs_init gives every decoder from now on (a setting that outlives re-inits) */
void fm_cvbs_set_picture_default(cvbs_picture_t mode);
/* the decoder build's provenance tag */
const char *fm_cvbs_build_tag(void);

/* Receive-diversity combiner (two co-timed antenna chains -> one stream).
 * Both chains observe the same transmitter with independent noise. The chains
 * share one synthesiser, so a chain differs only by a static complex gain; a
 * slowly-tracked weight re-aligns the secondary chain's phase and amplitude
 * onto the primary before summing, which lifts SNR by up to 3 dB. The reference
 * follows the stronger chain with hysteresis so a fading chain never drags the
 * output down. The sum's amplitude is irrelevant to the FM demod downstream. */
typedef struct {
    float w_re, w_im;     /* tracked weight aligning the secondary chain onto the primary */
    float p0_slow;        /* smoothed power of chain 0 (for the reference pick) */
    float p1_slow;        /* smoothed power of chain 1 */
    int   primary;        /* 0 = chain 0 is the reference, 1 = chain 1 */
    int   primed;         /* 0 until the first block seeds the tracker */
} fm_cvbs_div_t;

/* Four receivers into one FM baseband (see fm_cvbs_x4_to_bb) */
#define X4_MAXN 8192                /* samples a call handles at once; longer blocks are split */
typedef struct {
    float dc_re[4], dc_im[4];       /* each receiver's DC, smoothed */
    float p[4];                     /* powers, smoothed over blocks */
    float c_re[4], c_im[4];         /* each one's correlation with the reference, smoothed */
    float w_re[4], w_im[4];         /* combining weights of the last block */
    int8_t hist[32];                /* the last 4 records of the block before, for the delays */
    int16_t y_re[X4_MAXN + 6], y_im[X4_MAXN + 6];   /* combined samples, 6 of the block before first */
    int16_t f_re[X4_MAXN], f_im[X4_MAXN];           /* the same low-passed */
    int16_t fprev_re, fprev_im;     /* last low-passed sample, for the discriminator */
    int   delay[4];                 /* samples each receiver is held back to line up with the others */
    int   ref;                      /* reference receiver */
    int   primed;                   /* blocks seen */
    uint32_t ref_changes;
} fm_cvbs_x4_t;
void fm_cvbs_x4_reset(fm_cvbs_x4_t *s);
uint32_t fm_cvbs_x4_to_bb(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb);
uint32_t fm_cvbs_x4_to_bb_plain(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb);   /* the same without NEON (tests) */
void fm_cvbs_div_reset(fm_cvbs_div_t *s);
/* Combine two co-timed interleaved-i8 IQ streams (a, b) into one i8 IQ stream (out),
 * count = IQ samples (each stream is 2*count int8). out may alias a. */
void fm_cvbs_div_combine_i8(fm_cvbs_div_t *s, const int8_t *a, const int8_t *b,
                            int8_t *out, uint32_t count);

void fm_cvbs_init(fm_cvbs_demod_t *d, uint32_t sample_rate_hz, int enable_color);
/* Carrier re-centring of the int8 FM baseband (on by default). The input stays untouched while
 * nothing folds over at +/-pi; once it does, the signal centre is taken off every sample. */
void fm_cvbs_set_recentre(fm_cvbs_demod_t *d, int enable);
void fm_cvbs_set_standard(fm_cvbs_demod_t *d, cvbs_std_t std);
void fm_cvbs_set_video_mode(fm_cvbs_demod_t *d, cvbs_vmode_t mode);
void fm_cvbs_set_parfor(fm_cvbs_demod_t *d, fm_cvbs_parfor_fn parfor);
int  fm_cvbs_process_i16(fm_cvbs_demod_t *d, const int16_t *iq, uint32_t count);
int  fm_cvbs_process_i8(fm_cvbs_demod_t *d, const int8_t *iq, uint32_t count);
int  fm_cvbs_process_bb_f32(fm_cvbs_demod_t *d, const float *bb, uint32_t count);
int  fm_cvbs_process_bb_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count);
int  fm_cvbs_process_phase_i8(fm_cvbs_demod_t *d, const int8_t *phase, uint32_t count);
/* Textbook ADV7180/LM1881/ld-decode Global Full-Field Time-Base-Corrected (TBC) decoder
 * for disjoint 21.33 ms PAL / 17.07 ms NTSC int8 FM fields (CMD_IQ_FIELD_FM):
 *   - Global histogram sync slicing + 16-tap boxcar sync separator
 *   - Circular-phase consensus (PAL vs NTSC) + OLS flywheel regression (tracks VTX crystal ppm)
 *   - LM1881 broad-pulse duty integrator V-sync + dark-VBI fallback + modulo-312/262 line map
 *   - 280-line coherent frame burst lock (+24 dB burst SNR, eliminates color/B&W flickering)
 *   - Top-to-bottom active-line render with true adjacent-line PAL delay comb
 * Returns 1 if locked field decoded, 0 if no valid CVBS lock (snow). */
int  fm_cvbs_decode_field_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count);
/* Streaming Rolling Multi-Strip Beam-Racing TBC decoder (AnalG3N v9.1, supports 2 or 4 strips/field):
 *   strip_idx == 0 (Top Strip):   verifies/snaps broad V-sync at *io_vsync_rel, renders y=[0..strip_h]
 *   strip_idx == 1..num_strips-2: 2-line top+bottom overlap for zero-seam PAL 2D comb & vertical post-proc
 *   strip_idx == num_strips-1:    renders bottom strip [strip_y0..active_h) and increments frames_completed
 * Returns 1 on clean lock, 0 if a 6.000 ms DMA pause or sync dropout occurred (caller runs 1 full TBC re-lock). */
int  fm_cvbs_decode_strip_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                 int strip_idx, int num_strips, double *io_vsync_rel);
/* Fast vertical relock (NTSC, after a strip failed): find the first complete field origin in bb[0..count)
 * using the current lock's line length and sync threshold. Returns 1 with *out_v (origin, full-TBC
 * convention) and *out_next_lines (263 / 262 to the next field), 0 if none yet (*out_resume = where the next
 * search should start, relative to bb), -1 if unsupported (no lock, PAL). */
int  fm_cvbs_find_field_origin_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                  double *out_v, double *out_next_lines, uint32_t *out_resume);
/* Backward-compatible 2-strip (half-field) wrapper calling fm_cvbs_decode_strip_tbc_i8(..., 2, ...). */
int  fm_cvbs_decode_slice_tbc_i8(fm_cvbs_demod_t *d, const int8_t *bb, uint32_t count,
                                 int slice_idx, double *io_vsync_rel);
void fm_cvbs_begin_disjoint_field(fm_cvbs_demod_t *d, int start_line);
int  fm_cvbs_find_vsync_end_i8(const int8_t *bb, uint32_t count, int invert_fm);
int  fm_cvbs_find_vsync_end_iq8(const int8_t *iq, uint32_t count, int invert_fm);
int  fm_cvbs_find_vsync_end_iq16(const int16_t *iq, uint32_t count, int invert_fm);

/* Blit active field (640 x out_h) or a vertical band [dst_y0..dst_y1) into a 640x360 ARGB canvas.
 * aspect_16_9 = 1 -> 16:9 widescreen (full 640x360)
 * aspect_16_9 = 0 -> 4:3 native FPV (480x360 centered, pillarboxed with black bars) */
void fm_cvbs_blit_band_640x360_aspect(const fm_cvbs_demod_t *d, uint32_t *dst_argb,
                                      int dst_stride_px, int aspect_16_9,
                                      int dst_y0, int dst_y1);
void fm_cvbs_blit_640x360_aspect(const fm_cvbs_demod_t *d, uint32_t *dst_argb,
                                 int dst_stride_px, int aspect_16_9);
void fm_cvbs_blit_640x360(const fm_cvbs_demod_t *d, uint32_t *dst_argb, int dst_stride_px);

#ifdef __cplusplus
}
#endif

#endif /* ODJI_FM_CVBS_DEMOD_H */
