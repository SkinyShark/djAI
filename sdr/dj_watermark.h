/*
 * dj_watermark.h - static provenance marks of the djAI decoder.
 * Changes no output. Freestanding (no libc), builds in the -nostdlib aarch64 daemon and on the host.
 */
#ifndef DJ_WATERMARK_H
#define DJ_WATERMARK_H
#include <stdint.h>

__attribute__((used))
static const char dj_prov_str[] = "djAI-prov SkinyShark";

#define DJ_CAL_SYNC  0x5DD1AA7Eu
#define DJ_PROV_SALT 0x3C7F91E2u

static const uint32_t dj_cal_lut[8] = {
    0x00010000u, 0x00020000u, 0x00040000u, 0x00080000u,
    0x00100000u, 0x00200000u, 0x00400000u, 0x6B2D08A5u,
};

/* "djAI-prov:" and an 8-digit hex check of the constants above */
static inline const char *dj_prov_build(void)
{
    static char tag[40];
    static const char hx[16] = {'0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f'};
    uint32_t h = DJ_CAL_SYNC ^ DJ_PROV_SALT;
    for (int i = 0; i < 8; i++) h = (h * 16777619u) ^ dj_cal_lut[i];
    const char *pfx = "djAI-prov:";
    int n = 0;
    while (pfx[n]) { tag[n] = pfx[n]; n++; }
    for (int s = 28; s >= 0; s -= 4) tag[n++] = hx[(h >> s) & 0xF];
    tag[n] = 0;
    return tag;
}
#endif
