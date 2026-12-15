/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "rk_cp_fusion.h"

#define CP_REG(a) (*(volatile uint32_t *)(uintptr_t)(a))

/* The ring as the job reads it: its cached lines dropped first (regions 13/14 below make it
 * cacheable on this core; the DMA writes it behind the cache). */
static inline void cp_dcache_inv(uintptr_t a, uint32_t n)
{
    uintptr_t end = a + n;
    __asm__ volatile("dsb sy" ::: "memory");
    for (a &= ~(uintptr_t)31u; a < end; a += 32u)
        CP_REG(0xe000ef5cu) = (uint32_t)a;    /* DCIMVAC */
    __asm__ volatile("dsb sy\n isb sy" ::: "memory");
}
#define RK_CP_SERVE_INV(a, n) cp_dcache_inv((a), (n))
#define RK_CP_SERVE_ONLY
#include "rk_cp_pipe.h"
static struct quad_state fusion;

static void rk_cp_main(uint32_t stock_rbar12, uint32_t stock_rasr12)
    __attribute__((used, noreturn, noinline));

/* Entered by a branch from the stock idle loop (`wfi; b`), which uses no stack.
 *
 * First, before anything touches our RAM (0x611f0000..0x611fffff: output, bss, stack, mailbox),
 * MPU region 12 maps it normal non-cacheable on this core, shared with the AP; no dirty line
 * from a stock cacheable map can be written back over it later. The DMA ring keeps the CP's
 * stock attributes.
 *
 * Then our own stack (rk_cp_fusion.ld, past the bss). The idle task's stack is only big enough
 * for its saved context: a frame pushed there landed in what lies below, and with a VTX on the
 * L1 core stopped opening receive windows (verified on actual hardware, 2026-12-12).
 * The loop never returns, so the old SP is not needed.
 *
 * The quiet DMA ring (0x732f0000..0x733a3fff) sits in stock region 6 (0x73000000, 4 MiB, shareable
 * write-through), which this M7 treats as non-cacheable: every ring word was a single bus read
 * (~200k cycles a 1024-sample job, measured on actual hardware, 2026-12-12). Regions 13
 * and 14 (free on fw 1600: RASR 0, dumped) map exactly the ring non-shareable write-through, so
 * it is read in cache lines and PLD works; rk_cp_serve drops the job's lines before reading.
 * 13: 0x732f0000, 64 KiB. 14: 0x73300000, 1 MiB with subregions 6-7 (0x733c0000 up, stock's)
 * off, so above the ring region 6 still decides. The higher region wins where they overlap.
 *
 * Region 15 (free) maps our private page, bss + stack (0x611fe000, 4 KiB; the AP never touches
 * it), write-back cacheable: the IQ8X4 kernel reads its lane correction from the stack every
 * sample (quad_fm.S sample8 `ldr r11, [sp]`), which non-cacheable was a bus round trip each
 * (167k cycles a 1024-sample job with the ring cached, measured 2026-12-12). Its lines are
 * dropped first, before the stack is used.
 *
 * Region 12 as stock had it goes to rk_cp_main for the bench dump. */
__attribute__((section(".text.entry"), used, naked, noreturn))
void rk_cp_idle(void)
{
    __asm__ volatile(
        "ldr r2, =0xe000ed98\n"      /* MPU_RNR; RBAR at +4, RASR at +8 */
        "movs r3, #12\n"
        "str r3, [r2]\n"
        "dsb sy\n"
        "ldr r0, [r2, #4]\n"         /* stock region 12 */
        "ldr r1, [r2, #8]\n"
        "ldr r3, =0x6118001c\n"      /* 0x61180000 | VALID | region 12 */
        "str r3, [r2, #4]\n"
        "ldr r3, =0x13080025\n"      /* XN, full access, TEX 1 C 0 B 0, 512 KiB, enabled */
        "str r3, [r2, #8]\n"
        "ldr r3, =0x732f001d\n"      /* 0x732f0000 | VALID | region 13 */
        "str r3, [r2, #4]\n"
        "ldr r3, =0x1302001f\n"      /* XN, full access, TEX 0 C 1 B 0 (WT), S 0, 64 KiB, enabled */
        "str r3, [r2, #8]\n"
        "ldr r3, =0x7330001e\n"      /* 0x73300000 | VALID | region 14 */
        "str r3, [r2, #4]\n"
        "ldr r3, =0x1302c027\n"      /* XN, full access, WT, S 0, SRD 0xc0, 1 MiB, enabled */
        "str r3, [r2, #8]\n"
        "ldr r3, =0x611fe01f\n"      /* 0x611fe000 | VALID | region 15 */
        "str r3, [r2, #4]\n"
        "ldr r3, =0x130b0017\n"      /* XN, full access, TEX 1 C 1 B 1 (WB, RW-allocate), S 0, 4 KiB, enabled */
        "str r3, [r2, #8]\n"
        "dsb sy\n"
        "isb sy\n"
        "ldr r3, =0x611fe000\n"      /* drop any old lines of the page (DCIMVAC) */
        "ldr r12, =0xe000ef5c\n"
        "add r2, r3, #4096\n"
        "1:\n"
        "str r3, [r12]\n"
        "adds r3, r3, #32\n"
        "cmp r3, r2\n"
        "blo 1b\n"
        "dsb sy\n"
        "isb sy\n"
        "ldr r3, =__cp_stack_top\n"
        "mov sp, r3\n"
        "b rk_cp_main\n"
        ".ltorg\n");
}

/* bench: the CP's memory map as stock left it (MPU type, control, CCR for the caches, 16
 * regions RBAR/RASR; region 12 from before the entry changed it), in the mailbox page
 * (RK_CP_MPU_DUMP, rk_analogd cp-status). Read only. */
static void cp_dump_mpu(uint32_t stock_rbar12, uint32_t stock_rasr12)
{
    volatile uint32_t *d = (volatile uint32_t *)(uintptr_t)RK_CP_MPU_DUMP;
    uint32_t rnr = CP_REG(0xe000ed98u);
    uint32_t type = CP_REG(0xe000ed90u), regions = (type >> 8) & 0xffu;
    d[0] = type;
    d[1] = CP_REG(0xe000ed94u);           /* MPU_CTRL */
    d[2] = CP_REG(0xe000ed14u);           /* CCR: bit 16 D-cache, bit 17 I-cache */
    d[3] = rnr;
    for (uint32_t r = 0; r < 16u; ++r) {
        uint32_t base = 0, attr = 0;
        if (r == 12u) {
            base = stock_rbar12;
            attr = stock_rasr12;
        } else if (r < regions) {
            CP_REG(0xe000ed98u) = r;
            __asm__ volatile("dsb sy" ::: "memory");
            base = CP_REG(0xe000ed9cu);
            attr = CP_REG(0xe000eda0u);
        }
        d[4 + 2 * r] = base;
        d[5 + 2 * r] = attr;
    }
    CP_REG(0xe000ed98u) = rnr;
    __asm__ volatile("dsb sy\n isb sy" ::: "memory");
}

static void rk_cp_main(uint32_t stock_rbar12, uint32_t stock_rasr12)
{
    extern uint32_t __cp_bss_start, __cp_bss_end;
    for (uint32_t *p = &__cp_bss_start; p < &__cp_bss_end; ++p) *p = 0;
    struct rk_cp_job *job = (void *)(uintptr_t)RK_CP_MAILBOX;
    cp_dump_mpu(stock_rbar12, stock_rasr12);
    uint32_t done = 0;
    job->done = 0;
    /* bench: the CP's cycle counter, for the cycles a job takes (RK_CP_DIAG) */
    CP_REG(0xe000edfcu) |= 1u << 24;      /* DEMCR.TRCENA */
    CP_REG(0xe0001fb0u) = 0xc5acce55u;    /* DWT lock access */
    CP_REG(0xe0001000u) |= 1u;            /* DWT_CTRL.CYCCNTENA */
    volatile uint32_t *diag = (volatile uint32_t *)(uintptr_t)RK_CP_DIAG;
    for (unsigned i = RK_CP_D_CP_CYCLES; i < 28u; ++i) diag[i] = 0;   /* 20..27: sums (bench) */
    __atomic_store_n(&job->ready, RK_CP_READY, __ATOMIC_RELEASE);
    for (;;) {
        uint32_t request = __atomic_load_n(&job->request, __ATOMIC_ACQUIRE);
        if (request == done) {
            if (!__atomic_load_n(&job->active, __ATOMIC_ACQUIRE))
                __asm__ volatile("wfi" ::: "memory");
            continue;
        }
        uint32_t c0 = CP_REG(0xe0001004u);
        rk_cp_serve(job, &fusion, 0x732f0000u, 0x733a4000u);
        uint32_t cycles = CP_REG(0xe0001004u) - c0;
        diag[RK_CP_D_CP_CYCLES] = cycles;
        if (cycles > diag[RK_CP_D_CP_CYCLES_MAX]) diag[RK_CP_D_CP_CYCLES_MAX] = cycles;
        if (job->count == QUAD_BLOCK && !job->error &&
            (!diag[RK_CP_D_CP_CYCLES_MIN] || cycles < diag[RK_CP_D_CP_CYCLES_MIN]))
            diag[RK_CP_D_CP_CYCLES_MIN] = cycles;
        diag[RK_CP_D_CP_COUNT] = diag[RK_CP_D_CP_COUNT] + 1u;
        diag[20] = diag[20] + (cycles >> 4);   /* bench: sum of job cycles / 16 */
        diag[RK_CP_D_CP_SAMPLES] = job->count;
        done = request;
        __atomic_store_n(&job->done, done, __ATOMIC_RELEASE);
    }
}
