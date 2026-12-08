/* Host unit test for freestanding MJPEG-in-AVI Analog DVR encoder (sdr/dvr_mjpeg.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "dvr_mjpeg.h"

int main(int argc, char **argv)
{
    const char *out_jpg = (argc > 1) ? argv[1] : NULL;
    dvr_u32 *fb = calloc(DVR_W * DVR_H, sizeof(dvr_u32));
    dvr_u8  *jpg = malloc(DVR_JPEG_CAP);
    assert(fb && jpg);

    /* Colorful SMPTE-like test bars + gradient */
    static const dvr_u32 bars[8] = {
        0xFFEBEBEBu, 0xFFEBEB10u, 0xFF10EBEBu, 0xFF10EB10u,
        0xFFEB10EBu, 0xFFEB1010u, 0xFF1010EBu, 0xFF101010u
    };
    for (dvr_u32 y = 0; y < DVR_H; y++) {
        for (dvr_u32 x = 0; x < DVR_W; x++) {
            if (y < 260u) {
                fb[y * DVR_W + x] = bars[(x * 8u) / DVR_W];
            } else {
                dvr_u32 g = (x * 255u) / (DVR_W - 1u);
                fb[y * DVR_W + x] = 0xFF000000u | (g << 16) | (g << 8) | g;
            }
        }
    }

    dvr_u32 sz = dvr_encode_jpeg_argb(fb, DVR_W, DVR_H, jpg, DVR_JPEG_CAP);
    assert(sz > 2000u && sz < DVR_JPEG_CAP);
    assert(jpg[0] == 0xffu && jpg[1] == 0xd8u);                 /* SOI */
    assert(jpg[sz - 2u] == 0xffu && jpg[sz - 1u] == 0xd9u);     /* EOI */

    if (out_jpg) {
        FILE *f = fopen(out_jpg, "wb");
        assert(f != NULL);
        fwrite(jpg, 1, sz, f);
        fclose(f);
    }

    /* Validate 240-byte RIFF/AVI header */
    dvr_u8 hdr[DVR_AVI_HDR_SIZE];
    dvr_u32 padded = (sz + 1u) & ~1u;
    dvr_u32 movi_bytes = 8u + padded;
    dvr_u32 idx1_bytes = 8u + 16u;
    dvr_build_avi_header(hdr, DVR_W, DVR_H, 40u, 1u, movi_bytes, idx1_bytes);
    assert(memcmp(hdr + 0, "RIFF", 4) == 0);
    assert(memcmp(hdr + 8, "AVI ", 4) == 0);
    assert(memcmp(hdr + 24, "avih", 4) == 0);
    assert(memcmp(hdr + 100, "strh", 4) == 0);
    assert(memcmp(hdr + 112, "MJPG", 4) == 0);
    assert(memcmp(hdr + 164, "strf", 4) == 0);
    assert(memcmp(hdr + 228, "LIST", 4) == 0);
    assert(memcmp(hdr + 236, "movi", 4) == 0);

    free(jpg);
    free(fb);
    printf("test_dvr_mjpeg: OK (640x360 JPEG=%u bytes, AVI header=240 bytes)\n", sz);
    return 0;
}
