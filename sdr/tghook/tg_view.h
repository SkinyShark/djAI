// SPDX-License-Identifier: AGPL-3.0-or-later
/* tg_view.c: phases of the four antennas combined to a picture, as the view's decode() and scaler() do it */
#ifndef TG_VIEW_H
#define TG_VIEW_H
#include <stdint.h>
void tgv_reset(void);
/* A block of phases (corrected in place), after `lost` missing samples; at each field's end `field` is called
 * with whether it was clear, once the field is handed to the scaler. Returns the fields ended. */
int tgv_block(uint8_t *ph, int n, uint32_t lost, int gain, void (*field)(int clear));
/* Scaler side: fields handed over and not yet scaled; scale the oldest into the picture (0: none waiting) */
unsigned tgv_waiting(void);
int tgv_scale(void);
/* The last scaled picture into a 640 x 360 ARGB canvas, rows [y0, y1); 4:3 in its middle 480 */
void tgv_blit(uint32_t *dst, int stride, int wide, int y0, int y1);
int tgv_pal(void);
int tgv_locked(void);
int tgv_color(void);
uint32_t tgv_hsyncs(void);
#endif
