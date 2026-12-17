/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RK_CANVAS_H
#define RK_CANVAS_H

#include <stdint.h>
#include "rk_bench.h"
#include "rk_beam.h"
#include "rk_osd.h"

#define RK_CANVAS_WIDTH 640u
#define RK_CANVAS_HEIGHT 360u
#define RK_CANVAS_MAGIC 0x5244534fu
#define RK_NV12_MAGIC 0x3231564eu
/* decoder working field + ready field + published front + an older field the viewer still pins */
#define RK_CANVAS_SLOTS 4u
#define RK_CANVAS_FIELD_TAG 0x31444c46u /* FLD1 */
#define RK_CANVAS_FIELD_SEQ 0u
#define RK_CANVAS_FIELD_META 1u
#define RK_CANVAS_RX_US_LO 2u
#define RK_CANVAS_RX_US_HI 3u
/* docs/PICTURE-PLAN.md: the picture level the field was decoded with, for the viewer's
 * sharpening (0 = sharp or clean: as before; older daemons leave it 0) */
#define RK_CANVAS_PQ 4u
#define RK_CANVAS_PQ_TAG 0x5051u    /* "PQ" in the high half */
/* bits 0..8 the level, 12..14 the field parity (rk_cvbs_line.vshift, -3..3) */
static inline uint32_t rk_canvas_pq(int mode, int level, int vshift)
{
    if (mode == 0) level = 0;
    if (level < 0) level = 0;
    if (level > 256) level = 256;
    if (vshift < -3 || vshift > 3) vshift = 0;
    return RK_CANVAS_PQ_TAG << 16 | ((uint32_t)vshift & 7u) << 12 | (uint32_t)level;
}

/* The level a published field carries, 0..256 (0 when the daemon did not set one). */
static inline unsigned rk_canvas_pq_level(uint32_t word)
{
    return word >> 16 == RK_CANVAS_PQ_TAG && (word & 0x1ffu) <= 256u ? word & 0x1ffu : 0u;
}

/* Its vertical offset in quarter field lines (+ lower), 0 when not set. */
static inline int rk_canvas_pq_vshift(uint32_t word)
{
    if (word >> 16 != RK_CANVAS_PQ_TAG) return 0;
    int v = (int)(word >> 12 & 7u);
    return v > 3 ? v - 8 : v;
}

/* Preserve the 64-byte OSDR header for standalone and older viewers. */
static inline unsigned rk_canvas_valid_height(unsigned height)
{
    return height == RK_CANVAS_HEIGHT || height == 240u || height == 288u;
}

/* First destination row whose nearest-neighbor source index is row. */
static inline unsigned rk_scale_row_start(unsigned row, unsigned source_height, unsigned dest_height)
{
    return (row * dest_height + source_height - 1u) / source_height;
}

struct rk_canvas_header {
    uint32_t magic, w, h, seq, mode, freq_mhz;
    int32_t signal_db;
    uint32_t ant_sel, hsync_score, reserved[5];
    uint64_t published_ms;
};

struct rk_canvas_frame {
    struct rk_canvas_header hdr;
    uint32_t argb[RK_CANVAS_WIDTH * RK_CANVAS_HEIGHT];
};

struct rk_nv12_pixels {
    uint8_t y[RK_CANVAS_WIDTH * RK_CANVAS_HEIGHT];
    uint8_t uv[RK_CANVAS_WIDTH * (RK_CANVAS_HEIGHT / 2u)];
};

struct rk_nv12_frame {
    struct rk_canvas_header hdr;
    struct rk_nv12_pixels pixels;
};

enum rk_video0_bench_stage {
    RK_VIDEO0_PREPARE, RK_VIDEO0_PUSH, RK_VIDEO0_RETURN, RK_VIDEO0_BENCH_STAGES
};

struct rk_video0_timing {
    uint64_t count, sum_us, max_us;
};

static inline void rk_video0_timing_add(struct rk_video0_timing *t, uint64_t begin, uint64_t end)
{
    if (!begin || end < begin) return;
    uint64_t elapsed = end - begin;
    __atomic_fetch_add(&t->sum_us, elapsed, __ATOMIC_RELAXED);
    if (elapsed > __atomic_load_n(&t->max_us, __ATOMIC_RELAXED))
        __atomic_store_n(&t->max_us, elapsed, __ATOMIC_RELAXED);
    __atomic_fetch_add(&t->count, 1u, __ATOMIC_RELEASE);
}

struct rk_canvas_shared {
    uint32_t front, reader;  /* one-based slot numbers; zero means absent */
    uint32_t submitted;      /* accepted VIDEO0 submissions from the shared viewer */
    struct rk_nv12_frame frames[RK_CANVAS_SLOTS];
    uint32_t rx_to_video0_hist[RK_BENCH_LATENCY_BINS];
    uint32_t rx_to_video0_max_us;
    struct rk_video0_timing video0_timing[RK_VIDEO0_BENCH_STAGES];
    struct rk_beam_ring beam;
    struct rk_osd_state osd;  /* toolbar values; the viewer draws them, never the daemon */
};

static inline void rk_canvas_set_rx_us(struct rk_canvas_header *header, uint64_t rx_us)
{
    header->reserved[RK_CANVAS_RX_US_LO] = (uint32_t)rx_us;
    header->reserved[RK_CANVAS_RX_US_HI] = (uint32_t)(rx_us >> 32);
}

static inline uint64_t rk_canvas_rx_us(const struct rk_canvas_header *header)
{
    if (header->reserved[RK_CANVAS_FIELD_META] != RK_CANVAS_FIELD_TAG) return 0u;
    return (uint64_t)header->reserved[RK_CANVAS_RX_US_HI] << 32 |
           header->reserved[RK_CANVAS_RX_US_LO];
}

/* One writer, after VIDEO0 accepts a new source field. The daemon reads deltas. */
static inline void rk_canvas_video0_bench(struct rk_canvas_shared *shared, uint64_t rx_us,
                                         uint64_t accepted_us)
{
    if (!rx_us || accepted_us < rx_us) return;
    uint64_t elapsed = accepted_us - rx_us;
    uint32_t *bin = &shared->rx_to_video0_hist[rk_bench_latency_bin(elapsed)];
    uint32_t count = __atomic_load_n(bin, __ATOMIC_RELAXED);
    __atomic_store_n(bin, count + 1u, __ATOMIC_RELAXED);
    uint32_t peak = __atomic_load_n(&shared->rx_to_video0_max_us, __ATOMIC_RELAXED);
    if (elapsed > peak) {
        uint32_t next = elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
        __atomic_store_n(&shared->rx_to_video0_max_us, next, __ATOMIC_RELAXED);
    }
}

static inline uint32_t rk_video_level(float v, float low, float high)
{
    if (v < low) v = low;
    if (v > high) v = high;
    return (uint32_t)(v + 0.5f);
}

/* Compose the decoder's analog YUV to RGB matrix with the VIDEO0 limited-range
 * BT.709 RGB to YUV matrix. Pack one full-resolution Y, U and V for line scaling. */
static inline uint32_t rk_video_yuv(float y, float u, float v)
{
    uint32_t luma = rk_video_level(16.0f + 219.140625f * y - 29.38776f * u - 37.48998f * v, 16, 235);
    uint32_t cb = rk_video_level(128.0f + 260.53230f * u + 20.24660f * v, 16, 240);
    uint32_t cr = rk_video_level(128.0f + 19.89199f * u + 186.2118f * v, 16, 240);
    return luma | cb << 8 | cr << 16;
}

/* Only the producer reserves slots in this three-slot display queue. The reader
 * can move its pin only to the current front, which is always excluded. */
static inline unsigned rk_field_work_slot(int front, int reader)
{
    unsigned slot = (unsigned)(front + 1) % RK_CANVAS_SLOTS;
    if ((int)slot == reader) slot = (slot + 1u) % RK_CANVAS_SLOTS;
    return slot;
}

/* One writer and one reader. The writer never touches a published or pinned slot. */
static inline uint32_t rk_canvas_writable(const struct rk_canvas_shared *shared)
{
    uint32_t front = __atomic_load_n(&shared->front, __ATOMIC_SEQ_CST);
    uint32_t reader = __atomic_load_n(&shared->reader, __ATOMIC_SEQ_CST);
    uint32_t slot = 1u;
    while (slot == front || slot == reader) ++slot;
    return slot;
}

/* With independent decode and overlay producers, a slot is also reserved before
 * writing. Recheck the front and pin after winning the reservation. While held,
 * no other producer can publish that slot and create a new reader pin. */
static inline unsigned rk_canvas_reserve(const struct rk_canvas_shared *shared, uint32_t *reserved)
{
    for (unsigned i = 0; i < RK_CANVAS_SLOTS; i++) {
        unsigned slot = i + 1u;
        uint32_t free = 0u;
        if (!__atomic_compare_exchange_n(&reserved[i], &free, 1u, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            continue;
        unsigned front = __atomic_load_n(&shared->front, __ATOMIC_SEQ_CST);
        unsigned reader = __atomic_load_n(&shared->reader, __ATOMIC_SEQ_CST);
        if (slot != front && slot != reader) return slot;
        __atomic_store_n(&reserved[i], 0u, __ATOMIC_SEQ_CST);
    }
    return 0u;
}

/* reserved[i]: bit 0 = a producer writes or hands over the slot, bit 1 = the decoder still reads
 * it (the previous field, the source of rows missing from the next one). Either bit keeps
 * rk_canvas_reserve off the slot. */
#define RK_CANVAS_HOLD 2u
static inline void rk_canvas_release_slot(uint32_t *reserved, unsigned slot)
{
    if (slot) __atomic_fetch_and(&reserved[slot - 1u], ~1u, __ATOMIC_SEQ_CST);
}

/* Only for a slot the caller has reserved (bit 0 set). */
static inline void rk_canvas_hold_slot(uint32_t *reserved, unsigned slot)
{
    if (slot) __atomic_fetch_or(&reserved[slot - 1u], RK_CANVAS_HOLD, __ATOMIC_SEQ_CST);
}

static inline void rk_canvas_drop_hold(uint32_t *reserved, unsigned slot)
{
    if (slot) __atomic_fetch_and(&reserved[slot - 1u], ~RK_CANVAS_HOLD, __ATOMIC_SEQ_CST);
}

static inline void rk_canvas_publish(struct rk_canvas_shared *shared, uint32_t slot)
{
    __atomic_store_n(&shared->front, slot, __ATOMIC_SEQ_CST);
}

static inline void rk_canvas_unpin(struct rk_canvas_shared *shared)
{
    __atomic_store_n(&shared->reader, 0u, __ATOMIC_SEQ_CST);
}

static inline struct rk_nv12_frame *rk_canvas_pin(struct rk_canvas_shared *shared)
{
    uint32_t slot;
    do {
        slot = __atomic_load_n(&shared->front, __ATOMIC_SEQ_CST);
        if (!slot || slot > RK_CANVAS_SLOTS) return 0;
        __atomic_store_n(&shared->reader, slot, __ATOMIC_SEQ_CST);
    } while (slot != __atomic_load_n(&shared->front, __ATOMIC_SEQ_CST));
    return &shared->frames[slot - 1u];
}

#endif
