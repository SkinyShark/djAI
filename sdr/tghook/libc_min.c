// SPDX-License-Identifier: AGPL-3.0-or-later
/* The few C library functions tghook/mrc4.c and iqlp.c call, for the daemon's -nostdlib build. */
#include <stddef.h>
void *memcpy(void *d, const void *s, size_t n) { unsigned char *o = d; const unsigned char *i = s; while (n--) *o++ = *i++; return d; }
void *memset(void *d, int c, size_t n) { unsigned char *o = d; while (n--) *o++ = (unsigned char)c; return d; }
void *memmove(void *d, const void *s, size_t n) {
    unsigned char *o = d; const unsigned char *i = s;
    if (o < i) while (n--) *o++ = *i++; else { o += n; i += n; while (n--) *--o = *--i; }
    return d;
}
float sqrtf(float x) { float r; __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x)); return r; }
float fabsf(float x) { float r; __asm__("fabs %s0, %s1" : "=w"(r) : "w"(x)); return r; }
float fmaxf(float a, float b) { return a > b ? a : b; }
float fminf(float a, float b) { return a < b ? a : b; }
long lrintf(float x) { long r; __asm__("fcvtns %0, %s1" : "=r"(r) : "w"(x)); return r; }
int abs(int x) { return x < 0 ? -x : x; }
