/*
 * mod_input-guard — suppress stock EW input while AnalG3N menu or Analog video is active
 * (original MIT code).
 *
 * Kernel EVIOCGRAB is denied by SELinux, so stock input is suppressed cleanly at
 * libew_gls.so's PLT boundary (verified R_AARCH64_JUMP_SLOT on Goggles 3 01.00.1600
 * and Goggles N3 01.00.0900):
 *
 *     void EwBspKeyEventProcess  (void *, void *, void *, void *);
 *     void EwBspTouchEventProcess(void *, void *, void *, void *, void *);
 *
 * MUST be listed in LD_PRELOAD alongside libodji_loader.so (same path as
 * ODJI_MODS_DIR so Bionic deduplicates dlopen). While suppressed (any flag file
 * present or within the 250 ms post-close cooldown), we ALSO drain
 * EwBspGetKeyCommand / EwBspGetTouchEvent so queued presses never replay into
 * stock DJI UI after closing our menu.
 *
 * Early LD_PRELOAD safety: no constructor runs fopen/pthread_create; the
 * interposition hot path uses only lock-free atomics and raw syscalls.
 *
 * License: MIT. Original code; no vendor code is copied.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdarg.h>
#include <time.h>

#include "../../api.h"

#define IG_STATE_DIR  "/data/local/tmp/odji"
#define IG_FLAG       IG_STATE_DIR "/overlay-on"
#define IG_FLAG_ANLG  IG_STATE_DIR "/analog-on"
#define IG_FLAG_POP   "/tmp/odji-rf-popup.txt"
#define IG_FLAG_VID   "/tmp/odji-sdr-canvas.bin"
#define IG_FLAG_SHM   "/tmp/odji-sdr-shm.bin"
#define IG_LOG        IG_STATE_DIR "/input-guard.log"
#define IG_STATE      IG_STATE_DIR "/input-guard.state"

#define IG_JUMP_LEN     16
#define IG_COOLDOWN_MS  250L

/* ------------------------------------------------------------- pure logic */

int ig_should_suppress(int flag_present)
{
    return flag_present ? 1 : 0;
}

/* Stateful cooldown decision: while flag_present is true, extend
 * *suppress_until_ms = now_ms + cooldown_ms and suppress. Once cleared,
 * keep suppressing until now_ms > *suppress_until_ms so the final BACK
 * key-up cannot trigger stock DJI UI right as the menu closes. */
int ig_should_suppress_timed(int flag_present, long now_ms,
                             long *suppress_until_ms, long cooldown_ms)
{
    if (!suppress_until_ms) return flag_present ? 1 : 0;
    if (flag_present) {
        if (now_ms > 0) *suppress_until_ms = now_ms + cooldown_ms;
        return 1;
    }
    long until = *suppress_until_ms;
    if (until > 0 && now_ms > 0 && now_ms <= until)
        return 1;
    return 0;
}

/* ldr x16, #8 ; br x16 ; .quad target  — a 16-byte absolute branch.
 * Kept for the host test and older loaders; the live path uses PLT interposition. */
void ig_encode_jump(uint8_t out[IG_JUMP_LEN], uint64_t target)
{
    uint32_t insn[2];
    insn[0] = 0x58000050u; /* ldr x16, #8  (literal at PC+8) */
    insn[1] = 0xD61F0200u; /* br  x16 */
    memcpy(out, insn, 8);
    memcpy(out + 8, &target, 8);
}

/* saved original prologue (16 B) followed by a jump back to target+16. */
void ig_build_trampoline(uint8_t out[32], const uint8_t saved[IG_JUMP_LEN],
                         uint64_t resume)
{
    memcpy(out, saved, IG_JUMP_LEN);
    ig_encode_jump(out + IG_JUMP_LEN, resume);
}

/* Copy the original prologue out, then overwrite the target with a jump. */
void ig_patch(uint8_t *code, uint64_t target, uint8_t saved[IG_JUMP_LEN])
{
    memcpy(saved, code, IG_JUMP_LEN);
    ig_encode_jump(code, target);
}

/* ------------------------------------------------------------- runtime ---- */

#if defined(__aarch64__) && !defined(ODJI_INPUT_TEST)

#include <pthread.h>
#include <dlfcn.h>
#include <sys/syscall.h>

#define IG_AT_FDCWD (-100)

typedef void (*ew_process_fn)(void *, void *, void *, void *);
typedef void (*ew_process5_fn)(void *, void *, void *, void *, void *);
typedef int  (*ew_get_key_fn)(void *, void *);
typedef int  (*ew_get_touch_fn)(void *, void *, void *);

static volatile int g_run;
static pthread_t g_thread;
static volatile unsigned long g_suppressed;
static volatile unsigned long g_drained;
static volatile unsigned long g_forwarded;
static volatile unsigned long g_key_calls;
static volatile unsigned long g_touch_calls;
static volatile int g_key_missing;
static volatile int g_touch_missing;
static volatile long g_suppress_until_ms;
static ew_process_fn   g_key_real;
static ew_process5_fn  g_touch_real;
static ew_get_key_fn   g_get_key;
static ew_get_touch_fn g_get_touch;

static void ig_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen(IG_LOG, "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int ig_exists(const char *path)
{
    return syscall(SYS_faccessat, IG_AT_FDCWD, path, F_OK, 0) == 0;
}

static long ig_now_ms(void)
{
    struct timespec ts;
    if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long)ts.tv_sec * 1000L + (long)(ts.tv_nsec / 1000000L);
}

static int ig_flag_on(void)
{
    return (ig_exists(IG_FLAG)      ||
            ig_exists(IG_FLAG_ANLG) ||
            ig_exists(IG_FLAG_POP)  ||
            ig_exists(IG_FLAG_VID)  ||
            ig_exists(IG_FLAG_SHM));
}

static int ig_check_suppress(void)
{
    int flag = ig_flag_on();
    long now = ig_now_ms();
    long until = __atomic_load_n(&g_suppress_until_ms, __ATOMIC_ACQUIRE);
    long next = until;
    int sup = ig_should_suppress_timed(flag, now, &next, IG_COOLDOWN_MS);
    if (next != until)
        __atomic_store_n(&g_suppress_until_ms, next, __ATOMIC_RELEASE);
    return sup;
}

/* Resolve real libew_gls / libewplatform_unity symbols lazily on first call. */
static ew_process_fn ig_resolve(ew_process_fn *slot, const char *name,
                                volatile int *missing)
{
    ew_process_fn f = *slot;
    if (f) return f;
    f = (ew_process_fn)dlsym(RTLD_NEXT, name);
    if (f) {
        *slot = f;
        *missing = 0;
    } else {
        *missing = 1;
    }
    return f;
}

__attribute__((visibility("default")))
void EwBspKeyEventProcess(void *a, void *b, void *c, void *d)
{
    __atomic_add_fetch(&g_key_calls, 1, __ATOMIC_RELAXED);
    if (ig_check_suppress()) {
        __atomic_add_fetch(&g_suppressed, 1, __ATOMIC_RELAXED);
        /* Drain InputAgent's key queue so presses made while AnalG3N menu is
         * open do NOT replay into stock DJI UI after the menu closes! */
        ew_get_key_fn gk = g_get_key;
        if (!gk) {
            gk = (ew_get_key_fn)dlsym(RTLD_NEXT, "EwBspGetKeyCommand");
            if (gk) g_get_key = gk;
        }
        if (gk && b && c) {
            int guard = 0;
            while (guard++ < 64 && gk(b, c) == 0) {
                __atomic_add_fetch(&g_drained, 1, __ATOMIC_RELAXED);
            }
        }
        return;
    }
    ew_process_fn f = ig_resolve(&g_key_real, "EwBspKeyEventProcess",
                                 &g_key_missing);
    if (!f) return;
    __atomic_add_fetch(&g_forwarded, 1, __ATOMIC_RELAXED);
    f(a, b, c, d);
}

__attribute__((visibility("default")))
void EwBspTouchEventProcess(void *a, void *b, void *c, void *d, void *e)
{
    __atomic_add_fetch(&g_touch_calls, 1, __ATOMIC_RELAXED);
    if (ig_check_suppress()) {
        __atomic_add_fetch(&g_suppressed, 1, __ATOMIC_RELAXED);
        ew_get_touch_fn gt = g_get_touch;
        if (!gt) {
            gt = (ew_get_touch_fn)dlsym(RTLD_NEXT, "EwBspGetTouchEvent");
            if (gt) g_get_touch = gt;
        }
        if (gt && b && c && d) {
            int guard = 0;
            while (guard++ < 64 && gt(b, c, d) == 0) {
                __atomic_add_fetch(&g_drained, 1, __ATOMIC_RELAXED);
            }
        }
        return;
    }
    ew_process5_fn f = g_touch_real;
    if (!f) {
        f = (ew_process5_fn)dlsym(RTLD_NEXT, "EwBspTouchEventProcess");
        if (f) { g_touch_real = f; g_touch_missing = 0; }
        else { g_touch_missing = 1; return; }
    }
    __atomic_add_fetch(&g_forwarded, 1, __ATOMIC_RELAXED);
    f(a, b, c, d, e);
}

/* Export the native loader name too, for completeness. */
__attribute__((visibility("default")))
void natartos_EwBspKeyEventProcess(void *a, void *b, void *c, void *d)
{
    EwBspKeyEventProcess(a, b, c, d);
}

static void ig_write_state(void)
{
    FILE *f = fopen(IG_STATE, "w");
    if (!f) return;
    fprintf(f, "key_calls=%lu touch_calls=%lu suppressed=%lu drained=%lu forwarded=%lu "
               "key_real=%d touch_real=%d flag=%d\n",
            g_key_calls, g_touch_calls, g_suppressed, g_drained, g_forwarded,
            g_key_missing ? 0 : 1, g_touch_missing ? 0 : 1, ig_flag_on());
    fclose(f);
}

static void *ig_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ig_write_state();
        if (!g_run) break;
        usleep(1000 * 1000);
    }
    return NULL;
}

static int ig_start(void)
{
    if (g_run) return 0;
    g_run = 1;
    ig_log("init: PLT interposition + queue drain (cooldown=%ldms)", IG_COOLDOWN_MS);
    if (pthread_create(&g_thread, NULL, ig_worker, NULL) != 0) {
        ig_log("pthread_create failed");
        g_run = 0;
        return 1;
    }
    return 0;
}

static void ig_stop(void)
{
    if (!g_run) return;
    g_run = 0;
    pthread_join(g_thread, NULL);
    ig_log("exit");
}

static int mod_init(void) { return ig_start(); }
static void mod_exit(void) { ig_stop(); }

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb;
    (void)ud;
    ig_log("menu register requested (%s)", label ? label : "?");
    return 0;
}

static const odji_mod_t MOD = {
    .name = "input-guard",
    .version = "0.3.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = mod_init,
    .exit = mod_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    ig_start();
    return 0;
}

#endif /* __aarch64__ && !ODJI_INPUT_TEST */
