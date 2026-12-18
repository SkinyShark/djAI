/* tg_ui internals shared by ui.c and draw.c. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TG_UI_INTERNAL_H
#define TG_UI_INTERNAL_H

#include "tg_popup.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

#include "tg_ui.h"

typedef struct {
    uint8_t *blob;
    size_t size;
    int line_h, count;
    const uint8_t *table, *data;
} ui_font;

#define UI_FRAMES 3

/* popup mode: the card the UI shows over itself (core.display), most of the screen */
#define POP_X 100
#define POP_Y 30
#define POP_W 1720
#define POP_H 1020
/* djAI look: the card fades into what is behind it over this many px, no edge */
#define POP_FADE_X 60
#define POP_FADE_Y 40

struct tg_ui {
    char app[32];
    uint32_t *px;                    /* canvas */
    ui_font font[TG_FONT_COUNT];
    /* buttons */
    int key_fd[2];
    int64_t opened_ms, back_down_ms;
    int key_sounds, sound_fd, sound_warned;
    /* GUI-hide lease */
    int lease_fd;
    /* popup mode: shared frame file and its lock (core.display shows it) */
    int popup, popup_fd, popup_lock;
    int pop_x, pop_y, pop_w, pop_h;  /* the card's place: POP_* or tg_ui_open_popup_at's */
    tg_popup_hdr *popup_map;
    size_t popup_len;
    /* display */
    void *ion, *dev, *disp;
    int8_t plane;
    void *desc[UI_FRAMES];
    uint8_t *va[UI_FRAMES];
    int busy[UI_FRAMES];
    uint8_t *nv12;                   /* staging (cached) before the copy to the frame */
    pthread_mutex_t mu;
    uint32_t pushed;
    int dump_n;                      /* host builds */
    int row_box[4];                  /* the selected row of the last tg_ui_pane */
    int row_box_ok;
    /* what is on screen as text, for host tools (contract files.ui_state, docs/dev.md "Driving the UI") */
    char *st_view, *st_modal, *st_last, *st_out;
    size_t st_view_n, st_modal_n, st_last_n;
    unsigned st_seq, st_keys, st_dropped;
    int st_live;
    char st_token[64], st_written[64];  /* the host's request (files.ui_state_req) and the one last written for */
    struct stat st_req;
};

void ui_log(tg_ui *ui, char level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void ui_state_pane(tg_ui *ui, const tg_ui_screen *s);
void ui_state_message(tg_ui *ui, const char *title, const char *text);
void ui_state_dropdown(tg_ui *ui, const char *title, const char *const *options, int n, int current, int sel);
void ui_state_dialog(tg_ui *ui, const char *title, const char *text, const char *ok, const char *alt, int danger, int focus);
void ui_state_detail(tg_ui *ui, const char *title, const char *text, int first, int lines);
void ui_state_modal_end(tg_ui *ui);
void ui_state_flush(tg_ui *ui);
void ui_state_poll(tg_ui *ui);
int ui_fonts_load(tg_ui *ui, const char *dir);
void ui_fonts_free(tg_ui *ui);

#endif
