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
/* for offset.c's tables: reduced to [-pi/4, pi/4], then the series */
static double ser_sin(double x) { const double x2 = x * x; return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72 * (1 - x2 / 110))))); }
static double ser_cos(double x) { const double x2 = x * x; return 1 - x2 / 2 * (1 - x2 / 12 * (1 - x2 / 30 * (1 - x2 / 56 * (1 - x2 / 90 * (1 - x2 / 132))))); }
static double quad(double x, int c)
{
    const double q = x / 1.5707963267948966;
    long k = (long)(q < 0 ? q - 0.5 : q + 0.5);
    const double r = x - (double)k * 1.5707963267948966;
    k = (k + c) & 3;
    return k == 0 ? ser_sin(r) : k == 1 ? ser_cos(r) : k == 2 ? -ser_sin(r) : -ser_cos(r);
}
double sin(double x) { return quad(x, 0); }
double cos(double x) { return quad(x, 1); }
/* for picture.c's tables */
double floor(double x) { double r; __asm__("frintm %d0, %d1" : "=w"(r) : "w"(x)); return r; }
long lround(double x) { long r; __asm__("fcvtas %0, %d1" : "=r"(r) : "w"(x)); return r; }
double fmax(double a, double b) { return a > b ? a : b; }
