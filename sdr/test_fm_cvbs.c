/*
 * test_fm_cvbs.c — Host testbench & synthetic 5.8 GHz FPV VTX I/Q generator
 * for fm_cvbs_demod.{c,h}.
 *
 * Synthesizes realistic NTSC composite baseband (H-sync, V-sync broad pulses,
 * 3.579545 MHz color burst, SMPTE color bars, grayscale ramp, FPV OSD reticle),
 * FM-modulates it to 15.36 MSPS / 7.68 MSPS signed int16 I/Q with intentional
 * +180 kHz LO frequency offset, +/-35% multipath fading, and AWGN noise, then
 * benchmarks our real-time C demodulator and writes a 4-panel visual proof PPM.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fm_cvbs_demod.h"
#include "fm_s8_ap.h"

#define TWO_PI 6.28318530717958647692

/* Deterministic xorshift32 PRNG + Box-Muller Gaussian noise */
static uint32_t g_rng = 0x13572468u;
static inline float rand_uniform(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return (float)(x & 0x00ffffffu) / (float)0x01000000u;
}

static float rand_gauss(void)
{
    float u1 = rand_uniform();
    float u2 = rand_uniform();
    if (u1 < 1e-6f) u1 = 1e-6f;
    return sqrtf(-2.0f * logf(u1)) * cosf((float)TWO_PI * u2);
}

/* Simple 5x7 uppercase glyphs for synthetic FPV OSD overlay */
static uint8_t glyph_row(char c, int r)
{
    if (r < 0 || r >= 7) return 0;
    switch (c) {
    case 'O': { static const uint8_t g[7]={0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}; return g[r]; }
    case 'D': { static const uint8_t g[7]={0x1e,0x11,0x11,0x11,0x11,0x11,0x1e}; return g[r]; }
    case 'J': { static const uint8_t g[7]={0x07,0x02,0x02,0x02,0x12,0x12,0x0c}; return g[r]; }
    case 'I': { static const uint8_t g[7]={0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}; return g[r]; }
    case 'A': { static const uint8_t g[7]={0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}; return g[r]; }
    case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; return g[r]; }
    case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1f}; return g[r]; }
    case 'G': { static const uint8_t g[7]={0x0e,0x11,0x10,0x17,0x11,0x11,0x0e}; return g[r]; }
    case 'R': { static const uint8_t g[7]={0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}; return g[r]; }
    case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0a,0x04}; return g[r]; }
    case '1': { static const uint8_t g[7]={0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}; return g[r]; }
    case '5': { static const uint8_t g[7]={0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}; return g[r]; }
    case '6': { static const uint8_t g[7]={0x0e,0x10,0x1e,0x11,0x11,0x11,0x0e}; return g[r]; }
    case '8': { static const uint8_t g[7]={0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}; return g[r]; }
    case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}; return g[r]; }
    default: return 0;
    }
}

static void draw_osd_text(uint32_t *img, int w, int h, int x0, int y0, const char *s, int scale)
{
    for (int ci = 0; s[ci]; ci++) {
        for (int r = 0; r < 7; r++) {
            uint8_t bits = glyph_row(s[ci], r);
            for (int c = 0; c < 5; c++) {
                if ((bits >> (4 - c)) & 1) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            int px = x0 + ci * 6 * scale + c * scale + sx;
                            int py = y0 + r * scale + sy;
                            if (px >= 1 && px < w - 1 && py >= 1 && py < h - 1) {
                                /* Black drop shadow + crisp white FPV OSD foreground */
                                img[(py + 1) * w + (px + 1)] = 0xff000000u;
                                img[py * w + px] = 0xffffffffu;
                            }
                        }
                    }
                }
            }
        }
    }
}

/* Build 640x240 SMPTE color bars + grayscale ramp + FPV OSD reference image */
static void make_ref_image(uint32_t *img)
{
    static const uint32_t bars[8] = {
        0xffebebeb, /* 92% White */
        0xffebeb10, /* Yellow */
        0xff10ebeb, /* Cyan */
        0xff10eb10, /* Green */
        0xffeb10eb, /* Magenta */
        0xffeb1010, /* Red */
        0xff1010eb, /* Blue */
        0xff101010  /* Black */
    };

    for (int y = 0; y < 240; y++) {
        for (int x = 0; x < 640; x++) {
            uint32_t c;
            if (y < 148) {
                c = bars[(x * 8) / 640];
            } else if (y < 192) {
                int g = (x * 255) / 639;
                c = 0xff000000u | ((uint32_t)g << 16) | ((uint32_t)g << 8) | (uint32_t)g;
            } else {
                /* Dark HUD band with checkerboard patch */
                int blk = ((x / 16) ^ (y / 8)) & 1;
                c = (x > 460 && x < 620 && y > 198 && y < 232)
                        ? (blk ? 0xffe0e0e0u : 0xff202020u)
                        : 0xff182028u;
            }
            img[y * 640 + x] = c;
        }
    }

    /* Center FPV artificial horizon & crosshair */
    for (int x = 240; x <= 400; x++) {
        if (x < 306 || x > 334) {
            img[120 * 640 + x] = 0xffffffffu;
            img[121 * 640 + x] = 0xff000000u;
        }
    }
    for (int y = 104; y <= 136; y++) {
        if (y < 115 || y > 125) {
            img[y * 640 + 320] = 0xffffffffu;
            img[y * 640 + 321] = 0xff000000u;
        }
    }
    draw_osd_text(img, 640, 240, 24, 206, "ODJI ANALOG R1 5658", 2);
    draw_osd_text(img, 640, 240, 320, 206, "15.8V", 2);
}

/* Synthesize `n_fields` of FM-modulated NTSC I/Q (int16 interleaved) */
static int16_t *synthesize_ntsc_fm_iq(const uint32_t *ref_img, uint32_t fs,
                                      int n_fields, float snr_db, float lo_off_hz,
                                      float dev_hz, int fading, uint32_t *out_count)
{
    const double line_dur = 1.0 / 15734.2657;
    const double fsc      = 3579545.45;
    const int lines_per_field = 262;
    const uint32_t total_samples = (uint32_t)((double)n_fields * lines_per_field * line_dur * fs) + 2048u;

    int16_t *iq = (int16_t *)malloc((size_t)total_samples * 2u * sizeof(int16_t));
    if (!iq) return NULL;

    /* Signal amplitude ~ 9000 (comfortable headroom in int16), noise sigma from SNR */
    const double sig_amp = 9000.0;
    const double noise_sigma = sig_amp / pow(10.0, (double)snr_db / 20.0) * 0.70710678;

    double phase = 0.0;
    uint32_t n = 0;

    for (int fld = 0; fld < n_fields; fld++) {
        for (int line = 0; line < lines_per_field; line++) {
            double t0 = ((double)(fld * lines_per_field + line)) * line_dur;
            double t1 = ((double)(fld * lines_per_field + line + 1)) * line_dur;
            uint32_t s0 = (uint32_t)(t0 * fs);
            uint32_t s1 = (uint32_t)(t1 * fs);
            if (s1 > total_samples) s1 = total_samples;

            int active_y = line - 20;

            for (uint32_t s = s0; s < s1; s++) {
                double t_abs = (double)s / (double)fs;
                double t_us  = (t_abs - t0) * 1e6;
                double cvbs  = 0.286; /* blanking = 0.286 (40 IRE above sync tip) */

                if (line < 3) {
                    /* Vertical sync broad pulses (27.3 us low, 4.5 us high, twice per line) */
                    double half = t_us < 31.778 ? t_us : (t_us - 31.778);
                    cvbs = (half < 27.1) ? 0.0 : 0.286;
                } else if (line < 6) {
                    /* Equalizing pulses */
                    double half = t_us < 31.778 ? t_us : (t_us - 31.778);
                    cvbs = (half < 2.3) ? 0.0 : 0.286;
                } else {
                    if (t_us < 4.7) {
                        cvbs = 0.0; /* H-sync tip */
                    } else if (t_us >= 5.3 && t_us < 7.8) {
                        /* True SMPTE 170M continuous-clock NTSC color burst: 180 deg (-cos) */
                        double ph_b = TWO_PI * fsc * t_abs;
                        cvbs = 0.286 - 0.143 * cos(ph_b);
                    } else if (t_us >= 9.6 && t_us < 62.0 && active_y >= 0 && active_y < 240) {
                        int px = (int)(((t_us - 9.6) / 52.4) * 640.0);
                        if (px < 0) px = 0;
                        if (px >= 640) px = 639;
                        uint32_t argb = ref_img[active_y * 640 + px];
                        double r = ((argb >> 16) & 0xff) / 255.0;
                        double g = ((argb >>  8) & 0xff) / 255.0;
                        double b = ((argb >>  0) & 0xff) / 255.0;
                        double Y =  0.299 * r + 0.587 * g + 0.114 * b;
                        double U = -0.14713 * r - 0.28886 * g + 0.436 * b;
                        double V =  0.615 * r - 0.51499 * g - 0.10001 * b;
                        double ph_c = TWO_PI * fsc * t_abs;
                        double chroma = U * cos(ph_c) - V * sin(ph_c);
                        cvbs = 0.286 + 0.714 * (Y + chroma);
                    }
                }

                /* Map composite [0.0 .. 1.0] -> FM deviation [-dev_hz .. +dev_hz] + LO offset */
                double inst_freq = (double)lo_off_hz + (cvbs - 0.5) * 2.0 * (double)dev_hz;
                phase += TWO_PI * inst_freq / (double)fs;
                if (phase > TWO_PI)  phase -= TWO_PI;
                if (phase < -TWO_PI) phase += TWO_PI;

                /* Optional multipath envelope fading (+/-35% @ 190 Hz) */
                double amp = sig_amp;
                if (fading) {
                    amp *= (1.0 + 0.35 * sin(TWO_PI * 190.0 * t_abs));
                }

                double si = amp * cos(phase) + noise_sigma * (double)rand_gauss();
                double sq = amp * sin(phase) + noise_sigma * (double)rand_gauss();
                if (si >  32767.0) si =  32767.0;
                if (si < -32768.0) si = -32768.0;
                if (sq >  32767.0) sq =  32767.0;
                if (sq < -32768.0) sq = -32768.0;
                iq[2u * s]     = (int16_t)si;
                iq[2u * s + 1] = (int16_t)sq;
                n = s + 1;
            }
        }
    }

    *out_count = n;
    return iq;
}

/* Convert synthetic int16 I/Q to AP FM-S8 phase bytes (127 codes == pi). */
static int8_t *iq_to_fm_s8(const int16_t *iq, uint32_t n)
{
    int8_t *ph = (int8_t *)malloc(n ? n : 1u);
    if (!ph || n == 0) return ph;
    int16_t pi = iq[0], pq = iq[1];
    ph[0] = 0;
    for (uint32_t k = 1; k < n; k++) {
        int16_t ci = iq[2u * k], cq = iq[2u * k + 1u];
        ph[k] = odji_fm_s8_phase(pi, pq, ci, cq);
        pi = ci;
        pq = cq;
    }
    return ph;
}

/* Convert synthetic int16 I/Q to int8 I/Q (HOST8 route). */
static int8_t *iq16_to_i8(const int16_t *iq, uint32_t n, int shift)
{
    int8_t *out = (int8_t *)malloc(n ? 2u * n : 1u);
    if (!out || n == 0) return out;
    for (uint32_t k = 0; k < 2u * n; k++) {
        int32_t v = (int32_t)iq[k] >> shift;
        if (v > 127) v = 127;
        if (v < -128) v = -128;
        out[k] = (int8_t)v;
    }
    return out;
}

static double compute_luma_psnr_dy(const uint32_t *ref, const uint32_t *got, int dy)
{
    double mse = 0.0;
    int cnt = 0;
    for (int y = 12; y < 228; y++) {
        int gy = y + dy;
        if (gy < 0 || gy >= 240) continue;
        for (int x = 20; x < 620; x++) {
            uint32_t a = ref[y * 640 + x];
            uint32_t b = got[gy * 640 + x];
            double ya = 0.299 * ((a >> 16) & 0xff) + 0.587 * ((a >> 8) & 0xff) + 0.114 * (a & 0xff);
            double yb = 0.299 * ((b >> 16) & 0xff) + 0.587 * ((b >> 8) & 0xff) + 0.114 * (b & 0xff);
            double d = ya - yb;
            mse += d * d;
            cnt++;
        }
    }
    mse /= (double)cnt;
    if (mse < 1e-6) return 99.0;
    return 10.0 * log10((255.0 * 255.0) / mse);
}

static double compute_luma_psnr(const uint32_t *ref, const uint32_t *got)
{
    return compute_luma_psnr_dy(ref, got, 0);
}

static double compute_best_dy_psnr(const uint32_t *ref, const uint32_t *got, int *out_dy)
{
    double best = -1.0;
    int bdy = 0;
    for (int dy = -5; dy <= 5; dy++) {
        double p = compute_luma_psnr_dy(ref, got, dy);
        if (p > best) { best = p; bdy = dy; }
    }
    if (out_dy) *out_dy = bdy;
    return best;
}

static void save_quad_ppm(const char *path,
                          const uint32_t *p00, const uint32_t *p01,
                          const uint32_t *p10, const uint32_t *p11)
{
    const int W = 1280, H = 480;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    uint8_t row[1280 * 3];
    for (int y = 0; y < H; y++) {
        const uint32_t *left  = (y < 240) ? &p00[y * 640] : &p10[(y - 240) * 640];
        const uint32_t *right = (y < 240) ? &p01[y * 640] : &p11[(y - 240) * 640];
        for (int x = 0; x < 640; x++) {
            uint32_t c0 = left[x];
            uint32_t c1 = right[x];
            row[x * 3 + 0] = (c0 >> 16) & 0xff;
            row[x * 3 + 1] = (c0 >>  8) & 0xff;
            row[x * 3 + 2] = (c0 >>  0) & 0xff;
            row[(x + 640) * 3 + 0] = (c1 >> 16) & 0xff;
            row[(x + 640) * 3 + 1] = (c1 >>  8) & 0xff;
            row[(x + 640) * 3 + 2] = (c1 >>  0) & 0xff;
        }
        fwrite(row, 1, sizeof(row), f);
    }
    fclose(f);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

int main(int argc, char **argv)
{
    const char *ppm_out = (argc > 1) ? argv[1] : NULL;

    static uint32_t ref_img[640 * 240];
    static uint32_t out_25db[640 * 240];
    static uint32_t out_10db[640 * 240];
    static uint32_t out_768m[640 * 240];
    make_ref_image(ref_img);

    int failures = 0;

    /* Test 1: 15.36 MSPS, 25 dB SNR, color ON, +180 kHz LO offset, +/-35% fading */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        const char *dump_iq = getenv("ODJI_DUMP_IQ16");
        if (dump_iq) {
            FILE *df = fopen(dump_iq, "wb");
            if (df) {
                for (uint32_t k = 0; k < nsamp; k++) {
                    int16_t w[4] = { iq[2u * k], iq[2u * k + 1u], 0, 0 };
                    fwrite(w, sizeof(int16_t), 4, df);
                }
                fclose(df);
            }
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double dt = now_ms() - t0;
        memcpy(out_25db, d.fb, sizeof(out_25db));
        double psnr = compute_luma_psnr(ref_img, out_25db);
        double ms_per_field = dt / 3.0;

        printf("TEST1 15.36M 25dB COLOR+FADE+180kHz: fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 600 || d.vsync_count < 2 || !d.color_locked || psnr < 22.0) {
            fprintf(stderr, "FAIL TEST1\n");
            failures++;
        }
        free(iq);
    }

    /* Test 2: 15.36 MSPS, 10 dB SNR (snowy long-range FPV) */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 10.0f, -120000.0f, 4000000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        memcpy(out_10db, d.fb, sizeof(out_10db));
        double psnr = compute_luma_psnr(ref_img, out_10db);

        printf("TEST2 15.36M 10dB SNOWY FPV:         fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr);
        if (fields < 2 || d.hsync_count < 550 || psnr < 14.0) {
            fprintf(stderr, "FAIL TEST2\n");
            failures++;
        }
        free(iq);
    }

    /* Test 3: 7.68 MSPS (bw_code=3, 30.72 MB/s raw 1-ant), 22 dB SNR, luma */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 7680000u, 3, 22.0f, 90000.0f, 2500000.0f, 1, &nsamp);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 7680000u, 0);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i16(&d, iq, nsamp);
        double dt = now_ms() - t0;
        memcpy(out_768m, d.fb, sizeof(out_768m));
        double psnr = compute_luma_psnr(ref_img, out_768m);
        double ms_per_field = dt / 3.0;

        printf("TEST3  7.68M 22dB BW3 LUMA:          fields=%d hsync=%u vsync=%u psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 600 || psnr < 20.0) {
            fprintf(stderr, "FAIL TEST3\n");
            failures++;
        }
        free(iq);
    }

    /* Test 4: AP FM-S8 route — integer phase LUT + E3T baseband pipeline */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);
        const char *dump_ph = getenv("ODJI_DUMP_PHASE");
        if (dump_ph) {
            FILE *df = fopen(dump_ph, "wb");
            if (df) { fwrite(ph, 1, nsamp, df); fclose(df); }
        }
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 15360000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_phase_i8(&d, ph, nsamp);
        double dt = now_ms() - t0;
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double ms_per_field = dt / 3.0;

        printf("TEST4 15.36M AP8 LUT PHASE:          fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 550 || d.vsync_count < 1 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST4\n");
            failures++;
        }
        free(ph);
        free(iq);
    }

    /* Test 5: HOST8 route — 7.68 MSPS int8 I/Q + E3T discriminator */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 7680000u, 3, 25.0f, 90000.0f, 2500000.0f, 1, &nsamp);
        int8_t *iq8 = iq16_to_i8(iq, nsamp, 8);
        fm_cvbs_demod_t d;
        fm_cvbs_init(&d, 7680000u, 1);

        double t0 = now_ms();
        int fields = fm_cvbs_process_i8(&d, iq8, nsamp);
        double dt = now_ms() - t0;
        double psnr = compute_luma_psnr(ref_img, d.fb);
        double ms_per_field = dt / 3.0;

        printf("TEST5  7.68M HOST8 INT8 I/Q:         fields=%d hsync=%u vsync=%u color=%d psnr=%.2fdB time=%.2fms/field (%.1f fps)\n",
               fields, d.hsync_count, d.vsync_count, d.color_locked, psnr, ms_per_field, 1000.0 / ms_per_field);
        if (fields < 2 || d.hsync_count < 550 || d.vsync_count < 1 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST5\n");
            failures++;
        }
        free(iq8);
        free(iq);
    }

    /* Test 6: AP8 split-block continuity — one long buffer vs 4 KiB chunks */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 3, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);
        fm_cvbs_demod_t d_whole, d_split;
        fm_cvbs_init(&d_whole, 15360000u, 1);
        fm_cvbs_init(&d_split, 15360000u, 1);
        int fields_w = fm_cvbs_process_phase_i8(&d_whole, ph, nsamp);
        int fields_s = 0;
        for (uint32_t off = 0; off < nsamp; off += 4096u) {
            uint32_t n = nsamp - off;
            if (n > 4096u) n = 4096u;
            fields_s += fm_cvbs_process_phase_i8(&d_split, ph + off, n);
        }
        double psnr = compute_luma_psnr(ref_img, d_split.fb);
        int same = memcmp(d_whole.fb, d_split.fb, sizeof(d_whole.fb)) == 0;
        printf("TEST6 AP8 SPLIT 4K BLOCKS:           fields=%d/%d same_fb=%d hsync=%u psnr=%.2fdB\n",
               fields_w, fields_s, same, d_split.hsync_count, psnr);
        if (fields_w != fields_s || !same || d_split.hsync_count < 550 || psnr < 18.0) {
            fprintf(stderr, "FAIL TEST6\n");
            failures++;
        }
        free(ph);
        free(iq);
    }

    /* Test 7: Full-Field TBC + Rolling Half-Field Beam-Racing TBC + NEON 4:3 Band Blit + 6 ms DMA pause recovery */
    {
        uint32_t nsamp = 0;
        int16_t *iq = synthesize_ntsc_fm_iq(ref_img, 15360000u, 4, 25.0f, 180000.0f, 4000000.0f, 1, &nsamp);
        int8_t *ph = iq_to_fm_s8(iq, nsamp);

        /* 7a. Full-field TBC acquire on field 0..1 */
        fm_cvbs_demod_t d_full, d_slice;
        fm_cvbs_init(&d_full, 15360000u, 1);
        fm_cvbs_set_video_mode(&d_full, CVBS_VMODE_QUALITY);
        uint32_t f_len = 262144u; /* 17.07 ms NTSC field */
        double t0 = now_ms();
        int ok_full = fm_cvbs_decode_field_tbc_i8(&d_full, ph + 80000u, f_len);
        double dt_full = now_ms() - t0;
        int dy_full = 0;
        double psnr_full = compute_best_dy_psnr(ref_img, d_full.fb, &dy_full);

        printf("TEST7 FULL-FIELD TBC (QUALITY):      ok=%d std=%s vs=%d clr=%d L=%.3f psnr=%.2fdB(dy=%d) time=%.2fms\n",
               ok_full, d_full.detected_std == CVBS_STD_PAL ? "PAL" : "NTSC",
               d_full.tbc_has_vsync, d_full.color_locked, d_full.tbc_L_exact, psnr_full, dy_full, dt_full);
        if (!ok_full || !d_full.tbc_has_vsync || !d_full.color_locked || psnr_full < 22.0) {
            fprintf(stderr, "FAIL TEST7 (full TBC)\n");
            failures++;
        }

        /* 7b. Rolling Half-Field Beam-Racing TBC (Slice 0 + Slice 1 on next field) */
        memcpy(&d_slice, &d_full, sizeof(d_slice));
        double L = d_slice.tbc_L_exact;
        double v_abs = 80000.0 + d_slice.tbc_vsync_off + 262.0 * L;
        /* Slice 0 window: [v_abs - 6*L .. v_abs + (20 + 120 + 5)*L] */
        uint32_t s0_start = (uint32_t)(v_abs - 6.0 * L);
        uint32_t s0_end   = (uint32_t)(v_abs + (20.0 + 120.0 + 5.0) * L);
        double v_rel0 = v_abs - (double)s0_start;
        double ts0 = now_ms();
        int ok_s0 = fm_cvbs_decode_slice_tbc_i8(&d_slice, ph + s0_start, s0_end - s0_start, 0, &v_rel0);
        double dt_s0 = now_ms() - ts0;
        double v_snapped = (double)s0_start + v_rel0;

        /* Slice 1 window: [v_snapped + (20 + 120 - 3)*L .. v_snapped + (20 + 240 + 3)*L] */
        uint32_t s1_start = (uint32_t)(v_snapped + (20.0 + 120.0 - 3.0) * L);
        uint32_t s1_end   = (uint32_t)(v_snapped + (20.0 + 240.0 + 3.0) * L);
        double v_rel1 = v_snapped - (double)s1_start;
        double ts1 = now_ms();
        int ok_s1 = fm_cvbs_decode_slice_tbc_i8(&d_slice, ph + s1_start, s1_end - s1_start, 1, &v_rel1);
        double dt_s1 = now_ms() - ts1;
        int dy_slice = 0;
        double psnr_slice = compute_best_dy_psnr(ref_img, d_slice.fb, &dy_slice);
        /* Compare against full-field TBC decoded on the SAME field 1 window (proves zero midline seam!) */
        fm_cvbs_demod_t d_f1;
        fm_cvbs_init(&d_f1, 15360000u, 1);
        fm_cvbs_set_video_mode(&d_f1, CVBS_VMODE_QUALITY);
        fm_cvbs_decode_field_tbc_i8(&d_f1, ph + s0_start, f_len);
        double psnr_vs_same = compute_luma_psnr(d_f1.fb, d_slice.fb);

        /* Verify NEON 4:3 & 16:9 band blit (two halves == single full blit bit-exact!) */
        static uint32_t c_full43[640 * 360], c_band43[640 * 360];
        static uint32_t c_full16[640 * 360], c_band16[640 * 360];
        fm_cvbs_blit_640x360_aspect(&d_slice, c_full43, 640, 0);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band43, 640, 0, 0, 180);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band43, 640, 0, 180, 360);
        fm_cvbs_blit_640x360_aspect(&d_slice, c_full16, 640, 1);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band16, 640, 1, 0, 180);
        fm_cvbs_blit_band_640x360_aspect(&d_slice, c_band16, 640, 1, 180, 360);
        int blit_eq = (memcmp(c_full43, c_band43, sizeof(c_full43)) == 0 &&
                       memcmp(c_full16, c_band16, sizeof(c_full16)) == 0);

        printf("TEST8 ROLLING HALF-FIELD SLICE TBC:  s0=%d(%.2fms) s1=%d(%.2fms) clr=%d psnr=%.2fdB(dy=%d) vs_same=%.2fdB blit_eq=%d\n",
               ok_s0, dt_s0, ok_s1, dt_s1, d_slice.color_locked, psnr_slice, dy_slice, psnr_vs_same, blit_eq);
        if (!ok_s0 || !ok_s1 || !d_slice.color_locked || dy_slice != dy_full || psnr_slice < 22.0 || psnr_vs_same < 32.0 || !blit_eq) {
            fprintf(stderr, "FAIL TEST8 (rolling half-field TBC)\n");
            failures++;
        }

        /* 7c. 6.000 ms Sparrow2 DMA pause injection -> slice MUST detect discontinuity (return 0)
         *     and full-field TBC MUST recover cleanly! */
        uint32_t pause_skip = 92160u; /* exact 6.000 ms @ 15.36 MSPS */
        uint32_t cut_off = s0_start + 50000u;
        uint32_t paused_len = f_len;
        int8_t *paused_bb = (int8_t *)malloc(paused_len);
        memcpy(paused_bb, ph + s0_start, 50000u);
        memcpy(paused_bb + 50000u, ph + cut_off + pause_skip, paused_len - 50000u);
        double v_rel_p = v_abs - (double)s0_start;
        int ok_s0_paused = fm_cvbs_decode_slice_tbc_i8(&d_slice, paused_bb, s0_end - s0_start, 0, &v_rel_p);
        int ok_full_recov = fm_cvbs_decode_field_tbc_i8(&d_slice, paused_bb, paused_len);
        int dy_rec = 0;
        double psnr_recov = compute_best_dy_psnr(ref_img, d_slice.fb, &dy_rec);
        printf("TEST9 6.000ms DMA PAUSE RECOVERY:    slice_reject=%d full_recov=%d psnr=%.2fdB(dy=%d)\n",
               ok_s0_paused == 0 ? 1 : 0, ok_full_recov, psnr_recov, dy_rec);
        if (ok_s0_paused != 0 || !ok_full_recov || psnr_recov < 20.0) {
            fprintf(stderr, "FAIL TEST9 (6 ms DMA pause recovery)\n");
            failures++;
        }

        /* 7d. 4-Strip (Quarter-Field) Beam-Racing TBC (AnalG3N v9.1):
         *     Decode Field 1 as 4 independent 60-line strips (~4.17 ms each!), verify zero seams
         *     vs full-field TBC, bit-exact 4-band canvas blit, and frames_completed increment! */
        fm_cvbs_demod_t d_q;
        memcpy(&d_q, &d_full, sizeof(d_q));
        double Lq = d_q.tbc_L_exact;
        double vq_abs = 80000.0 + d_q.tbc_vsync_off + 262.0 * Lq;
        uint32_t f_before_q = d_q.frames_completed;
        int q_ok = 1;
        double q_ms = 0.0;
        for (int k = 0; k < 4 && q_ok; k++) {
            int y0 = k * 60;
            int y1 = (k + 1) * 60;
            uint32_t qs = (k == 0) ? (uint32_t)(vq_abs - 6.0 * Lq)
                                   : (uint32_t)(vq_abs + (20.0 + (double)(y0 - 3)) * Lq);
            uint32_t qe = (k == 3) ? (uint32_t)(vq_abs + (20.0 + 240.0 + 3.0) * Lq)
                                   : (uint32_t)(vq_abs + (20.0 + (double)(y1 + 5)) * Lq);
            double v_relq = vq_abs - (double)qs;
            double tq0 = now_ms();
            int ok_k = fm_cvbs_decode_strip_tbc_i8(&d_q, ph + qs, qe - qs, k, 4, &v_relq);
            q_ms += now_ms() - tq0;
            if (!ok_k) q_ok = 0;
            if (k == 0) vq_abs = (double)qs + v_relq;
        }
        int dy_q = 0;
        double psnr_q = compute_best_dy_psnr(ref_img, d_q.fb, &dy_q);
        double psnr_q_same = compute_luma_psnr(d_f1.fb, d_q.fb);
        static uint32_t q_full43[640 * 360], q_band43[640 * 360];
        static uint32_t q_full16[640 * 360], q_band16[640 * 360];
        fm_cvbs_blit_640x360_aspect(&d_q, q_full43, 640, 0);
        fm_cvbs_blit_640x360_aspect(&d_q, q_full16, 640, 1);
        for (int k = 0; k < 4; k++) {
            fm_cvbs_blit_band_640x360_aspect(&d_q, q_band43, 640, 0, k * 90, (k + 1) * 90);
            fm_cvbs_blit_band_640x360_aspect(&d_q, q_band16, 640, 1, k * 90, (k + 1) * 90);
        }
        int q_blit_eq = (memcmp(q_full43, q_band43, sizeof(q_full43)) == 0 &&
                         memcmp(q_full16, q_band16, sizeof(q_full16)) == 0);
        printf("TEST10 4-STRIP QUARTER-FIELD TBC:    ok=%d(%.2fms/4) f_inc=%u clr=%d psnr=%.2fdB(dy=%d) vs_same=%.2fdB blit_eq=%d\n",
               q_ok, q_ms, d_q.frames_completed - f_before_q, d_q.color_locked,
               psnr_q, dy_q, psnr_q_same, q_blit_eq);
        if (!q_ok || (d_q.frames_completed - f_before_q) != 1u || !d_q.color_locked ||
            dy_q != dy_full || psnr_q < 22.0 || psnr_q_same < 32.0 || !q_blit_eq) {
            fprintf(stderr, "FAIL TEST10 (4-strip quarter-field TBC)\n");
            failures++;
        }

        free(paused_bb);
        free(ph);
        free(iq);
    }

    if (ppm_out) {
        save_quad_ppm(ppm_out, ref_img, out_25db, out_10db, out_768m);
        printf("Wrote 4-panel visual verification PPM: %s\n", ppm_out);
    }

    if (failures == 0) {
        printf("fm_cvbs_demod host test: ALL PASS\n");
        return 0;
    }
    return 1;
}
