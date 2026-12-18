/*
 * tg_ui drawing: fonts (pre-rendered .tgf atlases), anti-aliased rounded
 * rectangles, text and console panes. Pure CPU on the BGRA canvas.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_internal.h"
#include "djai_mark.h"
#include "tgc.h"
#include "tg_contract.h"
#include <time.h>

/* ---- palette (the app's dark theme) ------------------------------------ */
/* djAI look: black glass, lime marks, Geist letters */
#define C_BG_TOP     0xff040607u
#define C_BG_BOTTOM  0xff040607u
#define C_LINE       0x24ffffffu
#define C_TEXT       0xfff1f6eeu
#define C_MUTED      0xff99a39bu
#define C_ACCENT     0xffc6ff34u
#define C_ACCENT_INK 0xff040607u
#define C_OFF        0xff2a302bu
#define C_DANGER     0xffff6b6bu
#define C_FAIL       0xffe5534bu   /* the pill of a note that reports a failure */

/* ---- fonts ------------------------------------------------------------- */

static const char *const FONT_FILES[TG_FONT_COUNT] = { "body.tgf", "strong.tgf", "small.tgf", "title.tgf", "mono.tgf" };

static int load_font(ui_font *f, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    rewind(fp);
    if (n < 16 || n > (4 << 20)) { fclose(fp); return -1; }
    uint8_t *b = malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, fp) != (size_t)n) { fclose(fp); free(b); return -1; }
    fclose(fp);
    int count = b[10] | b[11] << 8;
    if (memcmp(b, "TGF1", 4) || count > (n - 16) / 20) { free(b); return -1; }
    f->blob = b;
    f->size = (size_t)n;
    f->line_h = b[6] | b[7] << 8;
    f->count = count;
    f->table = b + 16;
    f->data = f->table + count * 20;
    return 0;
}

int ui_fonts_load(tg_ui *ui, const char *dir) {
    for (int i = 0; i < TG_FONT_COUNT; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, FONT_FILES[i]);
        if (load_font(&ui->font[i], p) < 0) { ui_log(ui, 'E', "font %s missing or invalid", p); return -1; }
    }
    return 0;
}

void ui_fonts_free(tg_ui *ui) {
    for (int i = 0; i < TG_FONT_COUNT; i++) { free(ui->font[i].blob); ui->font[i].blob = NULL; }
}

typedef struct { uint16_t w, h; int16_t xo, yo; uint16_t adv; uint32_t off; } glyph_t;

static int glyph(const ui_font *f, uint32_t cp, glyph_t *g) {
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < f->count; i++) {
            const uint8_t *e = f->table + (size_t)i * 20;
            uint32_t c = e[0] | e[1] << 8 | e[2] << 16 | (uint32_t)e[3] << 24;
            if (c != cp) continue;
            g->w = (uint16_t)(e[4] | e[5] << 8);
            g->h = (uint16_t)(e[6] | e[7] << 8);
            g->xo = (int16_t)(e[8] | e[9] << 8);
            g->yo = (int16_t)(e[10] | e[11] << 8);
            g->adv = (uint16_t)(e[12] | e[13] << 8);
            g->off = e[16] | e[17] << 8 | e[18] << 16 | (uint32_t)e[19] << 24;
            size_t size = f->size - (size_t)(f->data - f->blob);
            if (g->off > size || (size_t)g->w * g->h > size - g->off) return -1;
            return 0;
        }
        cp = '?';
    }
    return -1;
}

/* next code point of a UTF-8 string (invalid bytes count as '?') */
static uint32_t utf8_next(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    if (c >= 0x80 && !more) { *s = (const char *)p; return '?'; }
    if (more) c &= 0x3f >> more;
    while (more--) {
        if ((*p & 0xc0) != 0x80) { *s = (const char *)p; return '?'; }
        c = c << 6 | (*p++ & 0x3f);
    }
    *s = (const char *)p;
    return c;
}

/* ---- pixels ------------------------------------------------------------ */

/* source over destination, both with straight alpha (the popup's canvas starts transparent) */
static inline void blend(uint32_t *d, uint32_t argb, unsigned cov) {
    unsigned a = ((argb >> 24) * cov + 127) / 255;
    if (!a) return;
    if (a == 255) { *d = argb | 0xff000000u; return; }   /* opaque source replaces the pixel */
    uint32_t s = *d;
    unsigned da = s >> 24;
    if (da == 255) {                       /* opaque destination: the common case */
        unsigned ia = 255 - a;
        unsigned r = (((argb >> 16) & 255) * a + ((s >> 16) & 255) * ia + 127) / 255;
        unsigned g = (((argb >> 8) & 255) * a + ((s >> 8) & 255) * ia + 127) / 255;
        unsigned b = ((argb & 255) * a + (s & 255) * ia + 127) / 255;
        *d = 0xff000000u | r << 16 | g << 8 | b;
        return;
    }
    unsigned dw = da * (255 - a) / 255;    /* what is left of the destination */
    unsigned oa = a + dw;
    unsigned r = (((argb >> 16) & 255) * a + ((s >> 16) & 255) * dw + oa / 2) / oa;
    unsigned g = (((argb >> 8) & 255) * a + ((s >> 8) & 255) * dw + oa / 2) / oa;
    unsigned b = ((argb & 255) * a + (s & 255) * dw + oa / 2) / oa;
    *d = oa << 24 | r << 16 | g << 8 | b;
}

void tg_ui_gradient(tg_ui *ui, uint32_t top, uint32_t bottom) {
    for (int y = 0; y < TG_UI_H; y++) {
        unsigned t = (unsigned)y * 255 / (TG_UI_H - 1);
        uint32_t c = 0xff000000u;
        for (int sh = 0; sh < 24; sh += 8) {
            unsigned a = (top >> sh) & 255, b = (bottom >> sh) & 255;
            c |= ((a * (255 - t) + b * t) / 255) << sh;
        }
        uint32_t *row = ui->px + (size_t)y * TG_UI_W;
        for (int x = 0; x < TG_UI_W; x++) row[x] = c;
    }
}

/* coverage of pixel (px,py) by a rounded rect, 0..255 (only called near corners) */
static unsigned corner_cov(int px, int py, int x, int y, int w, int h, int r) {
    float cx = px + 0.5f, cy = py + 0.5f, ox, oy;
    if (cx < x + r) ox = x + r - cx; else if (cx > x + w - r) ox = cx - (x + w - r); else ox = 0;
    if (cy < y + r) oy = y + r - cy; else if (cy > y + h - r) oy = cy - (y + h - r); else oy = 0;
    if (ox <= 0 || oy <= 0) return 255;
    float c = (float)r + 0.5f - sqrtf(ox * ox + oy * oy);
    return c <= 0 ? 0 : c >= 1 ? 255 : (unsigned)(c * 255);
}

/* A run of pixels with one coverage of 255: an opaque colour is stored as it is; a translucent one is blended once per
 * run of equal pixels below it, which on a panel is nearly the whole run. */
static void span(uint32_t *d, int n, uint32_t argb) {
    if (n <= 0 || !(argb >> 24)) return;
    if (argb >> 24 == 255) { for (int i = 0; i < n; i++) d[i] = argb; return; }
    uint32_t under = d[0], over = d[0];
    blend(&over, argb, 255);
    for (int i = 0; i < n; i++) {
        if (d[i] != under) { under = over = d[i]; blend(&over, argb, 255); }
        d[i] = over;
    }
}

void tg_ui_rect(tg_ui *ui, int x, int y, int w, int h, int r, uint32_t argb) {
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > TG_UI_W ? TG_UI_W : x + w, y1 = y + h > TG_UI_H ? TG_UI_H : y + h;
    /* the columns between the corners */
    int m0 = x + r < x0 ? x0 : x + r, m1 = x + w - r > x1 ? x1 : x + w - r;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = ui->px + (size_t)py * TG_UI_W;
        if (py >= y + r && py < y + h - r) { span(row + x0, x1 - x0, argb); continue; }
        for (int px = x0; px < x1 && px < m0; px++) { unsigned cov = corner_cov(px, py, x, y, w, h, r); if (cov) blend(&row[px], argb, cov); }
        span(row + m0, m1 - m0, argb);
        for (int px = m1 > m0 ? m1 : m0; px < x1; px++) { unsigned cov = corner_cov(px, py, x, y, w, h, r); if (cov) blend(&row[px], argb, cov); }
    }
}

void tg_ui_outline(tg_ui *ui, int x, int y, int w, int h, int r, int t, uint32_t argb) {
    /* ring = outer rounded rect minus inner one, done per pixel near the edge */
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > TG_UI_W ? TG_UI_W : x + w, y1 = y + h > TG_UI_H ? TG_UI_H : y + h;
    int ir = r > t ? r - t : 0;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = ui->px + (size_t)py * TG_UI_W;
        int edge_row = py < y + t + r || py >= y + h - t - r;
        for (int px = x0; px < x1; px++) {
            int inner = px >= x + t && px < x + w - t && py >= y + t && py < y + h - t;
            if (inner && !edge_row && px >= x + t + r && px < x + w - t - r) { px = x + w - t - r - 1; continue; }
            unsigned o = corner_cov(px, py, x, y, w, h, r);
            unsigned i = inner ? corner_cov(px, py, x + t, y + t, w - 2 * t, h - 2 * t, ir) : 0;
            unsigned cov = o > i ? o - i : 0;
            if (cov) blend(&row[px], argb, cov);
        }
    }
}

int tg_ui_line_height(tg_ui *ui, int font) {
    return font >= 0 && font < TG_FONT_COUNT ? ui->font[font].line_h : 0;
}


/* ---- languages ------------------------------------------------------------
 * djAI: what is drawn is looked up in core.settings' assets/lang/<code>.tsv ("English<TAB>words"),
 * chosen by core.settings' setting `language`. Every app on tg_ui gets it, mod settings included
 * (their names, labels and choices are drawn through here; what is stored stays English). A text
 * not found whole is tried in pieces: between " · ", then a known label at its start
 * ("Antennas All four"). Re-read at most once a second, so a new choice shows at the next redraw. */
#define LANG_MAX 1024
typedef struct { const char *en, *tr; unsigned h; } lang_ent;
static lang_ent g_lang[LANG_MAX];
static int g_nlang;
static char *g_lang_buf;
static char g_lang_code[8];
static time_t g_lang_checked;

static unsigned lang_hash(const char *s, size_t n) {
    unsigned h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

static void lang_load(void) {
    time_t now = time(NULL);
    if (now == g_lang_checked) return;
    g_lang_checked = now;
    char v[32] = "", code[8] = "";
    if (tgc_cfg_get("core.settings", "language", v, sizeof v) <= 0) v[0] = 0;
    static const char *const names[][2] = { { "Deutsch", "de" }, { "Français", "fr" }, { "Italiano", "it" }, { "Español", "es" } };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!strcmp(v, names[i][0])) snprintf(code, sizeof code, "%s", names[i][1]);
    if (!strcmp(code, g_lang_code)) return;
    snprintf(g_lang_code, sizeof g_lang_code, "%s", code);
    free(g_lang_buf);
    g_lang_buf = NULL;
    g_nlang = 0;
    if (!*code) return;
    char rel[96], path[TGC_PATH_MAX];
    snprintf(rel, sizeof rel, TG_PATH_CURRENT "/core/assets/%s.tsv", code);
    tgc_path(path, sizeof path, rel);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (1 << 20) || !(g_lang_buf = malloc((size_t)n + 1))) { fclose(f); return; }
    n = (long)fread(g_lang_buf, 1, (size_t)n, f);
    fclose(f);
    g_lang_buf[n] = 0;
    for (char *l = g_lang_buf; l && *l && g_nlang < LANG_MAX;) {
        char *nl = strchr(l, '\n');
        if (nl) *nl = 0;
        char *tab = strchr(l, '\t');
        if (tab && tab > l && tab[1]) {
            *tab = 0;
            char *cr = strchr(tab + 1, '\r');
            if (cr) *cr = 0;
            g_lang[g_nlang++] = (lang_ent){ l, tab + 1, lang_hash(l, strlen(l)) };
        }
        l = nl ? nl + 1 : NULL;
    }
}

static const char *lang_find(const char *s, size_t n) {
    unsigned h = lang_hash(s, n);
    for (int i = 0; i < g_nlang; i++)
        if (g_lang[i].h == h && !strncmp(g_lang[i].en, s, n) && !g_lang[i].en[n]) return g_lang[i].tr;
    return NULL;
}

/* one piece: whole, or a known label and then the rest (a value), each looked up */
static void lang_piece(const char *s, size_t n, char *out, size_t cap) {
    const char *t = lang_find(s, n);
    if (t) { snprintf(out, cap, "%s", t); return; }
    for (size_t k = n; k > 0; k--) {
        if (s[k - 1] == ' ' || k == n) continue;
        if (s[k] != ' ') continue;
        const char *head = lang_find(s, k);
        if (!head) continue;
        const char *rest = s + k + 1;
        size_t rn = n - k - 1;
        const char *rt = lang_find(rest, rn);
        if (rt) snprintf(out, cap, "%s %s", head, rt);
        else snprintf(out, cap, "%s %.*s", head, (int)rn, rest);
        return;
    }
    /* a name the table leaves alone and then a word it knows ("DJI Avata 2 on") */
    const char *sp = NULL;
    for (size_t k = 0; k < n; k++) if (s[k] == ' ') sp = s + k;
    const char *last = sp ? lang_find(sp + 1, n - (size_t)(sp + 1 - s)) : NULL;
    if (last) { snprintf(out, cap, "%.*s %s", (int)(sp - s), s, last); return; }
    snprintf(out, cap, "%.*s", (int)n, s);
}

static const char *tr(const char *s) {
    if (!s || !*s) return s;
    lang_load();
    if (!g_nlang) return s;
    const char *t = lang_find(s, strlen(s));
    if (t) return t;
    static char ring[8][320];
    static int next;
    char *out = ring[next++ & 7];
    size_t used = 0;
    const char *p = s;
    int changed = 0;
    for (;;) {
        const char *dot = strstr(p, " · ");
        size_t n = dot ? (size_t)(dot - p) : strlen(p);
        size_t lead = 0;
        while (lead < n && p[lead] == ' ') lead++;
        size_t trail = n;
        while (trail > lead && p[trail - 1] == ' ') trail--;
        char piece[256];
        lang_piece(p + lead, trail - lead, piece, sizeof piece);
        if (strncmp(piece, p + lead, trail - lead) || piece[trail - lead]) changed = 1;
        used += (size_t)snprintf(out + used, sizeof ring[0] - used, "%.*s%s%.*s", (int)lead, p, piece, (int)(n - trail), p + trail);
        if (used >= sizeof ring[0] - 1) return s;
        if (!dot) break;
        used += (size_t)snprintf(out + used, sizeof ring[0] - used, " · ");
        if (used >= sizeof ring[0] - 1) return s;
        p = dot + strlen(" · ");
    }
    return changed ? out : s;
}

int tg_ui_text_width(tg_ui *ui, int font, const char *s) {
    if (font < 0 || font >= TG_FONT_COUNT || !s) return 0;
    s = tr(s);
    int w = 0;
    glyph_t g;
    while (*s) if (glyph(&ui->font[font], utf8_next(&s), &g) == 0) w += g.adv;
    return w;
}

static int text_raw(tg_ui *ui, int font, int x, int y, const char *s, uint32_t argb);
int tg_ui_text(tg_ui *ui, int font, int x, int y, const char *s, uint32_t argb) {
    return text_raw(ui, font, x, y, tr(s), argb);
}
static int text_raw(tg_ui *ui, int font, int x, int y, const char *s, uint32_t argb) {
    if (font < 0 || font >= TG_FONT_COUNT || !s) return 0;
    const ui_font *f = &ui->font[font];
    int pen = x;
    glyph_t g;
    while (*s) {
        if (glyph(f, utf8_next(&s), &g) < 0) continue;
        const uint8_t *a = f->data + g.off;
        for (int gy = 0; gy < g.h; gy++) {
            int py = y + g.yo + gy;
            if (py < 0 || py >= TG_UI_H) continue;
            uint32_t *row = ui->px + (size_t)py * TG_UI_W;
            for (int gx = 0; gx < g.w; gx++) {
                int px = pen + g.xo + gx;
                if (px < 0 || px >= TG_UI_W) continue;
                unsigned cov = a[gy * g.w + gx];
                if (cov) blend(&row[px], argb, cov);
            }
        }
        pen += g.adv;
    }
    return pen - x;
}

/* text cut to max_w with "…" */
static int text_fit(tg_ui *ui, int font, int x, int y, const char *s, int max_w, uint32_t argb) {
    if (!s || !*s || max_w <= 0) return 0;
    s = tr(s);
    int ellipsis = tg_ui_text_width(ui, font, "…"), w = 0;
    const char *p = s, *fit = s;
    while (*p) {
        glyph_t g;
        if (glyph(&ui->font[font], utf8_next(&p), &g) == 0) w += g.adv;
        if (w > max_w) break;
        if (w <= max_w - ellipsis) fit = p;
    }
    if (w <= max_w) return text_raw(ui, font, x, y, s, argb);
    if (ellipsis > max_w) return 0;
    char buf[256];
    size_t n = (size_t)(fit - s);
    if (n > sizeof buf - sizeof "…") {
        n = sizeof buf - sizeof "…";
        while (n && ((unsigned char)s[n] & 0xc0) == 0x80) n--;
    }
    memcpy(buf, s, n);
    memcpy(buf + n, "…", sizeof "…");
    return text_raw(ui, font, x, y, buf, argb);
}

/* ---- screens ----------------------------------------------------------- */

/* the djAI wordmark, `size` px high, its top left at (x, y); returns its width */
static int brand_mark(tg_ui *ui, int x, int y, int size) {
    int h = size, w = DJAI_MARK_W * size / DJAI_MARK_H;
    for (int dy = 0; dy < h; dy++) {
        if (y + dy < 0 || y + dy >= TG_UI_H) continue;
        int sy0 = dy * DJAI_MARK_H / h, sy1 = (dy + 1) * DJAI_MARK_H / h;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int dx = 0; dx < w; dx++) {
            if (x + dx < 0 || x + dx >= TG_UI_W) continue;
            int sx0 = dx * DJAI_MARK_W / w, sx1 = (dx + 1) * DJAI_MARK_W / w;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned sum = 0, n = 0;
            for (int sy = sy0; sy < sy1 && sy < DJAI_MARK_H; sy++)
                for (int sx = sx0; sx < sx1 && sx < DJAI_MARK_W; sx++) { sum += DJAI_MARK[sy * DJAI_MARK_W + sx]; n++; }
            if (n && sum) blend(&ui->px[(size_t)(y + dy) * TG_UI_W + x + dx], C_TEXT, sum / n);
        }
    }
    return w;
}

/* djAI's window: the card at r, solid inside, fading to nothing over POP_FADE_X/Y at its sides;
 * returns the inner rectangle where content belongs */
static void soft_card(tg_ui *ui, int x, int y, int w, int h, uint32_t argb) {
    unsigned a0 = argb >> 24;
    for (int dy = 0; dy < h; dy++) {
        if (y + dy < 0 || y + dy >= TG_UI_H) continue;
        int ey = dy < h - 1 - dy ? dy : h - 1 - dy;
        float fy = ey >= POP_FADE_Y ? 1.0f : (ey + 0.5f) / POP_FADE_Y;
        uint32_t *row = ui->px + (size_t)(y + dy) * TG_UI_W;
        for (int dx = 0; dx < w; dx++) {
            if (x + dx < 0 || x + dx >= TG_UI_W) continue;
            int ex = dx < w - 1 - dx ? dx : w - 1 - dx;
            float fx = ex >= POP_FADE_X ? 1.0f : (ex + 0.5f) / POP_FADE_X;
            float f = fx * fy;
            f = f * f * (3 - 2 * f);                 /* smooth, no visible line where the fade ends */
            row[x + dx] = ((uint32_t)(a0 * f + 0.5f) << 24) | (argb & 0xffffffu);
        }
    }
}

/* djAI's bar: a band with both ends slanted like a gill, the top `lean` px right of the foot */
static void slant(tg_ui *ui, int x, int y, int w, int h, uint32_t argb) {
    int lean = h / 4;
    for (int dy = 0; dy < h; dy++) {
        if (y + dy < 0 || y + dy >= TG_UI_H) continue;
        float off = lean * (float)(h - dy) / h;
        int x0 = x + (int)off, x1 = x + w - lean + (int)off;
        uint32_t *row = ui->px + (size_t)(y + dy) * TG_UI_W;
        float f0 = off - (int)off;
        if (x0 >= 0 && x0 < TG_UI_W) blend(&row[x0], argb, (unsigned)((1 - f0) * 255));
        for (int px = x0 + 1; px < x1; px++) if (px >= 0 && px < TG_UI_W) blend(&row[px], argb, 255);
        if (x1 >= 0 && x1 < TG_UI_W) blend(&row[x1], argb, (unsigned)(f0 * 255));
    }
}

#define PANEL_X 400
#define PANEL_W 1120

/* popup card: opaque (only its rounded corners let the UI show); the edge is the accent
 * at 23 % over the card, mixed in advance */
#define C_CARD       0xf0040607u   /* a touch see-through, as djAI's window */
#define C_CARD_EDGE  0xff1c221du
#define CARD_R       14

void tg_ui_message(tg_ui *ui, const char *title, const char *text) {
    ui_state_message(ui, title, text);
    if (ui->popup) {
        memset(ui->px, 0, (size_t)TG_UI_W * TG_UI_H * 4);
        soft_card(ui, ui->pop_x, ui->pop_y, ui->pop_w, ui->pop_h, C_CARD);
    } else {
        tg_ui_gradient(ui, C_BG_TOP, C_BG_BOTTOM);
    }
    int bx = PANEL_X, by = 150;
    int mw = brand_mark(ui, bx, by, 64);
    text_fit(ui, TG_FONT_TITLE, bx + mw + 40, by - 2, title, PANEL_W - mw - 40, C_TEXT);
    if (text) text_fit(ui, TG_FONT_BODY, PANEL_X, by + 110, text, PANEL_W, C_MUTED);
}

/* A switch with its state in words: on the goggles' small, dim picture the knob's side alone is
 * easy to misread, so "ON" (accent) or "OFF" (muted) stands left of it and the off track gets an
 * edge. Returns the width used, ending at x_end. */
#define SWITCH_W 92
#define SWITCH_H 48
static int toggle(tg_ui *ui, int x_end, int y, int on) {
    int x = x_end - SWITCH_W;
    if (on) {
        tg_ui_rect(ui, x, y, SWITCH_W, SWITCH_H, SWITCH_H / 2, C_ACCENT);
        tg_ui_rect(ui, x + 48, y + 4, 40, 40, 20, C_ACCENT_INK);
    } else {
        tg_ui_rect(ui, x, y, SWITCH_W, SWITCH_H, SWITCH_H / 2, C_OFF);
        tg_ui_outline(ui, x, y, SWITCH_W, SWITCH_H, SWITCH_H / 2, 3, C_MUTED);
        tg_ui_rect(ui, x + 6, y + 6, 36, 36, 18, C_MUTED);
    }
    /* the words right-aligned on the wider one, so every row's switch and word line up */
    int ww = tg_ui_text_width(ui, TG_FONT_STRONG, "OFF");
    const char *w = on ? "ON" : "OFF";
    int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
    tg_ui_text(ui, TG_FONT_STRONG, x - 20 - tg_ui_text_width(ui, TG_FONT_STRONG, w), y + (SWITCH_H - lh) / 2 + 2, w,
               on ? C_ACCENT : C_MUTED);
    return SWITCH_W + 20 + ww;
}

static int selectable(const tg_ui_item *it) {
    return it->kind != TG_ITEM_HEADER && it->kind != TG_ITEM_HERO && it->kind != TG_ITEM_LIVE &&
           it->kind != TG_ITEM_ROW && it->kind != TG_ITEM_NOTE;
}

/* the next selectable row in dir, wrapping around at the ends */
int tg_ui_move(const tg_ui_item *items, int n, int sel, int dir) {
    if (n <= 0) return -1;
    if (sel < 0) sel = 0;
    if (sel >= n) sel = n - 1;
    if (dir) {
        int step = dir > 0 ? 1 : -1;
        for (int k = 1; k <= n; k++) {
            int i = (sel + k * step + n) % n;
            if (selectable(&items[i])) return i;
        }
        return -1;
    }
    for (int i = sel; i < n; i++) if (selectable(&items[i])) return i;
    for (int i = sel - 1; i >= 0; i--) if (selectable(&items[i])) return i;
    return -1;
}

static void dot(tg_ui *ui, int x, int y, uint32_t c) { tg_ui_rect(ui, x, y, 20, 20, 10, c); }

/* ---- the two-pane screen ----------------------------------------------- */

#define PAD 26
#define RAIL_W 300
#define PANE_GAP 24
#define TAB_H 72
#define TAB_GAP 6
#define P_ROW 96
#define P_ROW_GAP 10
#define P_HERO 152
#define P_HERO_GAP 12
#define P_HEAD 40
#define P_HEAD_GAP 6
#define P_LIVE 48
#define P_LIVE_GAP 6
#define P_SLIM 36
#define P_SLIM_GAP 2
#define P_ALERT 38
#define P_ALERT_GAP 3
#define P_NOTE 30
#define P_STRIP 52
#define P_STRIP_GAP 14
#define P_BAR 84

#define C_RAIL        0xff040607u
#define C_RAIL_ROW    0xff040607u
#define C_PANE_TILE   0xff0b0f0cu
#define C_PANE_SEL    0xff4f6b18u   /* the chosen row: lime, dimmed */
#define C_PANE_CHIP   0xff1a201bu
#define C_ACCENT_DEEP 0xff4f6b18u
#define C_SCRIM       0xc0000000u

typedef struct { int x, y, w, h; } pb;

static pb cbox(tg_ui *ui) {
    return ui->popup ? (pb){ ui->pop_x, ui->pop_y, ui->pop_w, ui->pop_h } : (pb){ 0, 0, TG_UI_W, TG_UI_H };
}

static void tg_icon(tg_ui *ui, int kind, int x, int y, int size, int level, uint32_t color) {
    for (int dy = 0; dy < size; dy++) {
        if (y + dy < 0 || y + dy >= TG_UI_H) continue;
        uint32_t *row = ui->px + (size_t)(y + dy) * TG_UI_W;
        for (int dx = 0; dx < size; dx++) {
            if (x + dx < 0 || x + dx >= TG_UI_W) continue;
            blend(&row[x + dx], color, icon_coverage(kind, level, dx, dy, size));
        }
    }
}

static int chip_width(tg_ui *ui, const char *text, int limit) {
    int w = tg_ui_text_width(ui, TG_FONT_SMALL, text) + 22;
    return w < limit ? w : limit;
}

static void chip(tg_ui *ui, int x, int y, int w, const char *text, uint32_t fg, uint32_t bg) {
    tg_ui_rect(ui, x, y, w, 34, 17, bg);
    text_fit(ui, TG_FONT_SMALL, x + 11, y + 3, text, w - 22, fg);
}

static void draw_tab(tg_ui *ui, const tg_ui_tab *t, pb r, int active, int rail_focus, int dim) {
    uint32_t fg;
    if (active && !dim) { slant(ui, r.x, r.y, r.w, r.h, C_ACCENT); fg = C_ACCENT_INK; }
    else if (active) { slant(ui, r.x, r.y, r.w, r.h, C_ACCENT_DEEP); fg = C_TEXT; }
    else fg = dim ? 0xff5f6761u : C_MUTED;
    (void)rail_focus;
    int lx = r.x + 30;
    if (t->icon) { tg_icon(ui, t->icon, lx, r.y + (r.h - 34) / 2, 34, 4, fg); lx += 48; }
    int vw = t->value ? tg_ui_text_width(ui, TG_FONT_SMALL, t->value) : 0;
    int max = r.w - (lx - r.x) - 30 - (vw ? vw + 12 : 0) - (t->dot ? 24 : 0);
    text_fit(ui, active ? TG_FONT_STRONG : TG_FONT_BODY, lx, r.y + (r.h - 48) / 2 + 2, t->label, max, fg);
    if (t->value) {
        int vy = r.y + (r.h - 37) / 2;
        if (t->dot) dot(ui, r.x + r.w - 14 - vw - 24, vy + 10, t->dot);
        tg_ui_text(ui, TG_FONT_SMALL, r.x + r.w - 14 - vw, vy, t->value, active && !dim ? fg : C_MUTED);
    } else if (t->dot) {
        dot(ui, r.x + r.w - 30, r.y + (r.h - 20) / 2, t->dot);
    }
}

static void draw_live(tg_ui *ui, const tg_ui_screen *s, pb r) {
    int n = s->nlive > 2 ? 2 : s->nlive;
    if (n <= 0) return;
    int y = r.y + r.h - 22 - n * 42 - 26;
    tg_ui_rect(ui, r.x + 22, y - 26, r.w - 44, 1, 0, C_LINE);
    tg_ui_text(ui, TG_FONT_SMALL, r.x + 22, y - 60, "LIVE", C_ACCENT);
    for (int i = 0; i < n; i++) {
        const tg_ui_line *l = &s->live[i];
        int ly = y + i * 42;
        if (l->dot) dot(ui, r.x + 24, ly + 11, l->dot);
        int vw = tg_ui_text_width(ui, TG_FONT_SMALL, l->value);
        if (vw > r.w / 2) vw = r.w / 2;
        int rx = r.x + r.w - 20;
        text_fit(ui, TG_FONT_SMALL, r.x + 52, ly, l->label, rx - vw - 12 - (r.x + 52), C_MUTED);
        text_fit(ui, TG_FONT_SMALL, rx - vw, ly, l->value, vw, C_TEXT);
    }
}

static void draw_head(tg_ui *ui, const tg_ui_screen *s, pb c, int px, int pw) {
    int y = c.y + PAD, tend = px + pw;
    if (s->head.note && *s->head.note) {
        int nw = tg_ui_text_width(ui, TG_FONT_STRONG, s->head.note) + 44, nh = 60;
        int nx = tend - nw, ny = y + 34 + (74 - nh) / 2;
        tg_ui_rect(ui, nx, ny, nw, nh, nh / 2, s->head.note_failed ? C_FAIL : C_ACCENT);
        tg_ui_text(ui, TG_FONT_STRONG, nx + 22, ny + (nh - 48) / 2 + 2, s->head.note, C_ACCENT_INK);
        tend = nx - 22;
    }
    if (s->head.status && *s->head.status) {
        int sw = tg_ui_text_width(ui, TG_FONT_SMALL, s->head.status);
        if (sw > pw / 2) sw = pw / 2;
        text_fit(ui, TG_FONT_SMALL, tend - sw, y + 54, s->head.status, sw, C_MUTED);
        tend -= sw + 22;
    }
    text_fit(ui, TG_FONT_TITLE, px, y + 34, s->head.title, tend - px, C_TEXT);
}

static void row_shell(tg_ui *ui, pb r, int focused, int danger) {
    if (focused) slant(ui, r.x - 12, r.y, r.w + 24, r.h, danger ? 0xff7a2626u : C_PANE_SEL);
}

static void draw_hero(tg_ui *ui, const tg_ui_item *it, pb r) {
    tg_ui_rect(ui, r.x, r.y, r.w, r.h, 20, C_PANE_TILE);
    tg_ui_outline(ui, r.x, r.y, r.w, r.h, 20, 1, 0x18ffffff);
    int lx = r.x + 22, rx = r.x + r.w - 20;
    tg_icon(ui, it->icon, lx, r.y + 7, 28, it->level, it->dot);
    lx += 40;
    if (it->tag) {
        int w = chip_width(ui, it->tag, r.w / 3);
        chip(ui, rx - w, r.y + 6, w, it->tag, C_ACCENT, C_ACCENT_DEEP);
        rx -= w + 10;
    }
    text_fit(ui, TG_FONT_SMALL, lx, r.y + 3, it->label, rx - lx, C_MUTED);
    text_fit(ui, TG_FONT_TITLE, r.x + 22, r.y + 34, it->value ? it->value : "", r.w - 44, C_TEXT);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, r.x + 22, r.y + r.h - 42, it->detail, r.w - 44, C_MUTED);
}

static void draw_reading(tg_ui *ui, const tg_ui_item *it, pb r) {
    int slim = it->kind == TG_ITEM_ROW, size = slim ? 24 : 30;
    if (!slim) row_shell(ui, r, 0, 0);
    int lx = r.x + 22, rx = r.x + r.w - 20;
    tg_icon(ui, it->icon, lx, r.y + (r.h - size) / 2, size, it->level, it->dot);
    lx += size + 12;
    if (it->tag) {
        int tw = chip_width(ui, it->tag, r.w / 3);
        chip(ui, rx - tw, r.y + (r.h - 34) / 2, tw, it->tag, C_ACCENT, C_ACCENT_DEEP);
        rx -= tw + 14;
    }
    int vw = tg_ui_text_width(ui, TG_FONT_SMALL, it->value);
    int max = slim ? (rx - lx) / 2 : rx - lx - 220;
    if (vw > max) vw = max;
    text_fit(ui, TG_FONT_SMALL, rx - vw, r.y + (r.h - 37) / 2 + 2, it->value, vw, C_MUTED);
    int font = slim ? TG_FONT_SMALL : TG_FONT_BODY;
    text_fit(ui, font, lx, r.y + (r.h - tg_ui_line_height(ui, font)) / 2 + 2, it->label, rx - vw - 16 - lx, C_TEXT);
}

static void draw_alert(tg_ui *ui, const tg_ui_item *it, pb r, int focused) {
    uint32_t lc = C_DANGER;
    if (focused) {
        tg_ui_rect(ui, r.x, r.y, r.w, r.h, 12, C_PANE_SEL);
        tg_ui_rect(ui, r.x + 2, r.y + 3, 4, r.h - 6, 2, lc);
    }
    int bw = chip_width(ui, "ERR", r.w);
    chip(ui, r.x + 12, r.y + (r.h - 34) / 2, bw, "ERR", lc, C_PANE_CHIP);
    int cx = tg_ui_text_width(ui, TG_FONT_TITLE, "›"), tx = r.x + r.w - 12 - cx;
    tg_ui_text(ui, TG_FONT_TITLE, tx, r.y + (r.h - 74) / 2, "›", focused ? C_ACCENT : C_MUTED);
    int tw = it->value ? tg_ui_text_width(ui, TG_FONT_SMALL, it->value) : 0;
    if (it->value) tg_ui_text(ui, TG_FONT_SMALL, tx - 14 - tw, r.y + (r.h - 37) / 2 + 1, it->value, 0xff819698u);
    int lx = r.x + 12 + bw + 12;
    text_fit(ui, TG_FONT_SMALL, lx, r.y + (r.h - 37) / 2 + 1, it->label, tx - tw - 28 - lx, 0xffffb4b4u);
}

static void draw_log(tg_ui *ui, const tg_ui_item *it, pb r, int focused) {
    int lvl = it->level;
    uint32_t lc = lvl == 2 ? C_DANGER : lvl == 1 ? TG_UI_DOT_AMBER : 0xff4f6366u;
    uint32_t tc = lvl == 2 ? 0xffffb4b4u : lvl == 1 ? 0xffffd98au : 0xffc9d4d5u;
    if (lvl) tg_ui_rect(ui, r.x, r.y + 1, r.w, r.h - 2, 8, lvl == 2 ? 0x30e5484du : 0x22ffb020u);
    if (focused) tg_ui_outline(ui, r.x, r.y + 1, r.w, r.h - 2, 8, 2, C_ACCENT);
    int mh = tg_ui_line_height(ui, TG_FONT_MONO), ty = r.y + (r.h - mh) / 2 + 1;
    const char *tag = lvl == 2 ? "ERR" : lvl == 1 ? "WRN" : "INF";
    int bw = tg_ui_text_width(ui, TG_FONT_MONO, tag) + 16;
    tg_ui_rect(ui, r.x + 10, r.y + 6, bw, r.h - 12, 6, lc);
    tg_ui_text(ui, TG_FONT_MONO, r.x + 18, ty, tag, lvl ? C_ACCENT_INK : C_TEXT);
    int tx = r.x + 10 + bw + 14;
    if (it->value && *it->value) {
        tg_ui_text(ui, TG_FONT_MONO, tx, ty, it->value, 0xff819698u);
        tx += tg_ui_text_width(ui, TG_FONT_MONO, it->value) + 16;
    }
    text_fit(ui, TG_FONT_MONO, tx, ty, it->label, r.x + r.w - 14 - tx, tc);
}

static void pane_row(tg_ui *ui, const tg_ui_item *it, pb r, int focused) {
    if (it->kind == TG_ITEM_HEADER) {
        int sh = tg_ui_line_height(ui, TG_FONT_SMALL), w = text_fit(ui, TG_FONT_SMALL, r.x, r.y + 2, it->label, r.w, C_ACCENT);
        tg_ui_rect(ui, r.x + w + 18, r.y + 2 + sh / 2, r.w - w - 18, 1, 0, C_LINE);
        return;
    }
    if (it->kind == TG_ITEM_NOTE) {
        text_fit(ui, TG_FONT_SMALL, r.x, r.y + (r.h - 37) / 2 + 1, it->label, r.w, C_MUTED);
        return;
    }
    if (it->kind == TG_ITEM_LIVE || it->kind == TG_ITEM_ROW) { draw_reading(ui, it, r); return; }
    if (it->kind == TG_ITEM_ALERT) { draw_alert(ui, it, r, focused); return; }
    if (it->kind == TG_ITEM_LOG) { draw_log(ui, it, r, focused); return; }
    int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
    int rx = r.x + r.w - 24;
    row_shell(ui, r, focused, it->danger);
    int lx = r.x + 26, vw = 0;
    if (it->icon) {
        tg_icon(ui, it->icon, lx, r.y + (r.h - 28) / 2, 28, it->level, it->danger && !focused ? C_DANGER : focused ? C_TEXT : C_MUTED);
        lx += 40;
    }
    switch (it->kind) {
    case TG_ITEM_TOGGLE:
        vw = toggle(ui, rx, r.y + (r.h - SWITCH_H) / 2, it->value && *it->value == '1');
        break;
    case TG_ITEM_CHOICE: {
        int aw = tg_ui_text_width(ui, TG_FONT_STRONG, "‹");
        int cw = (it->value ? tg_ui_text_width(ui, TG_FONT_STRONG, it->value) : 0) + 44;
        if (cw > r.w / 2 - 2 * aw - 32) cw = r.w / 2 - 2 * aw - 32;
        int ch = lh + 12, cy = r.y + (r.h - ch) / 2, vy = r.y + (r.h - lh) / 2 + 2;
        vw = aw + 16 + cw + 16 + aw;
        tg_ui_text(ui, TG_FONT_STRONG, rx - vw, vy, "‹", focused ? C_ACCENT : C_MUTED);
        tg_ui_rect(ui, rx - aw - 16 - cw, cy, cw, ch, ch / 2, C_PANE_CHIP);
        text_fit(ui, TG_FONT_STRONG, rx - aw - 16 - cw + 22, vy, it->value ? it->value : "", cw - 44, focused ? C_ACCENT : C_TEXT);
        tg_ui_text(ui, TG_FONT_STRONG, rx - aw, vy, "›", focused ? C_ACCENT : C_MUTED);
        break;
    }
    case TG_ITEM_PICKER: {
        int tw = it->value ? tg_ui_text_width(ui, TG_FONT_STRONG, it->value) : 0;
        int cw = tw + 70, ch = lh + 14, max = r.w / 2;
        if (cw > max) { tw -= cw - max; cw = max; }
        int cx = rx - cw, cy = r.y + (r.h - ch) / 2, vy = r.y + (r.h - lh) / 2 + 2;
        tg_ui_rect(ui, cx, cy, cw, ch, 14, C_PANE_CHIP);
        tg_ui_outline(ui, cx, cy, cw, ch, 14, 2, focused ? C_ACCENT : C_MUTED);
        text_fit(ui, TG_FONT_STRONG, cx + 22, vy, it->value ? it->value : "", tw, focused ? C_ACCENT : C_TEXT);
        int tx = cx + cw - 24 - 18, ty = cy + ch / 2 - 4;
        for (int k = 0; k < 9; k++) tg_ui_rect(ui, tx + k, ty + k, 18 - 2 * k, 1, 0, focused ? C_ACCENT : C_MUTED);
        vw = cw;
        break;
    }
    case TG_ITEM_SLIDER: {
        int bw = 280, sbh = 12, bx = rx - bw, by = r.y + (r.h - sbh) / 2;
        int64_t span = (int64_t)it->max - it->min;
        int p = it->pos < it->min ? it->min : it->pos > it->max ? it->max : it->pos;
        int fill = span > 0 ? (int)(((int64_t)p - it->min) * bw / span) : 0;
        tg_ui_rect(ui, bx, by, bw, sbh, sbh / 2, C_OFF);
        if (fill > 0) tg_ui_rect(ui, bx, by, fill, sbh, sbh / 2, C_ACCENT);
        tg_ui_rect(ui, bx + fill - 16, by + sbh / 2 - 16, 32, 32, 16, focused ? C_ACCENT : 0xffc9d4d5u);
        const char *v = it->value ? it->value : "";
        int tw = tg_ui_text_width(ui, TG_FONT_BODY, v), max = (r.w - bw - 80) / 2;
        if (tw > max) tw = max;
        text_fit(ui, TG_FONT_BODY, bx - 32 - tw, r.y + (r.h - 48) / 2 + 2, v, tw, focused ? C_ACCENT : C_TEXT);
        vw = bw + 32 + tw + 16;
        break;
    }
    case TG_ITEM_SUBMENU: {
        int tl = tg_ui_line_height(ui, TG_FONT_TITLE), cw = tg_ui_text_width(ui, TG_FONT_TITLE, "›");
        tg_ui_text(ui, TG_FONT_TITLE, rx - cw, r.y + (r.h - tl) / 2, "›", focused ? C_ACCENT : C_MUTED);
        vw = cw;
        if (it->value && *it->value) {
            int tw = tg_ui_text_width(ui, TG_FONT_BODY, it->value), max = r.w / 2 - cw;
            if (tw > max) tw = max;
            text_fit(ui, TG_FONT_BODY, rx - cw - 20 - tw, r.y + (r.h - 48) / 2 + 2, it->value, tw, C_MUTED);
            vw += 20 + tw;
        }
        break;
    }
    case TG_ITEM_ACTION: {
        int cw = tg_ui_text_width(ui, TG_FONT_STRONG, "OK");
        tg_ui_text(ui, TG_FONT_STRONG, rx - cw, r.y + (r.h - lh) / 2 + 2, "OK", focused ? C_ACCENT : C_MUTED);
        vw = cw;
        break;
    }
    default: break;
    }
    int ty = it->detail ? r.y + 8 : r.y + (r.h - lh) / 2 + 2;
    if (it->dot) { dot(ui, lx, ty + (lh - 20) / 2, it->dot); lx += 32; }
    int maxw = rx - vw - 24 - lx;
    int tagw = it->tag ? tg_ui_text_width(ui, TG_FONT_SMALL, it->tag) + 34 : 0;
    int lw = text_fit(ui, focused ? TG_FONT_STRONG : TG_FONT_BODY, lx, ty, it->label, maxw - tagw,
                      it->danger && !focused ? C_DANGER : C_TEXT);
    if (it->tag) chip(ui, lx + lw + 14, ty + (lh - 34) / 2, tagw - 12, it->tag, C_MUTED, C_PANE_CHIP);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, lx, ty + 46, it->detail, maxw, C_MUTED);
}

static void draw_bar(tg_ui *ui, const tg_ui_item *it, pb r, int focused) {
    int n = it->value ? atoi(it->value) : 0, dirty = n > 0;
    uint32_t bg = !dirty ? C_PANE_TILE : focused ? C_ACCENT : C_ACCENT_DEEP;
    uint32_t fg = !dirty ? C_MUTED : focused ? C_ACCENT_INK : C_ACCENT;
    int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
    tg_ui_rect(ui, r.x, r.y, r.w, r.h, 20, bg);
    tg_ui_outline(ui, r.x, r.y, r.w, r.h, 20, 2, dirty ? C_ACCENT : C_LINE);
    if (focused) {
        tg_ui_outline(ui, r.x - 3, r.y - 3, r.w + 6, r.h + 6, 23, 3, C_ACCENT);
    }
    dot(ui, r.x + 26, r.y + (r.h - 20) / 2, dirty ? (focused ? C_ACCENT_INK : C_ACCENT) : C_MUTED);
    int lw = tg_ui_text(ui, TG_FONT_STRONG, r.x + 56, r.y + (r.h - lh) / 2 + 2, it->label, fg);
    int vw = tg_ui_text_width(ui, TG_FONT_STRONG, it->value);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, r.x + 78 + lw, r.y + (r.h - 37) / 2,
                             it->detail, r.w - 120 - lw - vw, dirty && !focused ? 0xff9fc7c2u : fg);
    if (it->value && dirty) {
        tg_ui_text(ui, TG_FONT_STRONG, r.x + r.w - 26 - vw, r.y + (r.h - lh) / 2 + 2, it->value, fg);
    }
}

static int row_box(tg_ui *ui, int *x, int *y, int *w, int *h) {
    if (!ui->row_box_ok) return -1;
    if (x) *x = ui->row_box[0];
    if (y) *y = ui->row_box[1];
    if (w) *w = ui->row_box[2];
    if (h) *h = ui->row_box[3];
    return 0;
}

static int item_h(const tg_ui_item *it) {
    switch (it->kind) {
    case TG_ITEM_HEADER: return P_HEAD;
    case TG_ITEM_HERO: return P_HERO;
    case TG_ITEM_LIVE: return P_LIVE;
    case TG_ITEM_ROW: return P_SLIM;
    case TG_ITEM_ALERT: return P_ALERT;
    case TG_ITEM_NOTE: return P_NOTE;
    case TG_ITEM_LOG: return 46;
    case TG_ITEM_FILTER: return P_STRIP;
    default: return P_ROW;
    }
}

static int item_gap(const tg_ui_item *it) {
    switch (it->kind) {
    case TG_ITEM_FILTER: return P_STRIP_GAP;
    case TG_ITEM_LOG: return 6;
    case TG_ITEM_HEADER: return P_HEAD_GAP;
    case TG_ITEM_LIVE: return P_LIVE_GAP;
    case TG_ITEM_HERO: return P_HERO_GAP;
    case TG_ITEM_ROW: return P_SLIM_GAP;
    case TG_ITEM_ALERT: return P_ALERT_GAP;
    case TG_ITEM_NOTE: return P_SLIM_GAP;
    default: return P_ROW_GAP;
    }
}

static int strip_item(int kind) { return kind == TG_ITEM_FILTER; }

static int next_row(const tg_ui_item *items, int n, int i) {
    int kind = items[i++].kind;
    if (kind == TG_ITEM_HERO) while (i < n && items[i].kind == kind) i++;
    if (strip_item(kind)) while (i < n && strip_item(items[i].kind)) i++;
    return i;
}

static int first_visible(const tg_ui_item *items, int n, int target, int height) {
    int first = 0, used = 0;
    for (int i = 0; i < n && i <= target; i = next_row(items, n, i)) {
        used += item_h(&items[i]);
        while (used > height && first < i) {
            used -= item_h(&items[first]) + item_gap(&items[first]);
            first = next_row(items, n, first);
        }
        used += item_gap(&items[i]);
    }
    return first;
}

/* whether the rows from `first` all fit in `height` */
static int rows_fit(const tg_ui_item *items, int n, int first, int height) {
    int used = 0;
    for (int i = first; i < n; i = next_row(items, n, i)) {
        used += item_h(&items[i]);
        if (used > height) return 0;
        used += item_gap(&items[i]);
    }
    return 1;
}

static const char *pane_keys(const tg_ui_item *it) {
    switch (it->kind) {
    case TG_ITEM_SUBMENU: return "OK  open";
    case TG_ITEM_TOGGLE: return "OK  switch";
    case TG_ITEM_CHOICE: return "LEFT RIGHT  change";
    case TG_ITEM_PICKER: return "LEFT RIGHT  change   ·   OK  list";
    case TG_ITEM_SLIDER: return "LEFT RIGHT  adjust   ·   OK  step";
    case TG_ITEM_ACTION: return "OK  run";
    case TG_ITEM_BAR: return "OK  apply";
    case TG_ITEM_ALERT: return "OK  open";
    case TG_ITEM_LOG: return "OK  show the line   ·   UP DOWN  scroll";
    case TG_ITEM_FILTER: return "OK  list   ·   LEFT RIGHT  filters   ·   DOWN  lines";
    default: return NULL;
    }
}

/* Keycaps use drawn arrows because the font atlases do not contain arrow glyphs. */
static int hint_key(tg_ui *ui, int x, int y, const char *name, int dir) {
    int h = 30, w = dir ? 30 : tg_ui_text_width(ui, TG_FONT_SMALL, name) + 12;
    tg_ui_rect(ui, x, y, w, h, 5, C_PANE_CHIP);
    tg_ui_outline(ui, x, y, w, h, 5, 1, C_MUTED);
    if (dir) {
        int cx = x + w / 2, cy = y + h / 2;
        if (dir == TG_UI_UP || dir == TG_UI_DOWN) {
            tg_ui_rect(ui, cx - 1, cy - 7, 2, 14, 0, C_TEXT);
            for (int i = 0; i < 6; i++)
                tg_ui_rect(ui, cx - i - 1, cy + (dir == TG_UI_UP ? i - 7 : 6 - i), 2 * i + 2, 2, 0, C_TEXT);
        } else {
            tg_ui_rect(ui, cx - 7, cy - 1, 14, 2, 0, C_TEXT);
            for (int i = 0; i < 6; i++)
                tg_ui_rect(ui, cx + (dir == TG_UI_LEFT ? i - 7 : 6 - i), cy - i - 1, 2, 2 * i + 2, 0, C_TEXT);
        }
    } else {
        tg_ui_text(ui, TG_FONT_SMALL, x + 6, y + (h - tg_ui_line_height(ui, TG_FONT_SMALL)) / 2, name, C_TEXT);
    }
    return w;
}

static void hint_line(tg_ui *ui, int x, int y, int width, const char *line) {
    line = tr(line);
    int end = x + width;
    const char *p = line;
    while (p && *p && x < end) {
        const char *sep = strstr(p, "   ·   ");
        int len = sep ? (int)(sep - p) : (int)strlen(p);
        char part[256];
        if (len >= (int)sizeof part) len = sizeof part - 1;
        memcpy(part, p, (size_t)len);
        part[len] = 0;
        char *label = part;
        int dirs[4], ndirs = 0;
        const char *key = NULL;
        static const struct { const char *name; int dir; } directions[] = {
            { "UP", TG_UI_UP }, { "DOWN", TG_UI_DOWN }, { "LEFT", TG_UI_LEFT }, { "RIGHT", TG_UI_RIGHT }
        };
        while (ndirs < 4) {
            size_t i;
            for (i = 0; i < sizeof directions / sizeof directions[0]; i++) {
                size_t n = strlen(directions[i].name);
                if (!strncmp(label, directions[i].name, n) && (label[n] == ' ' || !label[n])) {
                    dirs[ndirs++] = directions[i].dir;
                    label += n;
                    break;
                }
            }
            if (i == sizeof directions / sizeof directions[0] || label[0] != ' ' || label[1] == ' ') break;
            label++;
        }
        if (!ndirs && !strncmp(part, "OK", 2) && (part[2] == ' ' || !part[2])) { key = "OK"; label += 2; }
        else if (!ndirs && !strncmp(part, "BACK", 4) && (part[4] == ' ' || !part[4])) { key = "BACK"; label += 4; }
        while (*label == ' ') label++;
        if ((ndirs || key) && *label >= 'a' && *label <= 'z') *label -= 'a' - 'A';
        int kw = ndirs ? ndirs * 30 + (ndirs - 1) * 3 : key ? tg_ui_text_width(ui, TG_FONT_SMALL, key) + 12 : 0;
        if (x + kw > end) break;
        for (int i = 0; i < ndirs; i++) x += hint_key(ui, x, y + 3, NULL, dirs[i]) + (i + 1 < ndirs ? 3 : 0);
        if (key) x += hint_key(ui, x, y + 3, key, 0);
        if (kw && *label) x += 7;
        if (*label && x < end) {
            text_fit(ui, TG_FONT_SMALL, x, y, label, end - x, C_MUTED);
            x += tg_ui_text_width(ui, TG_FONT_SMALL, label);
        }
        x += 18;
        p = sep ? sep + strlen("   ·   ") : NULL;
    }
}

static int strip_pill_w(tg_ui *ui, const tg_ui_item *it) {
    return tg_ui_text_width(ui, TG_FONT_SMALL, it->label ? it->label : "") + 54;
}

static void draw_strip(tg_ui *ui, const tg_ui_item *items, int n, pb r, int sel, int focus) {
    int natural = 0, space = r.w - 8 * (n - 1);
    for (int i = 0; i < n; i++) natural += strip_pill_w(ui, &items[i]);
    int x = r.x;
    int h = 46, y = r.y + (r.h - h) / 2, sh = tg_ui_line_height(ui, TG_FONT_SMALL);
    for (int i = 0; i < n; i++) {
        int w = strip_pill_w(ui, &items[i]);
        if (space < natural) w = (int)((int64_t)w * space / natural);
        tg_ui_rect(ui, x, y, w, h, h / 2, C_PANE_CHIP);
        if (i == sel && focus) tg_ui_outline(ui, x + 2, y + 2, w - 4, h - 4, h / 2 - 2, 2, C_ACCENT);
        else tg_ui_outline(ui, x, y, w, h, h / 2, 1, C_LINE);
        text_fit(ui, TG_FONT_SMALL, x + 16, y + (h - sh) / 2 + 2, items[i].label ? items[i].label : "", w - 52, C_TEXT);
        int tx = x + w - 24, ty = y + h / 2 - 4;
        for (int j = 0; j < 9; j++) tg_ui_rect(ui, tx + j, ty + j, 18 - 2 * j, 1, 0, C_TEXT);
        if (i == sel) {
            ui->row_box[0] = x; ui->row_box[1] = y; ui->row_box[2] = w; ui->row_box[3] = h;
            ui->row_box_ok = 1;
        }
        x += w + 8;
    }
}

#ifdef TG_HOST
/* host tests read what each screen says from $TG_UI_TEXT: a block of tab-separated lines per frame */
static void pane_text(const tg_ui_screen *s) {
    const char *path = getenv("TG_UI_TEXT");
    FILE *f = path ? fopen(path, "a") : NULL;
    if (!f) return;
#define TXT_OF(v) ((v) ? (v) : "")
    fprintf(f, "screen\t%s\t%s\t%d\n", TXT_OF(s->head.title), TXT_OF(s->head.note), s->focus);
    for (int i = 0; i < s->nlive; i++)
        fprintf(f, "live\t%s\t%s\t%08x\n", TXT_OF(s->live[i].label), TXT_OF(s->live[i].value), s->live[i].dot);
    for (int i = 0; i < s->n; i++) {
        const tg_ui_item *it = &s->items[i];
        fprintf(f, "item\t%d\t%s\t%s\t%s\t%s\t%08x\t%d\t%d%s\n", it->kind, TXT_OF(it->label), TXT_OF(it->value),
                TXT_OF(it->detail), TXT_OF(it->tag), it->dot, it->icon, it->level,
                s->focus && i == s->sel ? "\t*" : "");
    }
#undef TXT_OF
    fclose(f);
}
#endif

void tg_ui_pane(tg_ui *ui, const tg_ui_screen *s) {
    pb c = cbox(ui);
    ui_state_pane(ui, s);
#ifdef TG_HOST
    pane_text(s);
#endif
    memset(ui->px, 0, (size_t)TG_UI_W * TG_UI_H * 4);
    if (ui->popup) {
        soft_card(ui, c.x, c.y, c.w, c.h, C_CARD);
        c = (pb){ c.x + POP_FADE_X, c.y + POP_FADE_Y, c.w - 2 * POP_FADE_X, c.h - 2 * POP_FADE_Y };
    } else tg_ui_rect(ui, c.x, c.y, c.w, c.h, CARD_R, C_CARD);
    pb rail = { c.x + PAD, c.y + PAD, RAIL_W, c.h - 2 * PAD };
    int px = rail.x + rail.w + PANE_GAP;
    int pw = c.x + c.w - PAD - px;
    int top = c.y + PAD + 125;
    int hints_y = c.y + c.h - PAD - 37;
    int bar_index = s->n && s->items[s->n - 1].kind == TG_ITEM_BAR ? s->n - 1 : -1;
    int bar_y = hints_y - 12 - P_BAR;
    int foot = bar_index >= 0 ? bar_y - 12 : hints_y - 12;
    int rows = bar_index >= 0 ? bar_index : s->n;
    int pin = s->pinned > 0 && s->pinned <= rows ? s->pinned : 0, pin_h = 0;
    for (int i = rows - pin; i < rows; i++) pin_h += item_h(&s->items[i]) + (i + 1 < rows ? item_gap(&s->items[i]) : 0);
    /* contract limits.settings_strings (6) keeps a console page's strings and header (272 px) under this
     * half of the pane even with an Apply bar (309 px) */
    if (pin_h > (foot - top) / 2) pin = pin_h = 0;
    int pin_y = foot - pin_h;
    int bottom = pin ? pin_y - 12 : foot;

    brand_mark(ui, rail.x + 30, rail.y + 30, 60);
    for (int i = 0; i < s->ntabs && i < 8; i++) {
        pb t = { rail.x, rail.y + 150 + i * (TAB_H + TAB_GAP), rail.w, TAB_H };
        if (i == s->ntabs - 1 && s->ntabs > 3) {   /* the last page stands apart at the foot, under a line */
            t.y = rail.y + rail.h - TAB_H;
            tg_ui_rect(ui, rail.x + 30, t.y - 18, rail.w - 60, 1, 0, C_LINE);
        }
        draw_tab(ui, &s->tabs[i], t, i == s->tab, s->focus == 0, s->dim_rail);
    }
    draw_live(ui, s, rail);

    draw_head(ui, s, c, px, pw);
    ui->row_box_ok = 0;
    int n = rows - pin;
    int sel = s->focus ? s->sel : -1;
    int target = sel >= n ? n - 1 : sel;
    int first = first_visible(s->items, n, target, bottom - top);
    /* rows hidden below: a marker under the last row shown says how many, in room kept for it */
    int mark_h = tg_ui_line_height(ui, TG_FONT_SMALL) + 8;
    if (!rows_fit(s->items, n, first, bottom - top)) {
        bottom -= mark_h;
        first = first_visible(s->items, n, target, bottom - top);
    }
    int y = top, end = top, more = 0;
    for (int i = first; i < n;) {
        const tg_ui_item *it = &s->items[i];
        int k = next_row(s->items, n, i) - i;
        if (it->kind == TG_ITEM_HERO) {
            int h = item_h(it);
            if (y + h > bottom) { more = n - i; break; }
            int tw = (pw - P_HERO_GAP * (k - 1)) / k;
            for (int j = 0; j < k; j++) {
                pb r = { px + j * (tw + P_HERO_GAP), y, tw, h };
                draw_hero(ui, &s->items[i + j], r);
            }
            end = y + h;
            y += h + item_gap(it);
            i += k;
            continue;
        }
        if (strip_item(it->kind)) {
            if (y + P_STRIP > bottom) { more = n - i; break; }
            pb r = { px, y, pw, P_STRIP };
            draw_strip(ui, it, k, r, sel - i, s->focus);
            end = y + P_STRIP;
            y += P_STRIP + P_STRIP_GAP;
            i += k;
            continue;
        }
        int h = item_h(it);
        if (y + h > bottom) { more = n - i; break; }
        pb r = { px, y, pw, h };
        pane_row(ui, it, r, i == sel && s->focus == 1);
        if (i == sel) {
            ui->row_box[0] = r.x; ui->row_box[1] = r.y; ui->row_box[2] = r.w; ui->row_box[3] = r.h;
            ui->row_box_ok = 1;
        }
        end = y + h;
        y += h + item_gap(it);
        i++;
    }
    if (more) {
        char m[32];
        snprintf(m, sizeof m, "···  %d %s", more, tr("more"));
        tg_ui_text(ui, TG_FONT_SMALL, px + (pw - tg_ui_text_width(ui, TG_FONT_SMALL, m)) / 2, end + 6, m, C_ACCENT);
    }
    if (first > 0) tg_ui_text(ui, TG_FONT_SMALL, px + pw / 2, top - 28, "···", C_MUTED);
    for (int i = n, py = pin_y; i < rows; i++) {
        const tg_ui_item *it = &s->items[i];
        pb r = { px, py, pw, item_h(it) };
        pane_row(ui, it, r, i == sel && s->focus == 1);
        py += r.h + item_gap(it);
    }
    if (bar_index >= 0) {
        pb r = { px, bar_y, pw, P_BAR };
        draw_bar(ui, &s->items[bar_index], r, sel == bar_index && s->focus == 1);
        if (sel == bar_index) {
            ui->row_box[0] = r.x; ui->row_box[1] = r.y; ui->row_box[2] = r.w; ui->row_box[3] = r.h;
            ui->row_box_ok = 1;
        }
    }
    char line[400];
    if (s->focus == 0) {
        int enter = tg_ui_move(s->items, s->n, 0, 0) >= 0;
        snprintf(line, sizeof line, "UP DOWN  categories   ·   %sBACK  close", enter ? "OK  open   ·   " : "");
    } else {
        const char *k = sel >= 0 && sel < s->n ? pane_keys(&s->items[sel]) : NULL;
        if (k && s->hint && *s->hint) snprintf(line, sizeof line, "%s   ·   %s", k, s->hint);
        else snprintf(line, sizeof line, "%s", k ? k : s->hint ? s->hint : "");
    }
    hint_line(ui, px, hints_y, pw, line);
}

/* ---- the overlays ------------------------------------------------------- */

static void restore(tg_ui *ui, const uint32_t *save, pb r) {
    for (int y = 0; y < r.h; y++)
        memcpy(ui->px + (size_t)(r.y + y) * TG_UI_W + r.x, save + (size_t)y * r.w, (size_t)r.w * 4);
}

static void scrim(tg_ui *ui) {
    pb c = cbox(ui);
    tg_ui_rect(ui, c.x, c.y, c.w, c.h, 40, C_SCRIM);
}

static int wrap_lines(tg_ui *ui, int font, const char *text, int max_w, char out[3][160], int *n) {
    int lines = 0;
    const char *p = text;
    while (p && *p && lines < 3) {
        int take = (int)strlen(p);
        char buf[160];
        for (;;) {
            if (take > 159) take = 159;
            memcpy(buf, p, (size_t)take);
            buf[take] = 0;
            char *sp = strrchr(buf, ' ');
            if (tg_ui_text_width(ui, font, buf) <= max_w) break;
            if (!sp) { if (take > 1) take--; else break; continue; }
            take = (int)(sp - buf);
            if (take <= 0) break;
        }
        memcpy(out[lines], buf, (size_t)take + 1);
        out[lines][take] = 0;
        p += take;
        while (*p == ' ') p++;
        lines++;
    }
    *n = lines;
    return lines;
}

int tg_ui_dialog(tg_ui *ui, const char *title, const char *text, const char *ok, const char *alt, int danger) {
    pb c = cbox(ui);
    int w = 720, h = 410, x = c.x + (c.w - w) / 2, y = c.y + (c.h - h) / 2;
    pb box = { x, y, w, h };
    uint32_t *base = malloc((size_t)w * (size_t)h * 4);
    if (!base) return -1;
    scrim(ui);
    for (int r = 0; r < h; r++)
        memcpy(base + (size_t)r * w, ui->px + (size_t)(y + r) * TG_UI_W + x, (size_t)w * 4);
    int focus = danger ? 1 : 0;
    for (;;) {
        restore(ui, base, box);
        tg_ui_rect(ui, x, y, w, h, 32, C_CARD);
        tg_ui_text(ui, TG_FONT_STRONG, x + 40, y + 30, title, C_TEXT);
        if (text) {
            char lines[3][160];
            int nl = 0;
            wrap_lines(ui, TG_FONT_BODY, text, w - 80, lines, &nl);
            for (int i = 0; i < nl; i++) tg_ui_text(ui, TG_FONT_BODY, x + 40, y + 92 + i * 48, lines[i], C_MUTED);
        }
        int bw = (w - 3 * 28) / 2, by = y + h - 40 - 84, bh = 84;
        int bxx[2] = { x + 28, x + 28 + bw + 28 };
        const char *labels[2] = { ok, alt ? alt : "Cancel" };
        for (int i = 0; i < 2; i++) {
            int sel = i == focus;
            uint32_t fill = i == 0 ? (danger ? C_DANGER : C_ACCENT) : 0;
            if (sel) tg_ui_rect(ui, bxx[i], by, bw, bh, bh / 2, fill ? fill : C_ACCENT_DEEP);
            tg_ui_outline(ui, bxx[i], by, bw, bh, bh / 2, sel ? 3 : 2, i == 0 ? (danger ? C_DANGER : C_ACCENT) : C_MUTED);
            int lw = tg_ui_text_width(ui, TG_FONT_STRONG, labels[i]);
            uint32_t ink = !sel ? (i == 0 ? (danger ? C_DANGER : C_ACCENT) : C_TEXT)
                               : fill ? (danger ? 0xffffffffu : C_ACCENT_INK) : C_ACCENT;
            tg_ui_text(ui, TG_FONT_STRONG, bxx[i] + (bw - lw) / 2, by + (bh - 48) / 2 + 2, labels[i], ink);
        }
        ui_state_dialog(ui, title, text, ok, alt, danger, focus);
        tg_ui_present(ui);
        int k = tg_ui_key(ui, -1);
        if (k == TG_UI_LEFT) focus = 0;
        if (k == TG_UI_RIGHT) focus = 1;
        if (k == TG_UI_OK || k == TG_UI_BACK || k == TG_UI_EXIT) {
            free(base);
            ui_state_modal_end(ui);
            return k == TG_UI_EXIT ? -1 : k == TG_UI_OK && focus == 0;
        }
    }
}

#define DETAIL_LINES 640

/* the longest prefix of text (at most len bytes, ending on a character) that fits max_w; one
 * character at least, so a narrow box still advances */
static int fit_bytes(tg_ui *ui, int font, const char *text, int len, int max_w) {
    char buf[256];
    int lo = 0, hi = len < 255 ? len : 255;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2, cut = mid;
        while (cut > lo && ((unsigned char)text[cut] & 0xc0) == 0x80) cut--;
        memcpy(buf, text, (size_t)cut);
        buf[cut] = 0;
        if (cut > lo && tg_ui_text_width(ui, font, buf) <= max_w) lo = cut;
        else hi = mid - 1;
    }
    if (lo) return lo;
    int one = 1;
    while (one < len && ((unsigned char)text[one] & 0xc0) == 0x80) one++;
    return one;
}

/* All of text, wrapped at spaces where it can and anywhere where it cannot; start[i] and len[i] are
 * line i's bytes. Returns the line count, DETAIL_LINES at most. */
static int wrap_all(tg_ui *ui, int font, const char *text, int max_w, int *start, int *len) {
    int n = 0, at = 0, total = (int)strlen(text);
    while (at < total && n < DETAIL_LINES) {
        int take = fit_bytes(ui, font, text + at, total - at, max_w);
        if (at + take < total) {
            int sp = take;
            while (sp > 1 && text[at + sp] != ' ') sp--;
            if (text[at + sp] == ' ' && sp > 0) take = sp;
        }
        start[n] = at;
        len[n++] = take;
        at += take;
        while (at < total && text[at] == ' ') at++;
    }
    return n;
}

#ifdef TG_HOST
static void detail_text(const char *title, const char *text, const int *start, const int *len, int n) {
    const char *path = getenv("TG_UI_TEXT");
    FILE *f = path ? fopen(path, "a") : NULL;
    if (!f) return;
    fprintf(f, "detail\t%s\n", title);
    for (int i = 0; i < n; i++) fprintf(f, "wrap\t%.*s\n", len[i], text + start[i]);
    fclose(f);
}
#endif

int tg_ui_detail(tg_ui *ui, const char *title, const char *text, int level) {
    pb c = cbox(ui);
    int w = 1040, h = 640, x = c.x + (c.w - w) / 2, y = c.y + (c.h - h) / 2;
    int pad = 40, top = y + 110, hint_y = y + h - 40 - 37;
    int lh = tg_ui_line_height(ui, TG_FONT_MONO);
    int vis = (hint_y - 16 - top) / lh;
    int start[DETAIL_LINES], len[DETAIL_LINES];
    int n = wrap_all(ui, TG_FONT_MONO, text, w - 2 * pad, start, len);
#ifdef TG_HOST
    detail_text(title, text, start, len, n);
#endif
    pb box = { x, y, w, h };
    uint32_t *base = malloc((size_t)w * (size_t)h * 4);
    if (!base) return -1;
    scrim(ui);
    for (int r = 0; r < h; r++)
        memcpy(base + (size_t)r * w, ui->px + (size_t)(y + r) * TG_UI_W + x, (size_t)w * 4);
    uint32_t tc = level == 2 ? C_DANGER : level == 1 ? TG_UI_DOT_AMBER : C_TEXT;
    int first = 0;
    for (;;) {
        restore(ui, base, box);
        tg_ui_rect(ui, x, y, w, h, 32, C_CARD);
        text_fit(ui, TG_FONT_STRONG, x + pad, y + 30, title, w - 2 * pad, tc);
        tg_ui_rect(ui, x + pad, y + 92, w - 2 * pad, 1, 0, C_LINE);
        for (int i = 0; i < vis && first + i < n; i++) {
            char buf[256];
            int k = len[first + i] < 255 ? len[first + i] : 255;
            memcpy(buf, text + start[first + i], (size_t)k);
            buf[k] = 0;
            tg_ui_text(ui, TG_FONT_MONO, x + pad, top + i * lh, buf, 0xffc9d4d5u);
        }
        char hint[96];
        if (n > vis) snprintf(hint, sizeof hint, "UP DOWN  scroll   ·   OK  close   ·   %d-%d of %d", first + 1,
                              first + vis < n ? first + vis : n, n);
        else snprintf(hint, sizeof hint, "OK  close");
        hint_line(ui, x + pad, hint_y, w - 2 * pad, hint);
        ui_state_detail(ui, title, text, first, n);
        tg_ui_present(ui);
        int k = tg_ui_key(ui, -1);
        if (k == TG_UI_UP && first > 0) first--;
        if (k == TG_UI_DOWN && first + vis < n) first++;
        if (k == TG_UI_OK || k == TG_UI_BACK || k == TG_UI_LEFT || k == TG_UI_EXIT) {
            free(base);
            ui_state_modal_end(ui);
            return k == TG_UI_EXIT ? -1 : 0;
        }
    }
}

int tg_ui_dropdown(tg_ui *ui, const char *title, const char *const *options, int n, int current) {
    pb c = cbox(ui);
    if (n <= 0) return -1;
    int vis = n > 8 ? 8 : n;
    int w = 520, rowh = 62, h = 16 + 37 + 10 + vis * rowh + 16 + 52;
    int x = c.x + c.w - PAD - w, y = c.y + 214;
    int rx = 0, ry = 0, rw = 0, rh = 0;
    if (row_box(ui, &rx, &ry, &rw, &rh) == 0) {
        x = rw < w ? rx : rx + rw - w;   /* a pill narrower than the list: under its left edge */
        if (x < c.x + PAD) x = c.x + PAD;
        if (x + w > c.x + c.w - PAD) x = c.x + c.w - PAD - w;
        y = ry + rh + 8;
        if (y + h > c.y + c.h - PAD) y = ry - h - 8;
        if (y < c.y + PAD) y = c.y + PAD;
    }
    pb box = { x, y, w, h };
    uint32_t *base = malloc((size_t)w * (size_t)h * 4);
    if (!base) return -1;
    scrim(ui);
    for (int r = 0; r < h; r++)
        memcpy(base + (size_t)r * w, ui->px + (size_t)(y + r) * TG_UI_W + x, (size_t)w * 4);
    int sel = current >= 0 && current < n ? current : 0, start = 0;
    for (;;) {
        if (sel < start) start = sel;
        if (sel >= start + vis) start = sel - vis + 1;
        restore(ui, base, box);
        tg_ui_rect(ui, x, y, w, h, 24, C_CARD);
        text_fit(ui, TG_FONT_SMALL, x + 22, y + 12, title, w - 44, C_ACCENT);
        for (int j = 0; j < vis && start + j < n; j++) {
            int i = start + j, oy = y + 16 + 37 + j * rowh;
            if (i == sel) {
                tg_ui_rect(ui, x + 12, oy, w - 24, rowh - 6, 14, C_PANE_SEL);
                tg_ui_outline(ui, x + 12, oy, w - 24, rowh - 6, 14, 2, C_ACCENT);
            }
            text_fit(ui, TG_FONT_STRONG, x + 32, oy + (rowh - 6 - 48) / 2 + 2, options[i], w - 100,
                     i == current ? C_ACCENT : C_TEXT);
            if (i == current) dot(ui, x + w - 40, oy + (rowh - 6 - 14) / 2, C_ACCENT);
        }
        hint_line(ui, x + 22, y + h - 42, w - 44, "UP DOWN  choose   ·   OK  pick   ·   BACK");
        ui_state_dropdown(ui, title, options, n, current, sel);
        tg_ui_present(ui);
        int k = tg_ui_key(ui, -1);
        if (k == TG_UI_UP) sel = (sel - 1 + n) % n;
        else if (k == TG_UI_DOWN) sel = (sel + 1) % n;
        else if (k == TG_UI_OK || k == TG_UI_RIGHT || k == TG_UI_BACK || k == TG_UI_LEFT || k == TG_UI_EXIT) {
            free(base);
            ui_state_modal_end(ui);
            return k == TG_UI_EXIT ? -2 : k == TG_UI_OK || k == TG_UI_RIGHT ? sel : -1;
        }
    }
}
