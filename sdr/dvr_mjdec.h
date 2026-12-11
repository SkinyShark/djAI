/*
 * dvr_mjdec.h — Freestanding zero-libc baseline JPEG decoder, the inverse of
 * dvr_mjpeg.h, for AnalG3N analog-FPV clip playback on the goggles
 * (standard baseline .jpg frame -> 640x360 ARGB8888).
 *
 * Compiles both in the freestanding ARM64 s2_sdr_daemon (-nostdlib -nostdinc)
 * and in a standard host C test. No libc, no allocation: the caller passes the
 * output buffer, all scratch is static. Generic enough for any baseline
 * sequential JFIF (parses DQT/SOF0/DHT/DRI/SOS); tuned for our 4:2:0 frames.
 *
 * The integer IDCT follows the one in stb_image (Sean Barrett, public domain / MIT),
 * which in turn derives from the Independent JPEG Group's jidctint.
 *
 * License: MIT.
 */
#ifndef AG3N_DVR_MJDEC_H
#define AG3N_DVR_MJDEC_H

typedef unsigned char      mjd_u8;
typedef unsigned short     mjd_u16;
typedef unsigned int       mjd_u32;
typedef int                mjd_s32;

#define MJD_MAX_W 640
#define MJD_MAX_H 368            /* 360 rounded up to a whole MCU row (16) */
#define MJD_MAXCOMP 3

/* de-zigzag: natural index for each zigzag position */
static const mjd_u8 MJD_DEZIG[64] = {
     0, 1, 8,16, 9, 2, 3,10,
    17,24,32,25,18,11, 4, 5,
    12,19,26,33,40,48,41,34,
    27,20,13, 6, 7,14,21,28,
    35,42,49,56,57,50,43,36,
    29,22,15,23,30,37,44,51,
    58,59,52,45,38,31,39,46,
    53,60,61,54,47,55,62,63
};

/* ---- Huffman decode table (JPEG Annex F canonical) --------------------- */
typedef struct {
    mjd_s32 mincode[17];
    mjd_s32 maxcode[18];   /* maxcode[17] = sentinel -1 */
    mjd_s32 valptr[17];
    mjd_u8  vals[256];
    int     nvals;
} mjd_huff_t;

typedef struct {
    const mjd_u8 *p, *end;   /* current byte, end of buffer */
    mjd_u32 bitbuf;
    int     bitcnt;
    int     marker;          /* non-zero: a marker (0xFFxx) was hit, xx stored */
} mjd_bits_t;

typedef struct {
    int id, h, v, tq;        /* component id, sampling H/V, quant table */
    int td, ta;              /* DC/AC Huffman table selectors (from SOS) */
    int dcpred;
} mjd_comp_t;

typedef struct {
    int width, height;
    int ncomp;
    mjd_comp_t comp[MJD_MAXCOMP];
    mjd_u16 qt[4][64];       /* quant tables, in natural order */
    mjd_huff_t hdc[4], hac[4];
    int hmax, vmax;
    int restart;             /* DRI interval, 0 = none */
} mjd_ctx_t;

/* Decoded 8-bit component planes (padded to whole MCUs). */
static mjd_u8 g_mjd_plane[MJD_MAXCOMP][MJD_MAX_W * MJD_MAX_H];
static int    g_mjd_pw[MJD_MAXCOMP], g_mjd_ph[MJD_MAXCOMP];

static int mjd_build_huff(mjd_huff_t *h, const mjd_u8 bits[16], const mjd_u8 *vals, int nvals)
{
    int code = 0, k = 0;
    int huffsize[257], huffcode[257];
    int p = 0;
    for (int l = 1; l <= 16; l++)
        for (int i = 0; i < bits[l - 1]; i++) huffsize[p++] = l;
    huffsize[p] = 0;
    int si = huffsize[0]; p = 0;
    while (huffsize[p]) {
        while (huffsize[p] == si) huffcode[p++] = code++;
        code <<= 1; si++;
    }
    p = 0;
    for (int l = 1; l <= 16; l++) {
        if (bits[l - 1]) {
            h->valptr[l]  = p;
            h->mincode[l] = huffcode[p];
            p += bits[l - 1];
            h->maxcode[l] = huffcode[p - 1];
        } else {
            h->maxcode[l] = -1;
        }
    }
    h->maxcode[17] = -1;
    (void)k;
    h->nvals = nvals;
    for (int i = 0; i < nvals; i++) h->vals[i] = vals[i];
    return 0;
}

static int mjd_fill_bit(mjd_bits_t *b)
{
    if (b->marker || b->p >= b->end) { b->bitbuf = (b->bitbuf << 8); b->bitcnt += 8; return 0; }
    mjd_u8 c = *b->p++;
    if (c == 0xffu) {
        mjd_u8 c2 = (b->p < b->end) ? *b->p : 0xd9u;
        if (c2 == 0x00u) { b->p++; }                 /* stuffed 0xFF */
        else { b->marker = c2; c = 0xffu; b->p++; }   /* real marker -> feed 0xFF then pad */
    }
    b->bitbuf = (b->bitbuf << 8) | c;
    b->bitcnt += 8;
    return 0;
}

static int mjd_getbit(mjd_bits_t *b)
{
    if (b->bitcnt == 0) mjd_fill_bit(b);
    b->bitcnt--;
    return (int)((b->bitbuf >> b->bitcnt) & 1u);
}

static int mjd_getbits(mjd_bits_t *b, int n)
{
    int v = 0;
    while (n--) v = (v << 1) | mjd_getbit(b);
    return v;
}

static int mjd_receive_extend(mjd_bits_t *b, int s)
{
    if (s == 0) return 0;
    int v = mjd_getbits(b, s);
    if (v < (1 << (s - 1))) v -= (1 << s) - 1;
    return v;
}

static int mjd_decode_huff(mjd_bits_t *b, const mjd_huff_t *h)
{
    int code = mjd_getbit(b);
    int l = 1;
    while (code > h->maxcode[l]) {
        code = (code << 1) | mjd_getbit(b);
        if (++l > 16) return 0;
    }
    int idx = h->valptr[l] + (code - h->mincode[l]);
    if (idx < 0 || idx >= h->nvals) return 0;
    return h->vals[idx];
}

/* ---- Integer separable IDCT, constants (int)(c*4096+0.5) --------------- */
#define MJD_IDCT_1D(s0,s1,s2,s3,s4,s5,s6,s7)      \
    p2 = s2; p3 = s6;                             \
    p1 = (p2 + p3) * 2217;                         \
    t2 = p1 + p3 * -7568;                          \
    t3 = p1 + p2 * 3135;                           \
    p2 = s0; p3 = s4;                              \
    t0 = (p2 + p3) * 4096;                         \
    t1 = (p2 - p3) * 4096;                         \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2; \
    t0 = s7; t1 = s5; t2 = s3; t3 = s1;            \
    p3 = t0 + t2; p4 = t1 + t3;                    \
    p1 = t0 + t3; p2 = t1 + t2;                    \
    p5 = (p3 + p4) * 4816;                         \
    t0 = t0 * 1223; t1 = t1 * 8410; t2 = t2 * 12586; t3 = t3 * 6149; \
    p1 = p5 + p1 * -3686;                          \
    p2 = p5 + p2 * -10497;                         \
    p3 = p3 * -8035;                               \
    p4 = p4 * -1597;                               \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

static void mjd_idct8(mjd_s32 *blk)
{
    mjd_s32 p1, p2, p3, p4, p5, t0, t1, t2, t3, x0, x1, x2, x3;
    for (int i = 0; i < 8; i++) {
        mjd_s32 *s = blk + i * 8;
        MJD_IDCT_1D(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7])
        x0 += 512; x1 += 512; x2 += 512; x3 += 512;
        s[0] = (x0 + t3) >> 10; s[7] = (x0 - t3) >> 10;
        s[1] = (x1 + t2) >> 10; s[6] = (x1 - t2) >> 10;
        s[2] = (x2 + t1) >> 10; s[5] = (x2 - t1) >> 10;
        s[3] = (x3 + t0) >> 10; s[4] = (x3 - t0) >> 10;
    }
    for (int i = 0; i < 8; i++) {
        mjd_s32 *s = blk + i;
        MJD_IDCT_1D(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56])
        x0 += 65536 + (128 << 17); x1 += 65536 + (128 << 17);
        x2 += 65536 + (128 << 17); x3 += 65536 + (128 << 17);
        s[0]  = (x0 + t3) >> 17; s[56] = (x0 - t3) >> 17;
        s[8]  = (x1 + t2) >> 17; s[48] = (x1 - t2) >> 17;
        s[16] = (x2 + t1) >> 17; s[40] = (x2 - t1) >> 17;
        s[24] = (x3 + t0) >> 17; s[32] = (x3 - t0) >> 17;
    }
}

static mjd_u8 mjd_clamp8(mjd_s32 v) { return v < 0 ? 0 : (v > 255 ? 255 : (mjd_u8)v); }

/* read a 16-bit big-endian length/value */
static int mjd_be16(const mjd_u8 *p) { return (p[0] << 8) | p[1]; }

/* Decode one baseline JPEG into the component planes. Returns 0 on success. */
static int mjd_parse(mjd_ctx_t *c, const mjd_u8 *jpg, mjd_u32 len)
{
    const mjd_u8 *p = jpg, *end = jpg + len;
    if (len < 4 || p[0] != 0xff || p[1] != 0xd8) return -1;  /* SOI */
    p += 2;
    c->restart = 0;
    for (int i = 0; i < MJD_MAXCOMP; i++) c->comp[i].dcpred = 0;
    while (p + 2 <= end) {
        if (p[0] != 0xff) { p++; continue; }
        mjd_u8 m = p[1]; p += 2;
        if (m == 0xd9) return -2;                 /* EOI before SOS */
        if (m == 0x01 || (m >= 0xd0 && m <= 0xd7)) continue;  /* standalone */
        if (p + 2 > end) return -3;
        int seg = mjd_be16(p);
        const mjd_u8 *q = p + 2, *segend = p + seg;
        if (segend > end) return -3;
        switch (m) {
        case 0xdb:                                /* DQT */
            while (q < segend) {
                int pq = (q[0] >> 4) & 15, tq = q[0] & 15; q++;
                if (tq > 3) return -4;
                for (int i = 0; i < 64; i++) {
                    int v = pq ? mjd_be16(q) : q[0];
                    q += pq ? 2 : 1;
                    c->qt[tq][MJD_DEZIG[i]] = (mjd_u16)v;
                }
            }
            break;
        case 0xc0:                                /* SOF0 baseline */
            c->height = mjd_be16(q + 1);
            c->width  = mjd_be16(q + 3);
            c->ncomp  = q[5];
            if (c->ncomp > MJD_MAXCOMP) return -5;
            for (int i = 0; i < c->ncomp; i++) {
                const mjd_u8 *cc = q + 6 + i * 3;
                c->comp[i].id = cc[0];
                c->comp[i].h  = (cc[1] >> 4) & 15;
                c->comp[i].v  = cc[1] & 15;
                c->comp[i].tq = cc[2];
            }
            break;
        case 0xc4: {                              /* DHT */
            while (q < segend) {
                int tc = (q[0] >> 4) & 15, th = q[0] & 15; q++;
                mjd_u8 bits[16]; int tot = 0;
                for (int i = 0; i < 16; i++) { bits[i] = q[i]; tot += q[i]; }
                q += 16;
                if (th > 3) return -6;
                if (tc) mjd_build_huff(&c->hac[th], bits, q, tot);
                else    mjd_build_huff(&c->hdc[th], bits, q, tot);
                q += tot;
            }
            break;
        }
        case 0xdd:                                /* DRI */
            c->restart = mjd_be16(q);
            break;
        case 0xda: {                              /* SOS -> entropy data follows */
            int ns = q[0]; const mjd_u8 *s = q + 1;
            for (int i = 0; i < ns; i++) {
                int cid = s[0], tdta = s[1]; s += 2;
                for (int k = 0; k < c->ncomp; k++) if (c->comp[k].id == cid) {
                    c->comp[k].td = (tdta >> 4) & 15;
                    c->comp[k].ta = tdta & 15;
                }
            }
            return (int)(segend - jpg);           /* offset of entropy data */
        }
        default: break;                           /* skip APPn/COM/etc. */
        }
        p = segend;
    }
    return -7;
}

/* Decode a full baseline 4:2:0/4:4:4 frame into g_mjd_plane. 0 on success. */
static int mjd_decode_planes(mjd_ctx_t *c, const mjd_u8 *jpg, mjd_u32 len, int data_off)
{
    c->hmax = c->vmax = 1;
    for (int i = 0; i < c->ncomp; i++) {
        if (c->comp[i].h > c->hmax) c->hmax = c->comp[i].h;
        if (c->comp[i].v > c->vmax) c->vmax = c->comp[i].v;
    }
    int mcux = (c->width  + 8 * c->hmax - 1) / (8 * c->hmax);
    int mcuy = (c->height + 8 * c->vmax - 1) / (8 * c->vmax);
    for (int i = 0; i < c->ncomp; i++) {
        g_mjd_pw[i] = mcux * c->comp[i].h * 8;
        g_mjd_ph[i] = mcuy * c->comp[i].v * 8;
        if (g_mjd_pw[i] * g_mjd_ph[i] > MJD_MAX_W * MJD_MAX_H) return -10;
        c->comp[i].dcpred = 0;
    }

    mjd_bits_t b; b.p = jpg + data_off; b.end = jpg + len;
    b.bitbuf = 0; b.bitcnt = 0; b.marker = 0;

    int rst = c->restart, mcu_cnt = 0;
    for (int my = 0; my < mcuy; my++) {
        for (int mx = 0; mx < mcux; mx++) {
            for (int ci = 0; ci < c->ncomp; ci++) {
                mjd_comp_t *cp = &c->comp[ci];
                for (int by = 0; by < cp->v; by++) {
                    for (int bx = 0; bx < cp->h; bx++) {
                        mjd_s32 blk[64];
                        for (int i = 0; i < 64; i++) blk[i] = 0;
                        const mjd_huff_t *hd = &c->hdc[cp->td];
                        const mjd_huff_t *ha = &c->hac[cp->ta];
                        const mjd_u16 *qt = c->qt[cp->tq];
                        int t = mjd_decode_huff(&b, hd);
                        int diff = mjd_receive_extend(&b, t);
                        cp->dcpred += diff;
                        blk[0] = cp->dcpred * qt[0];
                        int k = 1;
                        while (k < 64) {
                            int rs = mjd_decode_huff(&b, ha);
                            int r = rs >> 4, s2 = rs & 15;
                            if (s2 == 0) { if (r == 15) { k += 16; continue; } break; }
                            k += r;
                            if (k > 63) break;
                            int nat = MJD_DEZIG[k];
                            blk[nat] = mjd_receive_extend(&b, s2) * qt[nat];
                            k++;
                        }
                        mjd_idct8(blk);
                        int px0 = (mx * cp->h + bx) * 8;
                        int py0 = (my * cp->v + by) * 8;
                        mjd_u8 *pl = g_mjd_plane[ci];
                        int pw = g_mjd_pw[ci];
                        for (int yy = 0; yy < 8; yy++) {
                            mjd_u8 *dst = pl + (py0 + yy) * pw + px0;
                            mjd_s32 *srow = blk + yy * 8;
                            for (int xx = 0; xx < 8; xx++) dst[xx] = mjd_clamp8(srow[xx]);
                        }
                    }
                }
            }
            if (rst && ++mcu_cnt == rst && !(my == mcuy - 1 && mx == mcux - 1)) {
                mcu_cnt = 0;
                /* align to byte, consume RSTn marker, reset DC predictors */
                b.bitcnt = 0;
                if (b.marker >= 0xd0 && b.marker <= 0xd7) b.marker = 0;
                for (int i = 0; i < c->ncomp; i++) c->comp[i].dcpred = 0;
            }
        }
    }
    return 0;
}

/* Full decode: standard baseline JPEG -> ARGB8888 (0xff000000 | rgb), out_w x out_h.
 * Fails (-1) if the frame's dimensions do not match out_w x out_h. */
static int mjd_decode(const mjd_u8 *jpg, mjd_u32 len, mjd_u32 *argb, int out_w, int out_h)
{
    static mjd_ctx_t c;
    int off = mjd_parse(&c, jpg, len);
    if (off < 0) return off;
    if (c.width != out_w || c.height != out_h) return -1;
    if (mjd_decode_planes(&c, jpg, len, off) != 0) return -11;

    /* assume comp[0]=Y, comp[1]=Cb, comp[2]=Cr (JFIF order) */
    const mjd_u8 *yp = g_mjd_plane[0];
    int ypw = g_mjd_pw[0];
    int gray = (c.ncomp < 3);
    const mjd_u8 *up = gray ? yp : g_mjd_plane[1];
    const mjd_u8 *vp = gray ? yp : g_mjd_plane[2];
    int upw = gray ? ypw : g_mjd_pw[1];
    int vpw = gray ? ypw : g_mjd_pw[2];
    int uhs = gray ? 1 : c.hmax / c.comp[1].h, uvs = gray ? 1 : c.vmax / c.comp[1].v;
    int vhs = gray ? 1 : c.hmax / c.comp[2].h, vvs = gray ? 1 : c.vmax / c.comp[2].v;

    for (int y = 0; y < out_h; y++) {
        const mjd_u8 *yr = yp + y * ypw;
        const mjd_u8 *ur = up + (y / uvs) * upw;
        const mjd_u8 *vr = vp + (y / vvs) * vpw;
        mjd_u32 *dst = argb + y * out_w;
        for (int x = 0; x < out_w; x++) {
            int Y = yr[x];
            int cb = gray ? 128 : ur[x / uhs];
            int cr = gray ? 128 : vr[x / vhs];
            int d = cb - 128, e = cr - 128;
            int R = Y + ((91881 * e) >> 16);
            int G = Y - ((22554 * d + 46802 * e) >> 16);
            int B = Y + ((116130 * d) >> 16);
            dst[x] = 0xff000000u | ((mjd_u32)mjd_clamp8(R) << 16) |
                     ((mjd_u32)mjd_clamp8(G) << 8) | (mjd_u32)mjd_clamp8(B);
        }
    }
    return 0;
}

#endif /* AG3N_DVR_MJDEC_H */
