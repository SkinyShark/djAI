/* Four receivers into one FM baseband: maximal ratio combining of the radio's 8-bit four-receiver records */
#ifndef X4COMB_H
#define X4COMB_H
#include <stdint.h>
#define X4_MAXN 8192                /* samples a call handles at once; longer blocks are split */
typedef struct {
    float dc_re[4], dc_im[4];       /* each receiver's DC, smoothed */
    float p[4];                     /* powers, smoothed over blocks */
    float c_re[4], c_im[4];         /* each one's correlation with the reference, smoothed */
    float w_re[4], w_im[4];         /* combining weights of the last block */
    int8_t hist[32];                /* the last 4 records of the block before, for the delays */
    int16_t y_re[X4_MAXN + 6], y_im[X4_MAXN + 6];   /* combined samples, 6 of the block before first */
    int16_t f_re[X4_MAXN], f_im[X4_MAXN];           /* the same low-passed */
    int16_t fprev_re, fprev_im;     /* last low-passed sample, for the discriminator */
    int   delay[4];                 /* samples each receiver is held back to line up with the others */
    int   ref;                      /* reference receiver */
    int   primed;                   /* blocks seen */
    uint32_t ref_changes;
} fm_cvbs_x4_t;
void fm_cvbs_x4_reset(fm_cvbs_x4_t *s);
uint32_t fm_cvbs_x4_to_bb(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb);
uint32_t fm_cvbs_x4_to_bb_plain(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int8_t *bb);   /* the same without NEON (tests) */
uint32_t fm_cvbs_x4_front(fm_cvbs_x4_t *s, const int8_t *rec, uint32_t n, int16_t *f_re, int16_t *f_im);
uint32_t fm_cvbs_x4_split(fm_cvbs_x4_t *s, const int8_t *iq, uint32_t n, int16_t *f_re, int16_t *f_im);
void fm_cvbs_x4_back(int16_t prev[2], int16_t *f_re, int16_t *f_im, uint32_t n, int8_t *bb);
#endif
