// SPDX-License-Identifier: AGPL-3.0-or-later
#include "offset.h"
#include <math.h>
#include <string.h>

/* With an offset d (signal = 1) the phase p reads p + Im(d e^-jp), nearly. Its third difference h is
 * small for the video itself away from edges, and the rest follows g, the third difference of e^-jp:
 * least squares over h = Im(d g). */
#define EDGE 14                         /* change of frequency over 3 samples that counts as an edge */
#define RUN 64                          /* looks at every second run of this many samples */

static float g_cos[256], g_sin[256];

static void tables(void) {
    for (int i = 0; i < 256; i++) {
        g_cos[i] = (float)cos(2 * M_PI * i / 256);
        g_sin[i] = (float)sin(2 * M_PI * i / 256);
    }
}

/* Adds a block's sums to S (aa, bb, ab, ha, hb) */
static void sums(const uint8_t *p, int n, float S5[5]) {
    float aa = S5[0], bb = S5[1], ab = S5[2], ha = S5[3], hb = S5[4];
    for (; n >= RUN + 3; n -= 2 * RUN, p += 2 * RUN) {
        float c[RUN + 3], s[RUN + 3], h[RUN], S[5][4] = { { 0 } };
        int8_t v[RUN + 2];
        for (int i = 0; i < RUN + 3; i++) { c[i] = g_cos[p[i]]; s[i] = g_sin[p[i]]; }
        for (int i = 0; i < RUN + 2; i++) v[i] = (int8_t)(uint8_t)(p[i + 1] - p[i]);
        int32_t ok[RUN];
        for (int i = 0; i < RUN; i++) {
            const int e = v[i + 2] - v[i];
            ok[i] = e <= EDGE && e >= -EDGE;
            h[i] = (float)(v[i + 2] - 2 * v[i + 1] + v[i]);
        }
        for (int i = 0; i < RUN; i += 4)
            for (int k = 0; k < 4; k++) {
                const int j = i + k;
                const float w = (float)ok[j];
                const float A = -(s[j + 3] - s[j] - 3 * (s[j + 2] - s[j + 1])) * w;         /* Im g */
                const float B = (c[j + 3] - c[j] - 3 * (c[j + 2] - c[j + 1])) * w;          /* Re g */
                S[0][k] += A * A; S[1][k] += B * B; S[2][k] += A * B; S[3][k] += h[j] * A; S[4][k] += h[j] * B;
            }
        aa += S[0][0] + S[0][1] + S[0][2] + S[0][3];
        bb += S[1][0] + S[1][1] + S[1][2] + S[1][3];
        ab += S[2][0] + S[2][1] + S[2][2] + S[2][3];
        ha += S[3][0] + S[3][1] + S[3][2] + S[3][3];
        hb += S[4][0] + S[4][1] + S[4][2] + S[4][3];
    }
    S5[0] = aa; S5[1] = bb; S5[2] = ab; S5[3] = ha; S5[4] = hb;
}

static int solve(const float S5[5], float *re, float *im) {
    const float aa = S5[0], bb = S5[1], ab = S5[2], ha = S5[3], hb = S5[4];
    const float det = aa * bb - ab * ab;
    if (det < 9.0f || det < 0.002f * (aa + bb) * (aa + bb)) return 0;       /* too little rotation to see an offset by */
    const float u = (float)(2 * M_PI / 256) / det;
    *re = (ha * bb - hb * ab) * u;
    *im = (hb * aa - ha * ab) * u;
    return 1;
}

#define EVERY 8                         /* blocks: the offset is measured in one of them, once it is known */
#define AWAY  470                       /* blocks after which an antenna's offset may be another one */

static void make_map(uint8_t map[256], float re, float im) {
    for (int i = 0; i < 256; i++) {
        const float x = im * g_cos[i] - re * g_sin[i], x2 = x * x;
        const float as = x * (1.0f + x2 * (0.16667f + x2 * (0.075f + x2 * 0.0446f)));       /* asin */
        map[i] = (uint8_t)(int)((float)i + 256.5f - as * (float)(256 / (2 * M_PI)));
    }
}

/* An offset is measured over at least MEASURE samples: one block, or blocks in a row of one antenna (four antennas
 * combined come in frames of 3966) */
#define MEASURE 8000
static struct { uint8_t map[256]; float re, im, s[5]; unsigned seen, block, last; int got, take; } A[4];

void offset_forget(int ant) {
    if (g_cos[0] == 0.0f) tables();
    A[ant].re = A[ant].im = 0;
    A[ant].seen = 0;
    A[ant].got = 0;
    make_map(A[ant].map, 0, 0);
}

void offset_regain(void) {
    for (int a = 0; a < 4; a++) if (A[a].seen > 1) A[a].seen = 1;
}

void offset_remove(uint8_t *ph, int n, int ant, int measure, float d[2]) {
    static unsigned now;
    float r, i;
    if (g_cos[0] == 0.0f) for (int a = 0; a < 4; a++) offset_forget(a);
    const uint8_t *map = A[ant].map;
    if (++now - A[ant].last > AWAY && A[ant].seen > 1) A[ant].seen = 1;
    A[ant].last = now;
    if (!measure) A[ant].got = 0;
    else {
        if (!A[ant].got) {
            A[ant].take = A[ant].seen < 16 || A[ant].block++ % EVERY == 0;
            memset(A[ant].s, 0, sizeof A[ant].s);
        }
        if (A[ant].take) sums(ph, n, A[ant].s);
        if ((A[ant].got += n) >= MEASURE) {
            A[ant].got = 0;
            if (A[ant].take && solve(A[ant].s, &r, &i) && r * r + i * i < 0.5f) {
                const float k = A[ant].seen < 16 ? 1.0f / (float)++A[ant].seen : 0.0625f;   /* settles in 8 ms */
                A[ant].re += k * (r - A[ant].re);
                A[ant].im += k * (i - A[ant].im);
                make_map(A[ant].map, A[ant].re, A[ant].im);
            }
        }
    }
    for (int k = 0; k < n; k++) ph[k] = map[ph[k]];
    d[0] = A[ant].re;
    d[1] = A[ant].im;
}
