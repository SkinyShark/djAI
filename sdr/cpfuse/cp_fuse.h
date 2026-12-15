/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef CP_FUSE_H
#define CP_FUSE_H
#include <stdint.h>

/* The Sparrow2's second core (CP) combines the four receivers: its image sits in unused CP ITCM,
 * entered from the stock idle loop. Everything it shares with the hook lies above the four-receiver
 * DMA ring, in radio RAM that nothing else uses (0x733a4000..0x733bffff):
 *   0x733a4000  output, CPF_OUT_LEN: the combined I/Q of the hook's frames (Im << 16 | Re, int16)
 *   0x733bc000  the mailbox page (job, counters), non-cacheable on the CP (MPU region 15)
 *   0x733bd000  the CP's own bss and stack (cp_fuse.ld) */
#define CPF_ENTRY        0x0006e500u
#define CPF_GLOBAL_ENTRY 0x7006e500u
#define CPF_IDLE_GLOBAL  0x70004118u
#define CPF_IDLE_STOCK   0xe7fdbf30u
#define CPF_IDLE_BRANCH  0xb9f2f06au
#define CPF_IDLE_PARK    0xe7fde7feu   /* 0x4118 `b .`, 0x411a stock `b 0x4118`: the CP parks on 0x4118 */
#define CPF_READY        0x52434631u
#define CPF_RING_LO      0x732f0000u
#define CPF_RING_HI      0x733a4000u
#define CPF_OUT          0x733a4000u
#define CPF_OUT_LEN      0x00018000u   /* 96 KiB */
#define CPF_MAILBOX      0x733bc000u
#define CPF_DIAG         (CPF_MAILBOX + 0x40u)
#define CPF_MPU_DUMP     (CPF_MAILBOX + 0x100u)
enum {
    CPF_D_CYCLES = 8, CPF_D_CYCLES_MAX, CPF_D_COUNT, CPF_D_SAMPLES, CPF_D_CYCLES_MIN, CPF_D_N
};
enum { CPF_MPU_DUMP_WORDS = 36 };

struct cpf_job {
    uint32_t ready;
    uint32_t request;
    uint32_t done;
    uint32_t error;
    uint32_t ring;
    uint32_t ring_n;      /* samples in the ring (records / (stride / 2)) */
    uint32_t position;    /* the job's first sample */
    uint32_t count;       /* samples, at most QUAD_BLOCK */
    uint32_t stride;      /* words a sample: 2 (bw=4) or 4 (bw=5) */
    uint32_t reset;       /* 1: weights and phase start over */
    uint32_t active;      /* 0: the CP may sleep between jobs */
    uint32_t out;         /* where the combined samples go: inside [CPF_OUT, CPF_OUT + CPF_OUT_LEN) */
    uint64_t power;
};
_Static_assert(sizeof(struct cpf_job) == 56, "CP mailbox ABI");
#endif
