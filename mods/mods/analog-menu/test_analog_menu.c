/* Host test for the AnalG3N DJI Native Cascade menu + QoL logic + renderer.
 *
 *   ./test_analog_menu
 *   ./test_analog_menu --render OUT.ppm [theme.json] [depth 0-2] [cat 0-4] [sub_row] [side 0|1] [mode 0|1]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/stat.h>

#define ODJI_ANALOG_TEST 1
#include "analog_menu.c"

static int fails;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

static void init_ui(am_ui_t *ui)
{
    memset(ui, 0, sizeof *ui);
    ui->depth = AM_DEPTH_RAIL;
    ui->cat = AM_CAT_ANALOG;
}

static void populate_mock_catalogs(void)
{
    static const char *const tn[7] = {
        "cyber", "dji-dark", "dji-light", "fpv-amber", "kestrel", "night-green", "stealth"
    };
    static const uint32_t ts[7] = {
        0xFF00F0FFu, 0xFF00D1C1u, 0xFF0A84FFu, 0xFFFF9F1Cu,
        0xFFFF6B35u, 0xFF39FF14u, 0xFF6B7785u
    };
    g_theme_count = 7;
    for (int i = 0; i < 7; i++) {
        snprintf(g_theme_names[i], sizeof g_theme_names[0], "%s", tn[i]);
        g_theme_swatches[i] = ts[i];
    }
    g_bg_count = 8;
    snprintf(g_bg_names[0], sizeof g_bg_names[0], "stock");
    snprintf(g_bg_names[1], sizeof g_bg_names[1], "analg3n_carbon.jpg");
    snprintf(g_bg_names[2], sizeof g_bg_names[2], "analg3n_horizon.jpg");
    snprintf(g_bg_names[3], sizeof g_bg_names[3], "analg3n_night_grid.jpg");
    snprintf(g_bg_names[4], sizeof g_bg_names[4], "analg3n_obsidian.jpg");
    snprintf(g_bg_names[5], sizeof g_bg_names[5], "analg3n_radar.jpg");
    snprintf(g_bg_names[6], sizeof g_bg_names[6], "analg3n_topo.jpg");
    snprintf(g_bg_names[7], sizeof g_bg_names[7], "analg3n_topo_clean.jpg");
}

static void preview(int argc, char **argv)
{
    const char *out        = argc > 2 ? argv[2] : "/tmp/analg3n_preview.ppm";
    const char *theme_path = argc > 3 ? argv[3] : NULL;
    int depth              = argc > 4 ? atoi(argv[4]) : 1;
    int cat                = argc > 5 ? atoi(argv[5]) : 0;
    int sub_row            = argc > 6 ? atoi(argv[6]) : 1;
    int side               = argc > 7 ? atoi(argv[7]) : 0;
    int mode               = argc > 8 ? atoi(argv[8]) : 1;
    const char *thumb_dir  = argc > 9 ? argv[9] : NULL;   /* render the recordings gallery */
    int clip_sel           = argc > 10 ? atoi(argv[10]) : 0;
    int clip_n             = argc > 11 ? atoi(argv[11]) : 20;

    populate_mock_catalogs();

    am_theme_t t;
    am_settings_t s;
    am_status_t st;
    am_ui_t ui;
    am_theme_defaults(&t);
    if (theme_path && strcmp(theme_path, "-") != 0) {
        char json[8192];
        FILE *f = fopen(theme_path, "rb");
        if (f) {
            size_t n = fread(json, 1, sizeof json - 1, f);
            json[n] = 0;
            fclose(f);
            am_theme_parse(json, &t);
        }
    }
    am_settings_defaults(&s);
    s.mode = mode ? 1 : 0;
    s.band = 4;
    s.channel = 2;
    s.freq_mhz = AM_BAND_FREQ[4][2];
    s.menu_side = side ? 1 : 0;
    s.dji_menu_beeps = 0;
    s.dji_warnings = 1;
    s.odji_menu_beeps = 1;
    s.sound_vol = 70;
    s.sound_pack = 2; /* SOFT CHIME */
    s.hide_cam_cal = 1; /* AUTO (15S) */
    s.night_stock_ui = 1;
    snprintf(s.home_bg, sizeof s.home_bg, "analg3n_obsidian.jpg");
    snprintf(s.theme, sizeof s.theme, "%s", t.name);
    for (int i = 0; i < g_theme_count; i++)
        if (!strcmp(g_theme_names[i], s.theme)) s.theme_idx = i;

    am_status_defaults(&st);
    st.link = 1;
    st.signal_db = -58;
    st.temp_c = 41;
    st.frames = 12345;
    st.uptime_s = 3600;
    st.log_scanned = 1;
    st.log_files = 42;
    st.log_bytes = 38ULL * 1024ULL * 1024ULL;
    snprintf(st.die, sizeof st.die, "1020");
    snprintf(st.scan_mask, sizeof st.scan_mask, "000000ff0f000000000000");

    init_ui(&ui);
    ui.depth = am_clampi(depth, AM_DEPTH_RAIL, AM_DEPTH_PICK);
    ui.cat = am_clampi(cat, 0, AM_CAT_COUNT - 1);
    int rcnt = 0;
    const int *rows = am_cat_rows(ui.cat, &rcnt);
    ui.sub_row[ui.cat] = am_clampi(sub_row, 0, rcnt - 1);
    if (ui.depth == AM_DEPTH_PICK)
        ui.pick_idx = am_pick_current(rows[ui.sub_row[ui.cat]], &s);

    /* Simulated dark FPV flight backdrop */
    uint32_t *fb = calloc((size_t)AM_FRAME_W * AM_FRAME_H, sizeof(uint32_t));
    if (!fb) exit(2);
    for (int y = 0; y < AM_FRAME_H; y++) {
        for (int x = 0; x < AM_FRAME_W; x++) {
            int r, g, b;
            if (y < AM_FRAME_H * 58 / 100) {
                /* Dusk sky gradient */
                r = 24 + y * 44 / AM_FRAME_H;
                g = 34 + y * 36 / AM_FRAME_H;
                b = 58 + y * 42 / AM_FRAME_H;
            } else {
                /* Ground horizon gradient */
                int gy = y - AM_FRAME_H * 58 / 100;
                r = 22 + gy * 18 / 450;
                g = 36 + gy * 24 / 450;
                b = 26 + gy * 14 / 450;
            }
            fb[(long)y * AM_FRAME_W + x] = 0xFF000000u |
                ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }

    if (thumb_dir) {
        g_thumb_dir = thumb_dir;
        g_play_clip_n = am_clampi(clip_n, 1, 256);
        for (int i = 0; i < g_play_clip_n; i++) g_play_clips[i] = i + 1;
        g_play_sel_idx = clip_sel;
        am_open_clip_gallery(&ui);
    }
    am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);

    FILE *o = fopen(out, "wb");
    if (!o) exit(2);
    fprintf(o, "P6\n%d %d\n255\n", AM_FRAME_W, AM_FRAME_H);
    for (long i = 0; i < (long)AM_FRAME_W * AM_FRAME_H; i++) {
        uint32_t c = fb[i];
        fputc((int)((c >> 16) & 0xff), o);
        fputc((int)((c >> 8) & 0xff), o);
        fputc((int)(c & 0xff), o);
    }
    fclose(o);
    free(fb);
    printf("rendered %s (depth=%d cat=%d sub=%d side=%d mode=%d theme=%s)\n",
           out, ui.depth, ui.cat, ui.sub_row[ui.cat], s.menu_side, s.mode, t.name);
}

static void test_log_cleaner_safety(void)
{
    /* 1. Forbidden paths MUST always be rejected by lc_is_safe_dir */
    CHECK(!lc_is_safe_dir(NULL), "lc rejects NULL");
    CHECK(!lc_is_safe_dir(""), "lc rejects empty");
    CHECK(!lc_is_safe_dir("relative/path"), "lc rejects relative");
    CHECK(!lc_is_safe_dir("/sdcard"), "lc rejects /sdcard");
    CHECK(!lc_is_safe_dir("/sdcard/DCIM/100MEDIA"), "lc rejects /sdcard subdir");
    CHECK(!lc_is_safe_dir("/storage/emulated/0"), "lc rejects /storage");
    CHECK(!lc_is_safe_dir("/mnt/media_rw"), "lc rejects /mnt");
    CHECK(!lc_is_safe_dir("/cali"), "lc rejects /cali");
    CHECK(!lc_is_safe_dir("/vendor/odji"), "lc rejects /vendor");
    CHECK(!lc_is_safe_dir("/system/bin"), "lc rejects /system");
    CHECK(!lc_is_safe_dir("/data/local/tmp/odji"), "lc rejects odji state dir");
    CHECK(!lc_is_safe_dir("/blackbox/../sdcard"), "lc rejects .. traversal");
    CHECK(lc_is_safe_dir("/blackbox/system"), "lc allows /blackbox/system");
    CHECK(lc_is_safe_dir("/data/tombstones"), "lc allows /data/tombstones");

    /* 2. Protected filenames MUST never be eligible for cleanup */
    CHECK(!lc_is_safe_log_file("calibration.bin"), "lc protects calibration");
    CHECK(!lc_is_safe_log_file("cam_cali_0.dat"), "lc protects cali*");
    CHECK(!lc_is_safe_log_file("nvram.bin"), "lc protects nvram");
    CHECK(!lc_is_safe_log_file("gps.default.so.bak"), "lc protects .bak");
    CHECK(!lc_is_safe_log_file("analog.conf"), "lc protects .conf");
    CHECK(!lc_is_safe_log_file("DJI_0001.MP4"), "lc protects .MP4");
    CHECK(!lc_is_safe_log_file("flight.srt"), "lc protects .srt");
    CHECK(lc_is_safe_log_file("dji_sys_001.log"), "lc allows .log");
    CHECK(lc_is_safe_log_file("tombstone_00"), "lc allows tombstone");

    /* 3. Live sandbox test in /tmp/odji_lc_test_XXXXXX */
    char dir[] = "/tmp/odji_lc_test_XXXXXX";
    char *created = mkdtemp(dir);
    CHECK(created != NULL, "lc mkdtemp");
    if (!created) return;

    char p_log[256], p_sub[256], p_sublog[256], p_bak[256], p_mp4[256], p_sym[256], p_target[256];
    snprintf(p_log, sizeof p_log, "%s/crash_01.log", dir);
    snprintf(p_sub, sizeof p_sub, "%s/sub", dir);
    snprintf(p_sublog, sizeof p_sublog, "%s/sub/inner.txt", dir);
    snprintf(p_bak, sizeof p_bak, "%s/keep.bak", dir);
    snprintf(p_mp4, sizeof p_mp4, "%s/video.mp4", dir);
    snprintf(p_target, sizeof p_target, "%s/symlink_target.conf", dir);
    snprintf(p_sym, sizeof p_sym, "%s/link.log", dir);

    mkdir(p_sub, 0755);
    FILE *f;
    if ((f = fopen(p_log, "wb")))    { fwrite("1234567890", 1, 10, f); fclose(f); }
    if ((f = fopen(p_sublog, "wb"))) { fwrite("abcdefghij12345", 1, 15, f); fclose(f); }
    if ((f = fopen(p_bak, "wb")))    { fwrite("KEEP", 1, 4, f); fclose(f); }
    if ((f = fopen(p_mp4, "wb")))    { fwrite("VID", 1, 3, f); fclose(f); }
    if ((f = fopen(p_target, "wb"))) { fwrite("TARGET", 1, 6, f); fclose(f); }
    int sym_ok = (symlink(p_target, p_sym) == 0);
    CHECK(sym_ok, "lc symlink setup");

    const char *dirs[3] = { dir, "/sdcard/should_skip", NULL };
    lc_stats_t st_scan;
    lc_scan_dirs(dirs, &st_scan);
    CHECK(st_scan.files == 2 && st_scan.bytes == 25ULL, "lc scan counts only safe regular logs");

    lc_stats_t st_clean;
    lc_clean_dirs(dirs, &st_clean);
    CHECK(st_clean.files == 2 && st_clean.bytes == 25ULL, "lc clean removes 2 safe logs");
    CHECK(access(p_log, F_OK) != 0 && access(p_sublog, F_OK) != 0, "lc removed logs");
    CHECK(access(p_bak, F_OK) == 0, "lc preserved .bak");
    CHECK(access(p_mp4, F_OK) == 0, "lc preserved .mp4");
    CHECK(access(p_target, F_OK) == 0, "lc never followed symlink");
    CHECK(access(p_sub, F_OK) == 0, "lc preserved subdirectory structure");

    /* Cleanup temp sandbox */
    unlink(p_sym);
    unlink(p_target);
    unlink(p_mp4);
    unlink(p_bak);
    rmdir(p_sub);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--render")) {
        preview(argc, argv);
        return 0;
    }

    populate_mock_catalogs();

    /* ---- theme: role keys + legacy fallbacks ---- */
    am_theme_t t;
    const char *json =
        "{\"name\":\"Test\",\"text\":\"#ffffff\",\"data\":\"#00ff00\","
        "\"accent\":\"#ff8800\",\"ground\":\"#112233\",\"quiet\":\"#445566\","
        "\"border\":\"#aabbcc\",\"line\":\"#010203\","
        "\"panel\":{\"x\":10,\"y\":20,\"w\":900,\"h\":700},\"font_scale\":3}";
    am_theme_parse(json, &t);
    CHECK(!strcmp(t.name, "Test"), "theme name");
    CHECK(t.text == 0xFFFFFFFFu, "text role");
    CHECK(t.data == 0xFF00FF00u, "data role");
    CHECK(t.accent == 0xFFFF8800u, "accent role");
    CHECK(t.ground == 0xFF112233u, "ground role");
    CHECK(t.quiet == 0xFF445566u, "quiet role");
    CHECK(t.border == 0xFFAABBCCu, "border");
    CHECK(t.line == 0xFF010203u, "line");
    CHECK(t.panel.x == 10 && t.panel.y == 20 &&
          t.panel.w == 900 && t.panel.h == 700, "panel");
    CHECK(t.font_scale == 3, "font scale");

    const char *legacy =
        "{\"bg\":\"#112233\",\"dim\":\"#445566\",\"accent\":\"#778899\","
        "\"accent2\":\"#aabbcc\"}";
    am_theme_parse(legacy, &t);
    CHECK(t.ground == 0xFF112233u, "legacy bg -> ground");
    CHECK(t.quiet == 0xFF445566u, "legacy dim -> quiet");
    CHECK(t.data == 0xFF778899u, "legacy accent -> data");
    CHECK(t.accent == 0xFFAABBCCu, "legacy accent2 -> accent");

    /* ---- settings round-trip (Analog + QoL fields) ---- */
    am_settings_t s, s2;
    am_settings_defaults(&s);
    s.mode = 1;
    s.band = 4;
    s.channel = 2;
    s.freq_mhz = 5806;
    s.fine_tune = -2;
    s.standard = 2;
    s.video_mode = 1;
    s.deinterlace = 3; /* ADAPTIVE */
    s.menu_side = 1;
    s.startup = 1;
    s.theme_idx = 5;
    snprintf(s.theme, sizeof s.theme, "night-green");
    s.brightness = -20;
    s.aspect = 2;
    s.oled_hz_mode = 0; /* 60HZ ECO */
    s.antenna = 2;
    s.gain = 7;
    s.dji_menu_beeps = 0;
    s.dji_warnings = 0;
    s.odji_menu_beeps = 1;
    s.sound_vol = 60;
    s.sound_pack = 3;
    s.night_stock_ui = 1;
    s.hide_cam_cal = 2;
    snprintf(s.home_bg, sizeof s.home_bg, "analg3n_obsidian.jpg");
    snprintf(s.idle_bg, sizeof s.idle_bg, "analg3n_radar.jpg");
    char conf[2048];
    am_settings_format(conf, sizeof conf, &s);
    am_settings_parse(conf, &s2);
    CHECK(s2.mode == 1 && s2.band == 4 && s2.channel == 2 &&
          s2.freq_mhz == 5806 && s2.fine_tune == -2, "settings numeric");
    CHECK(s2.standard == 2 && s2.video_mode == 1 && s2.deinterlace == 3 &&
          s2.menu_side == 1 && s2.startup == 1, "settings enums");
    CHECK(!strcmp(s2.theme, "night-green") && s2.theme_idx == 5, "theme persist");
    CHECK(s2.brightness == -20 && s2.aspect == 2 && s2.oled_hz_mode == 0 &&
          s2.antenna == 2 && s2.gain == 7, "settings values");
    CHECK(s2.dji_menu_beeps == 0 && s2.dji_warnings == 0 &&
          s2.odji_menu_beeps == 1 && s2.sound_vol == 60 && s2.sound_pack == 3 &&
          s2.night_stock_ui == 1 && s2.hide_cam_cal == 2, "qol settings persist");
    CHECK(!strcmp(s2.home_bg, "analg3n_obsidian.jpg") &&
          !strcmp(s2.idle_bg, "analg3n_radar.jpg"), "bg filenames persist");
    am_settings_parse("dvr_quality=5\n", &s2);
    CHECK(s2.dvr_quality == 6, "dvr quality snaps to 4/6/8");
    am_settings_parse("deinterlace=ela\n", &s2);
    CHECK(s2.deinterlace == 1, "deinterlace string parse ela");
    am_settings_parse("deinterlace=weave\n", &s2);
    CHECK(s2.deinterlace == 2, "deinterlace string parse weave");
    am_settings_parse("deinterlace=adaptive\n", &s2);
    CHECK(s2.deinterlace == 3, "deinterlace string parse adaptive");
    am_settings_parse("deinterlace=99\n", &s2);
    CHECK(s2.deinterlace == 3, "deinterlace clamps to 0..3");

    /* ---- status + scan mask ---- */
    am_status_t st;
    am_status_defaults(&st);
    am_status_parse("link=1\narmed=0\nsignal_db=-61\ntemp_c=42\n"
                    "frames=999\nuptime_s=12\ndie=1020\n"
                    "air_model=P1 AIR\nair_sw=01.00\n", &st);
    CHECK(st.link == 1 && st.armed == 0 && st.signal_db == -61, "status link");
    CHECK(st.temp_c == 42 && st.frames == 999 && st.uptime_s == 12, "status num");
    CHECK(!strcmp(st.die, "1020") && !strcmp(st.air_model, "P1 AIR"), "status str");
    st.armed = 1;
    am_status_parse("signal_db=-60\n", &st);
    CHECK(st.armed == 1 && st.signal_db == -60, "partial status merges");
    am_status_parse("", &st);
    CHECK(st.armed == 1 && st.signal_db == -60, "empty status ignored");
    snprintf(st.scan_mask, sizeof st.scan_mask, "000000ff0f000000000000");
    CHECK(am_scan_found(&st, 3, 0) == 1 && am_scan_found(&st, 4, 3) == 1 &&
          am_scan_found(&st, 0, 0) == 0, "scan mask decode");

    /* ---- Pure 4-button DJI Native Cascade navigation ---- */
    am_ui_t ui;
    am_settings_defaults(&s);
    am_status_defaults(&st);
    init_ui(&ui);

    /* LEFT/RIGHT (105/106) MUST be no-ops in cascade */
    CHECK(am_input(&ui, &s, &st, 105, 1000, g_theme_count) == AM_RES_NONE &&
          ui.depth == AM_DEPTH_RAIL && ui.cat == AM_CAT_ANALOG, "LEFT ignored on rail");
    CHECK(am_input(&ui, &s, &st, 106, 1000, g_theme_count) == AM_RES_NONE &&
          ui.depth == AM_DEPTH_RAIL && ui.cat == AM_CAT_ANALOG, "RIGHT ignored on rail");

    /* UP/DOWN moves category on rail, wraps cleanly */
    am_input(&ui, &s, &st, 108, 1000, g_theme_count);
    CHECK(ui.cat == AM_CAT_SYSTEM, "UP wraps rail to SYSTEM");
    am_input(&ui, &s, &st, 103, 1000, g_theme_count);
    CHECK(ui.cat == AM_CAT_ANALOG, "DOWN wraps rail back to ANALOG");
    am_input(&ui, &s, &st, 103, 1000, g_theme_count);
    CHECK(ui.cat == AM_CAT_AUDIO, "DOWN moves to AUDIO & BEEPS");

    /* OK enters Depth 1 (Submenu) */
    CHECK(am_input(&ui, &s, &st, 28, 1000, g_theme_count) == AM_RES_NONE &&
          ui.depth == AM_DEPTH_SUB, "OK opens AUDIO submenu");
    /* LEFT/RIGHT still ignored inside Submenu */
    CHECK(am_input(&ui, &s, &st, 106, 1000, g_theme_count) == AM_RES_NONE &&
          ui.sub_row[AM_CAT_AUDIO] == 0 && s.dji_menu_beeps == 1,
          "RIGHT ignored in submenu");
    /* OK on toggle row flips immediately & flags qol_dirty */
    int rc = am_input(&ui, &s, &st, 28, 1000, g_theme_count);
    CHECK(rc == AM_RES_APPLY && s.dji_menu_beeps == 0 && ui.qol_dirty == 1,
          "OK flips DJI MENU BEEPS immediately");
    ui.qol_dirty = 0;

    /* Verify QoL defaults (O4 cam cal defaults to AUTO 15S + djAI Sharkskin default home wallpaper!) */
    am_settings_defaults(&s);
    CHECK(s.hide_cam_cal == 1 && s.sound_vol == 100 && s.sound_pack == 0 && s.night_stock_ui == 0,
          "default O4 cal auto-hide 15s + 100% vol");
    CHECK(!strcmp(s.home_bg, "djai_sharkskin.jpg") && !strcmp(s.idle_bg, "stock") && s.bg_rev == 1,
          "default home wallpaper is djai_sharkskin.jpg");
    /* Verify true mixed-case 5x7 glyphs so AnalG3N never uppercases 'nal' on OLED */
    CHECK(memcmp(am_glyph('a'), am_glyph('A'), 7) != 0 &&
          memcmp(am_glyph('n'), am_glyph('N'), 7) != 0 &&
          memcmp(am_glyph('l'), am_glyph('L'), 7) != 0,
          "5x7 font renders true lowercase glyphs for AnalG3N");
    /* Legacy pre-wallpaper conf migrates stock -> djai_sharkskin.jpg, explicit bg_rev=1 stock stays stock */
    am_settings_parse("home_bg=stock\n", &s2);
    CHECK(!strcmp(s2.home_bg, "djai_sharkskin.jpg") && s2.bg_rev == 1,
          "legacy pre-wallpaper conf migrates to djai_sharkskin.jpg");
    am_settings_parse("home_bg=stock\nbg_rev=1\n", &s2);
    CHECK(!strcmp(s2.home_bg, "stock") && s2.bg_rev == 1,
          "explicit stock selection preserved with bg_rev=1");

    /* Move through AUDIO & BEEPS: volume slider LEFT/RIGHT + sound pack picker + silent preset */
    am_input(&ui, &s, &st, 103, 1000, g_theme_count); /* row 1: DJI WARNINGS */
    am_input(&ui, &s, &st, 28, 1000, g_theme_count);  /* mute warnings */
    CHECK(s.dji_warnings == 0, "DJI WARNINGS toggled off");
    am_input(&ui, &s, &st, 103, 1000, g_theme_count); /* row 2: AnalG3N BEEPS */
    am_input(&ui, &s, &st, 28, 1000, g_theme_count);  /* turn on */
    CHECK(s.odji_menu_beeps == 1, "AnalG3N BEEPS toggled on");
    am_input(&ui, &s, &st, 103, 1000, g_theme_count); /* row 3: BUZZER VOLUME (slider) */
    rc = am_input(&ui, &s, &st, 106, 1000, g_theme_count); /* physical LEFT -> -10% */
    CHECK(rc == AM_RES_APPLY && s.sound_vol == 90 && ui.preview_vol == 90, "LEFT lowers volume 10%");
    rc = am_input(&ui, &s, &st, 106, 1000, g_theme_count); /* physical LEFT -> -10% */
    CHECK(rc == AM_RES_APPLY && s.sound_vol == 80, "LEFT lowers volume to 80%");
    rc = am_input(&ui, &s, &st, 105, 1000, g_theme_count); /* physical RIGHT -> +10% */
    CHECK(rc == AM_RES_APPLY && s.sound_vol == 90, "RIGHT raises volume to 90%");
    am_input(&ui, &s, &st, 103, 1000, g_theme_count); /* row 4: MENU SOUND PACK */
    CHECK(am_input(&ui, &s, &st, 28, 1000, g_theme_count) == AM_RES_NONE &&
          ui.depth == AM_DEPTH_PICK, "OK opens sound pack picker");
    rc = am_input(&ui, &s, &st, 103, 1000, g_theme_count); /* scroll to CRISP TICK */
    CHECK(rc == AM_RES_SOUND_PREV && ui.preview_pack == 1, "sound pack live preview");
    rc = am_input(&ui, &s, &st, 28, 1000, g_theme_count);  /* apply CRISP TICK */
    CHECK(rc == AM_RES_APPLY && s.sound_pack == 1 && ui.depth == AM_DEPTH_SUB, "sound pack committed");
    am_input(&ui, &s, &st, 103, 1000, g_theme_count); /* row 5: SILENT PRESET */
    rc = am_input(&ui, &s, &st, 28, 1000, g_theme_count);
    CHECK(rc == AM_RES_APPLY && s.dji_menu_beeps == 0 &&
          s.dji_warnings == 1 && s.odji_menu_beeps == 0,
          "SILENT FLIGHT PRESET mutes UI & keeps warnings");

    /* BACK returns from Submenu to Parent Rail; BACK on Rail closes menu */
    CHECK(am_input(&ui, &s, &st, 158, 1000, g_theme_count) == AM_RES_NONE &&
          ui.depth == AM_DEPTH_RAIL, "BACK returns to rail");
    CHECK(am_input(&ui, &s, &st, 158, 1000, g_theme_count) == AM_RES_CLOSE,
          "BACK on rail closes menu");

    /* ---- Column 3 Picker + live theme preview + BACK undo ---- */
    init_ui(&ui);
    ui.cat = AM_CAT_DISPLAY;
    ui.depth = AM_DEPTH_SUB;
    ui.sub_row[AM_CAT_DISPLAY] = 0; /* R_THEME */
    s.theme_idx = 1;
    snprintf(s.theme, sizeof s.theme, "dji-dark");
    CHECK(am_input(&ui, &s, &st, 28, 1200, g_theme_count) == AM_RES_NONE &&
          ui.depth == AM_DEPTH_PICK && ui.pick_idx == 1, "OK opens theme picker");
    /* LEFT/RIGHT ignored in picker too */
    CHECK(am_input(&ui, &s, &st, 105, 1200, g_theme_count) == AM_RES_NONE &&
          ui.pick_idx == 1, "LEFT ignored in picker");
    /* DOWN previews next theme live */
    rc = am_input(&ui, &s, &st, 103, 1200, g_theme_count);
    CHECK(rc == AM_RES_THEME_PREV && ui.pick_idx == 2 && s.theme_idx == 2,
          "DOWN previews next theme live");
    /* BACK reverts to original theme */
    rc = am_input(&ui, &s, &st, 158, 1200, g_theme_count);
    CHECK(rc == AM_RES_THEME_PREV && ui.depth == AM_DEPTH_SUB && s.theme_idx == 1,
          "BACK restores original theme");
    /* Re-open, scroll to night-green (idx 5), press OK to commit */
    am_input(&ui, &s, &st, 28, 1300, g_theme_count);
    for (int i = 0; i < 4; i++) am_input(&ui, &s, &st, 103, 1300, g_theme_count);
    CHECK(ui.pick_idx == 5, "picker reached night-green");
    rc = am_input(&ui, &s, &st, 28, 1300, g_theme_count);
    CHECK(rc == AM_RES_APPLY && ui.depth == AM_DEPTH_SUB &&
          s.theme_idx == 5 && !strcmp(s.theme, "night-green"),
          "OK commits night-green theme");

    /* ---- Warnings & QoL: O4 Camera Cal 3-mode picker (SHOW / AUTO 15S / ALWAYS HIDE) ---- */
    init_ui(&ui);
    ui.cat = AM_CAT_WARNINGS;
    ui.depth = AM_DEPTH_SUB;
    ui.sub_row[AM_CAT_WARNINGS] = 0; /* R_HIDE_CAL (choice) */
    CHECK(s.hide_cam_cal == 1, "O4 cam cal defaults to AUTO (15S)");
    CHECK(am_input(&ui, &s, &st, 28, 1400, g_theme_count) == AM_RES_NONE &&
          ui.depth == AM_DEPTH_PICK && ui.pick_idx == 1, "OK opens O4 cal mode picker");
    am_input(&ui, &s, &st, 103, 1400, g_theme_count); /* pick ALWAYS HIDE (2) */
    rc = am_input(&ui, &s, &st, 28, 1400, g_theme_count);
    CHECK(rc == AM_RES_APPLY && s.hide_cam_cal == 2 && ui.qol_dirty == 1,
          "O4 CAM CAL BANNER switches to ALWAYS HIDE");
    /* Info row stays read-only */
    am_input(&ui, &s, &st, 103, 1400, g_theme_count); /* R_CAL_CRIT_INFO */
    rc = am_input(&ui, &s, &st, 28, 1400, g_theme_count);
    CHECK(rc == AM_RES_NONE && strstr(ui.toast, "INFO") != NULL,
          "info row shows INFO ONLY toast");

    /* ---- System-wide Stock DJI UI Night Tint: toggle + exact idempotence ---- */
    init_ui(&ui);
    ui.cat = AM_CAT_DISPLAY;
    ui.depth = AM_DEPTH_SUB;
    ui.sub_row[AM_CAT_DISPLAY] = 1; /* R_NIGHT_STOCK */
    rc = am_input(&ui, &s, &st, 28, 1450, g_theme_count);
    CHECK(rc == AM_RES_APPLY && s.night_stock_ui == 1 && ui.qol_dirty == 1,
          "STOCK UI NIGHT TINT toggles on");
    {
        uint32_t samples[6] = {
            0x00FFFFFFu, /* alpha=0 video passthrough -> untouched */
            0xFFFF2820u, /* critical red warning -> untouched */
            0xFFFFFFFFu, /* white UI text -> phosphor green */
            0xFF00D1C1u, /* cyan icon -> phosphor green */
            0xFF808080u, /* mid gray -> phosphor green */
            0x804060A0u  /* translucent blue -> preserves alpha */
        };
        CHECK(am_night_tint_pixel(samples[0]) == samples[0], "night tint keeps alpha=0");
        CHECK(am_night_tint_pixel(samples[1]) == samples[1], "night tint keeps red warning");
        for (int k = 0; k < 6; k++) {
            uint32_t p1 = am_night_tint_pixel(samples[k]);
            uint32_t p2 = am_night_tint_pixel(p1);
            CHECK(p1 == p2, "night tint is bit-exact idempotent f(f(x))==f(x)");
        }
        uint32_t w1 = am_night_tint_pixel(0xFFFFFFFFu);
        CHECK(((w1 >> 8) & 0xffu) == 255u && ((w1 >> 16) & 0xffu) < 40u,
              "white maps to vivid phosphor green");
        uint32_t buf_nt[16];
        for (int k = 0; k < 16; k++) buf_nt[k] = samples[k % 6];
        am_night_tint_surface(buf_nt, 16, 1);
        for (int k = 0; k < 16; k++)
            CHECK(buf_nt[k] == am_night_tint_pixel(samples[k % 6]), "surface night tint matches scalar");
    }

    /* ---- Analog DVR action ---- */
    init_ui(&ui);
    ui.cat = AM_CAT_ANALOG;
    ui.depth = AM_DEPTH_SUB;
    ui.sub_row[AM_CAT_ANALOG] = 1; /* R_DVR_REC */
    s.mode = 0;
    rc = am_input(&ui, &s, &st, 28, 1480, g_theme_count);
    CHECK(rc == AM_RES_NONE && strstr(ui.toast, "ANALOG") != NULL, "DVR requires analog mode");
    s.mode = 1;
    rc = am_input(&ui, &s, &st, 28, 1480, g_theme_count);
    CHECK(rc == AM_RES_APPLY && !strcmp(ui.action, "record-toggle"), "DVR queues record-toggle");
    s.mode = 0;

    /* ---- System & Logs: auto-scan on enter + clean action ---- */
    init_ui(&ui);
    ui.cat = AM_CAT_SYSTEM;
    st.log_scanned = 0;
    rc = am_input(&ui, &s, &st, 28, 1500, g_theme_count);
    CHECK(rc == AM_RES_SCAN_LOGS && ui.depth == AM_DEPTH_SUB,
          "entering SYSTEM triggers initial log scan");
    st.log_scanned = 1;
    rc = am_input(&ui, &s, &st, 28, 1500, g_theme_count); /* row 0: R_CLEAN_LOGS */
    CHECK(rc == AM_RES_CLEAN_LOGS, "OK on CLEAN INTERNAL LOGS queues cleanup");

    /* ---- Recordings gallery: 4x3 thumbnail grid, arrows move, OK plays, BACK returns ---- */
    {
        am_ui_t gu;
        init_ui(&gu);
        g_play_clip_n = 14;                      /* 2 pages: 12 + 2 */
        for (int i = 0; i < g_play_clip_n; i++) g_play_clips[i] = 101 + i;
        g_play_sel_idx = 0;
        g_thumb_dir = "/nonexistent-odji-thumbs";
        am_open_clip_gallery(&gu);
        CHECK(gu.clip_panel == 1 && gu.clip_sel == 0, "gallery opens on the remembered clip");
        CHECK(g_thumbs_missing == 12, "a page without preview files shows 12 placeholders");
        am_input(&gu, &s, &st, 105, 1000, g_theme_count);
        CHECK(gu.clip_sel == 1, "RIGHT moves one clip");
        am_input(&gu, &s, &st, 103, 1000, g_theme_count);
        CHECK(gu.clip_sel == 5, "DOWN moves one row");
        am_input(&gu, &s, &st, 108, 1000, g_theme_count);
        am_input(&gu, &s, &st, 108, 1000, g_theme_count);
        CHECK(gu.clip_sel == 1, "UP stops at the first row");
        am_input(&gu, &s, &st, 106, 1000, g_theme_count);
        am_input(&gu, &s, &st, 106, 1000, g_theme_count);
        CHECK(gu.clip_sel == 13, "LEFT wraps from the first to the last clip");
        CHECK(g_thumbs[0].clip == 113 && g_thumbs[2].clip == 0, "second page holds the 2 remaining clips");
        gu.clip_sel = 9;
        am_input(&gu, &s, &st, 103, 1000, g_theme_count);
        CHECK(gu.clip_sel == 13, "DOWN into a short last row lands on the last clip");
        int grc = am_input(&gu, &s, &st, 28, 1000, g_theme_count);
        CHECK(grc == AM_RES_NONE && gu.clip_menu == 1 && gu.clip_menu_sel == 0 && gu.clip_panel == 1,
              "OK opens the per-clip dropdown on Open");
        grc = am_input(&gu, &s, &st, 28, 1000, g_theme_count);
        CHECK(grc == AM_RES_APPLY_CLOSE && !strcmp(gu.action, "play 114") &&
              gu.clip_panel == 0 && gu.clip_menu == 0,
              "OK on Open plays the selected clip and closes the menu");
        am_open_clip_gallery(&gu);
        CHECK(gu.clip_sel == 13, "gallery reopens on the clip played last");
        grc = am_input(&gu, &s, &st, 158, 1000, g_theme_count);
        CHECK(grc == AM_RES_NONE && gu.clip_panel == 0, "BACK leaves the gallery, menu stays open");

        /* Dropdown -> DELETE removes the clip locally and queues play-del */
        am_open_clip_gallery(&gu);
        gu.clip_sel = 0; g_play_sel_idx = 0;
        int before = g_play_clip_n;
        am_input(&gu, &s, &st, 28, 1000, g_theme_count);      /* open dropdown */
        am_input(&gu, &s, &st, 103, 1000, g_theme_count);     /* DOWN -> Delete */
        grc = am_input(&gu, &s, &st, 28, 1000, g_theme_count);/* OK -> delete */
        CHECK(grc == AM_RES_APPLY && !strcmp(gu.action, "play-del 101") &&
              g_play_clip_n == before - 1 && g_play_clips[0] == 102 &&
              gu.clip_menu == 0 && gu.clip_panel == 1,
              "dropdown DELETE removes the clip and keeps the gallery open");
        g_thumb_dir = AM_DIR "/thumbs";
    }

    /* ---- Capability-gated OLED REFRESH row: HIDDEN on N3, SHOWN & selectable on G3 ---- */
    {
        int cnt_n3 = 0, cnt_g3 = 0;
        g_has_oled_100hz = 0; /* DJI Goggles N3 (60 Hz LCD) */
        const int *rows_n3 = am_cat_rows(AM_CAT_ANALOG, &cnt_n3);
        int has_row_n3 = 0;
        for (int i = 0; i < cnt_n3; i++)
            if (rows_n3[i] == R_OLED_HZ) has_row_n3 = 1;
        CHECK(has_row_n3 == 0 && cnt_n3 == 17, "N3 hides OLED REFRESH row");

        g_has_oled_100hz = 1; /* DJI Goggles 3 (100 Hz micro-OLED) */
        const int *rows_g3 = am_cat_rows(AM_CAT_ANALOG, &cnt_g3);
        int oled_pos = -1, deint_pos = -1, bar_pos = -1, hud_pos = -1;
        for (int i = 0; i < cnt_g3; i++) {
            if (rows_g3[i] == R_OLED_HZ) oled_pos = i;
            if (rows_g3[i] == R_DEINTERLACE) deint_pos = i;
            if (rows_g3[i] == R_TOP_BAR) bar_pos = i;
            if (rows_g3[i] == R_ANT_HUD) hud_pos = i;
        }
        CHECK(deint_pos == 7, "DEINTERLACE row exposed at index 7");
        CHECK(oled_pos == 9 && cnt_g3 == 18, "G3 exposes OLED REFRESH row at index 9");
        CHECK(bar_pos == 11 && hud_pos == 12, "TOP INFO BAR and 4:3 ANTENNA HUD exposed after ANTENNA");

        /* Test TOP INFO BAR toggle and 4:3 ANTENNA HUD picker + conf persistence */
        am_settings_defaults(&s);
        CHECK(s.banner == 1 && s.ant_hud == 1, "TOP INFO BAR defaults ON and 4:3 ANTENNA HUD defaults LEFT");
        init_ui(&ui);
        ui.cat = AM_CAT_ANALOG;
        ui.depth = AM_DEPTH_SUB;
        ui.sub_row[AM_CAT_ANALOG] = bar_pos;
        rc = am_input(&ui, &s, &st, 28, 1510, g_theme_count);
        CHECK(rc == AM_RES_APPLY && s.banner == 0 && ui.backend_dirty == 1 &&
              strstr(ui.toast, "HIDDEN") != NULL, "TOP INFO BAR toggles OFF");
        ui.sub_row[AM_CAT_ANALOG] = hud_pos;
        CHECK(am_input(&ui, &s, &st, 28, 1515, g_theme_count) == AM_RES_NONE &&
              ui.depth == AM_DEPTH_PICK && ui.pick_idx == 1, "OK opens 4:3 ANTENNA HUD picker at LEFT");
        am_input(&ui, &s, &st, 103, 1515, g_theme_count); /* RIGHT (2) */
        rc = am_input(&ui, &s, &st, 28, 1515, g_theme_count);
        CHECK(rc == AM_RES_APPLY && s.ant_hud == 2 && ui.backend_dirty == 1 &&
              strstr(ui.toast, "RIGHT") != NULL, "4:3 ANTENNA HUD commits RIGHT");
        {
            char hbuf[2048];
            am_settings_t sp;
            am_settings_format(hbuf, sizeof hbuf, &s);
            am_settings_parse(hbuf, &sp);
            CHECK(sp.banner == 0 && sp.ant_hud == 2, "banner and ant_hud persist via analog.conf");
        }

        /* Test DEINTERLACE 4-mode picker (BOB -> ELA -> WEAVE -> ADAPTIVE) */
        am_settings_defaults(&s);
        CHECK(s.deinterlace == 0, "DEINTERLACE defaults to BOB (0)");
        init_ui(&ui);
        ui.cat = AM_CAT_ANALOG;
        ui.depth = AM_DEPTH_SUB;
        ui.sub_row[AM_CAT_ANALOG] = deint_pos;
        CHECK(am_input(&ui, &s, &st, 28, 1520, g_theme_count) == AM_RES_NONE &&
              ui.depth == AM_DEPTH_PICK && ui.pick_idx == 0, "OK opens DEINTERLACE picker");
        am_input(&ui, &s, &st, 103, 1520, g_theme_count); /* ELA */
        am_input(&ui, &s, &st, 103, 1520, g_theme_count); /* WEAVE */
        am_input(&ui, &s, &st, 103, 1520, g_theme_count); /* ADAPTIVE */
        CHECK(ui.pick_idx == 3, "DEINTERLACE picker reaches ADAPTIVE");
        rc = am_input(&ui, &s, &st, 28, 1520, g_theme_count);
        CHECK(rc == AM_RES_APPLY && s.deinterlace == 3 && ui.backend_dirty == 1 &&
              strstr(ui.toast, "ADAPTIVE") != NULL, "DEINTERLACE commits ADAPTIVE");

        am_settings_defaults(&s);
        CHECK(s.oled_hz_mode == 2, "G3 OLED refresh defaults to 100HZ GENLOCK (2)");
        init_ui(&ui);
        ui.cat = AM_CAT_ANALOG;
        ui.depth = AM_DEPTH_SUB;
        ui.sub_row[AM_CAT_ANALOG] = oled_pos;
        CHECK(am_input(&ui, &s, &st, 28, 1550, g_theme_count) == AM_RES_NONE &&
              ui.depth == AM_DEPTH_PICK && ui.pick_idx == 2, "OK opens OLED REFRESH picker");
        /* Cycle DOWN (wraps 2 -> 0 = 60HZ ECO) and apply */
        am_input(&ui, &s, &st, 103, 1550, g_theme_count);
        CHECK(ui.pick_idx == 0, "picker cycles to 60HZ ECO");
        rc = am_input(&ui, &s, &st, 28, 1550, g_theme_count);
        CHECK(rc == AM_RES_APPLY && s.oled_hz_mode == 0 && ui.qol_dirty == 1 &&
              strstr(ui.toast, "60HZ ECO") != NULL, "OLED REFRESH switches to 60HZ ECO");
        g_has_oled_100hz = 0;
    }

    /* ---- Armed interlock + Analog FPV switch ---- */
    init_ui(&ui);
    ui.cat = AM_CAT_ANALOG;
    ui.depth = AM_DEPTH_SUB;
    ui.sub_row[AM_CAT_ANALOG] = 0; /* R_MODE */
    s.mode = 0;
    st.armed = 1;
    rc = am_input(&ui, &s, &st, 28, 1600, g_theme_count);
    CHECK(rc == AM_RES_NONE && s.mode == 0 && strstr(ui.toast, "REFUSED") != NULL,
          "armed interlock refuses Analog switch");
    st.armed = 0;
    rc = am_input(&ui, &s, &st, 28, 1600, g_theme_count);
    CHECK(rc == AM_RES_APPLY_CLOSE && s.mode == 1 && ui.backend_dirty == 1,
          "disarmed OK launches Analog and closes menu");

    /* ---- 2D 11x8 Channel Grid (LEFT/RIGHT active here!) ---- */
    init_ui(&ui);
    ui.channel_panel = 1;
    ui.chan_band = 4;
    ui.chan_ch = 2;
    am_input(&ui, &s, &st, 105, 1700, g_theme_count); /* ch + 1 = 3 */
    am_input(&ui, &s, &st, 103, 1700, g_theme_count); /* band + 1 = 5 */
    rc = am_input(&ui, &s, &st, 28, 1700, g_theme_count);
    CHECK(rc == AM_RES_APPLY && !ui.channel_panel &&
          s.band == 5 && s.channel == 3 &&
          s.freq_mhz == AM_BAND_FREQ[5][3], "channel grid tunes");

    /* ---- Left & Right edge layout bounds ---- */
    for (int side = 0; side <= 1; side++) {
        s.menu_side = side;
        for (int depth = AM_DEPTH_RAIL; depth <= AM_DEPTH_PICK; depth++) {
            init_ui(&ui);
            ui.cat = AM_CAT_ANALOG;
            ui.depth = depth;
            ui.sub_row[AM_CAT_ANALOG] = 2; /* R_BAND (choice) */
            am_rect_t r = am_effective_cascade_rect(&s, &ui, g_theme_count);
            CHECK(r.x >= 0 && r.y >= 0 &&
                  r.x + r.w <= AM_FRAME_W && r.y + r.h <= AM_FRAME_H,
                  "cascade rect inside 1920x1080 bounds");
        }
        am_rect_t rail = am_rail_rect(&s);
        am_rect_t sub  = am_sub_rect(&s);
        CHECK(!am_same_rect(&rail, &sub), "rail and sub rects differ");
        if (side == 0) CHECK(rail.x == AM_EDGE_MGN && sub.x > rail.x, "left edge cascade order");
        else           CHECK(rail.x + rail.w == AM_FRAME_W - AM_EDGE_MGN && sub.x < rail.x,
                             "right edge cascade order");
    }

    /* ---- Safe internal log cleaner tests ---- */
    test_log_cleaner_safety();

    /* ---- maps parser ---- */
    {
        unsigned long addrs[4] = {0};
        const char *maps =
            "7f0000000000-7f00007e9000 rw-s 00000000 00:0e 123 /dmabuf:foo\n"
            "7f1000000000-7f10007e9000 rw-s 00000000 00:0e 124 /dmabuf:bar\n"
            "7f2000000000-7f2000100000 rw-s 00000000 00:0e 125 /dmabuf:small\n"
            "7f3000000000-7f30007e9000 rw-s 00000000 00:0e 126 /anon\n"
            "7f1000000000-7f10007e9000 rw-s 00000000 00:0e 124 /dmabuf:bar\n";
        int n = am_maps_find(maps, addrs, 4);
        CHECK(n == 2 && addrs[0] == 0x7f0000000000UL && addrs[1] == 0x7f1000000000UL,
              "maps parser dedupes 1920x1080 dmabufs");
    }

    /* ---- backup/restore/blit pixel path ---- */
    {
        uint32_t *f0 = malloc((size_t)AM_FRAME_W * AM_FRAME_H * 4);
        uint32_t *f1 = malloc((size_t)AM_FRAME_W * AM_FRAME_H * 4);
        uint32_t *cv = malloc((size_t)AM_FRAME_W * AM_FRAME_H * 4);
        CHECK(f0 && f1 && cv, "backup buffers");
        if (f0 && f1 && cv) {
            unsigned long surf[2] = { (unsigned long)f0, (unsigned long)f1 };
            uint32_t *bak[2] = {0, 0};
            int have[2] = {0, 0};
            for (long i = 0; i < (long)AM_FRAME_W * AM_FRAME_H; i++) {
                f0[i] = 0xAA000000u | (uint32_t)(i & 0xffff);
                f1[i] = 0xBB000000u | (uint32_t)(i & 0xffff);
                cv[i] = 0xCC000000u;
            }
            am_rect_t L = {32, 48, 360, 120};
            am_capture_rects(surf, 2, have, bak, &L);
            am_blit_rect(cv, surf, 2, have, &L);
            CHECK(f0[(long)48 * AM_FRAME_W + 32] == 0xCC000000u, "blit writes panel");
            CHECK(f0[(long)48 * AM_FRAME_W + 31] == (0xAA000000u | (uint32_t)((48L * AM_FRAME_W + 31) & 0xffff)),
                  "blit leaves outside untouched");
            am_restore_rects(surf, 2, have, bak, &L);
            CHECK(!have[0] && !have[1] &&
                  f0[(long)48 * AM_FRAME_W + 32] == (0xAA000000u | (uint32_t)((48L * AM_FRAME_W + 32) & 0xffff)),
                  "restore is pixel exact");
            free(bak[0]); free(bak[1]);
        }
        free(f0); free(f1); free(cv);
    }

    /* ---- draw smoke test across all categories, depths, sides, and overlays ---- */
    uint32_t *fb = calloc((size_t)AM_FRAME_W * AM_FRAME_H, sizeof(uint32_t));
    CHECK(fb != NULL, "canvas alloc");
    if (fb) {
        am_theme_defaults(&t);
        am_settings_defaults(&s);
        am_status_defaults(&st);
        st.link = 1;
        st.signal_db = -55;
        st.log_scanned = 1;
        st.log_bytes = 24ULL * 1024ULL * 1024ULL;
        for (int side = 0; side <= 1; side++) {
            s.menu_side = side;
            for (int c = 0; c < AM_CAT_COUNT; c++) {
                init_ui(&ui);
                ui.cat = c;
                ui.depth = AM_DEPTH_SUB;
                memset(fb, 0, (size_t)AM_FRAME_W * AM_FRAME_H * 4);
                am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
                am_rect_t rail = am_rail_rect(&s);
                CHECK(fb[(long)(rail.y + 40) * AM_FRAME_W + rail.x + 40] != 0, "cascade rail drawn");
                CHECK(fb[0] == 0, "corner outside cascade untouched");
            }
        }
        /* Picker, Channel Grid, Stats Card */
        init_ui(&ui);
        s.menu_side = 0;
        ui.cat = AM_CAT_ANALOG;
        ui.depth = AM_DEPTH_PICK;
        ui.sub_row[AM_CAT_ANALOG] = 2; /* R_BAND */
        am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
        ui.channel_panel = 1;
        am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
        ui.channel_panel = 0;
        ui.stats = 1;
        am_draw(fb, AM_FRAME_W, &t, &s, &st, &ui, NULL, 1000);
        free(fb);
    }

    /* ---- PPM loader ---- */
    const char *ppm = "/tmp/am_test.ppm";
    FILE *f = fopen(ppm, "wb");
    CHECK(f != NULL, "ppm temp");
    if (f) {
        fputs("P6\n2 1\n255\n", f);
        fwrite("\x01\x02\x03\x04\x05\x06", 1, 6, f);
        fclose(f);
        am_image_t img;
        CHECK(am_ppm_load(ppm, &img) == 0 && img.w == 2 && img.h == 1 &&
              img.px && img.px[0] == 0xFF010203u, "ppm load");
        am_image_free(&img);
        remove(ppm);
    }

    /* ---- Dual-Antenna MRC settings round-trip & G3 vs N3 hardware gating ---- */
    {
        am_settings_t sa, sb;
        am_settings_defaults(&sa);
        sa.antenna = 5; /* DUAL MRC (ANT2+ANT3, 0x0c) */
        char cbuf[2048];
        am_settings_format(cbuf, sizeof cbuf, &sa);
        am_settings_parse(cbuf, &sb);
        CHECK(sb.antenna == 5, "DUAL MRC 2+3 antenna persists");
        /* Legacy dual antenna=6/7/8 safely migrates to 5 (clean 0x0c ANT2+ANT3) */
        am_settings_parse("antenna=7\n", &sb);
        CHECK(sb.antenna == 5, "legacy dual antenna=7 migrates cleanly to 5");

        /* N3 mode (g_has_oled_100hz == 0): 4 antenna options (AUTO 2CH, DUAL MRC 2+3, ANT2, ANT3) */
        g_has_oled_100hz = 0;
        CHECK(am_pick_count(R_ANTENNA, 1) == 4, "N3 antenna picker has 4 options");
        CHECK(am_ant_pick_val(1) == 5, "N3 picker idx 1 is DUAL MRC 2+3");
        CHECK(am_ant_val_to_pick(5) == 1 && am_ant_val_to_pick(6) == 1 && am_ant_val_to_pick(7) == 1,
              "N3 maps all dual modes cleanly to DUAL MRC 2+3");

        /* G3 mode (g_has_oled_100hz == 1): 6 options (AUTO 4CH, DUAL MRC 2+3, ANT2, ANT3, RX0, RX1) */
        g_has_oled_100hz = 1;
        CHECK(am_pick_count(R_ANTENNA, 1) == 6, "G3 antenna picker has 6 options");
        CHECK(am_ant_pick_val(0) == 0 && am_ant_pick_val(1) == 5 &&
              am_ant_pick_val(4) == 3 && am_ant_pick_val(5) == 4,
              "G3 picker exposes AUTO 4CH, DUAL MRC 2+3, ANT2, ANT3, RX0, RX1");
        g_has_oled_100hz = 0;
    }

    if (fails) {
        printf("%d FAILURE(S)\n", fails);
        return 1;
    }
    printf("analog_menu host test: OK\n");
    return 0;
}
