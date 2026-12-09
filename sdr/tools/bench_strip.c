/*
 * bench_strip.c — offline timing of the 4-strip TBC decoder on a raw FM-S8 capture.
 *
 *   bench_strip <fmdump.s8> [rounds] [threads 1|3] [std 1=NTSC 2=PAL]
 *
 * The capture is what the daemon's "dump-fm" command writes (15.36 MSPS FM-S8).
 * One full-field TBC decode acquires lock, then the strips are decoded over the
 * capture the same way the daemon's STRIP4 path does it, `rounds` times.  The
 * worker split (caller + 2 helpers, rows cut in thirds) mirrors parfor_dispatch.
 * Build with -DFMCVBS_PROF so fm_cvbs_demod.c reports its phase timers.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../fm_cvbs_demod.h"

extern uint64_t fmcvbs_prof_acc[8];

uint64_t fmcvbs_prof_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static fm_cvbs_demod_t g_d;
static volatile unsigned g_gen, g_done[2];
static volatile int g_rows;
static fm_cvbs_slice_fn volatile g_fn;
static void *volatile g_ctx;
static uint64_t g_slice_ns[3];

static void *helper(void *arg)
{
    int id = (int)(intptr_t)arg;
    unsigned seen = 0;
    for (;;) {
        unsigned g;
        while ((g = __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE)) == seen) __asm__ volatile("yield" ::: "memory");
        seen = g;
        int total = g_rows;
        int y0 = (id == 0) ? (total / 3) : ((total * 2) / 3);
        int y1 = (id == 0) ? ((total * 2) / 3) : total;
        uint64_t t0 = fmcvbs_prof_now_ns();
        if (y1 > y0) g_fn(y0, y1, id + 1, g_ctx);
        g_slice_ns[id + 1] += fmcvbs_prof_now_ns() - t0;
        __atomic_store_n(&g_done[id], seen, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void parfor3(int total, fm_cvbs_slice_fn fn, void *ctx)
{
    if (total < 24) { fn(0, total, 0, ctx); return; }
    g_rows = total; g_fn = fn; g_ctx = ctx;
    unsigned gen = g_gen + 1u;
    __atomic_store_n(&g_gen, gen, __ATOMIC_RELEASE);
    uint64_t t0 = fmcvbs_prof_now_ns();
    fn(0, total / 3, 0, ctx);
    g_slice_ns[0] += fmcvbs_prof_now_ns() - t0;
    while (__atomic_load_n(&g_done[0], __ATOMIC_ACQUIRE) != gen ||
           __atomic_load_n(&g_done[1], __ATOMIC_ACQUIRE) != gen) __asm__ volatile("yield" ::: "memory");
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <fmdump.s8> [rounds] [threads] [std] [strips]\n", argv[0]); return 2; }
    int rounds  = argc > 2 ? atoi(argv[2]) : 50;
    int threads = argc > 3 ? atoi(argv[3]) : 3;
    int std     = argc > 4 ? atoi(argv[4]) : 1;
    int ns      = argc > 5 ? atoi(argv[5]) : 4;   /* strips per field: 2, 4, 6 or 8 */
    if (ns < 2 || ns > 8) ns = 4;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("open"); return 1; }
    static int8_t cap[4 << 20];
    size_t n = fread(cap, 1, sizeof(cap), f);
    fclose(f);

    fm_cvbs_init(&g_d, 15360000u, 1);
    fm_cvbs_set_video_mode(&g_d, CVBS_VMODE_QUALITY);
    fm_cvbs_set_standard(&g_d, std == 2 ? CVBS_STD_PAL : CVBS_STD_NTSC);
    if (threads == 3) {
        pthread_t th;
        pthread_create(&th, NULL, helper, (void *)0);
        pthread_create(&th, NULL, helper, (void *)1);
        fm_cvbs_set_parfor(&g_d, parfor3);
    }

    const uint32_t field_b = (std == 2) ? 315392u : 262144u;
    int ok = 0;
    for (int tries = 0; tries < 4 && !ok; tries++) ok = fm_cvbs_decode_field_tbc_i8(&g_d, cap, field_b);
    if (!ok) { fprintf(stderr, "full-field TBC found no lock\n"); return 1; }
    const int    is_pal   = (g_d.detected_std == CVBS_STD_PAL);
    const int    first    = is_pal ? 23 : 20, active_h = is_pal ? 288 : 240, strip_h = active_h / ns;
    const double vs0      = g_d.tbc_vsync_off;
    const double frame_l  = is_pal ? 625.0 : 525.0;
    const double nl0      = (g_d.tbc_field_lines > 250.0) ? g_d.tbc_field_lines : frame_l * 0.5;
    printf("lock: std=%s L=%.3f vsync_off=%.1f next=%.1f lines bytes=%zu\n", is_pal ? "PAL" : "NTSC",
           g_d.tbc_L_exact, vs0, nl0, n);

    memset(fmcvbs_prof_acc, 0, sizeof(fmcvbs_prof_acc));
    memset(g_slice_ns, 0, sizeof(g_slice_ns));
    static int8_t win[512 << 10];
    uint64_t t_strip[8] = {0}, t_max[8] = {0};
    int n_ok[8] = {0}, n_try[8] = {0};
    for (int r = 0; r < rounds; r++) {
        double vabs = vs0, next_l = nl0;
        for (;;) {
            const double L = g_d.tbc_L_exact;
            int done = 0;
            for (int k = 0; k < ns; k++) {
                const int y0 = k * strip_h, y1 = (k == ns - 1) ? active_h : (k + 1) * strip_h;
                double ws = (k == 0) ? vabs - 6.0 * L : vabs + (double)(first + y0 - 3) * L;
                double we = (k == ns - 1) ? vabs + (double)(first + active_h + 3) * L : vabs + (double)(first + y1 + 5) * L;
                if (ws < 0.0 || we > (double)n) { done = 1; break; }
                uint32_t w0 = (uint32_t)ws, wl = (uint32_t)((uint64_t)we - w0);
                memcpy(win, cap + w0, wl);
                double vrel = vabs - (double)w0;
                uint64_t t0 = fmcvbs_prof_now_ns();
                int sok = fm_cvbs_decode_strip_tbc_i8(&g_d, win, wl, k, ns, &vrel);
                uint64_t dt = fmcvbs_prof_now_ns() - t0;
                n_try[k]++;
                if (r == 0) printf("  field@%9.0f strip %d: %s", vabs, k, sok ? "ok\n" : "FAIL");
                if (r == 0 && !sok) printf(" code %d arg %d\n", g_d.strip_fail, g_d.strip_fail_arg);
                if (sok) {
                    n_ok[k]++;
                    t_strip[k] += dt;
                    if (dt > t_max[k]) t_max[k] = dt;
                    if (k == 0) { vabs = (double)w0 + vrel; next_l = g_d.tbc_field_lines; }
                }
            }
            if (done) break;
            /* NTSC field origins alternate 263 / 262 lines apart (see tbc_ntsc_next_lines) */
            vabs += next_l * g_d.tbc_L_exact;
            next_l = frame_l - next_l;
        }
    }
    int tot_ok = 0;
    for (int k = 0; k < ns; k++) tot_ok += n_ok[k];
    for (int k = 0; k < ns; k++)
        printf("strip %d: ok %d/%d  avg %.0f us  max %.0f us\n", k, n_ok[k], n_try[k],
               n_ok[k] ? t_strip[k] / 1e3 / n_ok[k] : 0.0, t_max[k] / 1e3);
    static const char *names[8] = { "hist+thr", "vscan(s0)", "analyze(par)", "burst+map",
                                    "render(par)", "postproc", "total", "gapfill+pp" };
    if (tot_ok > 0) {
        printf("per strip (avg over %d ok strips):\n", tot_ok);
        for (int i = 0; i < 8; i++) printf("  %-13s %7.0f us\n", names[i], fmcvbs_prof_acc[i] / 1e3 / tot_ok);
        printf("  parfor slices: t0 %.0f  t1 %.0f  t2 %.0f us/strip\n", g_slice_ns[0] / 1e3 / tot_ok,
               g_slice_ns[1] / 1e3 / tot_ok, g_slice_ns[2] / 1e3 / tot_ok);
    }
    /* Output frame for visual A/B: 640 x active_h PPM next to the capture. */
    char out[512];
    snprintf(out, sizeof(out), "%s.bench.ppm", argv[1]);
    FILE *o = fopen(out, "wb");
    if (o) {
        fprintf(o, "P6\n640 %d\n255\n", active_h);
        for (int i = 0; i < 640 * active_h; i++) {
            uint32_t p = g_d.fb[i];
            uint8_t rgb[3] = { (uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p };
            fwrite(rgb, 1, 3, o);
        }
        fclose(o);
    }
    return 0;
}
