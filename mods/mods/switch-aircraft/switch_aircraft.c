/*
 * mod_switch_aircraft — Adds native "Analog FPV" entry into DJI Goggles 3's
 * Stock "Status -> Switch Aircraft" menu (DuStatusMenuUavSwitchMenu).
 *
 * How it works (100% volatile RAM-only, zero /system or /vendor writes):
 *   - Resolves exported Embedded Wizard symbols from already-loaded libew_gls.so:
 *       * __vmt_DuStatusMenuUavSwitchItemMenuDataSource (slot 11 Size, slot 12 At)
 *       * DuStatusMenuUavSwitchDataSource_OnGetToSetUavType (GOT +0x6cc0a38)
 *       * DuStatusMenuUavSwitchDataSource_OnSetToSetUavType (GOT +0x6cc0a40)
 *       * DuStatusMenuUavSwitchDataSource_DismissCurrentMenu
 *   - Runtime-verifies every function pointer before patching anything.
 *   - Appends 1 extra item ("Analog FPV") cloned from a live stock aircraft row
 *     so it renders natively with DJI styling, font, icon, and radio checkmark.
 *   - Clicking "Analog FPV" plays DJI's native confirm sound, dismisses the
 *     Switch Aircraft menu, and sends "set-mode analog" to s2_sdr_daemon (which
 *     displays the volatile setup popup and transitions to live Analog FPV).
 *   - Clicking any stock DJI aircraft while Analog mode is active sends
 *     "set-mode digital" (which displays the revert popup and hardware-resets
 *     Sparrow2 back to stock DJI O4 digital RF).
 *
 * License: MIT. Original code for OpenDJI.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include "../../api.h"

#define SA_DIR          "/data/local/tmp/odji"
#define SA_CMD_FILE     SA_DIR "/analog.cmd"
#define SA_LOG_FILE     SA_DIR "/switch-aircraft.log"
#define SA_CANVAS_FILE  "/tmp/odji-sdr-canvas.bin"
#define SA_POPUP_FILE   "/tmp/odji-rf-popup.txt"

/* Verified Goggles 3 (e3t_zv902, fw 01.00.1400) libew_gls.so offsets
 * Relative to exported __vmt_DuStatusMenuUavSwitchItemMenuDataSource (0x6c94ec0)
 * so non-zero PT_LOAD p_vaddr never skews dladdr's dli_fbase! */
#define SA_VMT_SLOT_SIZE        11
#define SA_VMT_SLOT_AT          12
#define SA_VMT_ELF_VADDR        0x6c94ec0UL
#define SA_GOT_GET_DELTA        (0x6cc0a38UL - SA_VMT_ELF_VADDR) /* +0x2bb78 */
#define SA_GOT_SET_DELTA        (0x6cc0a40UL - SA_VMT_ELF_VADDR) /* +0x2bb80 */
#define SA_DS_OFF_CUR_IDX       0x230
#define SA_DS_OFF_LUT_COUNT     0x26c
#define SA_DS_OFF_SYNCING       0x271
#define SA_ITEM_SIZE            0x98

typedef int   (*sa_size_fn)(void *ds);
typedef void *(*sa_at_fn)(void *ds, int idx);
typedef int   (*sa_get_uav_fn)(void *self);
typedef void  (*sa_set_uav_fn)(void *self, int idx);
typedef void  (*sa_dismiss_fn)(void *self);

static volatile int g_run = 0;
static pthread_t g_thread;

static sa_size_fn      g_orig_size;
static sa_at_fn        g_orig_at;
static sa_get_uav_fn   g_orig_get_uav;
static sa_set_uav_fn   g_orig_set_uav;
static sa_dismiss_fn   g_dismiss;

/* Cloned MxBindableMenuItemData for the "Analog FPV" row */
static uint8_t g_analog_item[256] __attribute__((aligned(8)));

/* Static immutable Embedded Wizard 11.00 XString literals (0x4557 header + UTF-16LE + NUL).
 * Unlike EwNewStringAnsi() (which allocates on EW's GC heap list and gets freed by
 * EwDisposeStrings() even after EwShareString(), crashing VerifyString()->EwPanic() on
 * subsequent Switch Aircraft popup opens!), static literals live outside EW's heap lists
 * (EwCanMarkString()==0), always pass VerifyString() ([-1] == 0x4557), and are 100%
 * immune to EW garbage collection and rapid menu clicking forever! */
static uint16_t g_ew_title_buf[] __attribute__((aligned(4))) = {
    0x4557u, 'A','n','a','l','o','g',' ','F','P','V', 0u
};
static uint16_t g_ew_tag_buf[] __attribute__((aligned(4))) = {
    0x4557u, 'a','n','a','l','o','g','_','f','p','v', 0u
};
static uint64_t g_last_switch_ms = 0u;

static void sa_log(const char *fmt, ...)
{
    FILE *f = fopen(SA_LOG_FILE, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "[switch-aircraft] ");
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
    fclose(f);
}

static int sa_is_analog_active(void)
{
    struct stat st;
    return stat(SA_CANVAS_FILE, &st) == 0;
}

static int sa_is_rf_switching(void)
{
    struct stat st;
    return stat(SA_POPUP_FILE, &st) == 0;
}

static uint64_t sa_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void sa_send_cmd(const char *cmd)
{
    FILE *f = fopen(SA_CMD_FILE, "a");
    if (!f) return;
    fprintf(f, "%s\n", cmd);
    fclose(f);
    sa_log("sent cmd: %s", cmd);
}

static int sa_is_ui(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = 0;
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

static int sa_patch_ptr(void **slot, void *expected, void *replacement, const char *name)
{
    if (!slot || *slot != expected) {
        sa_log("verify failed for %s: slot=%p got=%p expected=%p",
               name, (void *)slot, slot ? *slot : NULL, expected);
        return 0;
    }
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    uintptr_t page = (uintptr_t)slot & ~((uintptr_t)ps - 1u);
    if (mprotect((void *)page, (size_t)ps, PROT_READ | PROT_WRITE) != 0) {
        sa_log("mprotect RW failed for %s", name);
        return 0;
    }
    *slot = replacement;
    __builtin___clear_cache((char *)slot, (char *)slot + sizeof(void *));
    /* Keep PROT_READ|PROT_WRITE: __vmt lives on a shared writable .data page
     * alongside DuStatusMenugUavSwitchDataSource, so never strip PROT_WRITE! */
    sa_log("patched %s (%p -> %p)", name, expected, replacement);
    return 1;
}

/* ---- Hooked Switch Aircraft DataSource methods ------------------------- */

static int hook_uav_size(void *ds)
{
    if (!g_orig_size) return 0;
    int n = g_orig_size(ds);
    return (n > 0) ? (n + 1) : n;
}

static void *hook_uav_at(void *ds, int idx)
{
    if (!g_orig_at || !g_orig_size) return NULL;
    int n = g_orig_size(ds);
    if (idx >= 0 && idx < n) {
        return g_orig_at(ds, idx);
    }
    if (idx == n && n > 0) {
        /* Clone from the last stock aircraft row (typically O4/O3 Air Unit) so
         * Value/Icon/VMT pointers always belong to the current live DataSource. */
        void *tmpl = g_orig_at(ds, n - 1);
        if (!tmpl) tmpl = g_orig_at(ds, 0);
        if (!tmpl) return NULL;

        memcpy(g_analog_item, tmpl, SA_ITEM_SIZE);
        uint64_t *fields = (uint64_t *)g_analog_item;

        /* Re-assert 0x4557 shared/const header defensively and point to static UTF-16LE chars */
        g_ew_title_buf[0] = 0x4557u;
        g_ew_tag_buf[0]   = 0x4557u;
        fields[16] = (uint64_t)(uintptr_t)&g_ew_title_buf[1]; /* +0x80 Title */
        fields[17] = (uint64_t)(uintptr_t)&g_ew_tag_buf[1];   /* +0x88 Tag   */
        return g_analog_item;
    }
    return g_orig_at(ds, 0);
}

static int hook_get_uav(void *self)
{
    if (!self || !g_orig_get_uav) return 0;
    int lut_count = *(int *)((char *)self + SA_DS_OFF_LUT_COUNT);
    if (lut_count > 0 && sa_is_analog_active()) {
        return lut_count; /* highlight "Analog FPV" radio button when active */
    }
    return g_orig_get_uav(self);
}

static void hook_set_uav(void *self, int idx)
{
    if (!self || !g_orig_set_uav) return;

    int lut_count = *(int *)((char *)self + SA_DS_OFF_LUT_COUNT);
    uint8_t syncing = *(uint8_t *)((char *)self + SA_DS_OFF_SYNCING);
    int cur_digital_idx = *(int *)((char *)self + SA_DS_OFF_CUR_IDX);

    /* Internal drone-sync callback: never hijack */
    if (syncing) {
        g_orig_set_uav(self, idx);
        return;
    }

    /* User selected our injected "Analog FPV" row in Switch Aircraft */
    if (lut_count > 0 && idx == lut_count) {
        uint64_t now = sa_now_ms();
        sa_log("user selected Analog FPV in Switch Aircraft (idx=%d)", idx);
        if (g_dismiss) g_dismiss(self);
        if (!sa_is_analog_active() && !sa_is_rf_switching() &&
            (now == 0u || now - g_last_switch_ms >= 600u)) {
            g_last_switch_ms = now;
            sa_send_cmd("set-mode analog");
        }
        return;
    }

    /* User selected a stock DJI aircraft while Analog mode is currently active */
    if (idx >= 0 && idx < lut_count && sa_is_analog_active()) {
        uint64_t now = sa_now_ms();
        sa_log("user selected stock aircraft idx=%d while in Analog -> reverting RF", idx);
        if (!sa_is_rf_switching() && (now == 0u || now - g_last_switch_ms >= 600u)) {
            g_last_switch_ms = now;
            sa_send_cmd("set-mode digital");
        }
        if (idx == cur_digital_idx) {
            if (g_dismiss) g_dismiss(self);
            return;
        }
        g_orig_set_uav(self, idx);
        return;
    }

    /* Normal DJI-to-DJI aircraft switch */
    g_orig_set_uav(self, idx);
}

/* ---- Late installer thread (waits until libew_gls.so is dlopen'd) ------ */

static void *sa_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 160 && g_run; i++) {
        void *ew = dlopen("/system/lib64/libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ew) ew = dlopen("libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ew) {
            usleep(250 * 1000);
            continue;
        }

        void **vmt = (void **)dlsym(ew, "__vmt_DuStatusMenuUavSwitchItemMenuDataSource");
        g_orig_size    = (sa_size_fn)dlsym(ew, "DuStatusMenuUavSwitchItemMenuDataSource_Size");
        g_orig_at      = (sa_at_fn)dlsym(ew, "DuStatusMenuUavSwitchItemMenuDataSource_At");
        g_orig_get_uav = (sa_get_uav_fn)dlsym(ew, "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType");
        g_orig_set_uav = (sa_set_uav_fn)dlsym(ew, "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType");
        g_dismiss      = (sa_dismiss_fn)dlsym(ew, "DuStatusMenuUavSwitchDataSource_DismissCurrentMenu");

        if (!vmt || !g_orig_size || !g_orig_at || !g_orig_get_uav || !g_orig_set_uav) {
            sa_log("missing symbols in libew_gls.so (vmt=%p size=%p at=%p get=%p set=%p)",
                   (void *)vmt, (void *)g_orig_size, (void *)g_orig_at,
                   (void *)g_orig_get_uav, (void *)g_orig_set_uav);
            return NULL;
        }

        uint8_t *vmt_base = (uint8_t *)vmt;
        void **got_get = (void **)(vmt_base + SA_GOT_GET_DELTA);
        void **got_set = (void **)(vmt_base + SA_GOT_SET_DELTA);

        /* Verify ALL 4 slots match exact expected pointers before patching any */
        if (vmt[SA_VMT_SLOT_SIZE] != (void *)g_orig_size ||
            vmt[SA_VMT_SLOT_AT]   != (void *)g_orig_at   ||
            *got_get              != (void *)g_orig_get_uav ||
            *got_set              != (void *)g_orig_set_uav) {
            sa_log("pointer mismatch (firmware differs?) — aborting safely without patching");
            sa_log("  vmt[11]=%p exp=%p | vmt[12]=%p exp=%p",
                   vmt[SA_VMT_SLOT_SIZE], (void *)g_orig_size,
                   vmt[SA_VMT_SLOT_AT], (void *)g_orig_at);
            sa_log("  got_get=%p exp=%p | got_set=%p exp=%p",
                   *got_get, (void *)g_orig_get_uav,
                   *got_set, (void *)g_orig_set_uav);
            return NULL;
        }

        int ok = 1;
        ok &= sa_patch_ptr(&vmt[SA_VMT_SLOT_SIZE], (void *)g_orig_size, (void *)hook_uav_size, "UavSwitch.Size");
        ok &= sa_patch_ptr(&vmt[SA_VMT_SLOT_AT],   (void *)g_orig_at,   (void *)hook_uav_at,   "UavSwitch.At");
        ok &= sa_patch_ptr(got_get, (void *)g_orig_get_uav, (void *)hook_get_uav, "UavSwitch.OnGetToSetUavType");
        ok &= sa_patch_ptr(got_set, (void *)g_orig_set_uav, (void *)hook_set_uav, "UavSwitch.OnSetToSetUavType");
        sa_log("Switch Aircraft 'Analog FPV' hook %s (vmt=%p)", ok ? "ACTIVE" : "PARTIAL", (void *)vmt);
        return NULL;
    }
    sa_log("timed out waiting for libew_gls.so");
    return NULL;
}

static int sa_init(void)
{
    if (!sa_is_ui()) return 0;
    g_run = 1;
    if (pthread_create(&g_thread, NULL, sa_worker, NULL) != 0) {
        g_run = 0;
        return -1;
    }
    return 0;
}

static void sa_exit(void)
{
    if (g_run) {
        g_run = 0;
        pthread_join(g_thread, NULL);
    }
}

static const odji_mod_t MOD = {
    .name          = "switch-aircraft",
    .version       = "0.2.0",
    .api_version   = ODJI_MOD_API_VERSION,
    .init          = sa_init,
    .exit          = sa_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}
