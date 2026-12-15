/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RK_CP_FUSION_H
#define RK_CP_FUSION_H
#include <stdint.h>

/* G3 1600 CP RAM map. See NOTICE for the hardware reference.
 * The mailbox and output stay outside the hook's AP BSS and USB pool. */
#define RK_CP_ENTRY 0x0006e500u
#define RK_CP_GLOBAL_ENTRY 0x7006e500u
#define RK_CP_IDLE_GLOBAL 0x70004118u
#define RK_CP_IDLE_STOCK 0xe7fdbf30u
#define RK_CP_IDLE_BRANCH 0xb9f2f06au
#define RK_CP_IDLE_PARK 0xe7fde7feu   /* 0x4118 `b .`, 0x411a stock `b 0x4118`: the CP parks on 0x4118 */
#define RK_CP_READY 0x52434631u
#define RK_CP_MAILBOX 0x611ff000u
/* bench counters in the mailbox page, past the job (rk_analogd cp-status reads 32 words):
 * AP side [0..7], written by the hook; CP side [8..11], written by the CP */
#define RK_CP_DIAG 0x611ff040u
enum {
    RK_CP_D_NOT_READY, RK_CP_D_PUSH_TIMEOUT, RK_CP_D_JOB_ERROR, RK_CP_D_DRAIN_TIMEOUT,
    RK_CP_D_OVERRUN, RK_CP_D_DMA_TIMEOUT, RK_CP_D_WAIT_MAX, RK_CP_D_JOBS,
    RK_CP_D_CP_CYCLES = 8, RK_CP_D_CP_CYCLES_MAX, RK_CP_D_CP_COUNT, RK_CP_D_CP_SAMPLES,
    RK_CP_D_CP_CYCLES_MIN,
    /* AP side again: the phase of a chunk (rk_cp_phase), and the gap between two pushes */
    RK_CP_D_AP_PHASE_LAST, RK_CP_D_AP_PHASE_MAX, RK_CP_D_AP_GAP_LAST, RK_CP_D_AP_GAP_MAX,
    RK_CP_D_N
};
/* bench: the CP's stock MPU map, 36 words (rk_cp_fusion.c cp_dump_mpu) */
#define RK_CP_MPU_DUMP 0x611ff100u
enum { RK_CP_MPU_DUMP_WORDS = 36 };
#define RK_CP_OUTPUT 0x733ba000u   /* fast RAM for the AP (0x611f0000 was a bus crawl there: ~52 cycles a sample) */

struct rk_cp_job {
    uint32_t ready;
    uint32_t request;
    uint32_t done;
    uint32_t error;
    uint32_t ring;
    uint32_t ring_n;
    uint32_t position;
    uint32_t count;
    uint32_t stride;
    uint32_t reset;
    uint32_t active;
    uint32_t out_slot;    /* output slot 0/1: RK_CP_OUTPUT + slot * QUAD_BLOCK * 4 */
    uint64_t power;
};
_Static_assert(sizeof(struct rk_cp_job) == 56, "CP mailbox ABI");
#endif
