// SPDX-License-Identifier: AGPL-3.0-or-later
/* offset.c: the receiver's DC offset. Left in, it beats with the picture (fine ripples whose width
 * follows the brightness). Of the radio's own correction radio.c leaves the slow part on; what stays of the offset
 * after that is measured here and taken out of the phases. */
#ifndef ANALOG_OFFSET_H
#define ANALOG_OFFSET_H
#include <stdint.h>

#define OFFSET_BLOCK 8192               /* samples at most: a frame, 0.53 ms */

/* Corrects n phase bytes, and follows the offset on the way. d: the offset (I, Q) as a part of the
 * signal's amplitude. Each antenna has its own. With `measure` 0 (no picture, so noise) it only corrects by what it knows. */
void offset_remove(uint8_t *ph, int n, int ant, int measure, float d[2]);
void offset_forget(int ant);
/* The gain changed: the offset, as a part of the signal, is another one; each antenna learns it again quickly */
void offset_regain(void);
#endif
