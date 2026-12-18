/*
 * choice — which picture the background mod serves, from its settings.
 * Header-only so a host test can drive it. SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef BG_CHOICE_H
#define BG_CHOICE_H

#include <stdio.h>
#include <string.h>

#define BG_MINE_NAME "My picture"        /* the uploaded picture */
#define BG_STOCK_NAME "DJI picture"      /* the stock file */

enum { BG_STOCK = -1, BG_MINE = -2 };    /* else a preset: an index into BG_PRESETS */

/* The shipped presets, in the order of mod.json's options; 0 is the default. A preset's
 * picture is assets/<slug>.jpg (1920x1080 JPEG), also shown in the web app. */
static const struct { const char *name, *slug; } BG_PRESETS[] = {
    { "Sharkskin", "sharkskin" },     { "Sharkskin 3D", "sharkskin3d" },
    { "tinkerglass", "tinkerglass" }, { "Aurora", "aurora" },
    { "Stars", "stars" },             { "Contours", "contours" },
};
#define BG_PRESET_COUNT ((int)(sizeof BG_PRESETS / sizeof BG_PRESETS[0]))

/* index of the preset called `name`, or -1 */
static inline int bg_preset_find(const char *name) {
    for (int i = 0; i < BG_PRESET_COUNT; i++)
        if (!strcmp(name, BG_PRESETS[i].name)) return i;
    return -1;
}

/* picture, enabled: the settings `picture` and `enabled` (mod 2.x), NULL when
 * unset; mine: the uploaded picture exists. An unknown picture is the default
 * preset, and "My picture" without one is DJI's (as before the presets). */
static inline int bg_decide(const char *picture, const char *enabled, int mine) {
    if (!picture) {
        /* settings from mod 2.x (remove after 2027-03): enabled=0 meant DJI's
         * picture, else an uploaded picture was shown */
        return enabled && !strcmp(enabled, "0") ? BG_STOCK : mine ? BG_MINE : 0;
    }
    if (!strcmp(picture, BG_MINE_NAME)) return mine ? BG_MINE : BG_STOCK;
    if (!strcmp(picture, BG_STOCK_NAME)) return BG_STOCK;
    int p = bg_preset_find(picture);
    return p >= 0 ? p : 0;
}

/* The preset's shipped file, below the mod's installed files directory `files`. */
static inline int bg_preset_path(int preset, const char *files, char *out, size_t n) {
    return snprintf(out, n, "%s/assets/%s.jpg", files, BG_PRESETS[preset].slug);
}

#endif
