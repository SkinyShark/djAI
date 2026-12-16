// SPDX-License-Identifier: AGPL-3.0-or-later
/* picture.c: a decoded field to the NV12 picture the video plane shows. The display has no
 * plane scaler (/proc/display/feature), so this is the scaler. */
#ifndef ANALOG_PICTURE_H
#define ANALOG_PICTURE_H
#include <stdint.h>

#define FIELD_W  640
#define FIELD_H  288            /* PAL; NTSC has 240 lines */
#ifndef PIC_W
#define PIC_W    1440           /* 4:3 on the 1920x1080 panel */
#define PIC_H    1080
#endif

/* One field as the decoder drew it, before scaling. */
typedef struct {
    int h;                      /* lines */
    int lower;                  /* its lines lie between (below) those of the other field */
    uint64_t t_us;              /* when its last samples arrived */
    uint8_t noise[FIELD_H];     /* per line, the decoder's line_noise */
    uint8_t y[FIELD_H][FIELD_W];
    uint8_t c[2][FIELD_H][FIELD_W / 2];     /* Cb, Cr */
} field_t;

/* Which field is it? The decoder measures where in a line the vertical sync began: at the start
 * of one or in its middle. One noisy measurement must not make the picture jump by a line, so
 * the pattern over the last fields decides (alternating, or always the same from cameras that
 * send no interlace). */
typedef struct { int alternating, constant; unsigned n; } parity_t;
int parity_next(parity_t *p, float vsync_line_fraction);

void picture_init(void);
/* Lines [line0, line1) of the decoder's picture (f->h is set) */
void field_lines_from_argb(field_t *f, const uint32_t *argb, int line0, int line1);

/* Less grain where the picture stands still: a line is mixed with what was shown of it one frame ago,
 * the more the more alike the two are over a few pixels. Where something moves nothing is mixed, and
 * it needs no later field, so it adds no delay.
 * Lines torn by a short burst (Wi-Fi: 5 to 15 lines) are replaced by those of one frame ago, as long as the
 * picture around them is clean and not more than HOLD_MAX times in a row: what comes in from a weak
 * transmitter is shown as it is, never held. With g_hold_lost, lines with nothing of the picture left (the signal gone) are
 * held too, however many, up to HOLD_MAX times. */
#define BURST_BEGIN 5           /* line_noise; bright spots and text stay below */
#define BURST_GOES_ON 3
#define BURST_LINES 32          /* torn lines, of the last few hundred, that are still bursts */
#define HOLD_MAX 2
#define LOST_NOISE 15           /* line_noise of a line that is noise from end to end */
typedef struct {
    int h;
    int burst, torn;                    /* the line before was torn; leaky count of them, in 1/256 */
    uint8_t held[2][FIELD_H];           /* times in a row; HOLD_MAX also while there is nothing to hold */
    uint8_t y[2][FIELD_H][FIELD_W], c[2][2][FIELD_H][FIELD_W / 2];      /* by field->lower */
} calm_t;
void field_calm(calm_t *m, field_t *f, int line0, int line1);
extern int g_calm;                      /* 0: no mixing with the frame before (the setting temporal_filter) */
extern int g_hold_lost;                 /* the setting hold_lost_lines */

/* The flight controller's OSD chip draws its text one line higher in every lower field, although the
 * field lies only half a line lower: scaled like the camera's picture, the text shakes by half a
 * line. So blocks with text in them (hard white next to black) are placed by the chip's rule.
 * Whether it applies is seen from the white pixels per line of successive fields. */
#define OSD_BLOCK 16
typedef struct { int16_t line; uint8_t w[4]; } row_tap_t;    /* the filter's top line but one, weights */
typedef struct {
    uint8_t across[3][FIELD_H][PIC_W];
    uint8_t text[FIELD_H][PIC_W / OSD_BLOCK];
    uint16_t white[2][FIELD_H];             /* per line: this field's and the one before */
    int h, lower, osd;                      /* osd > 0: the rule applies */
    int taps_h;                             /* field height the tables below are for */
    row_tap_t luma[2][PIC_H], text_taps[2][PIC_H], chroma[2][PIC_H / 2];  /* by lower */
    int16_t need[2][2][PIC_H / 2];          /* [lower][osd > 0][row / 2]: picture_ready's lowest line */
} scaler_t;                                 /* one per thread of use */
/* Before the field's first line */
void picture_begin(scaler_t *s, const field_t *f);
/* First across for the field's lines, then down for the picture's rows [row0, row1) (even numbers)
 * whose source lines (two above, two below) are done. Both can follow a field that is still
 * coming in. */
void picture_across(scaler_t *s, const field_t *f, int line0, int line1);
/* With the field's first `lines` lines there: the picture's rows before this one can be made (from: some are known to be) */
int picture_ready(const scaler_t *s, const field_t *f, int from, int lines);
void picture_down(const scaler_t *s, const field_t *f, uint8_t *y, uint8_t *uv, int stride, int row0, int row1);
#endif
