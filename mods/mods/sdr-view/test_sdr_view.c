/* Host unit test for mod_sdr_view (header validation, 2x/3x blits, popup parser & renderer). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#define ODJI_SDR_VIEW_TEST
#include "sdr_view.c"

static void dump_ppm(const char *path, const uint32_t *fb, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3u);
    if (!row) { fclose(f); return; }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t p = fb[(size_t)y * (size_t)w + x];
            row[x * 3 + 0] = (uint8_t)((p >> 16) & 0xffu);
            row[x * 3 + 1] = (uint8_t)((p >> 8)  & 0xffu);
            row[x * 3 + 2] = (uint8_t)(p & 0xffu);
        }
        fwrite(row, 1, (size_t)w * 3u, f);
    }
    free(row);
    fclose(f);
}

int main(int argc, char **argv)
{
    sv_canvas_hdr_t h;
    memset(&h, 0, sizeof h);
    h.magic = SV_CANVAS_MAGIC;
    h.w = SV_CANVAS_W;
    h.h = SV_CANVAS_H;
    h.mode = 1;
    size_t full_sz = sizeof(h) + (size_t)SV_CANVAS_W * SV_CANVAS_H * 4u;
    assert(sv_validate_canvas(&h, full_sz) == 1);
    assert(sv_validate_canvas(&h, full_sz - 4) == 0);
    h.magic = 0x12345678u;
    assert(sv_validate_canvas(&h, full_sz) == 0);

    uint32_t *fb = (uint32_t *)calloc((size_t)SV_FRAME_W * SV_FRAME_H, 4u);
    uint32_t *src = (uint32_t *)calloc((size_t)SV_CANVAS_W * SV_CANVAS_H, 4u);
    assert(fb && src);
    src[0] = 0xff112233u;
    src[SV_CANVAS_W * SV_CANVAS_H - 1] = 0xffaabbccu;

    /* 2x centered blit */
    sv_blit_2x_centered(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    assert(fb[178 * SV_FRAME_W + 320] == 0xff2fd3c8u);
    assert(fb[180 * SV_FRAME_W + 320] == 0xff112233u);
    assert(fb[181 * SV_FRAME_W + 321] == 0xff112233u);
    assert(fb[899 * SV_FRAME_W + 1599] == 0xffaabbccu);
    assert(fb[0] == 0u);

    /* 3x full-screen blit (640x360 -> 1920x1080) */
    memset(fb, 0, (size_t)SV_FRAME_W * SV_FRAME_H * 4u);
    sv_blit_3x_fullscreen(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    assert(fb[0 * SV_FRAME_W + 0] == 0xff112233u);
    assert(fb[2 * SV_FRAME_W + 2] == 0xff112233u);
    assert(fb[3 * SV_FRAME_W + 3] == 0u);
    assert(fb[1079 * SV_FRAME_W + 1919] == 0xffaabbccu);
    assert(fb[1077 * SV_FRAME_W + 1917] == 0xffaabbccu);

    /* 3x direct dirty-band rolling half-field blit (top [0..180) + bottom [180..360) == full!) */
    uint32_t *fb_band = (uint32_t *)calloc((size_t)SV_FRAME_W * SV_FRAME_H, 4u);
    assert(fb_band);
    for (int y = 0; y < (int)SV_CANVAS_H; y++) {
        for (int x = 0; x < (int)SV_CANVAS_W; x++) {
            int is_bar = (y >= 16 && (x < 80 || x >= 560));
            src[(size_t)y * SV_CANVAS_W + (size_t)x] = is_bar ? 0xff000000u : (0xff000000u | ((uint32_t)(y * 131 + x * 7) & 0x00ffffffu));
        }
    }
    sv_blit_3x_fullscreen(fb, SV_FRAME_W, SV_FRAME_H, src, (int)SV_CANVAS_W, (int)SV_CANVAS_H);
    uint32_t *surfs[1] = { fb_band };
    sv_blit_3x_direct_rows(surfs, 1, src, 0, 180, 0, 1);
    sv_blit_3x_direct_rows(surfs, 1, src, 180, 360, 0, 1);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);
    /* 4:3 pillarbox-skip pass must leave pillarboxes untouched & match active region bit-exact */
    sv_blit_3x_direct_rows(surfs, 1, src, 0, 180, 1, 0);
    sv_blit_3x_direct_rows(surfs, 1, src, 180, 360, 1, 0);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);

    /* 4-strip quarter-field direct dirty-band blit ([0..90), [90..180), [180..270), [270..360)) */
    memset(fb_band, 0, (size_t)SV_FRAME_W * SV_FRAME_H * 4u);
    for (int k = 0; k < 4; k++)
        sv_blit_3x_direct_rows(surfs, 1, src, k * 90, (k + 1) * 90, 0, 1);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);
    for (int k = 0; k < 4; k++)
        sv_blit_3x_direct_rows(surfs, 1, src, k * 90, (k + 1) * 90, 1, 0);
    assert(memcmp(fb, fb_band, (size_t)SV_FRAME_W * SV_FRAME_H * 4u) == 0);

    /* 4:3 side Antenna HUD mask (bit1=LEFT, bit2=RIGHT on y=[116..244)) updates active sidebar only */
    src[150 * SV_CANVAS_W + 20]  = 0xff28f29cu; /* left HUD pixel */
    src[150 * SV_CANVAS_W + 600] = 0xff2ae8ffu; /* right HUD pixel */
    sv_blit_3x_direct_rows(surfs, 1, src, 90, 180, 1 | 2, 0); /* LEFT HUD enabled */
    assert(fb_band[(150 * 3) * SV_FRAME_W + (20 * 3)]  == 0xff28f29cu);
    assert(fb_band[(150 * 3) * SV_FRAME_W + (600 * 3)] == 0xff000000u); /* right bar untouched */
    sv_blit_3x_direct_rows(surfs, 1, src, 90, 180, 1 | 4, 0); /* RIGHT HUD enabled */
    assert(fb_band[(150 * 3) * SV_FRAME_W + (600 * 3)] == 0xff2ae8ffu);
    free(fb_band);

    /* Popup parsing tests */
    sv_popup_t pop;
    assert(sv_parse_popup("SETUP|62|SETTING UP ANALOG RF...|STAGING VOLATILE FIRMWARE (8/12)\n", &pop) == 1);
    assert(pop.active == 1 && pop.kind == SV_POP_SETUP && pop.pct == 62);
    assert(strcmp(pop.line1, "SETTING UP ANALOG RF...") == 0);
    assert(strcmp(pop.line2, "STAGING VOLATILE FIRMWARE (8/12)") == 0);

    assert(sv_parse_popup("REVERT|50|REVERTING TO STOCK DIGITAL RF...|WIPING VOLATILE RF RAM (HW RESET)\n", &pop) == 1);
    assert(pop.active == 1 && pop.kind == SV_POP_REVERT && pop.pct == 50);

    assert(sv_parse_popup("DONE|120|STOCK DIGITAL RF RESTORED|VOLATILE IMAGE CLEARED", &pop) == 1);
    assert(pop.kind == SV_POP_DONE && pop.pct == 100);

    assert(sv_parse_popup("BOGUS|10|NO|NO", &pop) == 0);
    assert(sv_parse_popup("", &pop) == 0);

    /* Popup rendering tests (ensure outside pixels untouched & borders drawn) */
    for (size_t i = 0; i < (size_t)SV_FRAME_W * SV_FRAME_H; i++) fb[i] = 0xff223344u;
    assert(sv_parse_popup("SETUP|65|SETTING UP ANALOG RF...|STAGING VOLATILE FIRMWARE (8/12)", &pop) == 1);
    sv_draw_popup(fb, SV_FRAME_W, SV_FRAME_H, &pop);
    assert(fb[0] == 0xff223344u);
    assert(fb[(SV_POP_Y - 1) * SV_FRAME_W + SV_POP_X] == 0xff223344u);
    assert(fb[SV_POP_Y * SV_FRAME_W + SV_POP_X] == 0xff2fd3c8u); /* cyan SETUP border */
    if (argc >= 2) dump_ppm(argv[1], fb, SV_FRAME_W, SV_FRAME_H);

    for (size_t i = 0; i < (size_t)SV_FRAME_W * SV_FRAME_H; i++) fb[i] = 0xff223344u;
    assert(sv_parse_popup("REVERT|50|REVERTING TO STOCK DIGITAL RF...|WIPING VOLATILE RF RAM (HW RESET)", &pop) == 1);
    sv_draw_popup(fb, SV_FRAME_W, SV_FRAME_H, &pop);
    assert(fb[SV_POP_Y * SV_FRAME_W + SV_POP_X] == 0xffffb830u); /* amber REVERT border */
    if (argc >= 3) dump_ppm(argv[2], fb, SV_FRAME_W, SV_FRAME_H);

    free(src);
    free(fb);
    printf("sdr-view host test: PASS\n");
    return 0;
}
