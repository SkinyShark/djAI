// SPDX-License-Identifier: AGPL-3.0-or-later
/* Is there video on the channel? Decided once a second for analog.status: "No video signal" stands on the screen while
 * video_next() says no. */
#ifndef ANALOG_VIDEO_H
#define ANALOG_VIDEO_H
#include <stdint.h>

/* As in an FM squelch: how many of the steps from sample to sample are longer than the video's
 * deviation allows (3.8 MHz). The line syncs cannot tell, the decoder finds about 200 a field in plain noise.
 * A recording with noise added in the receiver's 10 MHz: 0 % for a good picture, 7 % at 3 dB, 13 % at
 * 0 dB, where shapes can still be made out, 19 % at -3 dB, hardly anything; 28 % for noise alone. */
#define NOISE_CLEAR 8           /* %, at most, with the line syncs */
#define NOISE_ONLY  17
static inline unsigned noise_steps(const uint8_t *ph, int n)
{
    unsigned k = 0;
    for (int i = 1; i < n; i++) k += (uint8_t)(ph[i] - ph[i - 1] + 64) > 128;
    return k;
}

/* The share of lines with their sync on time that is enough for a picture. A transmitter that deviates far or is off the
 * channel measures as noisy at any signal level, its lines stay. Offline, 2026-12-12: 8 % at most in noise and on a bare
 * carrier; recordings at the edge of range 80 to 95 %. With real noise added they fall under 50 % from 6 to 9 % noise:
 * there the notice stays. A lower limit clears it, but at the edge of range it then comes and goes more often. */
#define LINES_VIDEO 50          /* % */

typedef struct { int video, none, seen; } video_t;
#define VIDEO_INIT { .video = 1 }

/* What a second was like */
typedef struct {
    unsigned fields, clear;     /* fields, and those under NOISE_CLEAR with their line syncs */
    unsigned noise;             /* %, as above */
    unsigned syncs;             /* line syncs a field */
    unsigned on_time;           /* %, lines whose sync came one line after the last (hsync_on_time) */
} video_second_t;

/* locking: the first second. It is asked about in quarters, too short to go by the lines, and says nothing against a
 * picture */
static inline int video_lines(const video_second_t *s, int locking) { return !locking && s->on_time >= LINES_VIDEO; }

/* The same for one second alone, for who asks whether a picture is on air now */
static inline int video_link(const video_second_t *s, int locking) { return s->clear * 2 > s->fields || video_lines(s, locking); }

static inline int video_next(video_t *v, const video_second_t *s, int locking)
{
    const int kept = video_lines(s, locking);
    v->seen = kept ? v->seen + 1 : 0;
    /* no noise and no lines either: a carrier without video, or the receiver's own offset */
    v->none = !locking && !kept && (s->noise >= NOISE_ONLY || s->syncs < 60) ? v->none + 1 : 0;
    if (v->none >= 2) v->video = 0;
    /* the noise alone goes up and down while the gain finds its place. Two seconds of lines, as for none: at the edge of
     * range the notice must not flicker */
    else if (s->clear * 4 > s->fields || v->seen >= 2) v->video = 1;
    return v->video;
}
#endif
