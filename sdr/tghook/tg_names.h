/* The view's decoder beside the daemon's own one of the same origin: its entry points under other names */
#define fm_cvbs_init                tgv_cvbs_init
#define fm_cvbs_process_i16         tgv_cvbs_process_i16
#define fm_cvbs_process_i16_strided tgv_cvbs_process_i16_strided
#define fm_cvbs_process_phase8      tgv_cvbs_process_phase8
#define fm_cvbs_skip                tgv_cvbs_skip
/* As the view builds them: the decoder's picture in YUV, scaled by picture.c, at twice the daemon canvas (640 x 360; its groups of 16 need an upscale) */
#define CVBS_OUT_YUV
#define PIC_W 1280
#define PIC_H 720
