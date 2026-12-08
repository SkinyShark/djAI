/*
 * mjpeg_enc.h — Fast integer baseline JPEG (YCbCr 4:2:0) encoder for AnalG3N
 * Live Screen Mirror (1920x1080 full-res or 960x540 half-res ARGB8888 -> JPEG).
 *
 * Zero heap allocations, zero libc stdio dependencies, pure integer AAN 8x8 FDCT
 * with standard Annex K Huffman & quality-scaled quantization tables.
 * Input pixel format: uint32_t 0xAARRGGBB (DJI Goggles 3 DMA-BUF native format).
 *
 * License: MIT. Original code for AnalG3N (based on OpenDJI).
 */
#ifndef AG3N_MJPEG_ENC_H
#define AG3N_MJPEG_ENC_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t MJ_ZIGZAG[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* Standard Annex K base tables (Q=50) */
static const uint8_t MJ_BASE_QY[64] = {
    16, 11, 10, 16, 24, 40, 51, 61,
    12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56,
    14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68,109,103, 77,
    24, 35, 55, 64, 81,104,113, 92,
    49, 64, 78, 87,103,121,120,101,
    72, 92, 95, 98,112,100,103, 99
};

static const uint8_t MJ_BASE_QC[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

static const uint8_t MJ_DC_Y_BITS[16]  = {0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
static const uint8_t MJ_DC_Y_VALS[12]  = {0,1,2,3,4,5,6,7,8,9,10,11};
static const uint8_t MJ_DC_C_BITS[16]  = {0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
static const uint8_t MJ_DC_C_VALS[12]  = {0,1,2,3,4,5,6,7,8,9,10,11};

static const uint8_t MJ_AC_Y_BITS[16]  = {0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d};
static const uint8_t MJ_AC_Y_VALS[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

static const uint8_t MJ_AC_C_BITS[16]  = {0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77};
static const uint8_t MJ_AC_C_VALS[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

typedef struct {
    uint16_t code[256];
    uint8_t  len[256];
} mj_huff_t;

typedef struct {
    mj_huff_t dc_y, ac_y, dc_c, ac_c;
    uint8_t   qt_y[64];
    uint8_t   qt_c[64];
    int32_t   qinv_y[64];
    int32_t   qinv_c[64];
    int       quality;
    int       huff_ready;
} mj_ctx_t;

static void mj_build_huff(mj_huff_t *h, const uint8_t bits[16], const uint8_t *vals)
{
    for (int i = 0; i < 256; i++) { h->code[i] = 0; h->len[i] = 0; }
    uint16_t code = 0;
    int k = 0;
    for (int len = 1; len <= 16; len++) {
        for (int n = 0; n < bits[len - 1]; n++) {
            uint8_t sym = vals[k++];
            h->code[sym] = code++;
            h->len[sym]  = (uint8_t)len;
        }
        code <<= 1;
    }
}

static void mj_init(mj_ctx_t *c, int quality)
{
    if (quality < 30) quality = 30;
    if (quality > 95) quality = 95;
    if (!c->huff_ready) {
        mj_build_huff(&c->dc_y, MJ_DC_Y_BITS, MJ_DC_Y_VALS);
        mj_build_huff(&c->ac_y, MJ_AC_Y_BITS, MJ_AC_Y_VALS);
        mj_build_huff(&c->dc_c, MJ_DC_C_BITS, MJ_DC_C_VALS);
        mj_build_huff(&c->ac_c, MJ_AC_C_BITS, MJ_AC_C_VALS);
        c->huff_ready = 1;
        c->quality = -1;
    }
    if (c->quality == quality) return;
    c->quality = quality;

    int scale = (quality < 50) ? (5000 / quality) : (200 - 2 * quality);
    for (int i = 0; i < 64; i++) {
        int qy = ((int)MJ_BASE_QY[i] * scale + 50) / 100;
        int qc = ((int)MJ_BASE_QC[i] * scale + 50) / 100;
        if (qy < 1) qy = 1; else if (qy > 255) qy = 255;
        if (qc < 1) qc = 1; else if (qc > 255) qc = 255;
        c->qt_y[i] = (uint8_t)qy;
        c->qt_c[i] = (uint8_t)qc;
        c->qinv_y[i] = (65536 + 4 * qy) / (8 * qy);
        c->qinv_c[i] = (65536 + 4 * qc) / (8 * qc);
    }
}

typedef struct {
    uint8_t *buf;
    size_t   pos;
    size_t   cap;
    uint32_t bitbuf;
    int      bitcnt;
} mj_bw_t;

static inline void mj_byte(mj_bw_t *w, uint8_t b)
{
    if (w->pos < w->cap) w->buf[w->pos++] = b;
}

static inline void mj_put_bits(mj_bw_t *w, uint32_t bits, int n)
{
    w->bitbuf = (w->bitbuf << n) | (bits & ((1u << n) - 1u));
    w->bitcnt += n;
    while (w->bitcnt >= 8) {
        w->bitcnt -= 8;
        uint8_t b = (uint8_t)((w->bitbuf >> w->bitcnt) & 0xffu);
        mj_byte(w, b);
        if (b == 0xffu) mj_byte(w, 0x00u);
    }
}

static inline void mj_flush_bits(mj_bw_t *w)
{
    if (w->bitcnt > 0)
        mj_put_bits(w, (1u << (8 - w->bitcnt)) - 1u, 8 - w->bitcnt);
}

static inline int mj_bit_size(int v)
{
    if (v == 0) return 0;
    unsigned u = (unsigned)(v < 0 ? -v : v);
#if defined(__GNUC__) || defined(__clang__)
    return 32 - __builtin_clz(u);
#else
    int s = 0;
    while (u) { u >>= 1; s++; }
    return s;
#endif
}

/* Integer Loeffler/LLM 8-point 1D DCT (fixed-point 13-bit, exact Annex K scaling) */
static void mj_fdct_8x8(int32_t *d)
{
    for (int r = 0; r < 8; r++) {
        int32_t *p = d + r * 8;
        int32_t t0 = p[0] + p[7], t7 = p[0] - p[7];
        int32_t t1 = p[1] + p[6], t6 = p[1] - p[6];
        int32_t t2 = p[2] + p[5], t5 = p[2] - p[5];
        int32_t t3 = p[3] + p[4], t4 = p[3] - p[4];

        int32_t t10 = t0 + t3, t13 = t0 - t3;
        int32_t t11 = t1 + t2, t12 = t1 - t2;

        p[0] = (t10 + t11) << 2;
        p[4] = (t10 - t11) << 2;

        int32_t z1 = (t12 + t13) * 4433;
        p[2] = (z1 + t13 * 6270 + 1024) >> 11;
        p[6] = (z1 - t12 * 15137 + 1024) >> 11;

        int32_t z2 = t4 + t6;
        int32_t z3 = t5 + t7;
        int32_t z4 = t4 + t7;
        int32_t z5 = t5 + t6;
        int32_t z6 = (z2 + z3) * 9633;

        int32_t m4 = t4 * 2446;
        int32_t m5 = t5 * 16819;
        int32_t m6 = t6 * 25172;
        int32_t m7 = t7 * 12299;
        z2 *= -16069;
        z3 *= -3196;
        z4 = z4 * -7373 + z6;
        z5 = z5 * -20995 + z6;

        p[7] = (m4 + z2 + z4 + 1024) >> 11;
        p[5] = (m5 + z3 + z5 + 1024) >> 11;
        p[3] = (m6 + z2 + z5 + 1024) >> 11;
        p[1] = (m7 + z3 + z4 + 1024) >> 11;
    }
    for (int c = 0; c < 8; c++) {
        int32_t t0 = d[c +  0] + d[c + 56], t7 = d[c +  0] - d[c + 56];
        int32_t t1 = d[c +  8] + d[c + 48], t6 = d[c +  8] - d[c + 48];
        int32_t t2 = d[c + 16] + d[c + 40], t5 = d[c + 16] - d[c + 40];
        int32_t t3 = d[c + 24] + d[c + 32], t4 = d[c + 24] - d[c + 32];

        int32_t t10 = t0 + t3, t13 = t0 - t3;
        int32_t t11 = t1 + t2, t12 = t1 - t2;

        d[c +  0] = (t10 + t11 + 2) >> 2;
        d[c + 32] = (t10 - t11 + 2) >> 2;

        int32_t z1 = (t12 + t13) * 4433;
        d[c + 16] = (z1 + t13 * 6270 + 16384) >> 15;
        d[c + 48] = (z1 - t12 * 15137 + 16384) >> 15;

        int32_t z2 = t4 + t6;
        int32_t z3 = t5 + t7;
        int32_t z4 = t4 + t7;
        int32_t z5 = t5 + t6;
        int32_t z6 = (z2 + z3) * 9633;

        int32_t m4 = t4 * 2446;
        int32_t m5 = t5 * 16819;
        int32_t m6 = t6 * 25172;
        int32_t m7 = t7 * 12299;
        z2 *= -16069;
        z3 *= -3196;
        z4 = z4 * -7373 + z6;
        z5 = z5 * -20995 + z6;

        d[c + 56] = (m4 + z2 + z4 + 16384) >> 15;
        d[c + 40] = (m5 + z3 + z5 + 16384) >> 15;
        d[c + 24] = (m6 + z2 + z5 + 16384) >> 15;
        d[c +  8] = (m7 + z3 + z4 + 16384) >> 15;
    }
}

static void mj_encode_block(mj_bw_t *w, int32_t *blk, int32_t *dc_prev,
                            const int32_t qinv[64],
                            const mj_huff_t *hdc, const mj_huff_t *hac)
{
    mj_fdct_8x8(blk);
    int32_t zz[64];
    int last = 0;
    for (int i = 0; i < 64; i++) {
        int idx = MJ_ZIGZAG[i];
        int32_t v = blk[idx];
        int32_t q = (v >= 0) ? ((v * qinv[idx] + 32768) >> 16)
                             : -(((-v) * qinv[idx] + 32768) >> 16);
        zz[i] = q;
        if (q != 0) last = i;
    }

    int32_t diff = zz[0] - *dc_prev;
    if (diff > 2047) diff = 2047;
    else if (diff < -2047) diff = -2047;
    *dc_prev = zz[0];
    int s = mj_bit_size(diff);
    mj_put_bits(w, hdc->code[s], hdc->len[s]);
    if (s) {
        uint32_t bits = (diff < 0) ? (uint32_t)(diff + (1 << s) - 1) : (uint32_t)diff;
        mj_put_bits(w, bits, s);
    }

    int zrun = 0;
    for (int i = 1; i <= last; i++) {
        int32_t v = zz[i];
        if (v == 0) {
            zrun++;
            if (zrun == 16) {
                mj_put_bits(w, hac->code[0xf0], hac->len[0xf0]);
                zrun = 0;
            }
        } else {
            if (v > 1023) v = 1023;
            else if (v < -1023) v = -1023;
            int sz = mj_bit_size(v);
            uint8_t sym = (uint8_t)((zrun << 4) | sz);
            mj_put_bits(w, hac->code[sym], hac->len[sym]);
            uint32_t bits = (v < 0) ? (uint32_t)(v + (1 << sz) - 1) : (uint32_t)v;
            mj_put_bits(w, bits, sz);
            zrun = 0;
        }
    }
    if (last < 63) mj_put_bits(w, hac->code[0x00], hac->len[0x00]);
}

static void mj_write_dqt(mj_bw_t *w, uint8_t id, const uint8_t qt[64])
{
    mj_byte(w, 0xff); mj_byte(w, 0xdb);
    mj_byte(w, 0x00); mj_byte(w, 67);
    mj_byte(w, id);
    for (int i = 0; i < 64; i++) mj_byte(w, qt[MJ_ZIGZAG[i]]);
}

static void mj_write_dht(mj_bw_t *w, uint8_t id, const uint8_t bits[16],
                         const uint8_t *vals, int nvals)
{
    int len = 2 + 1 + 16 + nvals;
    mj_byte(w, 0xff); mj_byte(w, 0xc4);
    mj_byte(w, (uint8_t)(len >> 8)); mj_byte(w, (uint8_t)(len & 0xff));
    mj_byte(w, id);
    for (int i = 0; i < 16; i++) mj_byte(w, bits[i]);
    for (int i = 0; i < nvals; i++) mj_byte(w, vals[i]);
}

/* Write JPEG header (SOI..SOS). If restart_mcus > 0, emits a DRI marker so
 * independent MCU strips can be encoded in parallel and joined with RST0..7. */
static size_t mj_write_header(const mj_ctx_t *ctx, int dst_w, int dst_h,
                              int restart_mcus, uint8_t *out, size_t out_cap)
{
    mj_bw_t w = { out, 0, out_cap, 0, 0 };

    /* SOI + APP0 (JFIF) */
    mj_byte(&w, 0xff); mj_byte(&w, 0xd8);
    static const uint8_t app0[18] = {
        0xff,0xe0, 0x00,16, 'J','F','I','F',0, 1,1, 0, 0,1, 0,1, 0,0
    };
    for (int i = 0; i < 18; i++) mj_byte(&w, app0[i]);

    mj_write_dqt(&w, 0, ctx->qt_y);
    mj_write_dqt(&w, 1, ctx->qt_c);

    /* SOF0 (Baseline DCT, YCbCr 4:2:0) */
    mj_byte(&w, 0xff); mj_byte(&w, 0xc0);
    mj_byte(&w, 0x00); mj_byte(&w, 17);
    mj_byte(&w, 8);
    mj_byte(&w, (uint8_t)((dst_h >> 8) & 0xff));
    mj_byte(&w, (uint8_t)(dst_h & 0xff));
    mj_byte(&w, (uint8_t)((dst_w >> 8) & 0xff));
    mj_byte(&w, (uint8_t)(dst_w & 0xff));
    mj_byte(&w, 3);
    mj_byte(&w, 1); mj_byte(&w, 0x22); mj_byte(&w, 0);
    mj_byte(&w, 2); mj_byte(&w, 0x11); mj_byte(&w, 1);
    mj_byte(&w, 3); mj_byte(&w, 0x11); mj_byte(&w, 1);

    if (restart_mcus > 0) {
        mj_byte(&w, 0xff); mj_byte(&w, 0xdd);
        mj_byte(&w, 0x00); mj_byte(&w, 0x04);
        mj_byte(&w, (uint8_t)((restart_mcus >> 8) & 0xff));
        mj_byte(&w, (uint8_t)(restart_mcus & 0xff));
    }

    mj_write_dht(&w, 0x00, MJ_DC_Y_BITS, MJ_DC_Y_VALS, 12);
    mj_write_dht(&w, 0x10, MJ_AC_Y_BITS, MJ_AC_Y_VALS, 162);
    mj_write_dht(&w, 0x01, MJ_DC_C_BITS, MJ_DC_C_VALS, 12);
    mj_write_dht(&w, 0x11, MJ_AC_C_BITS, MJ_AC_C_VALS, 162);

    /* SOS */
    mj_byte(&w, 0xff); mj_byte(&w, 0xda);
    mj_byte(&w, 0x00); mj_byte(&w, 12);
    mj_byte(&w, 3);
    mj_byte(&w, 1); mj_byte(&w, 0x00);
    mj_byte(&w, 2); mj_byte(&w, 0x11);
    mj_byte(&w, 3); mj_byte(&w, 0x11);
    mj_byte(&w, 0); mj_byte(&w, 63); mj_byte(&w, 0);

    return (w.pos < w.cap) ? w.pos : 0;
}

/* Encode an independent horizontal strip of MCU rows [mcu_y0 .. mcu_y1) into
 * out[0..out_cap). DC predictors reset to 0 and bit buffer flushes byte-aligned,
 * matching standard JPEG DRI/RSTm boundaries for multi-core encoding.
 * Copies each 16-row (or 32-row for half-res) band sequentially into an L2-cached
 * buffer once before MCU tiling so uncached DMA-BUF reads stay burst-sequential. */
static size_t mj_encode_strip(const mj_ctx_t *ctx, const uint32_t *argb,
                              int src_w, int src_h, int half_res,
                              int mcu_y0, int mcu_y1,
                              uint8_t *out, size_t out_cap)
{
    int dst_w = half_res ? (src_w >> 1) : src_w;
    int dst_h = half_res ? (src_h >> 1) : src_h;
    int band_rows = half_res ? 32 : 16;
    size_t band_bytes = (size_t)band_rows * (size_t)src_w * sizeof(uint32_t);
    uint32_t *band = (uint32_t *)malloc(band_bytes);
    mj_bw_t w = { out, 0, out_cap, 0, 0 };

    int32_t dc_y = 0, dc_cb = 0, dc_cr = 0;
    int32_t yb[4][64], cbb[64], crb[64];

    for (int mrow = mcu_y0; mrow < mcu_y1; mrow++) {
        int my = mrow * 16;
        int sy_base = half_res ? (my << 1) : my;
        int avail = src_h - sy_base;
        if (avail > band_rows) avail = band_rows;
        if (avail < 1) avail = 1;
        const uint32_t *band_src = argb + (size_t)sy_base * (size_t)src_w;
        if (band) {
            memcpy(band, band_src, (size_t)avail * (size_t)src_w * sizeof(uint32_t));
            for (int r = avail; r < band_rows; r++)
                memcpy(band + (size_t)r * (size_t)src_w,
                       band + (size_t)(avail - 1) * (size_t)src_w,
                       (size_t)src_w * sizeof(uint32_t));
        }

        for (int mx = 0; mx < dst_w; mx += 16) {
            for (int y = 0; y < 16; y++) {
                const uint32_t *row0, *row1;
                if (band) {
                    if (half_res) {
                        row0 = band + (size_t)(y << 1) * (size_t)src_w;
                        row1 = row0 + src_w;
                    } else {
                        row0 = band + (size_t)y * (size_t)src_w;
                        row1 = row0;
                    }
                } else {
                    int dy = my + y;
                    if (dy >= dst_h) dy = dst_h - 1;
                    if (half_res) {
                        int sy0 = dy << 1;
                        int sy1 = (sy0 + 1 < src_h) ? (sy0 + 1) : (src_h - 1);
                        row0 = argb + (size_t)sy0 * (size_t)src_w;
                        row1 = argb + (size_t)sy1 * (size_t)src_w;
                    } else {
                        row0 = argb + (size_t)dy * (size_t)src_w;
                        row1 = row0;
                    }
                }
                int by = (y >> 3) * 2;
                int iy = (y & 7) * 8;
                for (int x = 0; x < 16; x++) {
                    int dx = mx + x;
                    if (dx >= dst_w) dx = dst_w - 1;
                    int r, g, b;
                    if (half_res) {
                        int sx0 = dx << 1;
                        int sx1 = (sx0 + 1 < src_w) ? (sx0 + 1) : (src_w - 1);
                        uint32_t p00 = row0[sx0], p01 = row0[sx1];
                        uint32_t p10 = row1[sx0], p11 = row1[sx1];
                        r = (int)((((p00 >> 16) & 0xffu) + ((p01 >> 16) & 0xffu) +
                                   ((p10 >> 16) & 0xffu) + ((p11 >> 16) & 0xffu) + 2u) >> 2);
                        g = (int)((((p00 >> 8)  & 0xffu) + ((p01 >> 8)  & 0xffu) +
                                   ((p10 >> 8)  & 0xffu) + ((p11 >> 8)  & 0xffu) + 2u) >> 2);
                        b = (int)(((p00 & 0xffu) + (p01 & 0xffu) +
                                   (p10 & 0xffu) + (p11 & 0xffu) + 2u) >> 2);
                    } else {
                        uint32_t px = row0[dx];
                        r = (int)((px >> 16) & 0xffu);
                        g = (int)((px >>  8) & 0xffu);
                        b = (int)( px        & 0xffu);
                    }
                    int32_t lv = ((77 * r + 150 * g + 29 * b + 128) >> 8) - 128;
                    int bi = by + (x >> 3);
                    yb[bi][iy + (x & 7)] = lv;
                    if (((x | y) & 1) == 0) {
                        int ci = (y >> 1) * 8 + (x >> 1);
                        cbb[ci] = (-43 * r - 85 * g + 128 * b) >> 8;
                        crb[ci] = (128 * r - 107 * g - 21 * b) >> 8;
                    }
                }
            }
            mj_encode_block(&w, yb[0], &dc_y,  ctx->qinv_y, &ctx->dc_y, &ctx->ac_y);
            mj_encode_block(&w, yb[1], &dc_y,  ctx->qinv_y, &ctx->dc_y, &ctx->ac_y);
            mj_encode_block(&w, yb[2], &dc_y,  ctx->qinv_y, &ctx->dc_y, &ctx->ac_y);
            mj_encode_block(&w, yb[3], &dc_y,  ctx->qinv_y, &ctx->dc_y, &ctx->ac_y);
            mj_encode_block(&w, cbb,   &dc_cb, ctx->qinv_c, &ctx->dc_c, &ctx->ac_c);
            mj_encode_block(&w, crb,   &dc_cr, ctx->qinv_c, &ctx->dc_c, &ctx->ac_c);
        }
    }

    free(band);
    mj_flush_bits(&w);
    return (w.pos < w.cap) ? w.pos : 0;
}

/* Single-threaded convenience wrapper (used by host tests). */
static size_t mj_encode_argb(mj_ctx_t *ctx, const uint32_t *argb,
                             int src_w, int src_h, int half_res,
                             int quality, uint8_t *out, size_t out_cap)
{
    if (!ctx || !argb || !out || out_cap < 1024 || src_w <= 0 || src_h <= 0)
        return 0;
    mj_init(ctx, quality);
    int dst_w = half_res ? (src_w >> 1) : src_w;
    int dst_h = half_res ? (src_h >> 1) : src_h;
    int mcu_rows = (dst_h + 15) >> 4;

    size_t hlen = mj_write_header(ctx, dst_w, dst_h, 0, out, out_cap);
    if (hlen == 0 || hlen + 2 >= out_cap) return 0;
    size_t slen = mj_encode_strip(ctx, argb, src_w, src_h, half_res,
                                  0, mcu_rows, out + hlen, out_cap - hlen - 2);
    if (slen == 0) return 0;
    out[hlen + slen]     = 0xff;
    out[hlen + slen + 1] = 0xd9;
    return hlen + slen + 2;
}

#endif /* AG3N_MJPEG_ENC_H */
