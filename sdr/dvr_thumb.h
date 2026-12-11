/*
 * dvr_thumb.h - preview thumbnails for the in-goggles recordings gallery.
 *
 * The SDR daemon decodes one frame of every AnalG3N_NNNN.avi clip, box-filters it down
 * to THM_W x THM_H and stores it as <state dir>/thumbs/NNNN.thm. The analog-menu mod
 * reads these files and draws them in its recordings grid.
 *
 * File layout (little endian), THM_BYTES in total:
 *    0  'T' 'H' 'M' '1'
 *    4  u16 width, u16 height
 *    8  u32 size of the clip file in bytes (low 32 bit) - tells a stale thumbnail apart
 *   12  u32 clip duration in milliseconds (0 = unknown, e.g. still recording)
 *   16  width * height pixels, RGB565
 *
 * Freestanding: no libc, plain C types only.
 */
#ifndef DVR_THUMB_H
#define DVR_THUMB_H

#define THM_W     240
#define THM_H     135
#define THM_HDR   16
#define THM_BYTES (THM_HDR + THM_W * THM_H * 2)

static void thm_le32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)v;         p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

static unsigned int thm_rd32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* 1 if hdr is a thumbnail header of the current format made for a clip of clip_bytes. */
static int thm_header_matches(const unsigned char *hdr, unsigned int clip_bytes)
{
    return hdr[0] == 'T' && hdr[1] == 'H' && hdr[2] == 'M' && hdr[3] == '1' &&
           (hdr[4] | (hdr[5] << 8)) == THM_W && (hdr[6] | (hdr[7] << 8)) == THM_H &&
           thm_rd32(hdr + 8) == clip_bytes;
}

/* Box-filter an ARGB8888 frame (sw x sh, sw >= THM_W, sh >= THM_H) into out[THM_BYTES]. */
static void thm_pack(unsigned char *out, const unsigned int *argb, int sw, int sh,
                     unsigned int clip_bytes, unsigned int dur_ms)
{
    out[0] = 'T'; out[1] = 'H'; out[2] = 'M'; out[3] = '1';
    out[4] = (unsigned char)(THM_W & 0xff); out[5] = (unsigned char)(THM_W >> 8);
    out[6] = (unsigned char)(THM_H & 0xff); out[7] = (unsigned char)(THM_H >> 8);
    thm_le32(out + 8, clip_bytes);
    thm_le32(out + 12, dur_ms);
    unsigned char *o = out + THM_HDR;
    for (int oy = 0; oy < THM_H; oy++) {
        int sy0 = oy * sh / THM_H, sy1 = (oy + 1) * sh / THM_H;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int ox = 0; ox < THM_W; ox++) {
            int sx0 = ox * sw / THM_W, sx1 = (ox + 1) * sw / THM_W;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned int r = 0, g = 0, b = 0, n = 0;
            for (int y = sy0; y < sy1; y++) {
                const unsigned int *row = argb + y * sw;
                for (int x = sx0; x < sx1; x++) {
                    unsigned int p = row[x];
                    r += (p >> 16) & 0xffu; g += (p >> 8) & 0xffu; b += p & 0xffu;
                    n++;
                }
            }
            r /= n; g /= n; b /= n;
            unsigned int v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
            *o++ = (unsigned char)v;
            *o++ = (unsigned char)(v >> 8);
        }
    }
}

#endif /* DVR_THUMB_H */
