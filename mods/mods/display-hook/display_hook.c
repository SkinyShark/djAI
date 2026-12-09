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
#include <sys/stat.h>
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
#define DH_OLED_MODE    "/data/local/tmp/odji/oled-hz.mode"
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

/* Parse /proc/self/maps for exact 1920x1080 ARGB8888 /dmabuf: surfaces (and optional inodes). */
static int dh_maps_find_ex(const char *maps, uintptr_t *out, unsigned long *out_inos, int cap)
{
    if (!maps || !out || cap <= 0) return 0;
    int n = 0;
    const char *p = maps;
    while (*p && n < cap) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        unsigned long s = 0, e = 0, ino = 0;
        char perm[8] = {0};
        int nf = sscanf(p, "%lx-%lx %7s %*x %*x:%*x %lu", &s, &e, perm, &ino);
        if (nf >= 3 &&
            (size_t)(e - s) == DH_FRAME_BYTES &&
            perm[0] == 'r' && perm[1] == 'w' &&
            memmem(p, len, "/dmabuf:", 8) != NULL) {
            int dup = 0;
            for (int i = 0; i < n; i++)
                if (out[i] == (uintptr_t)s) { dup = 1; break; }
            if (!dup) {
                out[n] = (uintptr_t)s;
                if (out_inos) out_inos[n] = (nf >= 4) ? ino : 0UL;
                n++;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return n;
}

static __attribute__((unused)) int dh_maps_find(const char *maps, uintptr_t *out, int cap)
{
    return dh_maps_find_ex(maps, out, NULL, cap);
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
static unsigned long g_surf_inos[DH_MAX_SURF];
static uint64_t      g_surf_hashes[DH_MAX_SURF];
static int           g_nsurf;
static int           g_active_surf;
static uint32_t     *g_active_vaddr;

typedef struct {
    void     *frame_buf;
    uint32_t *vaddr;
    int       surf_idx;
} dh_buf_map_t;
static dh_buf_map_t  g_buf_map[8];
static int           g_buf_map_cnt;

typedef int (*dh_mem_get_size_fn)(void *mem_handle, uint64_t *out_sz);
typedef int (*dh_mem_get_fd_fn)(void *mem_handle, int *out_fd);
static dh_mem_get_size_fn g_mem_get_size;
static dh_mem_get_fd_fn   g_mem_get_fd;

static pthread_mutex_t g_mirror_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_mirror_cond = PTHREAD_COND_INITIALIZER;

#ifndef ODJI_DISPLAY_HOOK_TEST
static void dh_log(const char *fmt, ...);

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
    g_nsurf = dh_maps_find_ex(buf, g_surfs, g_surf_inos, DH_MAX_SURF);
    free(buf);
    if (g_active_surf >= g_nsurf) g_active_surf = 0;
    return g_nsurf;
}

/* Map the HAL frame_buf passed to duss_hal_display_push_frame directly to its exact
 * single 1920x1080 mapped DMA-BUF surface pointer via dmabuf inode match (cached O(1)
 * after first 2 pushes). Lets mod_sdr_view write ONLY 1 surface instead of 2 (2x faster!). */
static void dh_resolve_active_surface_locked(void *frame_buf)
{
    if (!frame_buf) return;
    for (int k = 0; k < g_buf_map_cnt; k++) {
        if (g_buf_map[k].frame_buf == frame_buf) {
            g_active_surf = g_buf_map[k].surf_idx;
            __atomic_store_n(&g_active_vaddr, g_buf_map[k].vaddr, __ATOMIC_RELEASE);
            return;
        }
    }
    if (!g_mem_get_size)
        g_mem_get_size = (dh_mem_get_size_fn)dlsym(RTLD_DEFAULT, "duss_hal_mem_get_size");
    if (!g_mem_get_fd)
        g_mem_get_fd = (dh_mem_get_fd_fn)dlsym(RTLD_DEFAULT, "duss_hal_mem_get_fd");
    if (!g_mem_get_size || !g_mem_get_fd) return;

    void *mem_h = *(void **)((char *)frame_buf + 0x20);
    if ((uintptr_t)mem_h < 0x10000u || (((uintptr_t)mem_h) & 7u) != 0u) return;

    uint64_t sz = 0u;
    if (g_mem_get_size(mem_h, &sz) != 0 || (uint32_t)sz != DH_FRAME_BYTES) return;

    int fd_buf[2] = { -1, 0 };
    if (g_mem_get_fd(mem_h, fd_buf) != 0 || fd_buf[0] < 0) return;

    struct stat st;
    if (fstat(fd_buf[0], &st) != 0 || st.st_ino == 0) return;

    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 || g_nsurf <= 0) dh_scan_maps_locked();
        for (int i = 0; i < g_nsurf; i++) {
            if (g_surf_inos[i] == (unsigned long)st.st_ino) {
                uint32_t *va = (uint32_t *)g_surfs[i];
                if (g_buf_map_cnt < 8) {
                    g_buf_map[g_buf_map_cnt].frame_buf = frame_buf;
                    g_buf_map[g_buf_map_cnt].vaddr     = va;
                    g_buf_map[g_buf_map_cnt].surf_idx  = i;
                    g_buf_map_cnt++;
                }
                g_active_surf = i;
                __atomic_store_n(&g_active_vaddr, va, __ATOMIC_RELEASE);
                dh_log("active-surf: frame_buf=%p -> surf[%d]=%p (ino=%lu)",
                       frame_buf, i, (void *)va, g_surf_inos[i]);
                return;
            }
        }
    }
}
#endif

/* Pick the surface that changed since last grab (handles double-buffered UI cleanly). */
#ifndef ODJI_DISPLAY_HOOK_TEST
static const uint32_t *dh_pick_surface_locked(void)
{
    uint32_t *act = __atomic_load_n(&g_active_vaddr, __ATOMIC_ACQUIRE);
    if (act) return act;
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

__attribute__((visibility("default")))
uint32_t *odji_display_hook_get_active_surface(void)
{
    return __atomic_load_n(&g_active_vaddr, __ATOMIC_ACQUIRE);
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
        __atomic_store_n(&g_last_handle, display_handle, __ATOMIC_RELEASE);
        g_last_plane = plane_id;
        g_last_buf = frame_buf;
        g_have_args = 1;
#ifndef ODJI_DISPLAY_HOOK_TEST
        dh_resolve_active_surface_locked(frame_buf);
#endif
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

/* ---- Capability-Gated OLED Refresh & Hardware VSync Genlock (G3 only) --
 *
 * Strictly capability-gated to DJI Goggles 3 (ro.product.device == "e3t_zv902",
 * dual 100 Hz micro-OLED panels). DJI Goggles N3 ("e3t_zv300", 60 Hz LCD) is
 * explicitly excluded: odji_display_hook_has_100hz() returns 0, the menu hides
 * the OLED REFRESH setting, and NO timing ioctls are ever issued on N3.
 *
 * Live-verified Goggles 3 VOP timing enum values (duss_hal_display_timing_set_sync):
 *   0x770 : 99.750 Hz  (10025 us, -0.25% slew slow)
 *   0x78d : 100.0015 Hz (10000 us, nominal 100 Hz)
 *   0x775 : 100.267 Hz (9973 us,  +0.27% slew fast)
 *   0x796 : 60.000 Hz  (16667 us, 60 Hz Eco for PAL)
 *   0x77f : 59.750 Hz  (16736 us, -0.32% slew slow for NTSC Eco Genlock)
 *   0x780 : 59.940 Hz  (16683 us, exact NTSC 1:1 Eco)
 *   0x77d : 60.137 Hz  (16629 us, +0.33% slew fast for NTSC Eco Genlock)
 * Original idle timing (e.g. 0x7db) is saved on Analog entry and restored on exit. */

enum {
    DH_OLED_60HZ_ECO      = 0,
    DH_OLED_100HZ_FIXED   = 1,
    DH_OLED_100HZ_GENLOCK = 2
};

#define DH_TIMING_100_SLOW    0x770u
#define DH_TIMING_100_NOM     0x78du
#define DH_TIMING_100_FAST    0x775u
#define DH_TIMING_60_ECO      0x796u
#define DH_TIMING_5994_SLOW   0x77fu
#define DH_TIMING_5994_NOM    0x780u
#define DH_TIMING_5994_FAST   0x77du

typedef int (*dh_timing_get_fn)(void *handle, uint32_t timing[3]);
typedef int (*dh_timing_set_fn)(void *handle, const uint32_t timing[3]);
typedef int (*dh_wait_vsync_fn)(void *handle);

/* Pure capability check (host-tested): ONLY Goggles 3 (e3t_zv902) supports 100 Hz OLED. */
static int dh_device_supports_100hz(const char *device_prop)
{
    if (!device_prop) return 0;
    return strcmp(device_prop, "e3t_zv902") == 0 ? 1 : 0;
}

/* Parse /data/local/tmp/odji/oled-hz.mode ("mode=2" or "2" or keyword). */
static int dh_parse_oled_mode(const char *text)
{
    if (!text || !text[0]) return DH_OLED_100HZ_GENLOCK;
    const char *p = strstr(text, "mode=");
    if (p) p += 5;
    else p = text;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "eco", 3) == 0 || strncmp(p, "60", 2) == 0)
        return DH_OLED_60HZ_ECO;
    if (strncmp(p, "genlock", 7) == 0)
        return DH_OLED_100HZ_GENLOCK;
    if (strncmp(p, "100", 3) == 0)
        return DH_OLED_100HZ_FIXED;
    int v = atoi(p);
    if (v <= 0) return DH_OLED_60HZ_ECO;
    if (v == 1) return DH_OLED_100HZ_FIXED;
    return DH_OLED_100HZ_GENLOCK;
}

typedef struct {
    int      slew_state;     /* -1 = slow, 0 = nom, +1 = fast */
    int      err_filt_us;    /* EMA-smoothed signed phase error (us) */
    int      filt_init;
    uint64_t last_switch_us;
} dh_genlock_t;

static void dh_genlock_reset(dh_genlock_t *gl)
{
    if (!gl) return;
    gl->slew_state = 0;
    gl->err_filt_us = 0;
    gl->filt_init = 0;
    gl->last_switch_us = 0ULL;
}

/* Select exact VOP timing enum for (oled_mode, is_ntsc, slew_state [-1,0,+1]).
 * Returns 1 if Genlock phase-slewing is active for this (mode, standard) pair, else 0. */
static int dh_select_timing(int oled_mode, int is_ntsc, int slew_state,
                            uint32_t *out_timing, int *out_period_us)
{
    uint32_t tm = DH_TIMING_100_NOM;
    int per_us = 10000;
    int genlock_on = 0;

    if (oled_mode == DH_OLED_60HZ_ECO) {
        if (is_ntsc) {
            /* Exact 1:1 59.94 Hz Genlock for NTSC in Eco mode! */
            genlock_on = 1;
            per_us = 16683;
            tm = (slew_state < 0) ? DH_TIMING_5994_SLOW :
                 (slew_state > 0) ? DH_TIMING_5994_FAST : DH_TIMING_5994_NOM;
        } else {
            /* Fixed 60.00 Hz Eco for PAL (no useless 60 vs 50 Hz hunting) */
            genlock_on = 0;
            per_us = 16667;
            tm = DH_TIMING_60_ECO;
        }
    } else if (oled_mode == DH_OLED_100HZ_GENLOCK && !is_ntsc) {
        /* Exact 2:1 100.00 Hz Genlock for 50.00 Hz PAL (10.00 ms period)! */
        genlock_on = 1;
        per_us = 10000;
        tm = (slew_state < 0) ? DH_TIMING_100_SLOW :
             (slew_state > 0) ? DH_TIMING_100_FAST : DH_TIMING_100_NOM;
    } else {
        /* Fixed 100.00 Hz (100HZ LOW-LAT mode, or NTSC at 100 Hz) */
        genlock_on = 0;
        per_us = 10000;
        tm = DH_TIMING_100_NOM;
    }

    if (out_timing) *out_timing = tm;
    if (out_period_us) *out_period_us = per_us;
    return genlock_on;
}

/* Compute next Genlock slew_state (-1 slow, 0 nom, +1 fast) so hardware VSync
 * lands ~1.6 ms AFTER present_us (minimum deterministic VSync wait without tearing). */
static int dh_genlock_step(dh_genlock_t *gl, uint64_t present_us, uint64_t vsync_us,
                           int period_us, uint64_t now_us)
{
    if (!gl || period_us <= 0 || present_us == 0ULL || vsync_us == 0ULL)
        return gl ? gl->slew_state : 0;

    int64_t diff = (int64_t)present_us - (int64_t)vsync_us;
    int64_t elapsed = diff % (int64_t)period_us;
    if (elapsed < 0) elapsed += (int64_t)period_us;

    /* margin = time until NEXT hardware VSync in (0, period_us]; target = 1600 us */
    int margin = (int)((int64_t)period_us - elapsed);
    const int target_margin = 1600;
    int err = margin - target_margin;
    int half_p = period_us / 2;
    while (err >  half_p) err -= period_us;
    while (err < -half_p) err += period_us;

    if (!gl->filt_init) {
        gl->err_filt_us = err;
        gl->filt_init = 1;
    } else {
        /* Circular-safe EMA (0.75 prev + 0.25 new) */
        int delta = err - gl->err_filt_us;
        while (delta >  half_p) delta -= period_us;
        while (delta < -half_p) delta += period_us;
        int nf = gl->err_filt_us + (delta / 4);
        while (nf >  half_p) nf -= period_us;
        while (nf < -half_p) nf += period_us;
        gl->err_filt_us = nf;
    }

    int desired = gl->slew_state;
    const int enter_thr = 1100;
    const int exit_thr  = 350;
    if (gl->slew_state == 0) {
        if (gl->err_filt_us > enter_thr)       desired = +1; /* VSync too late -> faster Hz */
        else if (gl->err_filt_us < -enter_thr) desired = -1; /* VSync too early -> slower Hz */
    } else if (gl->slew_state > 0) {
        if (gl->err_filt_us <= exit_thr)       desired = 0;
        if (gl->err_filt_us < -enter_thr)      desired = -1;
    } else {
        if (gl->err_filt_us >= -exit_thr)      desired = 0;
        if (gl->err_filt_us > enter_thr)       desired = +1;
    }

    if (desired != gl->slew_state) {
        if (gl->last_switch_us == 0ULL || now_us >= gl->last_switch_us + 300000ULL) {
            gl->slew_state = desired;
            gl->last_switch_us = now_us;
        }
    }
    return gl->slew_state;
}

static dh_timing_get_fn g_timing_get;
static dh_timing_set_fn g_timing_set_sync;
static dh_wait_vsync_fn g_wait_vsync;
static volatile int     g_oled_100hz_cap = -1; /* -1 unprobed, 0 unsupported (N3), 1 G3 */
static volatile int     g_oled_mode      = DH_OLED_100HZ_GENLOCK;
static volatile int     g_analog_active  = 0;
static volatile int     g_analog_is_ntsc = 1; /* start NTSC-safe (fixed 100 Hz 0x78d until locked PAL arrives) */
static volatile int     g_analog_std_locked = 0;
static volatile int     g_analog_std_votes  = 0;
static volatile uint64_t g_analog_present_us = 0ULL;
static volatile uint32_t g_analog_present_seq = 0u;
static volatile uint32_t g_applied_timing = 0u;
static volatile uint64_t g_last_vsync_us  = 0ULL;

static pthread_mutex_t  g_gl_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_gl_cond = PTHREAD_COND_INITIALIZER;

#ifdef ODJI_DISPLAY_HOOK_TEST
static char g_test_device_prop[64] = "";
#endif

static void dh_resolve_timing_hal(void)
{
#ifndef ODJI_DISPLAY_HOOK_TEST
    if (!g_timing_get)
        g_timing_get = (dh_timing_get_fn)dlsym(RTLD_DEFAULT, "duss_hal_display_timing_get");
    if (!g_timing_set_sync)
        g_timing_set_sync = (dh_timing_set_fn)dlsym(RTLD_DEFAULT, "duss_hal_display_timing_set_sync");
    if (!g_wait_vsync)
        g_wait_vsync = (dh_wait_vsync_fn)dlsym(RTLD_DEFAULT, "duss_hal_display_wait_sync_signal");
#endif
}

static int dh_probe_oled_100hz_cap(void)
{
    int cur = __atomic_load_n(&g_oled_100hz_cap, __ATOMIC_ACQUIRE);
    if (cur >= 0) return cur;
    char dev[64] = {0};
#ifdef ODJI_DISPLAY_HOOK_TEST
    snprintf(dev, sizeof dev, "%s", g_test_device_prop);
#elif defined(__ANDROID__)
    __system_property_get("ro.product.device", dev);
#endif
    int hw_ok = dh_device_supports_100hz(dev);
    dh_resolve_timing_hal();
    int cap = (hw_ok && g_timing_get && g_timing_set_sync && g_wait_vsync) ? 1 : 0;
    __atomic_store_n(&g_oled_100hz_cap, cap, __ATOMIC_RELEASE);
    return cap;
}

static void dh_load_oled_mode_file(void)
{
    int fd = open(DH_OLED_MODE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[64];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    int m = dh_parse_oled_mode(buf);
    __atomic_store_n(&g_oled_mode, m, __ATOMIC_RELEASE);
}

__attribute__((visibility("default")))
int odji_display_hook_has_100hz(void)
{
    return dh_probe_oled_100hz_cap();
}

__attribute__((visibility("default")))
void odji_display_hook_reload_oled_mode(void)
{
    if (!dh_probe_oled_100hz_cap()) return;
    dh_load_oled_mode_file();
    pthread_mutex_lock(&g_gl_mtx);
    pthread_cond_signal(&g_gl_cond);
    pthread_mutex_unlock(&g_gl_mtx);
}

/* Non-blocking (< 1 us) notification from mod_sdr_view whenever Analog FPV starts,
 * completes a field/strip blit, or exits back to stock DJI O4 digital mode. */
__attribute__((visibility("default")))
void odji_display_hook_notify_analog_present(uint64_t present_us, int is_ntsc,
                                             int active, int is_field_end)
{
    if (!dh_probe_oled_100hz_cap()) return;
    int prev_active = __atomic_load_n(&g_analog_active, __ATOMIC_ACQUIRE);
    int want_ntsc = is_ntsc ? 1 : 0;
    if (!active) {
        __atomic_store_n(&g_analog_std_locked, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_analog_std_votes, 0, __ATOMIC_RELAXED);
    } else if (is_field_end) {
        /* Update PAL/NTSC standard ONLY on verified locked fields with 8-field hysteresis
         * so brief fades/snow NEVER flip OLED panel timing and cause screen flickering! */
        if (!__atomic_load_n(&g_analog_std_locked, __ATOMIC_RELAXED)) {
            __atomic_store_n(&g_analog_is_ntsc, want_ntsc, __ATOMIC_RELEASE);
            __atomic_store_n(&g_analog_std_locked, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&g_analog_std_votes, 0, __ATOMIC_RELAXED);
        } else if (want_ntsc != __atomic_load_n(&g_analog_is_ntsc, __ATOMIC_RELAXED)) {
            int v = __atomic_load_n(&g_analog_std_votes, __ATOMIC_RELAXED) + 1;
            if (v >= 8) {
                __atomic_store_n(&g_analog_is_ntsc, want_ntsc, __ATOMIC_RELEASE);
                v = 0;
            }
            __atomic_store_n(&g_analog_std_votes, v, __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&g_analog_std_votes, 0, __ATOMIC_RELAXED);
        }
    }
    if (active && is_field_end && present_us > 0ULL) {
        __atomic_store_n(&g_analog_present_us, present_us, __ATOMIC_RELEASE);
        __atomic_add_fetch(&g_analog_present_seq, 1u, __ATOMIC_RELEASE);
    }
    if ((active ? 1 : 0) != prev_active) {
        __atomic_store_n(&g_analog_active, active ? 1 : 0, __ATOMIC_RELEASE);
        pthread_mutex_lock(&g_gl_mtx);
        pthread_cond_signal(&g_gl_cond);
        pthread_mutex_unlock(&g_gl_mtx);
    }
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
    char buf[224];
    int n = snprintf(buf, sizeof buf,
                     "pushes=%lu real=%p surfs=%d mirror_port=%d oled_100hz=%d oled_mode=%d timing=0x%x\n",
                     g_pushes, (void *)g_real, g_nsurf, DH_MIRROR_PORT,
                     dh_probe_oled_100hz_cap(),
                     __atomic_load_n(&g_oled_mode, __ATOMIC_RELAXED),
                     __atomic_load_n(&g_applied_timing, __ATOMIC_RELAXED));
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
static pthread_t g_vsync_thread;
static int g_vsync_started;
static int g_listen_fd = -1;

/* Dedicated Goggles 3 OLED Refresh & Hardware VSync Genlock worker.
 * Sleeps with 0% CPU when not in Analog FPV; on Analog entry saves stock timing
 * (0x7db), switches to the selected mode (60 Hz Eco / 100 Hz Low-Lat / 100 Hz Genlock),
 * tracks hardware VSync via duss_hal_display_wait_sync_signal, and restores exact
 * stock timing immediately on Analog exit or shutdown. */
static void *dh_vsync_worker(void *arg)
{
    (void)arg;
    uint32_t orig_timing[4] = {0, 0, 0, 0};
    int      have_orig      = 0;
    uint32_t cur_timing     = 0u;
    int      last_mode      = -1;
    int      last_ntsc      = -1;
    uint32_t seen_pseq      = 0u;
    uint64_t last_cfg_us    = 0ULL;
    uint64_t switches       = 0ULL;
    dh_genlock_t gl;
    dh_genlock_reset(&gl);

    dh_load_oled_mode_file();
    dh_log("oled-genlock: worker online (G3 100Hz capable, default mode=%d)",
           __atomic_load_n(&g_oled_mode, __ATOMIC_RELAXED));

    while (g_run) {
        if (!__atomic_load_n(&g_analog_active, __ATOMIC_ACQUIRE)) {
            if (have_orig) {
                void *h = __atomic_load_n(&g_last_handle, __ATOMIC_ACQUIRE);
                if (h && g_timing_set_sync && orig_timing[0] != 0u &&
                    cur_timing != orig_timing[0]) {
                    int rc = g_timing_set_sync(h, orig_timing);
                    dh_log("oled-genlock: analog exit -> restored stock timing=0x%x rc=%d (switches=%llu)",
                           orig_timing[0], rc, (unsigned long long)switches);
                }
                have_orig  = 0;
                cur_timing = orig_timing[0];
                __atomic_store_n(&g_applied_timing, cur_timing, __ATOMIC_RELEASE);
                last_mode  = -1;
                last_ntsc  = -1;
                switches   = 0ULL;
                dh_genlock_reset(&gl);
            }
            pthread_mutex_lock(&g_gl_mtx);
            while (g_run && !__atomic_load_n(&g_analog_active, __ATOMIC_ACQUIRE)) {
                pthread_cond_wait(&g_gl_cond, &g_gl_mtx);
            }
            pthread_mutex_unlock(&g_gl_mtx);
            continue;
        }

        void *h = __atomic_load_n(&g_last_handle, __ATOMIC_ACQUIRE);
        if (!h || !g_timing_get || !g_timing_set_sync || !g_wait_vsync) {
            usleep(20000);
            continue;
        }

        uint64_t now = dh_now_us();
        if (!have_orig) {
            memset(orig_timing, 0, sizeof orig_timing);
            if (g_timing_get(h, orig_timing) == 0 && orig_timing[0] != 0u) {
                have_orig  = 1;
                cur_timing = orig_timing[0];
                __atomic_store_n(&g_applied_timing, cur_timing, __ATOMIC_RELEASE);
                dh_load_oled_mode_file();
                last_cfg_us = now;
                dh_genlock_reset(&gl);
                dh_log("oled-genlock: analog enter -> saved stock timing=0x%x mode=%d",
                       orig_timing[0], __atomic_load_n(&g_oled_mode, __ATOMIC_RELAXED));
            } else {
                usleep(50000);
                continue;
            }
        }

        if (now >= last_cfg_us + 500000ULL) {
            dh_load_oled_mode_file();
            last_cfg_us = now;
        }

        int mode = __atomic_load_n(&g_oled_mode, __ATOMIC_ACQUIRE);
        int ntsc = __atomic_load_n(&g_analog_is_ntsc, __ATOMIC_RELAXED);
        if (mode != last_mode || ntsc != last_ntsc) {
            dh_genlock_reset(&gl);
            last_mode = mode;
            last_ntsc = ntsc;
        }

        uint32_t want_tm = DH_TIMING_100_NOM;
        int period_us = 10000;
        int genlock_on = dh_select_timing(mode, ntsc, gl.slew_state, &want_tm, &period_us);

        if (genlock_on) {
            /* Block until exact hardware VSync tick on lcdc=0, then measure phase vs present_us */
            if (g_wait_vsync(h) == 0) {
                uint64_t v_us = dh_now_us();
                __atomic_store_n(&g_last_vsync_us, v_us, __ATOMIC_RELEASE);
                uint32_t pseq = __atomic_load_n(&g_analog_present_seq, __ATOMIC_ACQUIRE);
                if (pseq != seen_pseq) {
                    seen_pseq = pseq;
                    uint64_t p_us = __atomic_load_n(&g_analog_present_us, __ATOMIC_ACQUIRE);
                    int next_slew = dh_genlock_step(&gl, p_us, v_us, period_us, v_us);
                    dh_select_timing(mode, ntsc, next_slew, &want_tm, &period_us);
                }
            } else {
                usleep(20000);
            }
        } else {
            /* Fixed 60 Hz Eco or Fixed 100 Hz: zero VSync wakeups, sleep cleanly! */
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100L * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_mutex_lock(&g_gl_mtx);
            if (g_run && __atomic_load_n(&g_analog_active, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&g_oled_mode, __ATOMIC_RELAXED) == mode &&
                __atomic_load_n(&g_analog_is_ntsc, __ATOMIC_RELAXED) == ntsc &&
                cur_timing == want_tm) {
                pthread_cond_timedwait(&g_gl_cond, &g_gl_mtx, &ts);
            }
            pthread_mutex_unlock(&g_gl_mtx);
        }

        if (want_tm != cur_timing && __atomic_load_n(&g_analog_active, __ATOMIC_ACQUIRE)) {
            uint32_t req_t[4] = { want_tm, orig_timing[1], orig_timing[2], 0u };
            int rc = g_timing_set_sync(h, req_t);
            if (rc == 0) {
                cur_timing = want_tm;
                switches++;
                __atomic_store_n(&g_applied_timing, cur_timing, __ATOMIC_RELEASE);
                if (switches <= 6ULL || (switches % 30ULL) == 0ULL) {
                    dh_log("oled-genlock: timing=0x%x (mode=%d ntsc=%d slew=%d err=%dus sw=%llu)",
                           cur_timing, mode, ntsc, gl.slew_state, gl.err_filt_us,
                           (unsigned long long)switches);
                }
            } else {
                dh_log("oled-genlock: timing_set_sync(0x%x) failed rc=%d", want_tm, rc);
                usleep(200000);
            }
        }
    }

    if (have_orig) {
        void *h = __atomic_load_n(&g_last_handle, __ATOMIC_ACQUIRE);
        if (h && g_timing_set_sync && orig_timing[0] != 0u && cur_timing != orig_timing[0]) {
            (void)g_timing_set_sync(h, orig_timing);
            __atomic_store_n(&g_applied_timing, orig_timing[0], __ATOMIC_RELEASE);
        }
    }
    return NULL;
}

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
        if (dh_probe_oled_100hz_cap()) {
            if (pthread_create(&g_vsync_thread, NULL, dh_vsync_worker, NULL) == 0)
                g_vsync_started = 1;
        } else {
            dh_log("oled-genlock: disabled (device not G3 100Hz OLED capable)");
        }
    }
    return 0;
}

static void dh_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    __atomic_store_n(&g_mirror_want, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_analog_active, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_mirror_mtx);
    pthread_cond_broadcast(&g_mirror_cond);
    pthread_mutex_unlock(&g_mirror_mtx);
    pthread_mutex_lock(&g_gl_mtx);
    pthread_cond_broadcast(&g_gl_cond);
    pthread_mutex_unlock(&g_gl_mtx);
    if (g_listen_fd >= 0) shutdown(g_listen_fd, SHUT_RDWR);
    pthread_join(g_thread, NULL);
    if (g_mirror_started) {
        pthread_join(g_mirror_thread, NULL);
        g_mirror_started = 0;
    }
    if (g_vsync_started) {
        pthread_join(g_vsync_thread, NULL);
        g_vsync_started = 0;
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
    .version = "0.5.0",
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
