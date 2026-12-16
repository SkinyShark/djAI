// SPDX-License-Identifier: AGPL-3.0-or-later
/* A low-pass on a combined complex stream before its phase is taken (setting channel_filter). The picture's FM fills
 * about +-5 MHz of the 15.36 MS/s stream; the noise beyond it goes into the phase too, and with it clicks. Any combiner
 * can feed it: it writes I and Q as int16 into iqlp_i/iqlp_q, and gets IQP_FMT_PHASE8 bytes 3 samples late. */
#ifndef ANALOG_IQLP_H
#define ANALOG_IQLP_H
#include <stdint.h>

#define IQLP_MAX 8192           /* samples a call */
typedef struct { int16_t i[8 + IQLP_MAX], q[8 + IQLP_MAX]; int have; } iqlp_t;   /* the previous call's last 8 first */

void iqlp_reset(iqlp_t *s);
static inline int16_t *iqlp_i(iqlp_t *s) { return s->i + 8; }
static inline int16_t *iqlp_q(iqlp_t *s) { return s->q + 8; }
/* the n samples written there (n <= IQLP_MAX) into n phase bytes, each that of the sample 3 before */
void iqlp_phase(iqlp_t *s, int n, const uint8_t *lut, uint8_t *ph);
#endif
