// SPDX-License-Identifier: AGPL-3.0-or-later
/* The receive gain followed inside the radio (hook.c), frame by frame (0.26 ms, or 0.53 with fewer than four antennas). A change written
 * straight to the radio chips is in the samples within two of them (measured 2026-12-12) and costs no picture, so the gain
 * need not be spared as in gain.h: down as soon as samples come near full scale, up again when the signal has been low for
 * longer than a fade lasts. One gain for all four: combining them and choosing the best take their noise to be equal.
 * Pure: the radio's registers are hook.c's, and test/fastgain_test.c runs it on the host. */
#ifndef ANALOG_FASTGAIN_H
#define ANALOG_FASTGAIN_H
#include <stdint.h>

#define FG_STEP_DB   2          /* a step of the radio's gain table */
#define FG_STEPS     44u        /* and how many it has: 0 the highest gain */
/* Peaks on the 16-bit scale: 2032 is an 8-bit sample's +127. A signal far too strong is limited in the radio chip before the
 * converter, and then peaks anywhere from 1600 up (2026-12-12): both limits are below that. */
#define FG_TOP       1536u      /* 6 dB down at once */
#define FG_HIGH      1408u      /* for FG_HIGH_N samples: a step down */
#define FG_LOW       896u       /* below: room for a step up (2 dB) and 1.9 dB for the level's own ripple. With 0.2 dB of it the gain
                                 * went to and fro 16 times a second on a still signal of one antenna (2026-12-12) */
#define FG_VERY_LOW  224u       /* two steps at a time */
#define FG_HIGH_N    30000u     /* samples: 2 ms */
#define FG_WAIT_N    250000u    /* 16 ms under FG_LOW before the first step up: a fade of a moving quad is shorter */
#define FG_UP_N      30000u     /* then one every 2 ms */
#define FG_HARD      4          /* one component in so many at FG_TOP, of all antennas looked at: 12 dB down at once */

typedef struct {
    int32_t  d;                 /* steps down from the gain the window was opened with */
    int32_t  min, max;          /* its limits */
    uint32_t high, low;         /* samples in a row */
} fastgain_t;

static inline void fastgain_init(fastgain_t *g, int32_t min, int32_t max)
{
    g->d = 0; g->min = min; g->max = max; g->high = 0u; g->low = 0u;
}

/* The peak to go by when only the best antennas are received: one that clips (antenna.h, over) is not chosen, so without
 * this the gain would stay where a weak one needs it, and the strong one shut out for good */
static inline uint32_t fastgain_peak(uint32_t peak, int over)
{
    return over && peak < FG_HIGH ? FG_HIGH : peak;
}

/* A frame of n samples wholly at the present gain: its peak, and of `looked` components `full` at FG_TOP or more. Returns the steps to
 * change by (positive: less gain), already in g->d */
static inline int32_t fastgain_frame(fastgain_t *g, uint32_t n, uint32_t peak, uint32_t full, uint32_t looked)
{
    int32_t by = 0;
    g->high = peak >= FG_HIGH ? g->high + n : 0u;
    g->low = peak < FG_LOW ? g->low + n : 0u;
    if (peak >= FG_TOP) by = full * FG_HARD > looked ? 6 : 3;
    else if (g->high >= FG_HIGH_N) by = 1;
    else if (g->low >= FG_WAIT_N + FG_UP_N) { by = peak < FG_VERY_LOW ? -2 : -1; g->low = FG_WAIT_N; }
    if (by > 0) g->high = 0u;
    if (g->d + by > g->max) by = g->max - g->d;
    if (g->d + by < g->min) by = g->min - g->d;
    g->d += by;
    return by;
}
#endif
