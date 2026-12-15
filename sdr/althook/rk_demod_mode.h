#ifndef RK_DEMOD_MODE_H
#define RK_DEMOD_MODE_H

#include <stdint.h>

/* Request flags (rk_analogd -> hook, the FM_S8 stream request's mode word). QuadFusion: ant 3,
 * format FM_S8, RK_FM_IQ8X4_FLAG; the CP combines the four chains' IQ8X4 records, the AP takes
 * the phase. Bits 12, 14, 19 were Classic and the persistent producer: do not reuse them. */
#define RK_FM_AUTO_LAYOUT_FLAG (1u << 13)
#define RK_FM_ASYNC_USB_FLAG (1u << 16)
#define RK_FM_DMA_HALVES_FLAG (1u << 17)
/* IQ8X4 records (4 chains x signed 8-bit I/Q, 8 B per instant); the hook ends the request with
 * RK_FM_STATUS_LAYOUT when the ring is not IQ8X4. */
#define RK_FM_IQ8X4_FLAG (1u << 20)
/* G3 FM_S8: the hook follows the signal level itself while the search is held (RK_FAST_GAIN,
 * rk_fast_gain.h). Each block header then reports the gain in cvr bits 24-31 (bit 31 on,
 * bits 24-30 gain dB + 64); 0 there means the hook left the gain alone. */
#define RK_FM_FAST_GAIN_FLAG (1u << 21)
/* Old readers always request the original 32 KiB framing. New readers may
 * request 16 KiB only after CMD_INFO advertises RK_FM_CAP_SHORT_BLOCK. */
#define RK_FM_SHORT_BLOCK_FLAG (1u << 22)
#define RK_FM_CAP_SHORT_BLOCK 32768u
#define RK_FM_BLOCK_MAX 32768u
static inline uint32_t rk_fm_block_mode(uint32_t caps, int short_blocks)
{
    return short_blocks && (caps & RK_FM_CAP_SHORT_BLOCK) ? RK_FM_SHORT_BLOCK_FLAG : 0u;
}
static inline uint32_t rk_fm_block_bytes(uint32_t modes)
{
    return (modes & RK_FM_SHORT_BLOCK_FLAG) ? 16384u : RK_FM_BLOCK_MAX;
}
#define RK_FM_CMD_PARK_STREAM 25u
/* 27 was RK_FM_CMD_IQ8X4_CFG (a dump format word for IQ8X4). Retired: IQ8X4 uses the stock
 * word 0x00103100 with mask 0x0f plus path-mode alignment (rk_s2_hook.c rk_cal_align). A hook
 * answers 27 with ST_UNKNOWN; do not reuse the number. */

/* Capabilities (CMD_INFO info[2] >> 8). Retired bits, not to be reused: 1, 4, 8, 16, 32, 64,
 * 256, 512, 4096, 8192 (Classic, the IQ16 quad path, the persistent producer, the M7 and AP
 * combiners). */
#define RK_FM_CAP_QUAD 2u
#define RK_FM_CAP_CACHE 128u
#define RK_FM_CAP_FAST_GAIN 1024u  /* RK_FM_FAST_GAIN_FLAG is honoured (G3 layout) */
/* Capability bit 2048 is reserved for older hooks with experimental 20 MHz support. */
#define RK_FM_CAP_CP_FUSION 16384u /* QuadFusion: the combine runs on the Sparrow2 CP */
#define RK_FM_STATUS_LAYOUT 0xe0000012u

#endif
