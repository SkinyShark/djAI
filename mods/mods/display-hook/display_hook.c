/*
 * mod_display_hook — pass-through interposition of the Goggles 3 / N3 display
 * push + opt-in 1080p USB/TCP Live Screen Mirror streamer (original MIT code).
 *
 * Features:
 *   - Interposes duss_hal_display_push_frame via RTLD_NEXT so AnalG3N's menu
 *     (mod_analog_menu) and live Analog FPV (mod_sdr_view) composite flicker-free
 *     under a single mutex right before the display engine pushes each frame.
 *   - Opt-in Live Screen Mirror server on 127.0.0.1:5900 (forwarded over USB via
 *     `adb forward tcp:5900 tcp:5900` by tools/g3_mirror.py):
 *       * ZERO extra RAM & ZERO CPU overhead when no PC client is connected.
 *       * On client connect: allocates snapshot + JPEG buffers, captures live
 *         1920x1080 (or 960x540) frames from dji_glasses's DMA-BUF surface on
 *         every push/repush/push_sync (plus a 200 ms static-screen heartbeat),
 *         encodes baseline JPEG on a background worker thread, and streams
 *         AG3N framed packets with live FPS / push-count / encode-time telemetry.
 *       * Frees all buffers immediately when the client disconnects.
 *
 * License: MIT. Original code for AnalG3N (based on OpenDJI).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../../api.h"
#include "mjpeg_enc.h"

#define DH_STATE        "/data/local/tmp/odji/display-hook.state"
#define DH_LOG          "/data/local/tmp/odji/display-hook.log"
#define DH_FRAME_W      1920
#define DH_FRAME_H      1080
#define DH_FRAME_BYTES  ((size_t)DH_FRAME_W * DH_FRAME_H * 4u)
#define DH_MAX_SURF     8
#define DH_MIRROR_PORT  5900
#define DH_MIRROR_MAGIC 0x4E334741u /* "AG3N" little-endian */
#define DH_JPEG_CAP     (4u * 1024u * 1024u) /* 4 MB (1 MB/strip) fits full-screen Analog static at Q=95 */

#define DH_FLAG_LIVE_PUSH     (1u << 0)
#define DH_FLAG_HEARTBEAT     (1u << 1)
#define DH_FLAG_ANALOG_ACTIVE (1u << 2)
#define DH_FLAG_KEEP_AWAKE    (1u << 3)

typedef struct __attribute__((packed)) {
    uint32_t magic;      /* "AG3N" */
    uint16_t flags;      /* bit 0 = half-res 960x540 */
    uint16_t max_fps;    /* 1..60 */
    uint16_t quality;    /* 30..95 */
    uint16_t reserved;
} dh_mirror_req_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;      /* "AG3N" */
    uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t jpeg_len;
    uint32_t encode_us;
    uint32_t push_count;
    uint32_t flags;
} dh_mirror_hdr_t;

typedef int (*dh_push_fn)(void *, int, void *);

static dh_push_fn g_real;
static volatile unsigned long g_pushes;
static void (*g_pre_push)(void);
static void (*g_sdr_pre_push)(void);
static pthread_mutex_t g_push_mtx = PTHREAD_MUTEX_INITIALIZER;
static void *g_last_handle;
static int g_last_plane;
static void *g_last_buf;
static volatile int g_have_args;

/* ---- Pure helpers (host-tested) ---------------------------------------- */

/* Parse /proc/self/maps for exact 1920x1080 ARGB8888 /dmabuf: surfaces. */
static int dh_maps_find(const char *maps, uintptr_t *out, int cap)
{
    if (!maps || !out || cap <= 0) return 0;
    int n = 0;
    const char *p = maps;
    while (*p && n < cap) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        unsigned long s = 0, e = 0;
        char perm[8] = {0};
        if (sscanf(p, "%lx-%lx %7s", &s, &e, perm) == 3 &&
            (size_t)(e - s) == DH_FRAME_BYTES &&
            perm[0] == 'r' && perm[1] == 'w' &&
            memmem(p, len, "/dmabuf:", 8) != NULL) {
            int dup = 0;
            for (int i = 0; i < n; i++)
                if (out[i] == (uintptr_t)s) { dup = 1; break; }
            if (!dup) out[n++] = (uintptr_t)s;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return n;
}

/* Fast 64-sample FNV-1a hash across a 1920x1080 surface (~1 us) to identify
 * which double-buffered DMA-BUF surface changed without dereferencing HAL structs. */
static uint64_t dh_surf_hash(const uint32_t *fb)
{
    uint64_t h = 14695981039346656037ULL;
    const size_t total = (size_t)DH_FRAME_W * DH_FRAME_H;
    const size_t step  = total / 64u;
    for (size_t i = 0; i < 64u; i++) {
        h ^= (uint64_t)fb[i * step + (i * 17u) % 64u];
        h *= 1099511628211ULL;
    }
    return h;
}

/* ---- Mirror capture shared state (all guarded by g_push_mtx / atomics) -- */

static volatile int  g_mirror_want;    /* 1 only when client connected & encoder waiting */
static volatile int  g_mirror_ready;   /* 1 when a live push woke the encoder */
static volatile uint32_t g_push_gen;   /* bumped on every push/repush/push_sync */
static uint32_t      g_mirror_flags;
static uintptr_t     g_surfs[DH_MAX_SURF];
static uint64_t      g_surf_hashes[DH_MAX_SURF];
static int           g_nsurf;
static int           g_active_surf;

static pthread_mutex_t g_mirror_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_mirror_cond = PTHREAD_COND_INITIALIZER;

#ifndef ODJI_DISPLAY_HOOK_TEST
static int dh_scan_maps_locked(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return g_nsurf;
    size_t cap = 512u * 1024u, off = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) { fclose(f); return g_nsurf; }
    for (;;) {
        if (off + 32768u > cap) {
            size_t ncap = cap * 2u;
            if (ncap > 8u * 1024u * 1024u) break;
            char *nb = (char *)realloc(buf, ncap);
            if (!nb) break;
            buf = nb;
            cap = ncap;
        }
        size_t got = fread(buf + off, 1, 32768u, f);
        off += got;
        if (got < 32768u) break;
    }
    fclose(f);
    buf[off < cap ? off : cap - 1u] = 0;
    g_nsurf = dh_maps_find(buf, g_surfs, DH_MAX_SURF);
    free(buf);
    if (g_active_surf >= g_nsurf) g_active_surf = 0;
    return g_nsurf;
}
#endif

/* Pick the surface that changed since last grab (handles double-buffered UI cleanly). */
#ifndef ODJI_DISPLAY_HOOK_TEST
static const uint32_t *dh_pick_surface_locked(void)
{
    if (g_nsurf <= 0) return NULL;
    int picked = g_active_surf;
    for (int i = 0; i < g_nsurf; i++) {
        const uint32_t *fb = (const uint32_t *)g_surfs[i];
        uint64_t h = dh_surf_hash(fb);
        if (h != g_surf_hashes[i]) {
            g_surf_hashes[i] = h;
            picked = i;
        }
    }
    g_active_surf = picked;
    return (const uint32_t *)g_surfs[picked];
}
#endif

/* Called under g_push_mtx right after pre-push hooks have composited onto the
 * DMA-BUF surface. No-op (1 atomic inc + 1 atomic load) when no mirror client is connected. */
static inline void dh_mirror_capture_locked(uint32_t flags)
{
    __atomic_add_fetch(&g_push_gen, 1u, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&g_mirror_want, __ATOMIC_ACQUIRE))
        return;
    /* Wake the mirror thread immediately — let it copy & encode off the UI push
     * thread so dji_glasses never stalls waiting on uncached DMA-BUF reads! */
    __atomic_store_n(&g_mirror_want, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_mirror_mtx);
    g_mirror_flags = flags;
    g_mirror_ready = 1;
    pthread_cond_signal(&g_mirror_cond);
    pthread_mutex_unlock(&g_mirror_mtx);
}

/* ---- Exported display hook API ----------------------------------------- */

__attribute__((visibility("default")))
void odji_display_hook_set_pre_push(void (*cb)(void))
{
    g_pre_push = cb;
}

__attribute__((visibility("default")))
void odji_display_hook_set_sdr_pre_push(void (*cb)(void))
{
    g_sdr_pre_push = cb;
}

/* Pure helper for the host test: forward one call and count it. */
int dh_forward(dh_push_fn real, void *h, int plane, void *buf,
               volatile unsigned long *count)
{
    if (count) (*count)++;
    if (!real) return 0;
    return real(h, plane, buf);
}

__attribute__((visibility("default")))
int duss_hal_display_push_frame(void *display_handle, int plane_id,
                                void *frame_buf)
{
    pthread_mutex_lock(&g_push_mtx);
    if (!g_real)
        g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    if (display_handle && frame_buf) {
        g_last_handle = display_handle;
        g_last_plane = plane_id;
        g_last_buf = frame_buf;
        g_have_args = 1;
    }
    if (g_pre_push) g_pre_push();
    if (g_sdr_pre_push) g_sdr_pre_push();
    dh_mirror_capture_locked(DH_FLAG_LIVE_PUSH);
    int rc = dh_forward(g_real, display_handle, plane_id, frame_buf, &g_pushes);
    pthread_mutex_unlock(&g_push_mtx);
    if (g_real && rc == 0) odji_health_frame();
    return rc;
}

__attribute__((visibility("default")))
int odji_display_hook_repush(void)
{
    pthread_mutex_lock(&g_push_mtx);
    if (!g_real)
        g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    if (!g_have_args || !g_real) {
        pthread_mutex_unlock(&g_push_mtx);
        return -1;
    }
    dh_mirror_capture_locked(DH_FLAG_LIVE_PUSH);
    g_pushes++;
    int rc = g_real(g_last_handle, g_last_plane, g_last_buf);
    pthread_mutex_unlock(&g_push_mtx);
    if (rc == 0) odji_health_frame();
    return rc;
}

__attribute__((visibility("default")))
int odji_display_hook_push_sync(void (*blit_cb)(void *ctx), void *ctx)
{
    pthread_mutex_lock(&g_push_mtx);
    if (blit_cb) blit_cb(ctx);
    if (!g_real)
        g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    if (!g_have_args || !g_real) {
        pthread_mutex_unlock(&g_push_mtx);
        return -1;
    }
    dh_mirror_capture_locked(DH_FLAG_LIVE_PUSH);
    g_pushes++;
    int rc = g_real(g_last_handle, g_last_plane, g_last_buf);
    pthread_mutex_unlock(&g_push_mtx);
    if (rc == 0) odji_health_frame();
    return rc;
}

/* ---- Keep OLED displays awake while a PC mirror client is connected ----
 *
 * Instead of spoofing ProximityManager (which would also enable off-head IMU
 * double-tap Real View / Seethrough PiP and hide on-head transitions from EW),
 * we interpose only DeviceDisplayBackLightControlMode_set_func (libew_gls.so):
 *   mode 1 = DIM, mode 2 = OFF, mode 3 = ON.
 * ProximityManager, IdleManager, and VstManager continue to see authentic
 * sensor data, while the OLED panel stays awake during active PC mirroring
 * and cleanly returns to DJI's desired backlight state on disconnect.
 *
 * Also handles cold dji_glasses restarts where the previous process left the
 * OLED panel in hardware sleep (dji.debug.lcd_recover == "disable") while the
 * new dji_glasses starts with last_bl_mode == 3 (ON): cycling OFF -> wait -> ON
 * forces bl_power_ctrl_task to exit hardware sleep and restore brightness. */

#define DH_BL_DIM 1
#define DH_BL_OFF 2
#define DH_BL_ON  3

typedef int   (*dh_bl_set_fn)(void *user_data, int mode);
typedef void *(*dh_get_ud_fn)(void);

static pthread_mutex_t g_bl_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int    g_mirror_connected;
static dh_bl_set_fn    g_real_bl_set;
static dh_get_ud_fn    g_get_user_data;
static void           *g_bl_ud;
static int             g_bl_wanted  = DH_BL_ON;
static int             g_bl_applied = DH_BL_ON;
static uint64_t        g_bl_off_us;
static uint64_t        g_bl_on_us;

#ifdef ODJI_DISPLAY_HOOK_TEST
static int g_test_hw_off;
#endif

static uint64_t dh_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static int dh_bl_recently_woke(void)
{
#ifdef ODJI_DISPLAY_HOOK_TEST
    return 0;
#else
    if (g_bl_on_us == 0) return 0;
    return (dh_now_us() - g_bl_on_us) < 600000ULL;
#endif
}

static void dh_resolve_bl(void)
{
    if (!g_real_bl_set)
        g_real_bl_set = (dh_bl_set_fn)dlsym(RTLD_NEXT,
                                            "DeviceDisplayBackLightControlMode_set_func");
    if (!g_get_user_data)
        g_get_user_data = (dh_get_ud_fn)dlsym(RTLD_NEXT,
                                              "DjiGuiMwAdapterGetUserData");
}

static int dh_panel_is_hw_off(void)
{
#ifdef ODJI_DISPLAY_HOOK_TEST
    return g_test_hw_off ? 1 : 0;
#elif defined(__ANDROID__)
    char val[PROP_VALUE_MAX] = {0};
    if (__system_property_get("dji.debug.lcd_recover", val) > 0 &&
        strcmp(val, "disable") == 0)
        return 1;
    return 0;
#else
    return 0;
#endif
}

static int dh_bl_force_on_locked(void)
{
    dh_resolve_bl();
    if (!g_real_bl_set) return -1;
    void *ud = g_bl_ud;
    if (!ud && g_get_user_data)
        ud = g_get_user_data();
    if (!ud) return -1;

    int hw_off = dh_panel_is_hw_off();
    if (g_bl_applied == DH_BL_ON && dh_bl_recently_woke())
        return 0;
    if (g_bl_applied != DH_BL_OFF && hw_off) {
        int rc_off = g_real_bl_set(ud, DH_BL_OFF);
        if (rc_off != 0) return rc_off;
        g_bl_applied = DH_BL_OFF;
        g_bl_off_us  = dh_now_us();
    }
    if (g_bl_applied != DH_BL_ON) {
#ifndef ODJI_DISPLAY_HOOK_TEST
        /* Ensure bl_power_ctrl_task finishes transitioning last_power -> 0
         * before we post 1; otherwise it reads 1 == last_power and skips wake. */
        if (g_bl_off_us != 0) {
            uint64_t now = dh_now_us();
            if (now < g_bl_off_us + 200000ULL) {
                usleep((useconds_t)((g_bl_off_us + 200000ULL) - now));
            }
        }
#endif
        int rc_on = g_real_bl_set(ud, DH_BL_ON);
        if (rc_on != 0) return rc_on;
        g_bl_applied = DH_BL_ON;
        g_bl_on_us   = dh_now_us();
    }
    return 0;
}

static int dh_bl_ensure_awake(void)
{
    pthread_mutex_lock(&g_bl_mtx);
    int rc = dh_bl_force_on_locked();
    pthread_mutex_unlock(&g_bl_mtx);
    return rc;
}

static void dh_bl_restore_after_mirror(void)
{
    pthread_mutex_lock(&g_bl_mtx);
    dh_resolve_bl();
    void *ud = g_bl_ud;
    if (!ud && g_get_user_data)
        ud = g_get_user_data();
    if (g_real_bl_set && ud && g_bl_wanted != g_bl_applied) {
        int target = g_bl_wanted;
        if (target == DH_BL_ON) {
            (void)dh_bl_force_on_locked();
        } else {
            if (g_real_bl_set(ud, target) == 0) {
                g_bl_applied = target;
                if (target == DH_BL_OFF) g_bl_off_us = dh_now_us();
            }
        }
    }
    pthread_mutex_unlock(&g_bl_mtx);
}

__attribute__((visibility("default")))
int DeviceDisplayBackLightControlMode_set_func(void *user_data, int mode)
{
    pthread_mutex_lock(&g_bl_mtx);
    dh_resolve_bl();
    if (user_data) g_bl_ud = user_data;
    g_bl_wanted = mode;

    if (__atomic_load_n(&g_mirror_connected, __ATOMIC_ACQUIRE) &&
        (mode == DH_BL_OFF || mode == DH_BL_DIM)) {
        if (g_bl_applied != DH_BL_ON || dh_panel_is_hw_off())
            (void)dh_bl_force_on_locked();
        pthread_mutex_unlock(&g_bl_mtx);
        return 0;
    }

    if (mode == DH_BL_ON && g_bl_applied != DH_BL_OFF && dh_panel_is_hw_off()) {
        int rc = dh_bl_force_on_locked();
        pthread_mutex_unlock(&g_bl_mtx);
        return rc;
    }

#ifndef ODJI_DISPLAY_HOOK_TEST
    if (mode == DH_BL_ON && g_bl_applied == DH_BL_OFF && g_bl_off_us != 0) {
        uint64_t now = dh_now_us();
        if (now < g_bl_off_us + 200000ULL)
            usleep((useconds_t)((g_bl_off_us + 200000ULL) - now));
    }
#endif

    int rc = g_real_bl_set ? g_real_bl_set(user_data, mode) : 0;
    if (rc == 0) {
        g_bl_applied = mode;
        if (mode == DH_BL_OFF) g_bl_off_us = dh_now_us();
        if (mode == DH_BL_ON)  g_bl_on_us  = dh_now_us();
    }
    pthread_mutex_unlock(&g_bl_mtx);
    return rc;
}

/* ---- 4-core parallel Baseline JPEG encoder (standard DRI + RST0..RST3) - */

typedef struct {
    const mj_ctx_t *mj;
    const uint32_t *argb;
    int             src_w, src_h, half_res;
    int             mcu_y0, mcu_y1;
    uint8_t        *out;
    size_t          cap;
    size_t          len;
} dh_strip_job_t;

static void *dh_strip_entry(void *arg)
{
    dh_strip_job_t *j = (dh_strip_job_t *)arg;
    j->len = mj_encode_strip(j->mj, j->argb, j->src_w, j->src_h, j->half_res,
                             j->mcu_y0, j->mcu_y1, j->out, j->cap);
    return NULL;
}

/* Encodes ARGB8888 across 4 threads (1080p: 4x17 MCU rows; 540p: 9+9+9+7 MCU rows)
 * using standard JPEG DRI + RST0..RST2 markers (final restart interval may be shorter
 * per ITU-T T.81). tmp_buf must hold tmp_cap bytes (e.g. DH_JPEG_CAP = 4 MB). */
static int dh_calc_strips(int mcu_rows, int *out_rows_per)
{
    int nstrips = (mcu_rows >= 4) ? 4 : ((mcu_rows >= 2) ? 2 : 1);
    int rows_per = (mcu_rows + nstrips - 1) / nstrips;
    while (nstrips > 1 && (nstrips - 1) * rows_per >= mcu_rows)
        nstrips--;
    if (out_rows_per) *out_rows_per = rows_per;
    return nstrips;
}

static size_t dh_encode_jpeg_mt(mj_ctx_t *mj, const uint32_t *argb,
                                int src_w, int src_h, int half_res,
                                int quality, uint8_t *out, size_t out_cap,
                                uint8_t *tmp_buf, size_t tmp_cap)
{
    mj_init(mj, quality);
    int dst_w = half_res ? (src_w >> 1) : src_w;
    int dst_h = half_res ? (src_h >> 1) : src_h;
    int mcu_cols = (dst_w + 15) >> 4;
    int mcu_rows = (dst_h + 15) >> 4;

    int rows_per = 0;
    int nstrips = dh_calc_strips(mcu_rows, &rows_per);
    if (nstrips == 1 || !tmp_buf || tmp_cap < 65536u) {
        return mj_encode_argb(mj, argb, src_w, src_h, half_res, quality, out, out_cap);
    }

    int restart_mcus = rows_per * mcu_cols;
    size_t hlen = mj_write_header(mj, dst_w, dst_h, restart_mcus, out, out_cap);
    if (hlen == 0) return 0;

    size_t strip_cap = tmp_cap / (size_t)nstrips;
    dh_strip_job_t jobs[4];
    pthread_t th[4];
    int spawned[4] = {0, 0, 0, 0};

    for (int i = 0; i < nstrips; i++) {
        int y0 = i * rows_per;
        int y1 = y0 + rows_per;
        if (y1 > mcu_rows) y1 = mcu_rows;
        jobs[i].mj       = mj;
        jobs[i].argb     = argb;
        jobs[i].src_w    = src_w;
        jobs[i].src_h    = src_h;
        jobs[i].half_res = half_res;
        jobs[i].mcu_y0   = y0;
        jobs[i].mcu_y1   = y1;
        jobs[i].out      = tmp_buf + (size_t)i * strip_cap;
        jobs[i].cap      = strip_cap;
        jobs[i].len      = 0;
    }

    /* Spawn strips 1..nstrips-1 in parallel, encode strip 0 on caller thread */
    for (int i = 1; i < nstrips; i++) {
        if (pthread_create(&th[i], NULL, dh_strip_entry, &jobs[i]) == 0) {
            spawned[i] = 1;
        } else {
            dh_strip_entry(&jobs[i]);
        }
    }
    dh_strip_entry(&jobs[0]);
    for (int i = 1; i < nstrips; i++) {
        if (spawned[i]) pthread_join(th[i], NULL);
    }

    size_t pos = hlen;
    for (int i = 0; i < nstrips; i++) {
        if (jobs[i].len == 0) return 0;
        if (pos + jobs[i].len + 4u > out_cap) return 0;
        memcpy(out + pos, jobs[i].out, jobs[i].len);
        pos += jobs[i].len;
        if (i + 1 < nstrips) {
            out[pos++] = 0xff;
            out[pos++] = (uint8_t)(0xd0 + (i & 7));
        }
    }
    out[pos++] = 0xff;
    out[pos++] = 0xd9;
    return pos;
}

/* Persistent 3-worker pool for zero-overhead 4-core parallel strip encoding. */
typedef struct {
    dh_strip_job_t  jobs[4];
    int             nstrips;
    int             gen;
    int             done_cnt;
    int             stop;
    pthread_mutex_t mtx;
    pthread_cond_t  cv_go;
    pthread_cond_t  cv_done;
    pthread_t       th[3];
    int             spawned[3];
} dh_pool_t;

typedef struct {
    dh_pool_t *pool;
    int        slot; /* 1..3 */
} dh_pool_arg_t;

static void *dh_pool_worker(void *varg)
{
    dh_pool_arg_t a = *(dh_pool_arg_t *)varg;
    dh_pool_t *p = a.pool;
    int slot = a.slot;
    int seen_gen = 0;
    for (;;) {
        pthread_mutex_lock(&p->mtx);
        while (!p->stop && p->gen == seen_gen)
            pthread_cond_wait(&p->cv_go, &p->mtx);
        if (p->stop) {
            pthread_mutex_unlock(&p->mtx);
            break;
        }
        seen_gen = p->gen;
        int active = (slot < p->nstrips);
        pthread_mutex_unlock(&p->mtx);

        if (active) {
            dh_strip_entry(&p->jobs[slot]);
        }

        pthread_mutex_lock(&p->mtx);
        p->done_cnt++;
        if (p->done_cnt >= 3)
            pthread_cond_signal(&p->cv_done);
        pthread_mutex_unlock(&p->mtx);
    }
    return NULL;
}

static void dh_pool_init(dh_pool_t *p, dh_pool_arg_t args[3])
{
    memset(p, 0, sizeof *p);
    pthread_mutex_init(&p->mtx, NULL);
    pthread_cond_init(&p->cv_go, NULL);
    pthread_cond_init(&p->cv_done, NULL);
    for (int i = 0; i < 3; i++) {
        args[i].pool = p;
        args[i].slot = i + 1;
        if (pthread_create(&p->th[i], NULL, dh_pool_worker, &args[i]) == 0)
            p->spawned[i] = 1;
    }
}

static void dh_pool_destroy(dh_pool_t *p)
{
    pthread_mutex_lock(&p->mtx);
    p->stop = 1;
    pthread_cond_broadcast(&p->cv_go);
    pthread_mutex_unlock(&p->mtx);
    for (int i = 0; i < 3; i++) {
        if (p->spawned[i]) pthread_join(p->th[i], NULL);
    }
    pthread_cond_destroy(&p->cv_go);
    pthread_cond_destroy(&p->cv_done);
    pthread_mutex_destroy(&p->mtx);
}

static size_t dh_encode_jpeg_pool(dh_pool_t *pool, mj_ctx_t *mj,
                                  const uint32_t *argb,
                                  int src_w, int src_h, int half_res,
                                  int quality, uint8_t *out, size_t out_cap,
                                  uint8_t *tmp_buf, size_t tmp_cap)
{
    mj_init(mj, quality);
    int dst_w = half_res ? (src_w >> 1) : src_w;
    int dst_h = half_res ? (src_h >> 1) : src_h;
    int mcu_cols = (dst_w + 15) >> 4;
    int mcu_rows = (dst_h + 15) >> 4;
    int rows_per = 0;
    int nstrips = dh_calc_strips(mcu_rows, &rows_per);
    if (nstrips == 1 || !pool || !tmp_buf || tmp_cap < 65536u ||
        !pool->spawned[0] || !pool->spawned[1] || !pool->spawned[2]) {
        return dh_encode_jpeg_mt(mj, argb, src_w, src_h, half_res, quality,
                                 out, out_cap, tmp_buf, tmp_cap);
    }

    int restart_mcus = rows_per * mcu_cols;
    size_t hlen = mj_write_header(mj, dst_w, dst_h, restart_mcus, out, out_cap);
    if (hlen == 0) return 0;

    size_t strip_cap = tmp_cap / (size_t)nstrips;
    for (int i = 0; i < nstrips; i++) {
        int y0 = i * rows_per;
        int y1 = y0 + rows_per;
        if (y1 > mcu_rows) y1 = mcu_rows;
        pool->jobs[i].mj       = mj;
        pool->jobs[i].argb     = argb;
        pool->jobs[i].src_w    = src_w;
        pool->jobs[i].src_h    = src_h;
        pool->jobs[i].half_res = half_res;
        pool->jobs[i].mcu_y0   = y0;
        pool->jobs[i].mcu_y1   = y1;
        pool->jobs[i].out      = tmp_buf + (size_t)i * strip_cap;
        pool->jobs[i].cap      = strip_cap;
        pool->jobs[i].len      = 0;
    }

    pthread_mutex_lock(&pool->mtx);
    pool->nstrips  = nstrips;
    pool->done_cnt = 0;
    pool->gen++;
    pthread_cond_broadcast(&pool->cv_go);
    pthread_mutex_unlock(&pool->mtx);

    /* Caller thread encodes strip 0 simultaneously with workers 1..3 */
    dh_strip_entry(&pool->jobs[0]);

    pthread_mutex_lock(&pool->mtx);
    while (pool->done_cnt < 3)
        pthread_cond_wait(&pool->cv_done, &pool->mtx);
    pthread_mutex_unlock(&pool->mtx);

    size_t pos = hlen;
    for (int i = 0; i < nstrips; i++) {
        if (pool->jobs[i].len == 0) return 0;
        if (pos + pool->jobs[i].len + 4u > out_cap) return 0;
        memcpy(out + pos, pool->jobs[i].out, pool->jobs[i].len);
        pos += pool->jobs[i].len;
        if (i + 1 < nstrips) {
            out[pos++] = 0xff;
            out[pos++] = (uint8_t)(0xd0 + (i & 7));
        }
    }
    out[pos++] = 0xff;
    out[pos++] = 0xd9;
    return pos;
}

/* Encode with automatic quality step-down if extreme high-frequency noise
 * (e.g. full-screen Analog static) ever overflows out_cap/tmp_cap at target Q. */
static size_t dh_encode_jpeg_adaptive(dh_pool_t *pool, mj_ctx_t *mj,
                                      const uint32_t *argb,
                                      int src_w, int src_h, int half_res,
                                      int quality, uint8_t *out, size_t out_cap,
                                      uint8_t *tmp_buf, size_t tmp_cap,
                                      int *out_used_q)
{
    static const int fallbacks[] = { 65, 45, 30 };
    size_t n = dh_encode_jpeg_pool(pool, mj, argb, src_w, src_h, half_res,
                                   quality, out, out_cap, tmp_buf, tmp_cap);
    if (n > 0) {
        if (out_used_q) *out_used_q = quality;
        return n;
    }
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
        int fq = fallbacks[i];
        if (fq >= quality) continue;
        n = dh_encode_jpeg_pool(pool, mj, argb, src_w, src_h, half_res,
                                fq, out, out_cap, tmp_buf, tmp_cap);
        if (n > 0) {
            if (out_used_q) *out_used_q = fq;
            return n;
        }
    }
    if (out_used_q) *out_used_q = 0;
    return 0;
}

/* ---- Fix stock DJI fw 01.00.1600 McTutorial::Manager uninit bug -------- */

/* In stock libapp_util.so, McTutorial::Manager::getInstance() allocates 0xe8
 * bytes via operator new and zeroes surrounding fields, but omits offset +0x38
 * (mStateMachine). Whenever preloaded mods churn jemalloc's 256-byte bin before
 * McTutorial initializes, +0x38 holds stale heap bytes (e.g. 0x79 / 0x7c) and
 * McTutorial::Manager::runStateMachine()+48 crashes with SIGSEGV on its first
 * timer tick. Zeroing +0x38 right before init() starts the timer cures it 100%. */
__attribute__((visibility("default")))
int _ZN10McTutorial7Manager4initEv(void *self)
{
    typedef int (*mc_init_fn)(void *);
    static mc_init_fn real_init;
    if (!real_init)
        real_init = (mc_init_fn)dlsym(RTLD_NEXT, "_ZN10McTutorial7Manager4initEv");
    if (self) {
        *(void **)((char *)self + 0x38) = NULL;
    }
    return real_init ? real_init(self) : 0;
}

/* ---- Runtime workers & TCP Live Mirror Server -------------------------- */

#ifndef ODJI_DISPLAY_HOOK_TEST

static void dh_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof buf - 1) n = (int)(sizeof buf - 2);
    buf[n++] = '\n';
    int fd = open(DH_LOG, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return;
    (void)!write(fd, buf, (size_t)n);
    close(fd);
}

static int dh_is_ui(void)
{
    char comm[32] = {0};
    int fd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, comm, sizeof comm - 1);
    close(fd);
    if (n <= 0) return 0;
    comm[n] = '\0';
    return strstr(comm, "dji_glasses") != NULL;
}

static void dh_write_state(void)
{
    char buf[160];
    int n = snprintf(buf, sizeof buf, "pushes=%lu real=%p surfs=%d mirror_port=%d\n",
                     g_pushes, (void *)g_real, g_nsurf, DH_MIRROR_PORT);
    if (n <= 0) return;
    int fd = open(DH_STATE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    (void)!write(fd, buf, (size_t)n);
    close(fd);
}

static int dh_client_alive(int cfd)
{
    char b;
    ssize_t n = recv(cfd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) return 0; /* peer sent FIN (CLOSE_WAIT) */
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        return 0; /* socket error / RST */
    return 1;
}

static int dh_send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static volatile int g_run;
static pthread_t g_thread;
static pthread_t g_mirror_thread;
static int g_mirror_started;
static int g_listen_fd = -1;

static void dh_serve_mirror_client(int cfd)
{
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv_snd = { 3, 0 };
    struct timeval tv_rcv = { 0, 250000 }; /* 250 ms optional handshake wait */
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof tv_snd);
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv_rcv, sizeof tv_rcv);

    int half_res = 0;
    int max_fps  = 30;
    int quality  = 82;

    dh_mirror_req_t req;
    memset(&req, 0, sizeof req);
    ssize_t got = recv(cfd, &req, sizeof req, MSG_WAITALL);
    if (got == 0) return; /* peer closed before handshake */
    if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        return;
    if (got == (ssize_t)sizeof req && req.magic == DH_MIRROR_MAGIC) {
        half_res = (req.flags & 1u) ? 1 : 0;
        if (req.max_fps >= 1 && req.max_fps <= 60) max_fps = (int)req.max_fps;
        if (req.quality >= 30 && req.quality <= 95) quality = (int)req.quality;
    }

    uint8_t *jpeg = (uint8_t *)malloc(DH_JPEG_CAP);
    uint8_t *jtmp = (uint8_t *)malloc(DH_JPEG_CAP);
    if (!jpeg || !jtmp) {
        free(jpeg);
        free(jtmp);
        dh_log("mirror: alloc failed");
        return;
    }

    /* Keep OLED displays awake while PC mirror is connected (even off-head!),
     * without spoofing ProximityManager (so off-head IMU taps can't trigger
     * Real View / Seethrough PiP). */
    __atomic_store_n(&g_mirror_connected, 1, __ATOMIC_RELEASE);
    int bl_awake_done = 0;
    int bl_wake_retries = 0;
    if (g_have_args && dh_bl_ensure_awake() == 0)
        bl_awake_done = 1;

    pthread_mutex_lock(&g_push_mtx);
    dh_scan_maps_locked();
    pthread_mutex_unlock(&g_push_mtx);

    dh_log("mirror: client connected (%dx%d fps=%d q=%d surfs=%d keep_awake=%d hw_off=%d)",
           half_res ? DH_FRAME_W / 2 : DH_FRAME_W,
           half_res ? DH_FRAME_H / 2 : DH_FRAME_H,
           max_fps, quality, g_nsurf, bl_awake_done, dh_panel_is_hw_off());

    mj_ctx_t mj;
    memset(&mj, 0, sizeof mj);
    dh_pool_t pool;
    dh_pool_arg_t pool_args[3];
    dh_pool_init(&pool, pool_args);

    uint32_t seq = 0;
    uint32_t last_push_gen = __atomic_load_n(&g_push_gen, __ATOMIC_ACQUIRE);
    uint64_t min_interval_us = 1000000ULL / (uint64_t)max_fps;
    uint64_t last_send_us = 0;
    size_t   cached_jlen = 0;
    uint64_t cached_hash = 0;
    int      first_frame = 1;

    while (g_run) {
        if (!dh_client_alive(cfd)) break;

        /* If mirror connected before EW finished booting (or hardware panel is
         * still waking from cold-restart sleep), complete OLED wake-up once
         * display pushes are live (with 600 ms grace after any wake call). */
        if (g_have_args &&
            (!bl_awake_done ||
             (bl_wake_retries < 3 && !dh_bl_recently_woke() && dh_panel_is_hw_off()))) {
            if (dh_bl_ensure_awake() == 0) {
                bl_awake_done = 1;
                bl_wake_retries++;
                dh_log("mirror: oled keep-awake applied (wanted=%d applied=%d hw_off=%d)",
                       g_bl_wanted, g_bl_applied, dh_panel_is_hw_off());
            }
        }

        /* Rate limit to target FPS */
        uint64_t now = dh_now_us();
        if (!first_frame && last_send_us > 0 && now < last_send_us + min_interval_us) {
            uint64_t rem = (last_send_us + min_interval_us) - now;
            if (rem > 500ULL) usleep((useconds_t)(rem > 33000ULL ? 33000ULL : rem));
        }

        uint32_t flags = 0;
        int need_encode = 0;

        if (first_frame) {
            first_frame = 0;
            need_encode = 1;
            flags = DH_FLAG_HEARTBEAT;
        } else {
            uint32_t cur_gen = __atomic_load_n(&g_push_gen, __ATOMIC_ACQUIRE);
            if (cur_gen != last_push_gen) {
                /* A display push happened while we were busy -> grab immediately! */
                last_push_gen = cur_gen;
                need_encode = 1;
                flags = DH_FLAG_LIVE_PUSH;
            } else {
                /* Wait up to 80 ms for the next live display push */
                pthread_mutex_lock(&g_mirror_mtx);
                g_mirror_ready = 0;
                __atomic_store_n(&g_mirror_want, 1, __ATOMIC_RELEASE);

                if (__atomic_load_n(&g_push_gen, __ATOMIC_ACQUIRE) != last_push_gen) {
                    g_mirror_ready = 1;
                    g_mirror_flags = DH_FLAG_LIVE_PUSH;
                } else {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 80L * 1000000L;
                    if (ts.tv_nsec >= 1000000000L) {
                        ts.tv_sec += 1;
                        ts.tv_nsec -= 1000000000L;
                    }
                    while (!g_mirror_ready && g_run) {
                        if (pthread_cond_timedwait(&g_mirror_cond, &g_mirror_mtx, &ts) == ETIMEDOUT)
                            break;
                    }
                }
                int woke = g_mirror_ready;
                flags = woke ? g_mirror_flags : DH_FLAG_HEARTBEAT;
                g_mirror_ready = 0;
                __atomic_store_n(&g_mirror_want, 0, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&g_mirror_mtx);

                last_push_gen = __atomic_load_n(&g_push_gen, __ATOMIC_ACQUIRE);
                if (woke) {
                    need_encode = 1;
                } else {
                    /* Static screen: 1 us hash check to catch direct dmabuf edits;
                     * if unchanged and we have a cached JPEG, resend it with 0 encode cost! */
                    pthread_mutex_lock(&g_push_mtx);
                    if (g_nsurf <= 0) dh_scan_maps_locked();
                    const uint32_t *src = dh_pick_surface_locked();
                    uint64_t h = src ? dh_surf_hash(src) : 0ULL;
                    pthread_mutex_unlock(&g_push_mtx);
                    if (src && (cached_jlen == 0 || h != cached_hash)) {
                        need_encode = 1;
                    }
                }
            }
        }

        if (!g_run) break;

        uint32_t encode_us = 0;
        size_t jlen = cached_jlen;

        if (need_encode) {
            /* Encode directly from the active surface across all 4 CPU cores
             * (avoids a redundant 8.3 MB single-core memcpy pass before encoding!) */
            pthread_mutex_lock(&g_push_mtx);
            if (g_nsurf <= 0) dh_scan_maps_locked();
            const uint32_t *src = dh_pick_surface_locked();
            uint64_t h = src ? dh_surf_hash(src) : 0ULL;
            pthread_mutex_unlock(&g_push_mtx);
            if (!src) {
                if (!dh_client_alive(cfd)) break;
                usleep(50 * 1000);
                continue;
            }
            uint64_t t0 = dh_now_us();
            int used_q = quality;
            jlen = dh_encode_jpeg_adaptive(&pool, &mj, src, DH_FRAME_W, DH_FRAME_H,
                                           half_res, quality, jpeg, DH_JPEG_CAP,
                                           jtmp, DH_JPEG_CAP, &used_q);
            uint64_t t1 = dh_now_us();
            if (jlen == 0) {
                if (!dh_client_alive(cfd)) break;
                usleep(20 * 1000);
                continue;
            }
            encode_us = (uint32_t)(t1 - t0);
            cached_jlen = jlen;
            cached_hash = h;
        } else if (jlen == 0) {
            if (!dh_client_alive(cfd)) break;
            continue;
        }

        if (access("/tmp/odji-sdr-shm.bin", F_OK) == 0 ||
            access("/tmp/odji-sdr-canvas.bin", F_OK) == 0)
            flags |= DH_FLAG_ANALOG_ACTIVE;
        flags |= DH_FLAG_KEEP_AWAKE;

        dh_mirror_hdr_t hdr;
        hdr.magic      = DH_MIRROR_MAGIC;
        hdr.seq        = ++seq;
        hdr.width      = (uint32_t)(half_res ? DH_FRAME_W / 2 : DH_FRAME_W);
        hdr.height     = (uint32_t)(half_res ? DH_FRAME_H / 2 : DH_FRAME_H);
        hdr.jpeg_len   = (uint32_t)jlen;
        hdr.encode_us  = encode_us;
        hdr.push_count = (uint32_t)g_pushes;
        hdr.flags      = flags;

        if (dh_send_all(cfd, &hdr, sizeof hdr) != 0 ||
            dh_send_all(cfd, jpeg, jlen) != 0)
            break;
        last_send_us = dh_now_us();
    }

    dh_pool_destroy(&pool);

    __atomic_store_n(&g_mirror_want, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mirror_connected, 0, __ATOMIC_RELEASE);
    /* Restore DJI's desired backlight state (e.g. OFF if still off-head) */
    dh_bl_restore_after_mirror();
    free(jpeg);
    free(jtmp);
    dh_log("mirror: client disconnected (sent=%u frames, bl wanted=%d applied=%d)",
           seq, g_bl_wanted, g_bl_applied);
}

static void *dh_mirror_worker(void *arg)
{
    (void)arg;
    /* Wait briefly for dji_glasses early init before opening loopback listener */
    usleep(500 * 1000);

    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        dh_log("mirror: socket failed errno=%d", errno);
        return NULL;
    }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(DH_MIRROR_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        listen(lfd, 2) != 0) {
        dh_log("mirror: bind/listen 127.0.0.1:%d failed errno=%d",
               DH_MIRROR_PORT, errno);
        close(lfd);
        return NULL;
    }
    g_listen_fd = lfd;
    dh_log("mirror: listening on 127.0.0.1:%d", DH_MIRROR_PORT);

    while (g_run) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (!g_run) break;
            usleep(100 * 1000);
            continue;
        }
        dh_serve_mirror_client(cfd);
        close(cfd);
    }
    close(lfd);
    g_listen_fd = -1;
    return NULL;
}

static void *dh_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 150 && g_run && !g_real; i++) {
        g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
        if (g_real) {
            dh_log("real push_frame=%p", (void *)g_real);
            break;
        }
        usleep(200 * 1000);
    }
    if (!g_real) dh_log("real push_frame not found via RTLD_NEXT");
    while (g_run) {
        dh_write_state();
        usleep(1000 * 1000);
    }
    return NULL;
}

static int dh_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    if (!g_real)
        g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    int ui = dh_is_ui();
    dh_log("init: ui=%d real=%p", ui, (void *)g_real);
    if (pthread_create(&g_thread, NULL, dh_worker, NULL) != 0) {
        dh_log("pthread_create failed");
        g_run = 0;
        return 1;
    }
    if (ui) {
        if (pthread_create(&g_mirror_thread, NULL, dh_mirror_worker, NULL) == 0)
            g_mirror_started = 1;
    }
    return 0;
}

static void dh_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    __atomic_store_n(&g_mirror_want, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_mirror_mtx);
    pthread_cond_broadcast(&g_mirror_cond);
    pthread_mutex_unlock(&g_mirror_mtx);
    if (g_listen_fd >= 0) shutdown(g_listen_fd, SHUT_RDWR);
    pthread_join(g_thread, NULL);
    if (g_mirror_started) {
        pthread_join(g_mirror_thread, NULL);
        g_mirror_started = 0;
    }
}

static int mod_init(void) { return dh_start(); }
static void mod_exit(void) { dh_stop(); }

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    dh_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "display-hook",
    .version = "0.4.3",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

/* Keep early LD_PRELOAD constructor free of stdio/pthread calls to avoid
 * Bionic API 28 init deadlocks; libodji_loader calls mod_init() once ready. */
__attribute__((constructor)) static void dh_ctor(void)
{
    g_real = (dh_push_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return dh_start();
}

#endif /* !ODJI_DISPLAY_HOOK_TEST */
