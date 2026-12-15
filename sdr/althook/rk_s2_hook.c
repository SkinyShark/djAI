/*
 * rk_s2_hook.c — volatile Sparrow2 AP (Cortex-M7) receive-only SDR hook.
 *
 * Derived from OpenDJI sdr/s2_ap_hook.c (MIT, Copyright (c) 2026 LAP87,
 * https://github.com/LAP87/OpenDJI).
 * Our changes are AGPL-3.0-or-later.
 *
 * What changed vs upstream:
 *  - AP firmware symbols come from a generated per-firmware header (profile_gen.h, made by
 *    gen_profile.py from profiles/<id>.json), so one source builds for every firmware we port.
 *  - L1C/DTCM data addresses (dump engine pointer, RXDFE dump control, RF current-NF, scan
 *    slots) are NOT compiled in: the host sends them at runtime with CMD_SET_CFG. Until it
 *    does, every RF command answers ST_NOT_CONFIGURED. That lets us find the 1600 data
 *    addresses live (CMD_READ_MEM) without rebuilding the hook.
 *  - Extra guards: no reads or writes of L1C ITCM (0x71000000..0x710fffff) at runtime (upstream
 *    notes it hard-faults the AP), on top of the TXDFE / CP-TX-release write block.
 *  - CMD_INFO reports hook version, profile id and config state.
 *
 * Wire protocol is unchanged ("ODJI" magic, same command numbers 1..14), so OpenDJI's
 * s2_usb3_ctl keeps working against this hook for cross-checks.
 *
 * Install: the loader (s2_rf_switch.sh) loads this into free AP ITCM 0x00051000 from the
 * Sparrow2 LK console and repoints one word of do_system_init (the omc_init slot) at
 * 0x00051001. RAM only: a power cycle, returns the die to stock.
 */

#include <stdint.h>
#include <stddef.h>
#include "rk_demod_mode.h"
#include "rk_cp_fusion.h"
#include "rk_bench.h"
#include "rk_m7_cache.h"
#include "rk_stream_math.h"
#include "demod_gen.h"     /* #includes the chosen s2/demods/<name>/demod.c (rk_demod.h contract) */
#define RK_BENCH_METERS 1

#include "profile_gen.h"   /* RK_PROFILE_ID, RK_AP_* symbol addresses (Thumb, bit0 = 1) */

#define RK_HOOK_VERSION 0x00010000u /* 1.0.0 */

typedef int      (*omc_init_fn)(void);
typedef void     (*ap_log_fn)(int level, const char *fmt, ...);
typedef int      (*kal_task_create_fn)(void **handle, const void *attr);
typedef void     (*vtask_delay_fn)(uint32_t ticks);
typedef uint32_t (*xtask_tick_fn)(void);
typedef void    *(*dev_find_name_fn)(const char *name);
typedef void    *(*dev_open_id_fn)(uint32_t dev_id, uint16_t flags);
typedef int      (*dev_read_fn)(void *dev, uint32_t off, void *buf, uint32_t len);
typedef int      (*dev_write_fn)(void *dev, uint32_t off, const void *buf, uint32_t len);

#define STOCK_OMC_INIT   ((omc_init_fn)RK_AP_OMC_INIT)
#define AP_LOG           ((ap_log_fn)RK_AP_AP_LOG)
#define KAL_TASK_CREATE  ((kal_task_create_fn)RK_AP_KAL_TASK_CREATE)
#define VTASK_DELAY      ((vtask_delay_fn)RK_AP_VTASK_DELAY)
#define XTASK_GET_TICK   ((xtask_tick_fn)RK_AP_XTASK_GET_TICK)
#define DEV_FIND_NAME    ((dev_find_name_fn)RK_AP_DEV_FIND_NAME)
#define DEV_OPEN_ID      ((dev_open_id_fn)RK_AP_DEV_OPEN_ID)
#define DEV_READ         ((dev_read_fn)RK_AP_DEV_READ)
#define DEV_WRITE        ((dev_write_fn)RK_AP_DEV_WRITE)

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
/* Setup and command code: smallest encoding. The streaming and DSP paths keep -Os. */
#ifndef RK_COLD
#define RK_COLD __attribute__((minsize))
#endif
/* The block stream once ran at task priority 0x1a (see RK_TASK_PRIO) and only blocked when the DMA ring runs dry,
 * which at full rate it almost never does. Every lower task on the die then starves (the AP
 * console goes silent) and the die resets itself ~6 s into a stream, after which the stock
 * agent reflashes stock firmware. Give up the CPU for one tick every RK_STREAM_YIELD_MS
 * ticks; 0 disables it. */
#ifndef RK_STREAM_YIELD_MS
#define RK_STREAM_YIELD_MS 50
#endif
/* Priority of the hook's tasks. At 0x1a the stream sat above nearly every stock task, so the
 * die ran at 99-100 % CPU and a low-priority stock task holding a read lock on the device
 * database (dev_info_db) could not run to release it. dev_mgr_t's write lock waits 100 s
 * (rw_lock.c line 143), then asserts and the die resets (2026-12-11, three of three stalls).
 * kal_task_create hands this value to FreeRTOS as is (higher = more urgent, idle = 0). At 1
 * every stock task preempts the stream when it has work; the stream still gets the rest. */
#ifndef RK_TASK_PRIO
#define RK_TASK_PRIO 1u
#endif
#define DSB() __asm__ volatile("dsb sy\n\t" ::: "memory")
#define DSB_ISB() __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory")

/* Cortex-M7 MPU */
#define MPU_RNR   0xe000ed98u
#define MPU_RBAR  0xe000ed9cu
#define MPU_RASR  0xe000eda0u

#define IQ_DUMP_FALLBACK   0x50020000u
#define IQ_DUMP_DST        0x731d8000u
#define IQ_DUMP_MAX        0x001e8000u

/* ---- Wire protocol (compatible with OpenDJI) ---- */
#define ODJI_MAGIC           0x494a444fu  /* "ODJI" */
#define CMD_PING             1u
#define CMD_R32              2u
#define CMD_W32              3u
#define CMD_READ_MEM         4u
#define CMD_IQ_CAPTURE       5u
#define CMD_BENCH_TX         6u
#define CMD_IQ_ARM_ONLY      7u
#define CMD_W32_BATCH        8u
#define CMD_TUNE_5G          9u
#define CMD_SET_BW           10u
#define CMD_SCAN_CH          11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_STREAM_RAW    13u
#define CMD_RESTORE_DIGITAL  14u
#define CMD_SET_CFG          15u  /* payload = struct rk_cfg after the request */
#define CMD_INFO             16u  /* version, profile id, cfg state */
#define CMD_IQ_CAPTURE_TS    17u  /* CMD_IQ_CAPTURE + a SysTick stamp taken with the stop pointer */
#define CMD_IQ_STREAM_BLK    18u  /* continuous stream with rk_blk_hdr */
#define CMD_GATEB            20u  /* gate B. a0 = 1 arm / 0 disarm. Re-parks the analog
                                  * tune into the link-context slots every block so the stock
                                  * re-acquisition cannot steal the receiver (data-only). */
#define CMD_SET_AGC          19u  /* a0 = L1C DTCM address of the AGC gain state (0 = none),
                                   * a1 = bit shift, a2 = mask; reported per block (rk_blk_hdr.info) */
#define CMD_PROF_STATS       21u  /* return struct rk_prof_stats from DWT->CYCCNT */
#define CMD_SEARCH_HOLD      22u  /* G3 search-hold (a0 = 1 hold, 0 release) */
#define CMD_DC_CAL           23u  /* G3 DC cal mode (a0 = 1 slow-track, 0 stock fast+slow) */
#define CMD_RX_DIAG          24u  /* read-only 1 ms time-correlated RXDFE/DMA/NF trace (a0 = ms <= 2048) */
#define CMD_USB_TX_POOL      26u  /* (RK_USB_TX_POOL): a0 = usb0bulk10 TX buffer bytes, 0 = stock 2048 */

#define ST_OK                0u
#define ST_FORBIDDEN         0xe0000001u
#define ST_BAD_NF            0xe0000002u
#define ST_NO_LOCK           0xe0000003u
#define ST_BAD_BW            0xe0000004u
#define ST_NOT_CONFIGURED    0xe0000010u
#define ST_BAD_CFG           0xe0000011u
#define ST_UNKNOWN           0xdead0001u

struct __attribute__((packed)) odji_req {
    uint32_t magic, cmd, a0, a1, a2, a3;
};

struct __attribute__((packed)) odji_rsp {
    uint32_t magic, cmd, status, len;
};

/* Runtime L1C/DTCM layout, sent by the host from the firmware profile. */
#define RK_CFG_MAGIC   0x46434b52u /* "RKCF" */
#define LAYOUT_G3      2u  /* 5 scan words (slot0 A/B, slot1 A/B, slot1 bw), cur_nf in bits 15:0 */

struct __attribute__((packed)) rk_cfg {
    uint32_t magic;
    uint32_t layout;
    uint32_t dump_base_ptr;   /* AP view of L1C DTCM word holding the dump-engine base */
    uint32_t rxdfe_dump_ctl;  /* AP view of L1C RXDFE_DUMP_CTRL block */
    uint32_t rf_cur_nf;       /* AP view of L1C "current RF NF" word */
    uint32_t slot[5];         /* scan slot word addresses (layout-specific order) */
    uint32_t stock[5];        /* stock values for CMD_RESTORE_DIGITAL */
};
_Static_assert(sizeof(struct rk_cfg) == 60u, "rk_analogd RK_CFG_BYTES and profiles.cfg_blob() send 60 bytes");

/* kal_task_attr_t (40 bytes) */
struct kal_task_attr {
    const char *name;
    void       *stack_buf;
    uint32_t    stack_size;
    uint32_t    priority;
    uint32_t    flags;
    void      (*entry)(void *);
    void       *arg;
    uint32_t    rsv[3];
};

static void           *g_task_handle;
static struct rk_cfg   g_cfg;          /* zeroed in .bss -> "not configured" */
static uint32_t        g_mmio_buf[512];
static uint8_t         g_rx_buf[2048];

static uint8_t *rk_stream_scratch(void)
{
    /* Reuse the G3 USB output window. Diagnostics and legacy I8 run on the command
     * task after stream_park; async streaming drains before the command task returns. */
    return (uint8_t *)(uintptr_t)RK_OUT_CACHED_BASE;
}

/* clang may emit these for struct/array initialisers even with -fno-builtin */
void *memset(void *d, int c, size_t n)
{
    uint8_t *p = (uint8_t *)d;
    while (n--) *p++ = (uint8_t)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    while (n--) *dp++ = *sp++;
    return d;
}

/* ...and the ARM EABI forms clang emits to zero or copy larger structs. Always provided:
 * the hook itself zeroes struct rk_prof_stats_v2 this way, so without them the default
 * fm_atan hook failed to link. RK_DEMOD_AEABI (rk_demod.h) is kept for older plugins. */
void __aeabi_memclr(void *d, size_t n) { memset(d, 0, n); }
void __aeabi_memclr4(void *d, size_t n) __attribute__((alias("__aeabi_memclr")));
void __aeabi_memclr8(void *d, size_t n) __attribute__((alias("__aeabi_memclr")));
void __aeabi_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
void __aeabi_memcpy4(void *d, const void *s, size_t n) __attribute__((alias("__aeabi_memcpy")));
void __aeabi_memcpy8(void *d, const void *s, size_t n) __attribute__((alias("__aeabi_memcpy")));

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len);

static void map_shareram_mpu_r12(void)
{
    REG32(MPU_RNR)  = 12u;
    REG32(MPU_RBAR) = 0x73000000u | 0x10u | 12u;
    REG32(MPU_RASR) = 0x1308002bu; /* XN, full RW, 4 MiB, enabled */
    DSB_ISB();
}

/* ---- Guards ---- */
static int in_l1c_itcm(uint32_t addr, uint32_t len)
{
    uint32_t end = addr + (len ? len : 1u);
    return (addr < 0x71100000u && end > 0x71000000u);
}

static int is_write_forbidden(uint32_t addr)
{
    if (addr >= 0x52080000u && addr < 0x520a0000u) return 1; /* TXDFE: receive-only */
    if (addr >= 0x50013150u && addr < 0x50013160u) return 1; /* CP/TX core release */
    if (in_l1c_itcm(addr, 4u)) return 1;                      /* hard-faults the AP */
    if (addr < 0x00100000u) return 1;                         /* AP ITCM (RO in MPU anyway) */
    return 0;
}

static int cfg_ok(void)
{
    return g_cfg.magic == RK_CFG_MAGIC &&
           g_cfg.layout == LAYOUT_G3;
}

static int cfg_addr_ok(uint32_t a)
{
    /* L1C DTCM AP view (MPU R6) only; never ITCM */
    return a >= 0x71200000u && a < 0x71300000u && (a & 3u) == 0u;
}

static int validate_cfg(const struct rk_cfg *c)
{
    if (c->magic != RK_CFG_MAGIC) return 0;
    if (c->layout != LAYOUT_G3) return 0;
    if (!cfg_addr_ok(c->dump_base_ptr) || !cfg_addr_ok(c->rxdfe_dump_ctl) ||
        !cfg_addr_ok(c->rf_cur_nf)) return 0;
    for (uint32_t i = 0; i < 5u; i++) {
        if (!cfg_addr_ok(c->slot[i])) return 0;
    }
    return 1;
}

static uint32_t get_live_dump_base(void)
{
    if (!cfg_ok()) return IQ_DUMP_FALLBACK;
    uint32_t base = REG32(g_cfg.dump_base_ptr);
    if (base < 0x50000000u || base > 0x53000000u || (base & 0xfffu) != 0u) {
        base = IQ_DUMP_FALLBACK;
    }
    return base;
}

/* 5 GHz NF validator: 5130..5249 MHz and expanded Band 4 5470.5..5969.5 MHz */
static int is_valid_5g_nf(uint32_t nf)
{
    if (nf >= 0x0810u && nf <= 0x0887u) return 1;
    if (nf >= 0x08ecu && nf <= 0x0adfu) return 1;
    return 0;
}

/* 20 MHz (bw 5) on G3 fw 1600, after upstream hook.c (SPDX MIT, Copyright (c) 2026
 * LAP87 and contributors; NOTICE): at 20 MHz one L1C call caps the receivers at two; this word
 * makes it take the number as configured, so all four antennas stay on.
 * Restore the stock word if a previous release left the 20 MHz override active. */
#define G3_L1C_RX_COUNT      0x7302f8a8u
#define G3_RX_COUNT_STOCK    0xfe1ff7fbu  /* bl limit */
#define G3_RX_COUNT_ALL      0xbf004608u  /* mov r0, r1; nop */
RK_COLD static uint32_t code_swap(uint32_t addr, uint32_t from, uint32_t to)
{
    if (REG32(addr) != from) return 0u;
    REG32(addr) = to;
    DSB_ISB();
    return 1u;
}

/* ---- Layout-dependent scan-slot access ---- */
/* G3 slot order: [0]=slot0_A (bw<<16|nf), [1]=slot1_A (nf<<16|flag), [2]=slot1_bw,
 *                [3]=slot0_B (bw<<16|nf), [4]=slot1_B (bw<<16|nf) */
RK_COLD static uint32_t set_bw_code(uint32_t bw)
{
    if (g_cfg.layout == LAYOUT_G3) {
        uint32_t w0 = (REG32(g_cfg.slot[0]) & 0x0000ffffu) | (bw << 16);
        uint32_t w3 = (REG32(g_cfg.slot[3]) & 0x0000ffffu) | (bw << 16);
        uint32_t w4 = (REG32(g_cfg.slot[4]) & 0x0000ffffu) | (bw << 16);
        REG32(g_cfg.slot[0]) = w0;
        REG32(g_cfg.slot[2]) = bw;
        REG32(g_cfg.slot[3]) = w3;
        REG32(g_cfg.slot[4]) = w4;
        (void)code_swap(G3_L1C_RX_COUNT, G3_RX_COUNT_ALL, G3_RX_COUNT_STOCK);
    }
    DSB();
    return REG32(g_cfg.slot[0]);
}

/* G3 01.00.1600 verified SHARERAM search branch & L1C DTCM DC-cal registers */
#define G3_SEARCH_BR         0x7302a690u
#define G3_SEARCH_STOCK      0xe027e146u
#define G3_SEARCH_HOLD       0xe11ae11bu
#define G3_DC_BASE           0x7120ebd4u
#define G3_DC_STEP           0x1cu
#define G3_DC_WORDS          8u
#define G3_DC_STOCK          0x01000100u
#define G3_DC_TRACK          0x00000100u
#define RXDFE_POWER(i)       (0x52041038u + 0x1000u * (i))
#define RXDFE_TICKS(i)       (0x520410b8u + 0x1000u * (i))

static uint8_t  g_search_held;
static uint8_t  g_dc_slow;
static uint32_t g_dc_saved[G3_DC_WORDS];
static struct rk_prof_stats g_prof;
static struct rk_prof_stats_v2 g_prof_v2;

static inline uint32_t rk_iq_dst(void)
{
    return (cfg_ok() && g_cfg.layout == LAYOUT_G3) ? RK_QUIET_RING_BASE : IQ_DUMP_DST;
}

static inline uint32_t rk_iq_max(void)
{
    return (cfg_ok() && g_cfg.layout == LAYOUT_G3) ? RK_QUIET_RING_LEN : IQ_DUMP_MAX;
}

static void search_release(void)
{
    if (g_search_held && g_cfg.layout == LAYOUT_G3) {
        REG32(G3_SEARCH_BR) = G3_SEARCH_STOCK;
        DSB_ISB();
    }
    g_search_held = 0u;
}

/* settle: first let two receive windows close (below). Not on a re-hold after a plain retune,
 * which changes no receiver, bandwidth or path mode (a scan retunes 39 times). */
RK_COLD static uint32_t search_hold(uint32_t settle)
{
    if (g_cfg.layout != LAYOUT_G3) return ST_BAD_CFG;
    uint32_t cur = REG32(G3_SEARCH_BR);
    if (cur != G3_SEARCH_STOCK && cur != G3_SEARCH_HOLD) return ST_BAD_CFG;
    uint32_t ms = 0u;
    for (; ms < 400u; ms++) {
        if (((REG32(g_cfg.rf_cur_nf) ^ REG32(g_cfg.slot[0])) & 0xffffu) == 0u) break;
        VTASK_DELAY(1);
    }
    if (ms > 0u) VTASK_DELAY(35);
    if (settle && cur == G3_SEARCH_STOCK) {
        /* The radio takes the receivers, bandwidth and antenna path modes when it prepares a window,
         * and the next window is already prepared while one is open: held too early, a window from
         * before a tune, a bandwidth change or rk_cal_align stays for the whole stream. So two
         * windows close first, each seen by receiver 0's ms counter standing still for 3 ms.
         * After upstream hook.c 4038b72 (WIN_PREPARED; MIT, LAP87 and contributors):
         * fresh starts at 20 MHz were right 0 of 3 after none, 2 of 4 after one, 8 of 8 after two.
         * At most 600 ms. */
        uint32_t was = REG32(RXDFE_TICKS(0u)), still = 0u, closed = 0u;
        for (uint32_t k = 0; k < 600u && closed < 2u; k++) {
            VTASK_DELAY(1);
            uint32_t t = REG32(RXDFE_TICKS(0u));
            if (t != was) still = 0u;
            else if (++still == 3u) closed++;
            was = t;
        }
    }
    REG32(G3_SEARCH_BR) = G3_SEARCH_HOLD;
    DSB_ISB();
    g_search_held = 1u;
    return ST_OK;
}

#include "rk_fast_gain.h"
/* ---- Fast gain: the hook follows the signal level itself (rk_fast_gain.h) ----
 * Port of upstream mods/analog/hook/hook.c (PR #125, 8ec048e; SPDX
 * MIT, Copyright (c) 2026 LAP87 and contributors; NOTICE), same firmware (G3 01.00.1600). The two radio chips hang on
 * serial buses the L1 core programs when it opens a receive window, each input's gain in a
 * register of its own: the gain table's byte. While the search is held no window opens, so
 * nothing else writes there, and a byte sent from here changes the gain within two samples:
 * no gap and no new window (a new window for each change, as rk_analogd's table writes do,
 * stalled the L1 core about once in 800 changes upstream; 12600 direct writes, no restart).
 * The external amplifiers (~18 dB) stay as the window opened them; the table alone covers 86 dB.
 * If the window is not one this can work in, or a bus does not answer, it leaves the gain
 * alone and reports itself off: rk_analogd's own loop takes over. */
#define RF_BUS(i)        (0x52008800u + 0x800u * ((uint32_t)(i) >> 1))
#define RF_BUS_WORD      0x14u          /* register << 8 | value */
#define RF_BUS_GO        0x1cu
#define RF_BUS_DONE      0x44u          /* bit 1: written */
#define RF_BUS_ACK       0x50u
#define RF_GAIN_REG(i)   (((i) & 1u) ? 0x2d00u : 0x2500u)
/* What the L1 core last set: an antenna's gain byte in bits 17-24, the step asked for in 7-12,
 * the external amplifier in bit 6 */
#define L1C_GAIN_WORD(i) (0x7126c028u + 4u * (i))
#define L1C_GAIN_TABLE   0x7126c0e0u    /* the band's table in shared memory, a word a step */
#define FG_DB0           45             /* the highest step's gain in dB, with the external amplifier */
#define FG_DB_MAX        36             /* more only amplifies noise */
#define FG_GAIN_ZERO     64             /* reported: gain dB + this, 7 bits */

static struct {
    struct rk_fastgain g;
    uint32_t on, failed;        /* failed: a bus did not answer; off until the next fresh stream */
    uint32_t word[4];           /* L1C_GAIN_WORD at the start: another value means another window */
    uint8_t  table[RK_FG_STEPS], at[4];
    int32_t  db;                /* the window's gain */
    int32_t  in;                /* the gain of the samples being read */
    int32_t  left;              /* input samples still in the ring from before the last change */
} g_fg;

static int rf_write(uint32_t i, uint32_t word)
{
    const uint32_t bus = RF_BUS(i);
    REG32(bus + RF_BUS_ACK) = 2u;       /* a done bit left over would pass for this write */
    REG32(bus + RF_BUS_WORD) = word;
    REG32(bus + RF_BUS_GO) = (((0x52100000u + 0x1000u * (i >> 1)) >> 8) << 1) | 1u;
    for (uint32_t k = 0; k < 2000u; k++)
        if (REG32(bus + RF_BUS_DONE) & 2u) { REG32(bus + RF_BUS_ACK) = 2u; return 1; }
    return 0;
}

/* All four to g_fg.g.d steps down. The chip's page 0 first, as in the L1 core's own lists. */
RK_COLD static void rf_gain_set(void)
{
    uint32_t ok = 1u;
    for (uint32_t i = 0; i < 4u; i++) {
        if (!(i & 1u)) ok &= (uint32_t)rf_write(i, 0x7c00u);
        ok &= (uint32_t)rf_write(i, RF_GAIN_REG(i) | g_fg.table[(int32_t)g_fg.at[i] + g_fg.g.d]);
    }
    if (!ok) { g_fg.failed = 1u; g_fg.on = 0u; }
}

/* At each request: is the window one this can work in, and still the one it began with? */
RK_COLD static void fg_look(uint32_t ring_n)
{
    uint32_t w[4], same = 1u, ok = REG32(G3_SEARCH_BR) == G3_SEARCH_HOLD;
    for (uint32_t i = 0; i < 4u; i++) {
        w[i] = REG32(L1C_GAIN_WORD(i));
        same &= w[i] == g_fg.word[i];
        ok &= (w[i] >> 6) & 1u & (((w[i] ^ w[0]) & 0x1f80u) == 0u);
    }
    if (g_fg.failed || (g_fg.on && same && ok)) return;
    g_fg.on = 0u;
    const uint32_t t = REG32(L1C_GAIN_TABLE);
    if (!ok || t < 0x73002b54u || t > 0x73003000u || (t & 3u)) return;
    int32_t lo = 0, hi = (int32_t)RK_FG_STEPS;
    for (uint32_t k = 0; k < RK_FG_STEPS; k++) g_fg.table[k] = (uint8_t)REG32(t + 4u * k);
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t k = 0u;
        while (k < RK_FG_STEPS && g_fg.table[k] != ((w[i] >> 17) & 0xffu)) k++;
        if (k == RK_FG_STEPS) return;
        g_fg.at[i] = (uint8_t)k;
        g_fg.word[i] = w[i];
        if ((int32_t)k > lo) lo = (int32_t)k;
        if ((int32_t)k < hi) hi = (int32_t)k;
    }
    g_fg.db = FG_DB0 - RK_FG_STEP_DB * (int32_t)((w[0] >> 7) & 63u);
    const int32_t up = (FG_DB_MAX - g_fg.db) / RK_FG_STEP_DB;
    rk_fastgain_init(&g_fg.g, -(up < hi ? up : hi), (int32_t)RK_FG_STEPS - 1 - lo);
    g_fg.in = g_fg.db;
    g_fg.left = (int32_t)ring_n;    /* whatever is in the ring already */
    g_fg.on = 1u;
    rf_gain_set();              /* an earlier stream may have left the window at another gain */
}

/* A block of n input samples at level code lv was read up to byte rd_byte of the ring. Returns
 * the report byte for the block header (rk_blk_hdr cvr bits 24-31): 0 off, else bit 7 on and
 * bits 0-6 the samples' gain in dB + FG_GAIN_ZERO. */
__attribute__((noinline))
static uint32_t fg_block(uint32_t base, uint32_t ring_base, uint32_t ring_len, uint32_t rd_byte,
                         uint32_t sb, uint32_t lv, uint32_t n)
{
    if (!g_fg.on) return 0u;
    const uint32_t report = 0x80u | (uint32_t)((g_fg.in + FG_GAIN_ZERO) & 0x7f);
    if (g_fg.left > 0) { g_fg.left -= (int32_t)n; return report; }
    g_fg.in = g_fg.db - RK_FG_STEP_DB * g_fg.g.d;
    if (rk_fastgain_block(&g_fg.g, n, lv) != 0) {
        rf_gain_set();
        /* the samples between the read and the write pointer were taken at the old gain */
        uint32_t wr = REG32(base + 0x5cu) - ring_base;
        uint32_t behind = wr >= ring_len ? ring_len : (wr >= rd_byte ? wr - rd_byte : wr + ring_len - rd_byte);
        g_fg.left = (int32_t)(behind / sb) + 1024;
    }
    return 0x80u | (uint32_t)((g_fg.in + FG_GAIN_ZERO) & 0x7f);
}

static uint32_t set_dc_cal(int slow)
{
    if (g_cfg.layout != LAYOUT_G3) return ST_BAD_CFG;
    if (slow) {
        if (!g_dc_slow) {
            for (uint32_t i = 0; i < G3_DC_WORDS; i++) {
                uint32_t w = REG32(G3_DC_BASE + i * G3_DC_STEP);
                if ((w & 0x00ffff00u) != 0x00000100u) return ST_BAD_CFG;
                g_dc_saved[i] = w;
            }
        }
        for (uint32_t i = 0; i < G3_DC_WORDS; i++)
            REG32(G3_DC_BASE + i * G3_DC_STEP) = G3_DC_TRACK;
        DSB();
        g_dc_slow = 1u;
    } else if (g_dc_slow) {
        for (uint32_t i = 0; i < G3_DC_WORDS; i++)
            REG32(G3_DC_BASE + i * G3_DC_STEP) = g_dc_saved[i];
        DSB();
        g_dc_slow = 0u;
    }
    return ST_OK;
}

static void restore_digital_stock(void)
{
    search_release();
    if (g_dc_slow) (void)set_dc_cal(0);
    if (g_cfg.layout == LAYOUT_G3) {
        for (uint32_t i = 0; i < 5u; i++) REG32(g_cfg.slot[i]) = g_cfg.stock[i];
        (void)code_swap(G3_L1C_RX_COUNT, G3_RX_COUNT_ALL, G3_RX_COUNT_STOCK);
    }
    DSB();
}

/* Gate B: re-park the analog tune into the link-context channel slots on every block, so the
 * stock digital re-acquisition cannot pull the shared receiver off the analog channel. Data-only
 * writes to the board-validated config slots (never instruction memory, no pre-boot patch). The
 * analog values are snapshotted at arm time, which the AP does right after a tune, so no channel
 * constant is hard-coded here. Disarm restores stock ownership. */
static int g_gate_on;
static uint32_t g_gate_n;
static uint32_t g_gate_addr[5];
static uint32_t g_gate_val[5];

static void gate_reassert(void)
{
    for (uint32_t i = 0; i < g_gate_n; i++) REG32(g_gate_addr[i]) = g_gate_val[i];
    DSB();
}

static uint32_t read_cur_nf(void)
{
    uint32_t v = REG32(g_cfg.rf_cur_nf);
    return v & 0xffffu;   /* G3: cur_nf in bits 15:0 */
}

RK_COLD static uint32_t tune_5g_sync(uint32_t nf, uint32_t *out_ms)
{
    int was_held = g_search_held;
    if (was_held) search_release();
    if (g_cfg.layout == LAYOUT_G3) {
        uint32_t bw0 = REG32(g_cfg.slot[0]) & 0xffff0000u;
        uint32_t bw1 = REG32(g_cfg.slot[4]) & 0xffff0000u;
        uint32_t flg = REG32(g_cfg.slot[1]) & 0x0000ffffu;
        REG32(g_cfg.slot[0]) = bw0 | nf;
        REG32(g_cfg.slot[1]) = flg | (nf << 16);
        REG32(g_cfg.slot[3]) = bw0 | nf;
        REG32(g_cfg.slot[4]) = bw1 | nf;
    }
    DSB();
    uint32_t cur = 0u, ms = 0u;
    for (; ms < 800u; ms++) {
        cur = read_cur_nf();
        if (cur == nf) break;
        VTASK_DELAY(1);
    }
    if (cur == nf && ms > 0u) {
        VTASK_DELAY(35); /* RFIC PLL/AGC settle after CUR_NF updates (OpenDJI measurement) */
    }
    if (was_held && cur == nf) (void)search_hold(0u);
    if (out_ms) *out_ms = ms;
    return cur;
}

static uint32_t isqrt32(uint32_t x)
{
    uint32_t r = 0u, bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else { r >>= 1; }
        bit >>= 2;
    }
    return r;
}

/* ---- Dump engine programming (shared by capture / stream) ---- */
static void dump_stop(uint32_t base)
{
    REG32(g_cfg.rxdfe_dump_ctl + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    DSB_ISB();
}

RK_COLD static void dump_arm_dst(uint32_t base, uint32_t dst, uint32_t cfg, uint32_t len, uint32_t ant_mask,
                         uint32_t sf_count, uint32_t tap)
{
    REG32(g_cfg.rxdfe_dump_ctl + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    DSB_ISB();
    REG32(base + 0x38u) = 0u;
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = cfg;
    REG32(base + 0x28u) = len;
    REG32(base + 0x2cu) = dst;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    DSB_ISB();
    REG32(base + 0x30u) = 0u;

    REG32(g_cfg.rxdfe_dump_ctl + 0x04u) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x08u) = sf_count & 0xffffu;
    REG32(g_cfg.rxdfe_dump_ctl + 0x0cu) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x10u) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x14u) = 0u;
    REG32(g_cfg.rxdfe_dump_ctl + 0x20u) = 0u;
    DSB();
    REG32(g_cfg.rxdfe_dump_ctl + 0x00u) = 1u | (tap << 8) | ((ant_mask & 0xffu) << 16);
}



static int usb_send_all_profiled(void *dev, const uint8_t *src, uint32_t len,
                                 uint64_t *call_cycles, uint64_t *wait_cycles)
{
    uint32_t sent = 0, retries = 0;
    while (sent < len) {
        uint32_t chunk = len - sent;
        if (chunk > 65536u) chunk = 65536u;
        uint32_t t = call_cycles ? rk_dwt_cycles() : 0u;
        int n = DEV_WRITE(dev, 0, src + sent, chunk);
        if (call_cycles) *call_cycles += rk_dwt_cycles() - t;
        if (n > 0) {
            if ((uint32_t)n > chunk) return -1;
            sent += (uint32_t)n;
            retries = 0;
        } else {
            if (++retries > 500u) return -1;
            t = wait_cycles ? rk_dwt_cycles() : 0u;
            VTASK_DELAY(1);
            if (wait_cycles) *wait_cycles += rk_dwt_cycles() - t;
        }
    }
    return (int)sent;
}

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len)
{
    return usb_send_all_profiled(dev, src, len, NULL, NULL);
}

static void send_rsp(void *dev, uint32_t cmd, uint32_t status, const void *payload, uint32_t len)
{
    struct odji_rsp hdr = { ODJI_MAGIC, cmd, status, len };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) return;
    if (len > 0 && payload != NULL) usb_send_all(dev, (const uint8_t *)payload, len);
}

#include "rk_usb_pool.h"

/* One-shot capture into SHARERAM. cfg bit17 = raw ADC tap. */
/* A time stamp with sub-ms resolution: the FreeRTOS tick (ms) plus the SysTick down
 * counter inside that ms. stamp[0] tick, [1] SysTick VAL, [2] LOAD, [3] CTRL (bit 0 = running).
 * Elapsed inside the ms = (LOAD - VAL) / (LOAD + 1). Read-only access to the SysTick block. */
#define SYST_CSR 0xe000e010u
#define SYST_RVR 0xe000e014u
#define SYST_CVR 0xe000e018u
static void rk_stamp(uint32_t *stamp)
{
    uint32_t t, v;
    for (uint32_t i = 0; i < 4u; i++) {
        t = XTASK_GET_TICK();
        v = REG32(SYST_CVR);
        if (XTASK_GET_TICK() == t) break;
    }
    stamp[0] = t;
    stamp[1] = v;
    stamp[2] = REG32(SYST_RVR);
    stamp[3] = REG32(SYST_CSR);
}

RK_COLD static uint32_t run_iq_capture(uint32_t cfg, uint32_t len, uint32_t ant_mask, uint32_t sf_count,
                               uint32_t timeout_ms, uint32_t *out_st, uint32_t *stamp)
{
    uint32_t base = get_live_dump_base();
    uint32_t dst = rk_iq_dst();
    uint32_t max_len = rk_iq_max();
    if (cfg == 0u)        cfg = 0x00103100u;
    if (len == 0u)        len = 0x00078000u;
    if (len > max_len)    len = max_len;
    if (ant_mask == 0u)   ant_mask = 0x0cu;
    if (sf_count == 0u)   sf_count = 0xffffu;
    if (timeout_ms == 0u) timeout_ms = 250u;
    uint32_t tap = ((cfg & 0x00020000u) == 0u) ? 1u : 0u;

    dump_arm_dst(base, dst, cfg, len, ant_mask, sf_count, tap);

    uint32_t st = 0u, prev_st = 0u, wrapped = 0u, settle = 0u;
    for (uint32_t t = 0; t < timeout_ms; t++) {
        st = REG32(base + 0x5cu);
        if (stamp) rk_stamp(stamp);   /* taken right after the pointer it goes with */
        if (st >= dst) {
            if (prev_st > st) { wrapped = 1u; break; }
            if (st >= dst + len) break;
            if (sf_count != 0xffffu) {
                uint32_t done_sf = (REG32(g_cfg.rxdfe_dump_ctl + 0x10u) >> 16) & 0xffu;
                if (done_sf >= sf_count && st > dst) {
                    if (st == prev_st) { if (++settle >= 3u) break; }
                    else settle = 0u;
                }
            }
            prev_st = st;
        }
        VTASK_DELAY(1);
    }
    dump_stop(base);
    if (out_st) *out_st = wrapped ? (st | 1u) : st;
    return len;
}

/* ---- Block stream (CMD_IQ_STREAM_BLK): QuadFusion. a0 = 3 (all four antennas), a1 = 5
 * (FM_S8: signed FM phase difference, one byte per sample, 127 codes per pi radians), a2 = bytes
 * to send (0 = 64 MB), a3 = mode flags (rk_demod_mode.h: RK_FM_IQ8X4_FLAG required).
 * Every 16 or 32 KiB block has a 32-byte header, then the samples. The header carries the
 * absolute index of the block's first input sample since the stream started, so the host sees
 * exactly where the stream fell behind and skipped ahead, and a SysTick stamp for the V-sync timebase.
 * Continuous across requests: the dump keeps running when a request ends, and the next request
 * with the same antenna / format / decim carries on at the next sample (same absolute index, same
 * demod state), so the host sees one unbroken stream. If the gap between requests outran the ring,
 * the first block says how many samples were lost (known gap, no resync). Any other command stops
 * the dump (rk_stream_park) and the next stream starts over at index 0.
 * The ring is read in 32-byte bursts (four 8-byte samples, LDM) instead of one uncached word per
 * sample, which is what limited CMD_IQ_STREAM_I8 to ~10 MB/s. */
#define RK_BLK_MAGIC  0x31424b52u   /* "RKB1" */
_Static_assert(2u * RK_FM_BLOCK_MAX == RK_OUT_BYTES, "USB ping-pong fits in the output window");
#define RK_FMT_FM_S8  5u         /* one signed phase-difference byte per IQ sample */
struct __attribute__((packed)) rk_blk_hdr {
    uint32_t magic, seq;
    uint32_t abs_lo, abs_hi;   /* input-sample index of the first sample (stream start = 0) */
    uint32_t tick, cvr;        /* SysTick when the block's last input sample was in the ring */
    uint32_t nsamp;            /* output samples in the block */
    uint32_t info;             /* fmt | decim << 8 | shift << 16 | skipped << 24 (samples lost before)
                                * FM-S8 (no shift): bits 16-23 = level, 8 log2(mean |x|^2) of the first
                                * antenna (0.376 dB per code); bits 25-31 = AGC gain state + 1 read at
                                * the block start (0 = no CMD_SET_AGC source) */
};
_Static_assert(sizeof(struct rk_blk_hdr) == 32u, "rk_analogd parses a 32-byte block header");





/* AGC gain state source (CMD_SET_AGC): a word in L1C DTCM, read once per block */
static struct { uint32_t addr, shift, mask; } g_agc;

static inline uint32_t rk_agc_code(void)
{
    if (!g_agc.addr) return 0u;
    uint32_t v = (REG32(g_agc.addr) >> g_agc.shift) & g_agc.mask;
    return (v > 126u ? 126u : v) + 1u;
}

/* 8 log2(v), 3 fraction bits taken linearly from the mantissa (error < 0.09 octave) */
static inline uint32_t rk_log2q3(uint64_t v)
{
    if (!v) return 0u;
    uint32_t hi = (uint32_t)(v >> 32);
    uint32_t msb = hi ? 63u - (uint32_t)__builtin_clz(hi) : 31u - (uint32_t)__builtin_clz((uint32_t)v);
    uint32_t frac = msb >= 3u ? (uint32_t)(v >> (msb - 3u)) & 7u : ((uint32_t)v << (3u - msb)) & 7u;
    return msb * 8u + frac;
}

static uint32_t g_probe_observed;   /* the last record stride the rate probe saw (refusal status) */
static uint32_t g_probe_kbpms, g_probe_outside;   /* last fill rate (KiB per ms), pointer left the ring */
/* sent after an IQ8X4 refusal (16 words, DEBUG 2026-12-12): DMA base, ring, ring length, ms
 * the probe took, then the write pointer before/after the first 6 of its 1 ms attempts.
 * CP build: 16 more words, the first records of the last window the byte check refused
 * (zeros, noise or signal: what the antennas gave), so a refusal can be read on the goggles. */
static uint32_t g_probe_dbg[32];
static uint32_t g_probe_wait_ms;   /* ms until the write pointer entered the ring */
/* Measure the producer before interpreting the ring. Use 1 ms delay + DWT_CYCCNT
 * so even 32 B records at 491.52 MB/s (~491 KB in 1 ms) never wrap a 960 KiB ring. */
static unsigned probe_quad_stride(uint32_t base, uint32_t ring, uint32_t len,
                                  uint32_t cpt, uint32_t *offset)
{
    uint32_t stride = 0;
    const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)ring;
    g_probe_dbg[0] = base; g_probe_dbg[1] = ring; g_probe_dbg[2] = len; g_probe_dbg[3] = XTASK_GET_TICK();
    for (unsigned i = 16; i < 32u; ++i) g_probe_dbg[i] = 0u;
    /* After rk_cal_align and the fresh search hold the engine only starts writing when the next
     * receive window opens: on our unit (fw 1600, 2026-12-12) the write pointer was still 0 for
     * the whole 8 ms probe. Wait for it to enter the ring first (at most 200 ms). */
    for (unsigned w = 0; w < 200u; ++w) {
        uint32_t p0 = REG32(base + 0x5cu);
        if (p0 >= ring && p0 < ring + len) break;
        VTASK_DELAY(1);
    }
    g_probe_wait_ms = XTASK_GET_TICK() - g_probe_dbg[3];
    /* Two tick intervals average out the DMA burst cadence on the 3 ms
     * quad ring at 20 MHz. Keep the 1 ms interval for layouts with larger records. */
    const unsigned attempts = 32, measure_ticks = 2;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        uint32_t first = REG32(base + 0x5cu);
        uint32_t c0 = rk_dwt_cycles();
        uint32_t t0 = XTASK_GET_TICK();
        VTASK_DELAY(measure_ticks);
        uint32_t last = REG32(base + 0x5cu);
        if (attempt < 6) { g_probe_dbg[4 + 2 * attempt] = first; g_probe_dbg[5 + 2 * attempt] = last; }
        uint32_t cyc = rk_dwt_cycles() - c0;
        uint32_t elapsed = XTASK_GET_TICK() - t0;
        if (first < ring || first >= ring + len || last < ring || last >= ring + len) {
            g_probe_outside = 1u;
            stride = 0;
            continue;
        }
        uint32_t bytes = last >= first ? last - first : len - (first - last);
        g_probe_kbpms = cpt && cyc ? (bytes >> 10) * cpt / cyc     /* no 64-bit divide on the M7 */
                                   : (elapsed ? (bytes >> 10) / elapsed : 0u);
        unsigned observed = cpt ? quad8_stride_from_cycles(bytes, cyc, cpt)
                                : quad8_stride_from_rate(bytes, elapsed);
        g_probe_observed = observed;
        if (!observed || observed != stride) {
            stride = observed;
            continue;
        }

        static uint32_t snapshot[(QUAD_LAYOUT_RECORDS + 1) * 8];
        uint32_t pos = ((last - ring + len - 8192u) % len) & ~31u;
        unsigned span = (QUAD_LAYOUT_RECORDS + 1) * observed;
        /* Never across the ring's end (one invalidate must cover the window): such a window is
         * taken from just before the end, written under one lap ago, behind the write pointer.
         * CP build only: the n3_0900 release hook has no room for it (24,496 B of 24,448). */
        if (pos + span * 4u > len) pos = (len - span * 4u) & ~31u;
        uint32_t index = pos / 4u;
        rk_dcache_inv(ring + pos, span * 4u);
        for (unsigned i = 0; i < span; ++i) {
            snapshot[i] = words[index++];
            if (index == len / 4u) index = 0;
        }
        if (quad8_layout_matches(snapshot, observed)) {
            *offset = last - ring;
            return observed;
        }
        for (unsigned i = 0; i < 16u; ++i) g_probe_dbg[16 + i] = snapshot[i];
    }
    return 0;
}

/* The short ring is a bench option until the dump engine's wrap and pointer cadence
 * have been validated on actual hardware. The quiet ring is the production fallback. */

struct rk_dma_cursor {
    uint64_t laps;
    uint32_t previous, cycles;
};

static uint64_t rk_dma_observe(struct rk_dma_cursor *cursor, uint32_t sample, uint32_t ring_n)
{
    uint32_t now = rk_dwt_cycles();
    uint32_t elapsed = now - cursor->cycles;
    uint32_t wraps = sample < cursor->previous;
    /* Use the cursor for short polls. Infer extra wraps only when the timebase supports
     * it and the pointer moved. A stalled producer must never manufacture samples. */
    if (sample != cursor->previous && g_prof.cpt >= 64u) {
        uint32_t elapsed_samples = elapsed / (g_prof.cpt >> 6) * 240u;
        if (elapsed_samples >= ring_n / 2u)
            wraps = rk_stream_wraps(cursor->previous, sample, ring_n, elapsed_samples);
    }
    cursor->laps += (uint64_t)wraps * ring_n;
    if (sample != cursor->previous) cursor->cycles = now;
    cursor->previous = sample;
    return cursor->laps + sample;
}

static void rk_dma_wait(uint32_t *start)
{
    uint32_t now = rk_dwt_cycles();
    /* Poll briefly for the current cache line/span to complete. Yield when it stalls. */
    if (!g_prof.cpt || now - *start >= g_prof.cpt / 10u) {
        VTASK_DELAY(1);
        *start = rk_dwt_cycles();
        g_prof_v2.wait_cycles += *start - now;
    }
}


/* IQ8X4 needs no format word of its own: with ant mask 0x0f the dump engine writes the four
 * antennas as 8-bit I/Q, [I0 Q0 I1 Q1 I2 Q2 I3 Q3] a sample, under the stock word 0x00103100.
 * The records are only clean when all four antennas are in one path mode, which the radio's
 * start-up I/Q calibration sets per antenna (mode 2 or 3: the whole part of a ~4-sample
 * delay, the rest a 4-tap filter). rk_cal_align moves a mode-3 antenna to mode 2 with its
 * filter one tap later (the same delay), in the L1C table and in the result copy the
 * firmware copies back into it. RAM only; a radio start restores the calibration.
 *
 * Ported from upstream mods/analog/hook/hook.c pk_cal_align (main 7e2587e, 2026-12-11;
 * the file is SPDX MIT, Copyright (c) 2026 LAP87 and contributors, OpenDJI-derived).
 * Evidence: reported by another implementation (fw 01.00.1600, 2026-12-09: "forced mode 2
 * on antenna 1 gave clean pairs at once"); not yet seen on our unit. Addresses are fw-1600
 * facts: G3 layout only. */
#define RK_L1C_CAL_MODE(a)   (0x7120eb50u + 2u * 0x70u + (a) * 0x1cu)
#define RK_L1C_CAL_RESULT(a) (0x73194b30u + (a) * 0x24u)
static void rk_cal_align(void)
{
    for (uint32_t i = 0; i < 4u; i++) {
        const uint32_t e = REG32(RK_L1C_CAL_MODE(i));
        if ((e & 0xffffu) || ((e >> 16) & 0xffu) != 3u) continue;  /* not calibrated, or mode 2 */
        const uint32_t w1 = REG32(RK_L1C_CAL_MODE(i) + 4u), w2 = REG32(RK_L1C_CAL_MODE(i) + 8u);
        const int32_t c0 = (int16_t)(w1 & 0xffffu), c1 = (int16_t)(w1 >> 16);
        const int32_t t3 = (int16_t)(w2 & 0xffffu) + (int16_t)(w2 >> 16);
        if (t3 > 511 || t3 < -512) continue;
        const uint32_t r = RK_L1C_CAL_RESULT(i);
        if ((REG32(r + 0x90u) & 0xffu) == 3u && REG32(r + 0xb0u)) {
            REG32(r + 0x90u) = (REG32(r + 0x90u) & ~0xffu) | 2u;
            REG32(r + 0x94u) = 0u;
            REG32(r + 0x98u) = (uint32_t)c0;
            REG32(r + 0x9cu) = (uint32_t)c1;
            REG32(r + 0xa0u) = (uint32_t)t3;
        }
        REG32(RK_L1C_CAL_MODE(i) + 4u) = (uint32_t)c0 << 16;
        REG32(RK_L1C_CAL_MODE(i) + 8u) = ((uint32_t)c1 & 0xffffu) | (uint32_t)t3 << 16;
        REG32(RK_L1C_CAL_MODE(i)) = (e & ~0xff0000u) | 2u << 16;
    }
}

/* the block stream between requests (zeroed .bss; the demod state is zero-filled as the contract says) */
static struct {
    uint32_t on, base;
    uint64_t rd_abs;
    struct rk_dma_cursor cursor;
    uint32_t rd_pos, tick, sb, requested_modes;
} g_sp;

/* The mailbox and the CP's output sit in shared RAM (0x611f0000..0x611fffff). The CP maps them
 * non-cacheable on its side (rk_cp_fusion.c, MPU region 12); on the AP nothing does, and
 * rk_cache_on turns the D-cache on for the stream, so they may be cached here (whether the AP's
 * map makes them cacheable is not verified). rk_cp_pipe.h treats them as cached: invalidate
 * before reading what the CP wrote, clean after writing what it must see (no-ops while the
 * cache is off). Waiting for the CP polls like the DMA wait: a short spin, then a yield. */
#define RK_CP_INV(a, n)   rk_dcache_inv((uint32_t)(a), (n))
#define RK_CP_CLEAN(a, n) rk_dcache_clean((uint32_t)(a), (n))
#define RK_CP_TICK()      XTASK_GET_TICK()
/* Waiting for the CP: spin up to half a tick before yielding. A job takes ~28k cycles and at
 * most ~86k with stock interrupts on the CP (measured on actual hardware, 2026-12-12);
 * the DMA wait's 1/10 tick spin then gave up a whole tick (~1 ms of ring) for a late job, and
 * the stream overran. */
static void rk_cp_spin(uint32_t *start)
{
    uint32_t now = rk_dwt_cycles();
    if (!g_prof.cpt || now - *start >= g_prof.cpt / 2u) {
        VTASK_DELAY(1);
        *start = rk_dwt_cycles();
        g_prof_v2.wait_cycles += *start - now;
    }
}
#define RK_CP_SPIN_DECL   uint32_t rk_cp_c0 = rk_dwt_cycles()
#define RK_CP_SPIN()      rk_cp_spin(&rk_cp_c0)
/* bench counters in the mailbox page (RK_CP_DIAG), read by rk_analogd cp-status */
#define RK_CP_DIAG_W(i)   (((volatile uint32_t *)(uintptr_t)RK_CP_DIAG)[i])
#define RK_CP_COUNT(i)    (RK_CP_DIAG_W(i) = RK_CP_DIAG_W(i) + 1u)
#define RK_CP_CYCLES()    rk_dwt_cycles()
#define RK_CP_NOTE(l, m, c) do { uint32_t c_ = (c); RK_CP_DIAG_W(l) = c_; \
        if (c_ > RK_CP_DIAG_W(m)) RK_CP_DIAG_W(m) = c_; } while (0)
#define RK_CP_NOTE_WAIT(c) do { uint32_t c_ = (c); \
        if (c_ > RK_CP_DIAG_W(RK_CP_D_WAIT_MAX)) RK_CP_DIAG_W(RK_CP_D_WAIT_MAX) = c_; } while (0)
#include "rk_cp_pipe.h"

/* any command other than the block stream: stop a parked dump, the next stream starts over */
static void rk_stream_park(void)
{
    rk_cp_stop();
    if (g_sp.on) dump_stop(g_sp.base);
    g_sp.on = 0u;
    rk_cache_off();
}

/* noinline: keeps the streaming path out of the RK_COLD command task in every build */
/* QuadFusion: all four receivers as IQ8X4 records in the quiet ring, fused on the CP, the phase
 * here, FM_S8 blocks to the goggles. The request: ant_sel 3, format FM_S8, RK_FM_IQ8X4_FLAG,
 * G3 layout; anything else is refused (ST_UNKNOWN). */
__attribute__((noinline)) static void run_iq_stream_blk(void *dev, uint32_t ant_sel, uint32_t fmt, uint32_t total_out_bytes,
                              uint32_t decim, int continuous)
{
    const uint32_t requested_modes = decim & (RK_FM_ASYNC_USB_FLAG | RK_FM_DMA_HALVES_FLAG | RK_FM_BENCH_FLAG |
                                              RK_FM_IQ8X4_FLAG | RK_FM_SHORT_BLOCK_FLAG);
    /* one gain for all four receivers, as upstream does for IQ8X4 (hook.c fg_frame) */
    const uint32_t fast = (decim & RK_FM_FAST_GAIN_FLAG) != 0;
    if (ant_sel != 3u || fmt != RK_FMT_FM_S8 || !(decim & RK_FM_IQ8X4_FLAG) || g_cfg.layout != LAYOUT_G3) {
        struct odji_rsp no = { ODJI_MAGIC, CMD_IQ_STREAM_BLK, ST_UNKNOWN, 0u };
        if (!continuous) (void)usb_send_all(dev, (const uint8_t *)&no, sizeof(no));
        return;
    }
    uint32_t base = get_live_dump_base();
    const uint32_t ring_base = RK_QUIET_RING_BASE;
    const uint32_t ring_len = RK_QUIET_RING_LEN;
    uint32_t sb = 8u;     /* the IQ8X4 record stride, set by the probe */
    uint32_t ring_n = ring_len / sb;
    if (total_out_bytes == 0u) total_out_bytes = 0x04000000u;
    const uint32_t block_bytes = rk_fm_block_bytes(requested_modes);
    uint32_t nblk = total_out_bytes / block_bytes;
    if (nblk == 0u) nblk = 1u;
    const uint32_t data_bytes = block_bytes - (uint32_t)sizeof(struct rk_blk_hdr);
    const uint32_t nsamp = data_bytes & ~3u;   /* FM_S8: one byte a sample */
    const uint32_t nin = nsamp;

    rk_dwt_start();
    if (!g_prof.cpt) {
        uint32_t t0 = XTASK_GET_TICK(), c0 = rk_dwt_cycles();
        VTASK_DELAY(4);
        uint32_t ticks = XTASK_GET_TICK() - t0;
        if (ticks) g_prof.cpt = (rk_dwt_cycles() - c0) / ticks;
    }

    uint64_t rd_abs = 0u;
    struct rk_dma_cursor cursor = { .cycles = rk_dwt_cycles() };
    uint32_t rd_pos = 0u;
    uint32_t skipped = 0u;
    const int resume = !continuous && g_sp.on && g_sp.base == base &&
                       g_sp.requested_modes == requested_modes &&
                       (uint32_t)(XTASK_GET_TICK() - g_sp.tick) < 100u;
    if (resume) {
        sb = g_sp.sb;
        ring_n = ring_len / sb;
        rd_abs = g_sp.rd_abs; rd_pos = g_sp.rd_pos;
        cursor = g_sp.cursor;
    } else {
        rk_stream_park();
        g_prof_v2 = (struct rk_prof_stats_v2){0};
        g_prof.blocks = 0u; g_prof.samples = 0u; g_prof.overruns = 0u; g_prof.stalls = 0u;
        g_prof.max_backlog_bytes = 0u; g_prof.total_cycles_lo = 0u; g_prof.total_cycles_hi = 0u;
        g_prof.inv_cycles = 0u; g_prof.demod_cycles = 0u; g_prof.clean_cycles = 0u;
        g_prof.usb_cycles = 0u; g_prof.block_cycles_max = 0u;
        rk_cache_on();
        g_prof.cache_active = g_rk_cache_on;
        rk_cal_align();
        /* a window held from before the alignment keeps the old path modes for the whole
         * stream (two antennas silent, upstream 4038b72): hold again in a fresh one */
        if (g_search_held) { search_release(); (void)search_hold(1u); }
        dump_arm_dst(base, ring_base, 0x00103100u, ring_len, 0x0fu, 0xffffu, 1u);
        cursor.cycles = rk_dwt_cycles();
        /* IQ8X4 is never streamed on trust: a rate or byte layout that is not IQ8X4 ends the
         * request with RK_FM_STATUS_LAYOUT (rk_analogd retries) */
        uint32_t offset;
        quad8_layout_why = 0xe0u;   /* stays if the byte check never ran: the rate never settled */
        g_probe_observed = 0u;
        g_probe_kbpms = 0u;
        g_probe_outside = 0u;
        unsigned stride = probe_quad_stride(base, ring_base, ring_len, g_prof.cpt, &offset);
        if (!stride) {
            /* bits 8-15 why (quad8_layout_why), 16-19 the stride the rate probe saw last, 20-23
             * log2 of the strongest lane's level: rk_analogd shows them */
            uint32_t why = quad8_layout_why & 0xffu, lvl = 0u;
            for (uint32_t h = quad8_layout_high; h > 1u && lvl < 15u; h >>= 1) lvl++;
            /* the rate never settled: say what the ring did instead (0xe1: the pointer was
             * outside the ring), with the fill rate in 16 KiB/ms steps where the level goes
             * (IQ8X4 at 15.36 MS/s is 120 KiB/ms: 7; 16 B records: 15) */
            if (why == 0xe0u) {
                why |= g_probe_outside;
                lvl = g_probe_kbpms >> 4 > 15u ? 15u : g_probe_kbpms >> 4;
            }
            struct odji_rsp fail = { ODJI_MAGIC, CMD_IQ_STREAM_BLK,
                                     RK_FM_STATUS_LAYOUT | why << 8 | (g_probe_observed & 0xfu) << 16 |
                                     lvl << 20, 0u };
            g_probe_dbg[3] = (XTASK_GET_TICK() - g_probe_dbg[3]) | g_probe_wait_ms << 16;   /* probe ms | wait ms << 16 */
            dump_stop(base);
            rk_cache_off();
            fail.len = sizeof(g_probe_dbg);
            if (!continuous) {
                (void)usb_send_all(dev, (const uint8_t *)&fail, sizeof(fail));
                (void)usb_send_all(dev, (const uint8_t *)g_probe_dbg, sizeof(g_probe_dbg));
            }
            return;
        }
        sb = stride * 4u;
        ring_n = ring_len / sb;
        cursor.previous = offset / sb;
        cursor.cycles = rk_dwt_cycles();
        rd_pos = cursor.previous & ~7u;
        rd_abs = rd_pos;
    }
    uint32_t b = 0, padding = 0;
    g_sp.on = 0u;
    struct odji_rsp hdr0 = { ODJI_MAGIC, CMD_IQ_STREAM_BLK, ST_OK, nblk * block_bytes };
    if (!continuous && usb_send_all(dev, (const uint8_t *)&hdr0, sizeof(hdr0)) < 0) goto stop;

    if (!resume) {
        rk_cp_begin();
        for (uint32_t w = 0; w < 100u; w++) {
            uint32_t cur = REG32(base + 0x5cu);
            if (cur >= ring_base && cur < ring_base + ring_len) break;
            VTASK_DELAY(1);
        }
    }

    if (fast) {
        if (!resume) g_fg.on = g_fg.failed = 0u;
        fg_look(ring_n);
    } else {
        g_fg.on = 0u;
    }
    uint8_t *out = g_rk_cache_on ? (uint8_t *)(uintptr_t)RK_OUT_CACHED_BASE : rk_stream_scratch();
    const uint32_t span_max = 1024u;   /* one CP job */
    g_prof_v2.guard_samples = ring_n / 4u;
    g_prof_v2.flags = 0u;
    uint32_t dma_tick = XTASK_GET_TICK(), wait_start = rk_dwt_cycles();
#if RK_STREAM_YIELD_MS
    uint32_t yield_tick = XTASK_GET_TICK();
#endif
    for (;;) {
#if RK_STREAM_YIELD_MS
        if (XTASK_GET_TICK() - yield_tick >= RK_STREAM_YIELD_MS) {
            VTASK_DELAY(1);
            yield_tick = XTASK_GET_TICK();
        }
#endif
        if (b == nblk) break;
        uint32_t blk_c0 = rk_dwt_cycles();
        uint32_t blk_in_done = 0u, blk_out_done = 0u;
        uint64_t pw = 0u;
        struct rk_blk_hdr *h = (struct rk_blk_hdr *)out;
        uint8_t *dst = out + sizeof(struct rk_blk_hdr);
        uint32_t agc_code = rk_agc_code();
        uint32_t st[4] = {0};

        while (blk_in_done < nin) {
            if (g_gate_on) gate_reassert();
            uint32_t wr = REG32(base + 0x5cu);
            if (blk_in_done == 0u) rk_stamp(st);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                g_prof.stalls++;
                rk_dma_wait(&wait_start);
                if ((uint32_t)(XTASK_GET_TICK() - dma_tick) > 500u) { RK_CP_COUNT(RK_CP_D_DMA_TIMEOUT); goto dma_failed; }
                continue;
            }
            uint32_t wr_s = (wr - ring_base) / sb;
            if (wr_s != cursor.previous) dma_tick = XTASK_GET_TICK();
            uint64_t wnow = rk_dma_observe(&cursor, wr_s, ring_n);
            uint64_t backlog = wnow - rd_abs;
            if (backlog * sb > g_prof.max_backlog_bytes)
                g_prof.max_backlog_bytes = (uint32_t)(backlog * sb);
            if (backlog > ring_n * 3u / 4u) {
                /* behind: the ring is being overwritten under us. A header describes one
                 * contiguous run, so the block ends here (dma_failed below) */
                uint64_t to = (wnow - ring_n / 4u) & ~(uint64_t)7u;
                if (to >= rd_abs) {
                    skipped = 1u;
                    rd_pos = (wr_s + ring_n - (uint32_t)(wnow - to)) % ring_n;
                    rd_abs = to;
                    backlog = wnow - rd_abs;
                    blk_in_done = blk_out_done = 0u;
                    pw = 0u;
                    g_prof.overruns++;
                }
            }
            uint32_t until_end = ring_n - rd_pos;
            uint32_t ready = (uint32_t)backlog;
            uint32_t want = nin - blk_in_done;
            if (want > span_max) want = span_max;
            if (want > until_end) want = until_end;
            if (ready < want) {
                rk_dma_wait(&wait_start);
                if ((uint32_t)(XTASK_GET_TICK() - dma_tick) > 500u) { RK_CP_COUNT(RK_CP_D_DMA_TIMEOUT); goto dma_failed; }
                continue;
            }
            wait_start = rk_dwt_cycles();

            if (blk_in_done == 0u) {
                h->magic = RK_BLK_MAGIC; h->seq = continuous ? b & RK_BENCH_SEQ_MASK : b;
                h->abs_lo = (uint32_t)rd_abs; h->abs_hi = (uint32_t)(rd_abs >> 32);
                h->tick = st[0]; h->cvr = st[1];
                h->nsamp = nsamp;
                h->info = fmt | (1u << 8) | ((skipped ? 1u : 0u) << 24) | (agc_code << 25);
                if (skipped) {
                    RK_CP_COUNT(RK_CP_D_OVERRUN);
                    goto dma_failed;
                }
            }

            /* the AP's own reads of the ring (the gain look); the CP drops its own lines */
            uint32_t tc0 = rk_dwt_cycles();
            rk_dcache_inv(ring_base + rd_pos * sb, want * sb);
            uint32_t tc1 = rk_dwt_cycles();
            g_prof.inv_cycles += tc1 - tc0;
            g_prof_v2.inv_cycles += tc1 - tc0;

            uint32_t pos = rd_pos;
            if (!rk_cp_push(ring_base, ring_n, &pos, want, sb / 4u, dst + blk_out_done, &pw)) goto dma_failed;
            blk_out_done += want;
            uint32_t demod_cycles = rk_dwt_cycles() - tc1;
            g_prof.demod_cycles += demod_cycles;
            g_prof_v2.demod_cycles += demod_cycles;
            rd_abs += want;
            rd_pos = pos;
            blk_in_done += want;
        }
        /* the block's last chunk: its FM and level before the block goes out */
        if (!rk_cp_drain(&pw)) goto dma_failed;
        {
            uint32_t lp = rk_log2q3(pw), ln = rk_log2q3(nin / 4u);
            uint32_t lv = lp > ln ? lp - ln : 0u;
            h->info |= (lv > 255u ? 255u : lv) << 16;
            if (fast) h->cvr = (h->cvr & 0x00ffffffu) |
                               fg_block(base, ring_base, ring_len, rd_pos * sb, sb, lv, nin) << 24;
        }

        uint32_t tcl0 = rk_dwt_cycles();
        rk_dcache_clean((uint32_t)(uintptr_t)out, block_bytes);
        uint32_t tu0 = rk_dwt_cycles();
        g_prof.clean_cycles += tu0 - tcl0;
        g_prof_v2.clean_cycles += tu0 - tcl0;

        if (usb_send_all_profiled(dev, out, block_bytes,
                                  &g_prof_v2.usb_cycles, &g_prof_v2.wait_cycles) < 0) goto stop;
        g_prof.usb_cycles += rk_dwt_cycles() - tu0;
        g_prof.blocks++;
        g_prof.samples += nsamp;
        uint32_t blk_cyc = rk_dwt_cycles() - blk_c0;
        if (blk_cyc > g_prof.block_cycles_max) g_prof.block_cycles_max = blk_cyc;
        uint64_t tot = ((uint64_t)g_prof.total_cycles_hi << 32) | g_prof.total_cycles_lo;
        tot += blk_cyc;
        g_prof.total_cycles_lo = (uint32_t)tot;
        g_prof.total_cycles_hi = (uint32_t)(tot >> 32);
        b++;
    }
    if (b == nblk) {
        g_sp.on = 1u; g_sp.base = base;
        g_sp.requested_modes = requested_modes;
        g_sp.rd_abs = rd_abs; g_sp.rd_pos = rd_pos; g_sp.cursor = cursor;
        g_sp.sb = sb;
        g_sp.tick = XTASK_GET_TICK();
        return;
    }
    goto stop;

dma_failed:
    padding = nblk - b;
stop:
    rk_cp_stop();
    dump_stop(base);
    if (padding) {
        /* Finish a committed response on DMA failure. These wire blocks carry no samples.
         * The next window starts a new capture, so the daemon reacquires sync. */
        uint8_t *blank = g_rk_cache_on ? (uint8_t *)(uintptr_t)RK_OUT_CACHED_BASE : rk_stream_scratch();
        memset(blank, 0, block_bytes);
        struct rk_blk_hdr *bh = (struct rk_blk_hdr *)blank;
        bh->magic = RK_BLK_MAGIC;
        bh->info = fmt | (1u << 8) | (1u << 24);
        rk_dcache_clean((uint32_t)(uintptr_t)blank, block_bytes);
        while (padding--) if (usb_send_all(dev, blank, block_bytes) < 0) break;
    }
    rk_cache_off();
}


RK_COLD static void do_scan_ch(void *opened, const struct odji_req *req)
{
    uint32_t nf = req->a0 & 0xffffu;
    if (!is_valid_5g_nf(nf)) { uint32_t e = ST_BAD_NF; send_rsp(opened, CMD_SCAN_CH, e, &e, 4u); return; }
    uint32_t lock_ms = 0u;
    uint32_t cur = tune_5g_sync(nf, &lock_ms);
    uint32_t cap_len = req->a1 ? req->a1 : 0x0003c000u;
    if (cap_len > 0x000f0000u) cap_len = 0x000f0000u;
    uint32_t dst = rk_iq_dst();
    uint32_t st = 0u;
    cap_len = run_iq_capture(0x00103100u, cap_len, 0x0cu, 2u, 80u, &st, NULL);
    uint32_t valid = (st & 1u) ? cap_len : ((st > dst) ? (st - dst) & ~7u : 0u);
    if (valid > cap_len) valid = cap_len;
    uint32_t nsamp = valid / 8u;
    if (nsamp > 16384u) nsamp = 16384u;
    int32_t s_i2 = 0, s_q2 = 0, s_i3 = 0, s_q3 = 0;
    const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)dst;
    for (uint32_t k = 0; k < nsamp; k++) {
        uint32_t w2 = p[2u * k], w3 = p[2u * k + 1u];
        s_i2 += (int16_t)(w2 & 0xffffu); s_q2 += (int16_t)(w2 >> 16);
        s_i3 += (int16_t)(w3 & 0xffffu); s_q3 += (int16_t)(w3 >> 16);
    }
    int32_t mi2 = nsamp ? s_i2 / (int32_t)nsamp : 0, mq2 = nsamp ? s_q2 / (int32_t)nsamp : 0;
    int32_t mi3 = nsamp ? s_i3 / (int32_t)nsamp : 0, mq3 = nsamp ? s_q3 / (int32_t)nsamp : 0;
    uint32_t acc2 = 0, acc3 = 0, pk2 = 0, pk3 = 0;
    for (uint32_t k = 0; k < nsamp; k++) {
        uint32_t w2 = p[2u * k], w3 = p[2u * k + 1u];
        int32_t di2 = (int16_t)(w2 & 0xffffu) - mi2, dq2 = (int16_t)(w2 >> 16) - mq2;
        int32_t di3 = (int16_t)(w3 & 0xffffu) - mi3, dq3 = (int16_t)(w3 >> 16) - mq3;
        uint32_t e2 = (uint32_t)(di2 * di2 + dq2 * dq2);
        uint32_t e3 = (uint32_t)(di3 * di3 + dq3 * dq3);
        acc2 += (e2 + 8u) >> 4;
        acc3 += (e3 + 8u) >> 4;
        if (e2 > pk2) pk2 = e2;
        if (e3 > pk3) pk3 = e3;
    }
    uint32_t m2 = nsamp ? ((acc2 / nsamp) * 10000u + ((acc2 % nsamp) * 10000u) / nsamp) : 0u;
    uint32_t m3 = nsamp ? ((acc3 / nsamp) * 10000u + ((acc3 % nsamp) * 10000u) / nsamp) : 0u;
    uint32_t res[8] = { cur, lock_ms, nsamp, st, 4u * isqrt32(m2), isqrt32(pk2),
                        4u * isqrt32(m3), isqrt32(pk3) };
    send_rsp(opened, CMD_SCAN_CH, (cur == nf) ? ST_OK : ST_NO_LOCK, res, sizeof(res));
}

static const char k_profile_id[32] = RK_PROFILE_ID;

RK_COLD static void rk_sdr_task(void *arg)
{
    (void)arg;
    /* Self-test ladder: one console line per profile symbol, in the order they are first used,
     * so a first boot on a newly ported firmware shows which address is wrong (bringup.py
     * parses the "[ALT-AP] Ln" lines; L1/L2 come from rk_omc_hook). */
    uint32_t t0 = XTASK_GET_TICK();
    AP_LOG(4, "[ALT-AP] L3 task running, xTaskGetTickCount=%u profile=%s\r\n", t0, k_profile_id);
    VTASK_DELAY(100);
    uint32_t t1 = XTASK_GET_TICK();
    AP_LOG(4, "[ALT-AP] L4 vTaskDelay(100) dt=%u\r\n", t1 - t0);
    VTASK_DELAY(1400);

    void *dev = NULL;
    for (int i = 0; i < 50 && !dev; i++) {
        dev = DEV_FIND_NAME("usb0bulk10");
        if (!dev) VTASK_DELAY(200);
    }
    if (!dev) { AP_LOG(4, "[ALT-AP] L5 FAIL dev_find_name(usb0bulk10) = NULL\r\n"); for (;;) VTASK_DELAY(1000); }
    uint32_t dev_id = *(uint32_t *)((uint8_t *)dev + 12);
    AP_LOG(4, "[ALT-AP] L5 dev_find_name ok dev=%p id=0x%08x\r\n", dev, dev_id);

    void *opened = DEV_OPEN_ID(dev_id, 3u);
    if (!opened) { AP_LOG(4, "[ALT-AP] L6 FAIL dev_open_id(0x%08x) = NULL\r\n", dev_id); for (;;) VTASK_DELAY(1000); }
    AP_LOG(4, "[ALT-AP] L6 dev_open_id ok, serving usb0bulk10\r\n");

    for (;;) {
        int n = DEV_READ(opened, 0, g_rx_buf, sizeof(g_rx_buf));
        if (n < 0) { VTASK_DELAY(20); continue; }
        if (n < (int)sizeof(struct odji_req)) continue;
        const struct odji_req *req = (const struct odji_req *)g_rx_buf;
        if (req->magic != ODJI_MAGIC) continue;

        /* RF commands need the runtime L1C layout first */
        int rf_cmd = (req->cmd == CMD_IQ_CAPTURE || req->cmd == CMD_IQ_CAPTURE_TS ||
                      req->cmd == CMD_IQ_ARM_ONLY ||
                      req->cmd == CMD_TUNE_5G || req->cmd == CMD_SET_BW || req->cmd == CMD_SCAN_CH ||
                      req->cmd == CMD_IQ_STREAM_I8 || req->cmd == CMD_IQ_STREAM_RAW ||
                      req->cmd == CMD_IQ_STREAM_BLK ||
                      req->cmd == CMD_RESTORE_DIGITAL);
        if (rf_cmd && !cfg_ok()) {
            uint32_t e = ST_NOT_CONFIGURED;
            send_rsp(opened, req->cmd, e, &e, 4u);
            continue;
        }

        /* CMD_PROF_STATS between two stream windows keeps the session (and its counters) */
        if (req->cmd != CMD_IQ_STREAM_BLK && req->cmd != CMD_PROF_STATS) rk_stream_park();

        switch (req->cmd) {
        case CMD_PING: {
            uint32_t base = get_live_dump_base();
            uint32_t info[8] = { XTASK_GET_TICK(), REG32(base + 0x00u), REG32(base + 0x24u),
                                 REG32(base + 0x2cu), REG32(0x52040000u), REG32(0x5200c000u),
                                 base, REG32(0x731b6850u) };
            send_rsp(opened, CMD_PING, ST_OK, info, sizeof(info));
            break;
        }
        case CMD_INFO: {
            uint32_t info[12];
            info[0] = RK_HOOK_VERSION;
            info[1] = cfg_ok() ? 1u : 0u;
            info[2] = g_cfg.layout;
            /* bits 8..: what this hook streams (rk_demod_mode.h): QuadFusion on the CP, G3 only */
            if (g_cfg.layout == LAYOUT_G3)
                info[2] |= (RK_FM_CAP_QUAD | RK_FM_CAP_CACHE | RK_FM_CAP_CP_FUSION |
                            RK_FM_CAP_FAST_GAIN | RK_FM_CAP_SHORT_BLOCK) << 8;
            info[3] = XTASK_GET_TICK();
            memcpy(&info[4], k_profile_id, 32);
            send_rsp(opened, CMD_INFO, ST_OK, info, sizeof(info));
            break;
        }
        case CMD_SET_CFG: {
            const struct rk_cfg *c = (const struct rk_cfg *)(g_rx_buf + sizeof(struct odji_req));
            if ((uint32_t)n < sizeof(struct odji_req) + sizeof(struct rk_cfg) || !validate_cfg(c)) {
                uint32_t e = ST_BAD_CFG;
                send_rsp(opened, CMD_SET_CFG, e, &e, 4u);
                break;
            }
            memcpy(&g_cfg, c, sizeof(g_cfg));
            uint32_t ok = 1u;
            send_rsp(opened, CMD_SET_CFG, ST_OK, &ok, 4u);
            break;
        }
        case CMD_R32: {
            uint32_t addr = req->a0 & ~3u, count = req->a1;
            if (count == 0u) count = 1u;
            if (count > 512u) count = 512u;
            if (in_l1c_itcm(addr, count * 4u)) { uint32_t e = ST_FORBIDDEN; send_rsp(opened, CMD_R32, e, &e, 4u); break; }
            for (uint32_t i = 0; i < count; i++) g_mmio_buf[i] = REG32(addr + i * 4u);
            send_rsp(opened, CMD_R32, ST_OK, g_mmio_buf, count * 4u);
            break;
        }
        case CMD_W32: {
            uint32_t addr = req->a0 & ~3u;
            if (is_write_forbidden(addr)) { uint32_t e = ST_FORBIDDEN; send_rsp(opened, CMD_W32, e, &e, 4u); break; }
            REG32(addr) = req->a1;
            uint32_t rb = REG32(addr);
            send_rsp(opened, CMD_W32, ST_OK, &rb, 4u);
            break;
        }
        case CMD_GATEB: {
            uint32_t e;
            if (!cfg_ok()) { e = ST_NOT_CONFIGURED; send_rsp(opened, CMD_GATEB, e, &e, 4u); break; }
            if (req->a0 == 0u) { g_gate_on = 0; e = ST_OK; send_rsp(opened, CMD_GATEB, e, &e, 4u); break; }
            /* arm: snapshot the channel slots the re-acquisition overwrites, with the analog
             * values currently in them (a tune has just set them): all five G3 slots. */
            uint32_t idx[5], n = 5u;
            for (uint32_t i = 0; i < 5u; i++) idx[i] = i;
            for (uint32_t i = 0; i < n; i++)
                if (is_write_forbidden(g_cfg.slot[idx[i]] & ~3u)) {
                    e = ST_FORBIDDEN; send_rsp(opened, CMD_GATEB, e, &e, 4u); goto gateb_done;
                }
            for (uint32_t i = 0; i < n; i++) {
                g_gate_addr[i] = g_cfg.slot[idx[i]];
                g_gate_val[i] = REG32(g_cfg.slot[idx[i]]);
            }
            g_gate_n = n; g_gate_on = 1;
            e = ST_OK; send_rsp(opened, CMD_GATEB, e, &e, 4u);
        gateb_done:
            break;
        }
        case CMD_READ_MEM: {
            uint32_t addr = req->a0, len = req->a1;
            if (len > IQ_DUMP_MAX) len = IQ_DUMP_MAX;
            if (in_l1c_itcm(addr, len)) { uint32_t e = ST_FORBIDDEN; send_rsp(opened, CMD_READ_MEM, e, &e, 4u); break; }
            send_rsp(opened, CMD_READ_MEM, ST_OK, (const void *)(uintptr_t)addr, len);
            break;
        }
        case CMD_IQ_CAPTURE: {
            uint32_t st = 0u;
            uint32_t len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 500u, &st, NULL);
            send_rsp(opened, CMD_IQ_CAPTURE, st, (const void *)(uintptr_t)rk_iq_dst(), len);
            break;
        }
        case CMD_IQ_CAPTURE_TS: {
            /* payload: 16-byte stamp (rk_stamp, taken with the final write pointer), then the ring */
            uint32_t st = 0u, stamp[4] = { 0u, 0u, 0u, 0u };
            uint32_t len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 500u, &st, stamp);
            struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_CAPTURE_TS, st, len + 16u };
            if (usb_send_all(opened, (const uint8_t *)&hdr, sizeof(hdr)) < 0) break;
            if (usb_send_all(opened, (const uint8_t *)stamp, 16u) < 0) break;
            usb_send_all(opened, (const uint8_t *)(uintptr_t)rk_iq_dst(), len);
            break;
        }
        case CMD_BENCH_TX: {
            uint32_t total = req->a0 ? req->a0 : 0x00400000u;
            struct odji_rsp hdr = { ODJI_MAGIC, CMD_BENCH_TX, XTASK_GET_TICK(), total };
            usb_send_all(opened, (const uint8_t *)&hdr, sizeof(hdr));
            uint32_t rem = total;
            uint32_t src = rk_iq_dst();
            while (rem > 0u) {
                uint32_t blk = rem > 0x00100000u ? 0x00100000u : rem;
                if (usb_send_all(opened, (const uint8_t *)(uintptr_t)src, blk) < 0) break;
                rem -= blk;
            }
            break;
        }
        case CMD_IQ_ARM_ONLY: {
            uint32_t st = 0u;
            uint32_t base = get_live_dump_base();
            uint32_t dst = rk_iq_dst();
            uint32_t len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 250u, &st, NULL);
            uint32_t res[8] = { st, len, REG32(base + 0x5cu), REG32(base + 0x24u),
                                REG32(dst), REG32(dst + 4u),
                                REG32(dst + 8u), REG32(dst + 12u) };
            send_rsp(opened, CMD_IQ_ARM_ONLY, st, res, sizeof(res));
            break;
        }
        case CMD_W32_BATCH: {
            uint32_t pairs = req->a0;
            if (pairs > 64u) pairs = 64u;
            const uint32_t *kv = (const uint32_t *)(g_rx_buf + sizeof(struct odji_req));
            uint32_t ok = 0u;
            for (uint32_t i = 0; i < pairs; i++) {
                uint32_t a = kv[i * 2u] & ~3u;
                if (is_write_forbidden(a)) continue;
                REG32(a) = kv[i * 2u + 1u];
                ok++;
            }
            send_rsp(opened, CMD_W32_BATCH, ok, NULL, 0u);
            break;
        }
        case CMD_TUNE_5G: {
            uint32_t nf = req->a0 & 0xffffu;
            if (!is_valid_5g_nf(nf)) { uint32_t e = ST_BAD_NF; send_rsp(opened, CMD_TUNE_5G, e, &e, 4u); break; }
            uint32_t ms = 0u;
            uint32_t cur = tune_5g_sync(nf, &ms);
            uint32_t res[2] = { cur, ms };
            send_rsp(opened, CMD_TUNE_5G, (cur == nf) ? ST_OK : ST_NO_LOCK, res, sizeof(res));
            break;
        }
        case CMD_SET_BW: {
            uint32_t bw = req->a0 & 0xffffu;
            /* Receiver and scanner both run at 10 MHz. */
            if (bw != 4u) { uint32_t e = ST_BAD_BW; send_rsp(opened, CMD_SET_BW, e, &e, 4u); break; }
            /* a held window keeps the old bandwidth and receivers: let go, the next hold
             * (rk_analogd holds after the tune) waits for two fresh windows */
            if (g_cfg.layout == LAYOUT_G3 && REG32(g_cfg.slot[2]) != bw) search_release();
            uint32_t rb = set_bw_code(bw);
            send_rsp(opened, CMD_SET_BW, ST_OK, &rb, 4u);
            break;
        }
        case CMD_SCAN_CH:
            do_scan_ch(opened, req);
            break;
        case CMD_IQ_STREAM_BLK:
            run_iq_stream_blk(opened, req->a0, req->a1, req->a2, req->a3, 0);
            break;
        case RK_FM_CMD_PARK_STREAM:
            send_rsp(opened, req->cmd, ST_OK, NULL, 0u);
            break;
        case CMD_SET_AGC: {
            /* read only, and only L1C DTCM (the AP faults on L1C ITCM) */
            uint32_t a = req->a0, e = ST_OK;
            if (a && ((a & 3u) || a < 0x71200000u || a >= 0x71300000u || in_l1c_itcm(a, 4u) ||
                      req->a1 > 31u)) {
                e = ST_FORBIDDEN;
            } else {
                g_agc.addr = a; g_agc.shift = req->a1; g_agc.mask = req->a2 ? req->a2 : 0xffu;
            }
            send_rsp(opened, CMD_SET_AGC, e, &e, 4u);
            break;
        }
        case CMD_RESTORE_DIGITAL: {
            restore_digital_stock();
            uint32_t rb = REG32(g_cfg.slot[0]);
            send_rsp(opened, CMD_RESTORE_DIGITAL, ST_OK, &rb, 4u);
            break;
        }
        case CMD_PROF_STATS: {
            if (req->a0 == 2u) {
                g_prof_v2.version = 2u;
                g_prof_v2.flags = (g_prof_v2.flags & 31u) |
                                  ((uint32_t)g_search_held << 8) | ((uint32_t)g_dc_slow << 9);
                g_prof_v2.max_backlog_bytes = g_prof.max_backlog_bytes;
                g_prof_v2.cpt = g_prof.cpt;
                send_rsp(opened, CMD_PROF_STATS, ST_OK, &g_prof_v2, sizeof(g_prof_v2));
            } else {
                send_rsp(opened, CMD_PROF_STATS, ST_OK, &g_prof, sizeof(g_prof));
            }
            break;
        }
        case CMD_SEARCH_HOLD: {
            uint32_t st = ST_OK;
            if (!cfg_ok()) st = ST_NOT_CONFIGURED;
            else if (req->a0) st = search_hold(1u);
            else search_release();
            send_rsp(opened, CMD_SEARCH_HOLD, st, &g_search_held, 1u);
            break;
        }
        case CMD_DC_CAL: {
            uint32_t st = cfg_ok() ? set_dc_cal(req->a0 != 0u) : ST_NOT_CONFIGURED;
            send_rsp(opened, CMD_DC_CAL, st, &g_dc_slow, 1u);
            break;
        }
        case CMD_RX_DIAG: {
            if (!cfg_ok()) { uint32_t e = ST_NOT_CONFIGURED; send_rsp(opened, CMD_RX_DIAG, e, &e, 4u); break; }
            uint32_t nms = req->a0 ? req->a0 : 1200u;
            const uint32_t max_records = RK_OUT_BYTES / (8u * sizeof(uint32_t));
            if (nms > max_records) nms = max_records;
            uint32_t base = get_live_dump_base();
            rk_dwt_start();
            uint8_t *scratch = rk_stream_scratch();
            uint32_t *rec = (uint32_t *)(void *)scratch;
            for (uint32_t k = 0; k < nms; k++) {
                uint32_t *r = rec + k * 8u;
                r[0] = XTASK_GET_TICK();
                r[1] = rk_dwt_cycles();
                r[2] = REG32(base + 0x5cu);
                r[3] = (read_cur_nf() & 0xffffu) | (rk_agc_code() << 16) | ((uint32_t)g_search_held << 24);
                r[4] = REG32(RXDFE_POWER(0)) & 0xffffffu;
                r[5] = REG32(RXDFE_POWER(1)) & 0xffffffu;
                r[6] = REG32(RXDFE_POWER(2)) & 0xffffffu;
                r[7] = REG32(RXDFE_POWER(3)) & 0xffffffu;
                VTASK_DELAY(1);
            }
            send_rsp(opened, CMD_RX_DIAG, ST_OK, scratch, nms * 32u);
            break;
        }
        case CMD_USB_TX_POOL: {
            uint32_t out[4] = {0};
            uint32_t st = rk_usb_pool_set(opened, req->a0, out);
            send_rsp(opened, CMD_USB_TX_POOL, st, out, sizeof(out));
            break;
        }
        default:
            send_rsp(opened, req->cmd, ST_UNKNOWN, NULL, 0u);
            break;
        }
    }
}

__attribute__((section(".text.entry")))
int rk_omc_hook(void)
{
    map_shareram_mpu_r12();

    extern uint32_t __bss_start, __bss_end;
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) *p = 0u;

    int ret = STOCK_OMC_INIT();
    AP_LOG(4, "[ALT-AP] L1 hook entered via the init slot, omc_init ret=%d, ap_log ok\r\n", ret);

    struct kal_task_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.name       = "alt_sdr";
    attr.stack_size = 0x1000u;
    attr.priority   = RK_TASK_PRIO;
    attr.entry      = rk_sdr_task;

    int rc = KAL_TASK_CREATE(&g_task_handle, &attr);
    AP_LOG(4, "[ALT-AP] L2 kal_task_create rc=%d\r\n", rc);
    return ret;
}
