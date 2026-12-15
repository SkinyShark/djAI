/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "cp_fuse.h"
#include "fuse.h"

/* the compiler clears arrays with memset; there is no libc here */
void *memset(void *d, int v, unsigned n);
void *memset(void *d, int v, unsigned n)
{
    unsigned char *p = d;
    while (n--) *p++ = (unsigned char)v;
    return d;
}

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

static struct quad_state fusion;

/* Run the job in the mailbox. Ring and output outside their areas are refused. */
static void cpf_serve(struct cpf_job *job)
{
    unsigned pos = job->position, count = job->count, stride = job->stride;
    uintptr_t ring = job->ring, out = job->out;
    uint32_t ring_n = job->ring_n;
    unsigned valid = (stride == 2u || stride == 4u) && count && count <= QUAD_BLOCK &&
                     count <= ring_n && pos < ring_n && !((pos | count | ring_n) & 3u) &&
                     ring >= CPF_RING_LO && ring < CPF_RING_HI &&
                     ring_n <= (CPF_RING_HI - ring) / (stride * 4u) &&
                     !(out & 3u) && out >= CPF_OUT && out + count * 4u <= CPF_OUT + CPF_OUT_LEN;
    job->error = !valid;
    if (!valid)
        return;
    {
        uint32_t first = ring_n - pos < count ? ring_n - pos : count;
        cp_dcache_inv(ring + (uintptr_t)pos * stride * 4u, first * stride * 4u);
        if (count > first)
            cp_dcache_inv(ring, (count - first) * stride * 4u);
    }
    if (job->reset) {
        fusion.previous = 0;
        for (unsigned a = 0; a < 4; ++a) fusion.weights[a] = 0;
    }
    job->power = quad8_iq_ring(&fusion, (const uint32_t *)ring, ring_n, &pos, (uint32_t *)out, count, stride);
    job->position = pos;
}

static void cpf_main(uint32_t stock_rbar12, uint32_t stock_rasr12)
    __attribute__((used, noreturn, noinline));

/* Entered by a branch from the stock idle loop (`wfi; b`), which uses no stack.
 *
 * First the MPU. Region 12 stays as stock has it (read for the dump only).
 * The DMA ring (0x732f0000..0x733a3fff) sits in stock region 6 (0x73000000, 4 MiB, shareable
 * write-through), which this M7 treats as non-cacheable: every ring word would be a single bus
 * read. Regions 13 and 14 (free: RASR 0) map it non-shareable write-through, so it is read in
 * cache lines and PLD works; cpf_serve drops the job's lines before reading.
 * 13: 0x732f0000, 64 KiB. 14: 0x73300000, 1 MiB with subregions 6-7 (0x733c0000 up) off, so
 * above our area region 6 still decides. Region 14 also covers the output and our bss + stack
 * (0x733bd000): written through, so the hook and the USB controller see the output in RAM.
 * Region 15 (free) makes the mailbox page (0x733bc000, 4 KiB) non-cacheable: the hook writes the
 * job there and this core has to see it. The higher region wins where they overlap.
 *
 * Then our own stack (cp_fuse.ld). The idle task's stack is only big enough for its saved
 * context. The loop never returns, so the old SP is not needed. */
__attribute__((section(".text.entry"), used, naked, noreturn))
void cpf_idle(void)
{
    __asm__ volatile(
        "ldr r2, =0xe000ed98\n"      /* MPU_RNR; RBAR at +4, RASR at +8 */
        "movs r3, #12\n"
        "str r3, [r2]\n"
        "dsb sy\n"
        "ldr r0, [r2, #4]\n"         /* stock region 12, for the dump */
        "ldr r1, [r2, #8]\n"
        "ldr r3, =0x732f001d\n"      /* 0x732f0000 | VALID | region 13 */
        "str r3, [r2, #4]\n"
        "ldr r3, =0x1302001f\n"      /* XN, full access, TEX 0 C 1 B 0 (WT), S 0, 64 KiB, enabled */
        "str r3, [r2, #8]\n"
        "ldr r3, =0x7330001e\n"      /* 0x73300000 | VALID | region 14 */
        "str r3, [r2, #4]\n"
        "ldr r3, =0x1302c027\n"      /* XN, full access, WT, S 0, SRD 0xc0, 1 MiB, enabled */
        "str r3, [r2, #8]\n"
        "ldr r3, =0x733bc01f\n"      /* 0x733bc000 | VALID | region 15 */
        "str r3, [r2, #4]\n"
        "ldr r3, =0x13080017\n"      /* XN, full access, TEX 1 C 0 B 0 (non-cacheable), 4 KiB, enabled */
        "str r3, [r2, #8]\n"
        "dsb sy\n"
        "isb sy\n"
        "ldr r3, =0x733bd000\n"      /* drop any old lines of our page (DCIMVAC) */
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
        "b cpf_main\n"
        ".ltorg\n");
}

/* the CP's memory map as stock left it (MPU type, control, CCR, 16 regions RBAR/RASR; region 12
 * from before the entry), in the mailbox page (CPF_MPU_DUMP). Read only. */
static void cp_dump_mpu(uint32_t stock_rbar12, uint32_t stock_rasr12)
{
    volatile uint32_t *d = (volatile uint32_t *)(uintptr_t)CPF_MPU_DUMP;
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

static void cpf_main(uint32_t stock_rbar12, uint32_t stock_rasr12)
{
    extern uint32_t __cp_bss_start, __cp_bss_end;
    for (uint32_t *p = &__cp_bss_start; p < &__cp_bss_end; ++p) *p = 0;
    struct cpf_job *job = (void *)(uintptr_t)CPF_MAILBOX;
    cp_dump_mpu(stock_rbar12, stock_rasr12);
    uint32_t done = 0;
    job->done = 0;
    CP_REG(0xe000edfcu) |= 1u << 24;      /* DEMCR.TRCENA */
    CP_REG(0xe0001fb0u) = 0xc5acce55u;    /* DWT lock access */
    CP_REG(0xe0001000u) |= 1u;            /* DWT_CTRL.CYCCNTENA */
    volatile uint32_t *diag = (volatile uint32_t *)(uintptr_t)CPF_DIAG;
    for (unsigned i = CPF_D_CYCLES; i < CPF_D_N; ++i) diag[i] = 0;
    __atomic_store_n(&job->ready, CPF_READY, __ATOMIC_RELEASE);
    for (;;) {
        uint32_t request = __atomic_load_n(&job->request, __ATOMIC_ACQUIRE);
        if (request == done) {
            if (!__atomic_load_n(&job->active, __ATOMIC_ACQUIRE))
                __asm__ volatile("wfi" ::: "memory");
            continue;
        }
        uint32_t c0 = CP_REG(0xe0001004u);
        cpf_serve(job);
        uint32_t cycles = CP_REG(0xe0001004u) - c0;
        diag[CPF_D_CYCLES] = cycles;
        if (cycles > diag[CPF_D_CYCLES_MAX]) diag[CPF_D_CYCLES_MAX] = cycles;
        if (job->count == QUAD_BLOCK && !job->error &&
            (!diag[CPF_D_CYCLES_MIN] || cycles < diag[CPF_D_CYCLES_MIN]))
            diag[CPF_D_CYCLES_MIN] = cycles;
        diag[CPF_D_COUNT] = diag[CPF_D_COUNT] + 1u;
        diag[CPF_D_SAMPLES] = job->count;
        done = request;
        __asm__ volatile("dsb sy" ::: "memory");   /* the output is in RAM before the hook sees done */
        __atomic_store_n(&job->done, done, __ATOMIC_RELEASE);
    }
}
