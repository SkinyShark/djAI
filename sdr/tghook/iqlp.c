// SPDX-License-Identifier: AGPL-3.0-or-later
#include "iqlp.h"
#include "iq_pack.h"
#include <string.h>

/* 7 taps, a Hamming-windowed sinc at 6 MHz: in the picture flat to 3.6 MHz and 0.82 at 4.2 MHz. Q15, the side taps
 * doubled because they take halving sums of a pair. On recordings of a weak link with four antennas: about 1 dB on top
 * of the click filter, ~0.3 dB of it what the plain loss above 4 MHz would give (FM-CLICKS.md). */
static const int16_t TAP[4] = { 25541, 2 * 5712, 2 * -2756, 2 * 657 };

void iqlp_reset(iqlp_t *s) { s->have = 0; }

static inline int32_t sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }
static inline int32_t rdmulh(int32_t a, int32_t b) { return sat16((2 * a * b + 0x8000) >> 16); }   /* SQRDMULH */

/* x[-3 .. 3] into one output, exactly as the vector code */
static inline int32_t fir(const int16_t *x)
{
    int32_t y = rdmulh(x[0], TAP[0]);
    for (int j = 1; j < 4; j++) y = sat16(y + rdmulh((x[-j] + x[j]) >> 1, TAP[j]));
    return y;
}

static inline uint8_t phase_of(int32_t yi, int32_t yq, const uint8_t *lut)
{
    const int32_t sg = yq < 0 ? -1 : 0;
    const int32_t fi = yi ^ sg, fq = yq ^ sg;
    const uint32_t big = (uint32_t)(fi < 0 ? -fi : fi) | (uint32_t)fq;
    uint32_t sh = 0;
    if (big > 63u) sh = 32u - (uint32_t)__builtin_clz(big) - 6u;
    return (uint8_t)iqp_phase_byte(((uint32_t)yi & 0xffffu) | ((uint32_t)yq << 16), sh, lut);
}

#if defined(__aarch64__)
#include <arm_neon.h>
static inline int16x8_t fir8(const int16_t *x)
{
    /* SQRDMLAH would save the adds, but it is ARMv8.1 and the build targets ARMv8.0 */
    int16x8_t y = vqrdmulhq_n_s16(vld1q_s16(x), TAP[0]);
    y = vqaddq_s16(y, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(x - 1), vld1q_s16(x + 1)), TAP[1]));
    y = vqaddq_s16(y, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(x - 2), vld1q_s16(x + 2)), TAP[2]));
    y = vqaddq_s16(y, vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16(x - 3), vld1q_s16(x + 3)), TAP[3]));
    return y;
}
/* as mrc4.c's combine forms the bytes */
static inline uint8x8_t phase8(int16x8_t yi, int16x8_t yq, const uint8_t *lut)
{
    const int16x8_t sg = vshrq_n_s16(yq, 15);
    const int16x8_t fi = veorq_s16(yi, sg), fq = veorq_s16(yq, sg);
    const uint16x8_t big = vorrq_u16(vreinterpretq_u16_s16(vabsq_s16(fi)), vreinterpretq_u16_s16(fq));
    const int16x8_t sh = vnegq_s16(vmaxq_s16(vsubq_s16(vdupq_n_s16(10), vreinterpretq_s16_u16(vclzq_u16(big))), vdupq_n_s16(0)));
    const uint16x8_t ri = vreinterpretq_u16_s16(vshlq_s16(fi, sh)), rq = vreinterpretq_u16_s16(vshlq_s16(fq, sh));
    const uint16x8_t idx = vorrq_u16(vshlq_n_u16(vandq_u16(ri, vdupq_n_u16(127)), 6), vandq_u16(rq, vdupq_n_u16(63)));
    const uint8x8_t neg = vmovn_u16(vandq_u16(vreinterpretq_u16_s16(sg), vdupq_n_u16(128)));
    uint8x8_t out = vdup_n_u8(0);
    out = vset_lane_u8(lut[vgetq_lane_u16(idx, 0)], out, 0); out = vset_lane_u8(lut[vgetq_lane_u16(idx, 1)], out, 1);
    out = vset_lane_u8(lut[vgetq_lane_u16(idx, 2)], out, 2); out = vset_lane_u8(lut[vgetq_lane_u16(idx, 3)], out, 3);
    out = vset_lane_u8(lut[vgetq_lane_u16(idx, 4)], out, 4); out = vset_lane_u8(lut[vgetq_lane_u16(idx, 5)], out, 5);
    out = vset_lane_u8(lut[vgetq_lane_u16(idx, 6)], out, 6); out = vset_lane_u8(lut[vgetq_lane_u16(idx, 7)], out, 7);
    return veor_u8(out, neg);
}
#endif

void iqlp_phase(iqlp_t *s, int n, const uint8_t *lut, uint8_t *ph)
{
    if (n <= 0) return;
    if (!s->have) {             /* the stream begins: as if its first sample had come before */
        for (int k = 0; k < 8; k++) { s->i[k] = s->i[8]; s->q[k] = s->q[8]; }
        s->have = 1;
    }
    /* output k: sample k - 3, which is at [k + 5], from [k + 2 .. k + 8] */
    const int16_t *xi = s->i + 5, *xq = s->q + 5;
    int k = 0;
#if defined(__aarch64__)
    for (; k + 8 <= n; k += 8) vst1_u8(ph + k, phase8(fir8(xi + k), fir8(xq + k), lut));
#endif
    for (; k < n; k++) ph[k] = phase_of(fir(xi + k), fir(xq + k), lut);
    memmove(s->i, s->i + n, 8 * sizeof *s->i);
    memmove(s->q, s->q + n, 8 * sizeof *s->q);
}
