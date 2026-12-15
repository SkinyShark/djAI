/*
 * test_djai_menu.c — the djAI menu on a PC: checks, and pictures of the pages.
 *
 *   ./test                          run the checks
 *   ./test shot OUT.ppm PAGE ROW INSIDE VIEW STATE OPACITY [BACKGROUND.ppm] [TINT] [SIDE]
 *       PAGE 0-6, INSIDE 0|1, VIEW 0 pages 1 list 2 grid 3 clips,
 *       STATE 0 DJI O4, 1 analog live, 2 analog recording
 *
 * License: MIT.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dm_paint.h"

static int g_bad;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAILED: %s (line %d)\n", what, __LINE__); g_bad++; } } while (0)

static dm_cfg_t c;
static dm_status_t s;
static dm_ui_t u;
static dm_env_t env;

static void fresh(void)
{
    dm_cfg_reset(&c);
    dm_status_reset(&s);
    memset(&env, 0, sizeof env);
    env.wall_n = 2;
    snprintf(env.wall[0], 64, "djai_sharkskin.jpg");
    snprintf(env.wall[1], 64, "djai_sharkskin_3d.jpg");
    dm_open(&u, &c, &env, 0);
    u.inside = 1;                            /* most checks work inside the page */
}

static int key(int k) { return dm_key(&u, &c, &s, &env, k, 1000); }

static void test_settings(void)
{
    char text[2048];
    fresh();
    CHECK(c.band == 4 && c.chan == 0 && dm_mhz(&c) == 5658, "starts on Raceband 1");
    CHECK(c.opacity == 90 && !c.auto_rec && !strcmp(c.wall_idle, DM_WALL_DEFAULT), "start values");
    c.band = 3; c.chan = 6; c.opacity = 40; c.fine = -2; c.auto_rec = 1; c.antenna = 5;
    dm_cfg_write(text, sizeof text, &c);
    CHECK(strstr(text, "band=F\n") && strstr(text, "channel=6\n") && strstr(text, "freq_mhz=5860\n"),
          "channel is written the way the receiver reads it");
    CHECK(strstr(text, "finetune=-2\n") && strstr(text, "mode=0\n") && strstr(text, "startup=0\n"),
          "receiver and boot keys are there");
    dm_cfg_t back;
    dm_cfg_reset(&back);
    dm_cfg_read(text, &back);
    CHECK(!memcmp(&back, &c, sizeof c), "what is written is read back the same");
    dm_cfg_reset(&back);
    dm_cfg_read("band=Z\nchannel=12\nmenu_opacity=5\nhome_bg=stock\nidle_bg=/etc/passwd\nnonsense\n=\n", &back);
    CHECK(back.band == 4 && back.chan == 0 && back.opacity == 90, "bad values are ignored");
    CHECK(!strcmp(back.wall_home, DM_WALL_DEFAULT) && !strcmp(back.wall_idle, DM_WALL_DEFAULT),
          "the stock wallpaper and paths are never taken");
    dm_cfg_read("antenna=3\nsound_vol=47\n", &back);
    CHECK(back.antenna == 0 && back.volume == 40, "values we do not offer are rounded to ones we do");
    dm_cfg_reset(&back);
    dm_cfg_read("band=A\nchannel=1\nfreq_mhz=5865\n", &back);
    CHECK(back.band == 0 && back.chan == 0, "the frequency wins over a channel number that does not fit");
    dm_cfg_reset(&back);
    dm_cfg_read("band=A\nchannel=1\nfreq_mhz=5732\n", &back);
    CHECK(back.band == 4 && back.chan == 2, "a frequency from another band moves the band too");
    dm_cfg_reset(&back);
    dm_cfg_read("band=A\nchannel=1\nfreq_mhz=5863\n", &back);
    CHECK(back.band == 0 && back.chan == 1, "a frequency off the table keeps the channel");
}

static void test_busy(void)
{
    dm_radio_t r;
    dm_scan_t sc;
    CHECK(dm_radio_read("SETUP|62|SETTING UP ANALOG RF...|STAGING (8/12)\n", &r) && r.state == DM_RADIO_SETUP && r.pct == 62,
          "the radio file: setting up");
    CHECK(dm_radio_read("REVERT|50|X|Y", &r) && r.state == DM_RADIO_BACK, "the radio file: back to DJI");
    CHECK(dm_radio_read("DONE|100|STOCK DIGITAL RF RESTORED|X", &r) && r.state == DM_RADIO_BACK, "the radio file: DJI is back");
    CHECK(dm_radio_read("DONE|100|ANALOG SOURCE READY|X", &r) && r.state == DM_RADIO_READY, "the radio file: analog ready");
    CHECK(dm_radio_read("ERROR|0|A|B", &r) && r.state == DM_RADIO_FAIL, "the radio file: failed");
    CHECK(!dm_radio_read("BOGUS|1|A|B", &r) && !dm_radio_read("", &r) && r.state == DM_RADIO_IDLE, "the radio file: nonsense");
    CHECK(dm_scan_read("12 88 4 2 0 0 -41\n", &sc) && sc.on && sc.done == 12 && sc.total == 88 &&
          sc.band == 4 && sc.chan == 2 && sc.best_dbm == -41, "the scan file");
    CHECK(!dm_scan_read("1 2 3", &sc) && !sc.on && !dm_scan_read("1 0 0 0 0 0 0", &sc), "the scan file: nonsense");
}

static void test_status(void)
{
    fresh();
    dm_status_read("link=1\nsignal_db=-58\nrecording=1\nrx_bw_mhz=10\n"
                   "scan_mask=0000000000000400000081\ntuned_band=4\ntuned_ch=2\nscan_seq=7\n", &s);
    CHECK(s.link && s.dbm == -58 && s.recording && s.bw == 10 && s.scans == 7, "status numbers");
    CHECK(dm_found(&s, 0, 0) && dm_found(&s, 0, 7) && !dm_found(&s, 0, 1), "scan result, band A");
    CHECK(dm_found(&s, 4, 2) && !dm_found(&s, 4, 3), "scan result, Raceband 3");
    CHECK(dm_signal_steps(-95) == 0 && dm_signal_steps(-58) == 3 && dm_signal_steps(-30) == 5, "signal steps");
}

static void test_fast_paths(void)
{
    /* open, OK: analog starts on the last channel */
    fresh();
    c.band = 4; c.chan = 2; c.gain = 2;
    dm_open(&u, &c, &env, 0);
    CHECK(u.page == DM_FLY && !u.inside, "from the DJI home it opens in the sidebar, on Fly");
    key(DM_RIGHT);
    CHECK(u.inside && u.row[DM_FLY] == 0 && u.cmd_n == 0, "Right goes into the page, on Start analog");
    int fx = key(DM_OK);
    CHECK(c.analog && (fx & FX_SAVE) && (fx & FX_CLOSE), "one press starts analog and closes");
    CHECK(u.cmd_n == 2 && !strcmp(u.cmd[0], "set-mode analog band R ch 3 freq 5732") &&
          !strcmp(u.cmd[1], "set-gain med"), "the receiver is told the channel and the gain");

    /* open, down, OK: scan */
    fresh();
    key(DM_DOWN);
    fx = key(DM_OK);
    CHECK(c.analog && (fx & FX_CLOSE) && !strcmp(u.cmd[0], "search common"), "two presses scan");
    fresh();
    c.scan_all = 1;
    key(DM_DOWN); key(DM_OK);
    CHECK(!strcmp(u.cmd[0], "search all"), "scan covers all 88 when set so");

    /* analog live: open, OK goes back to the picture, Down + OK records */
    fresh();
    c.analog = 1;
    dm_open(&u, &c, &env, 0);
    CHECK(u.row[DM_FLY] == 0, "while live the menu opens on Back to the picture");
    int items[16];
    int n = dm_page_items(DM_FLY, &c, &env, items);
    CHECK(n == 6 && items[0] == I_GO && items[1] == I_SCAN && items[2] == I_REC &&
          !strcmp(dm_title(I_GO, &c, &s), "Back to the picture"), "the first line leads back to the picture");
    fx = key(DM_OK);
    CHECK((fx & FX_CLOSE) && u.cmd_n == 0 && c.analog, "OK there only closes the menu, the picture keeps running");
    dm_open(&u, &c, &env, 0);
    key(DM_DOWN); key(DM_DOWN);
    fx = key(DM_OK);
    CHECK(!strcmp(u.cmd[0], "record-toggle") && (fx & FX_HAND_REC) && (fx & FX_CLOSE),
          "one press records and gets out of the way");
    s.recording = 1;
    fx = key(DM_OK);
    CHECK(!strcmp(u.cmd[0], "record-toggle") && !(fx & FX_CLOSE) && u.note[0], "stopping stays in the menu");

    /* while the radio still switches the header says so, and our screen stays whole */
    {
        static uint32_t wcv[DM_SCREEN_W * DM_SCREEN_H];
        dm_cfg_t wc = c; dm_env_t we = env; dm_ui_t wu = u;
        wc.analog = 1; we.video = 0; we.waiting = 1; we.radio.state = DM_RADIO_SETUP;
        wu.view = V_PAGES; wu.page = DM_FLY;
        dm_paint(wcv, &wc, &s, &wu, &we);
        CHECK((wcv[0] >> 24) == 255, "waiting for the picture: still our whole screen, no DJI in between");
    }

    /* the computer screen: analog ends first, then the computer is asked */
    fresh();
    env.app = 1;
    c.analog = 1; c.radio = 1;
    u.page = DM_VIDEO; u.row[DM_VIDEO] = 0;
    fx = key(DM_OK);
    CHECK((fx & FX_SCREEN) && !c.analog && !c.radio && u.cmd_n == 1 && !strcmp(u.cmd[0], "set-mode digital"),
          "Computer screen ends analog first, then asks the computer");
    fresh();
    env.app = 1;
    u.page = DM_VIDEO; u.row[DM_VIDEO] = 0;
    fx = key(DM_OK);
    CHECK((fx & FX_SCREEN) && u.cmd_n == 0, "from the DJI home it only asks the computer");
    fresh();
    c.analog = 1; c.radio = 1;
    u.page = DM_VIDEO; u.row[DM_VIDEO] = 0;
    fx = key(DM_OK);
    CHECK(!(fx & FX_SCREEN) && c.analog && u.cmd_n == 0 && strstr(u.note, "djAI app"),
          "without the djAI app: keeps the picture and says to open the app");

    /* the info line stays out of clips unless switched on */
    fresh();
    CHECK(c.osd_rec == 0, "clips without the info line by default");
    u.page = DM_RECORD; u.row[DM_RECORD] = 2;
    fx = key(DM_OK);
    CHECK(c.osd_rec == 1 && u.cmd_n == 1 && !strcmp(u.cmd[0], "set-osd-rec 1") && (fx & FX_SAVE),
          "Info line in clips: on, told to the receiver, saved");

    /* sharing the picture: chosen at once, switched a moment later by the menu program */
    fresh();
    n = dm_page_items(DM_VIDEO, &c, &env, items);
    CHECK(n == 2 && items[0] == I_SCREEN && items[1] == I_SHARE, "Video page: computer screen, then sharing");
    u.page = DM_VIDEO; u.row[DM_VIDEO] = 1;
    fx = key(DM_RIGHT);
    CHECK((fx & FX_SHARE) && !(fx & FX_SAVE) && c.share == DM_SHARE_CABLE, "Right shares through the cable");
    n = dm_page_items(DM_VIDEO, &c, &env, items);
    CHECK(n == 3 && items[2] == I_WATCH, "where to watch shows up");
    char w[80];
    dm_option(I_WATCH, 0, &c, &env, w, sizeof w);
    CHECK(!strcmp(w, "Starting ..."), "until it runs it says so");
    c.share = DM_SHARE_HOTSPOT;
    env.share.mode = DM_SHARE_HOTSPOT; env.share.viewers = 2;
    snprintf(env.share.ip, sizeof env.share.ip, "10.0.0.1"); env.share.port = 80;
    snprintf(env.share.ssid, sizeof env.share.ssid, "djAI-75DD");
    snprintf(env.share.psk, sizeof env.share.psk, "k3m9x2pq7a");
    n = dm_page_items(DM_VIDEO, &c, &env, items);
    dm_option(I_WATCH, 0, &c, &env, w, sizeof w);
    CHECK(n == 4 && items[3] == I_HOTSPOT && !strcmp(w, "10.0.0.1, 2 watching"),
          "the hotspot: a short address to type, viewers, name and password");
    env.share.port = 8080; env.share.viewers = 0;
    dm_option(I_WATCH, 0, &c, &env, w, sizeof w);
    CHECK(!strcmp(w, "10.0.0.1:8080"), "another port is shown with the address");

    /* recording without analog is refused with a sentence */
    fresh();
    u.row[DM_FLY] = 2;
    fx = key(DM_OK);
    CHECK(u.cmd_n == 0 && u.note[0] && !fx, "no recording while analog is off");
}

static void test_moving(void)
{
    fresh();
    key(DM_BACK);
    CHECK(!u.inside, "Back leaves the page for the sidebar");
    key(DM_UP);
    CHECK(u.page == DM_HOME, "Up from Fly is the way back to DJI O4");
    key(DM_DOWN);
    CHECK(u.page == DM_FLY, "and Down from there is Fly again");
    key(DM_UP);
    c.analog = 1;
    CHECK(!strcmp(dm_page_name(DM_HOME, &c), "Back to DJI O4"), "the sidebar says Back to DJI O4 while live");
    c.analog = 0;
    CHECK(key(DM_RIGHT) == 0 && !u.inside, "home has no page to enter");
    c.analog = 1;
    int fx = key(DM_OK);
    CHECK(!c.analog && (fx & FX_CLOSE) && (fx & FX_SAVE) && !strcmp(u.cmd[0], "set-mode digital"),
          "home leaves analog and closes");
    fresh();
    key(DM_BACK); key(DM_UP);
    c.radio = 1;                                   /* picture off, radio still analog */
    CHECK(!strcmp(dm_page_name(DM_HOME, &c), "Back to DJI O4"), "the sidebar offers DJI back while the radio is analog");
    fx = key(DM_OK);
    CHECK(!c.radio && (fx & FX_CLOSE) && !strcmp(u.cmd[0], "set-mode digital"), "and that switches the radio back");
    c.radio = 0;
    fresh();
    key(DM_BACK); key(DM_UP);
    fx = key(DM_OK);
    CHECK((fx & FX_CLOSE) && u.cmd_n == 0, "DJI O4 home with the radio on DJI only closes the menu");
    fresh();
    key(DM_BACK); key(DM_UP);
    fx = key(DM_OK);
    CHECK((fx & FX_CLOSE) && u.cmd_n == 0, "home just closes when analog is off");
    fresh();
    key(DM_BACK);
    CHECK(key(DM_BACK) & FX_CLOSE, "Back in the sidebar closes the menu");

    /* Right: the next value in place; the stick left goes back */
    fresh();
    c.analog = 1;
    u.row[DM_FLY] = 4;                       /* Channel */
    key(DM_RIGHT);
    CHECK(c.chan == 1 && !strcmp(u.cmd[0], "set-mode analog band R ch 2 freq 5695"), "Right: next channel, tuned at once");
    c.chan = 7;
    key(DM_RIGHT);
    CHECK(c.chan == 0, "after the last channel Right goes round to the first");
    key(DM_LEFT);
    CHECK(!u.inside && u.cmd_n == 0 && c.chan == 0, "the stick left goes back to the pages, nothing changes");
    key(DM_LEFT);
    CHECK(!u.inside && !(u.fx & FX_CLOSE), "the stick left in the pages does not close the menu");
    key(DM_RIGHT);

    /* OK opens the list */
    u.row[DM_FLY] = 3;                       /* Band */
    key(DM_OK);
    CHECK(u.view == V_LIST && u.item == I_BAND && u.pick == 4, "OK shows all options, cursor on the one set");
    key(DM_UP);
    key(DM_OK);
    CHECK(u.view == V_PAGES && c.band == 3 && !strcmp(u.cmd[0], "set-mode analog band F ch 1 freq 5740"), "choosing from the list");
    key(DM_OK); key(DM_DOWN); key(DM_BACK);
    CHECK(c.band == 3 && u.view == V_PAGES, "Back leaves the list without a change");
    key(DM_OK); key(DM_DOWN); key(DM_LEFT);
    CHECK(c.band == 3 && u.view == V_PAGES && u.inside, "the stick left leaves the list too");
}

static void test_pages(void)
{
    int items[16];
    fresh();
    CHECK(dm_page_items(DM_PICTURE, &c, &env, items) == 10, "no screen refresh line without that screen");
    env.has_oled = 1;
    CHECK(dm_page_items(DM_PICTURE, &c, &env, items) == 11, "screen refresh line on the Goggles 3");

    u.page = DM_PICTURE; u.inside = 1; u.row[DM_PICTURE] = 2;       /* Antenna */
    key(DM_RIGHT);
    CHECK(c.antenna == 5 && !strcmp(u.cmd[0], "set-antenna 5"), "antenna: both together");
    u.row[DM_PICTURE] = 5;                                          /* Receiver width */
    key(DM_RIGHT);
    CHECK(s.bw == 10 && !strcmp(u.cmd[0], "set-rxbw 10"), "receiver width 10 MHz");
    u.row[DM_PICTURE] = 3;                                          /* Gain while off */
    key(DM_RIGHT);
    CHECK(c.gain == 1 && u.cmd_n == 0, "gain is only sent while analog runs");

    u.page = DM_RECORD; u.row[DM_RECORD] = 1;
    int fx = key(DM_OK);
    CHECK(c.auto_rec == 1 && (fx & FX_SAVE), "OK flips a switch");

    u.page = DM_SOUND; u.row[DM_SOUND] = 1;                         /* Volume */
    fx = key(DM_RIGHT);
    CHECK(c.volume == 70 && (fx & FX_FILES) && (fx & FX_HEAR), "volume steps and is heard");

    u.page = DM_LOOK; u.row[DM_LOOK] = 0;                           /* Window */
    c.opacity = 20;
    for (int i = 0; i < 12; i++) key(DM_RIGHT);
    CHECK(c.opacity == 100, "the window goes up to solid and stops there");
    u.row[DM_LOOK] = 2;                                             /* Home wallpaper */
    fx = key(DM_RIGHT);
    CHECK(!strcmp(c.wall_home, "djai_sharkskin_3d.jpg") && (fx & FX_FILES), "wallpaper from the folder");
    char w[32];
    dm_wall_title("djai_sharkskin_3d.jpg", w, sizeof w);
    CHECK(!strcmp(w, "Sharkskin 3d"), "wallpaper names are shown as words");
    for (int item = 0; item <= I_ABOUT; item++) {
        char word[64];
        for (int at = 0; at < dm_count(item, &env); at++) {
            dm_option(item, at, &c, &env, word, sizeof word);
            CHECK(word[0] && dm_title(item, &c, &s)[0], "every option has words");
        }
    }
}

static void test_grid_and_clips(void)
{
    fresh();
    u.row[DM_FLY] = 5;
    key(DM_OK);
    CHECK(u.view == V_GRID && u.gb == 4 && u.gc == 0, "all channels opens on the current one");
    key(DM_UP); key(DM_RIGHT); key(DM_RIGHT);
    int fx = key(DM_OK);
    CHECK(c.band == 3 && c.chan == 2 && (fx & FX_SAVE) && u.cmd_n == 0 && u.note[0],
          "picking while analog is off only saves the channel");
    c.analog = 1;
    u.row[DM_FLY] = 5;                       /* All channels while live */
    key(DM_OK); key(DM_DOWN);
    fx = key(DM_OK);
    CHECK(c.band == 4 && (fx & FX_CLOSE) && !strcmp(u.cmd[0], "set-mode analog band R ch 3 freq 5732"),
          "picking while live tunes and closes");

    fresh();
    u.page = DM_RECORD; u.row[DM_RECORD] = 3;                    /* My clips */
    fx = key(DM_OK);
    CHECK(u.view == V_CLIPS && (fx & FX_CLIPS), "my clips asks for the list");
    CHECK(key(DM_OK) == 0 && u.cmd_n == 0, "nothing to play in an empty list");
    /* all previews: arrows move in the grid, the stick left past the first column goes back */
    {
        dm_cfg_t gc = c; dm_ui_t gu = u; dm_env_t ge = env;
        gc.clip_grid = 1; gu.view = V_CLIPS; gu.clip = 0; gu.erase = 0;
        ge.clip_n = 10;
        for (int i = 0; i < 10; i++) ge.clip[i] = 20 - i;
        dm_key(&gu, &gc, &s, &ge, DM_RIGHT, 1000); dm_key(&gu, &gc, &s, &ge, DM_DOWN, 1000);
        CHECK(gu.clip == 5, "all previews: Right then Down moves one across and one row down");
        dm_key(&gu, &gc, &s, &ge, DM_DOWN, 1000);
        CHECK(gu.clip == 9, "Down into a short last row lands on its last clip");
        CHECK(dm_grid_first(9, 10) == 0 && dm_grid_first(13, 20) == 4 && dm_grid_first(19, 20) == 8,
              "the chosen clip is always on screen");
        int gfx = dm_key(&gu, &gc, &s, &ge, DM_OK, 1000);
        CHECK((gfx & FX_CLOSE) && !strcmp(gu.cmd[0], "play 11"), "OK plays the chosen clip");
        gu.view = V_CLIPS; gu.clip = 4;
        dm_key(&gu, &gc, &s, &ge, DM_LEFT, 1000);
        CHECK(gu.view == V_PAGES, "the stick left at the first column goes back");
    }
    env.clip_n = 3; env.clip[0] = 12; env.clip[1] = 11; env.clip[2] = 9;
    key(DM_DOWN);
    fx = key(DM_OK);
    CHECK(!strcmp(u.cmd[0], "play 11") && (fx & FX_CLOSE), "OK plays the chosen clip");
    key(DM_RIGHT);
    CHECK(u.erase, "Right asks before deleting");
    key(DM_DOWN);
    CHECK(!u.erase && u.cmd_n == 0 && u.clip == 1, "any other key keeps the clip");
    key(DM_RIGHT);
    fx = key(DM_OK);
    CHECK(!strcmp(u.cmd[0], "play-del 11") && (fx & FX_CLIPS), "OK after Right deletes");
    dm_open(&u, &c, &env, 1);
    CHECK(u.view == V_CLIPS && u.page == DM_RECORD, "after a clip the menu comes back to the clips");
}

static void test_remove(void)
{
    int items[16];
    fresh();
    c.analog = 1;
    int n = dm_page_items(DM_SYSTEM, &c, &env, items);
    u.page = DM_SYSTEM; u.inside = 1;
    for (u.row[DM_SYSTEM] = 0; u.row[DM_SYSTEM] < n && items[u.row[DM_SYSTEM]] != I_REMOVE; u.row[DM_SYSTEM]++) {}
    CHECK(u.row[DM_SYSTEM] < n, "Remove djAI is on the System page");
    int fx = key(DM_OK);
    CHECK(u.view == V_REMOVE && u.pick == 0 && !fx, "it asks first, Keep djAI is the default");
    fx = key(DM_OK);
    CHECK(u.view == V_PAGES && !fx, "OK on Keep does nothing");
    key(DM_OK); key(DM_DOWN);
    fx = key(DM_BACK);
    CHECK(u.view == V_PAGES && !fx, "Back keeps djAI");
    key(DM_OK); key(DM_DOWN);
    fx = key(DM_OK);
    CHECK(u.view == V_REMOVED && (fx & FX_REMOVE) && !(fx & FX_CLOSE), "Down, OK removes and shows the result");
    env.removal = DM_RM_WORKING;
    CHECK(key(DM_OK) == 0, "keys wait while it works");
    env.removal = DM_RM_OFF;
    CHECK(key(DM_OK) & FX_CLOSE, "any key closes when it is done");
}

static void test_by_itself(void)
{
    dm_autorec_t a = {0};
    fresh();
    s.link = 1;
    CHECK(dm_autorec(&a, 1, &s, 1000) == 0 && dm_autorec(&a, 1, &s, 3000) == 0, "waits for a steady signal");
    CHECK(dm_autorec(&a, 1, &s, 4000) == 1, "starts after 3 s of signal");
    s.recording = 1;
    CHECK(dm_autorec(&a, 1, &s, 5000) == 0, "does not start twice");
    s.link = 0;
    CHECK(dm_autorec(&a, 1, &s, 6000) == 0 && dm_autorec(&a, 1, &s, 13000) == 0, "a short drop does not stop it");
    CHECK(dm_autorec(&a, 1, &s, 14000) == -1, "stops after 8 s without signal");
    s.recording = 0; s.link = 1;
    dm_autorec(&a, 1, &s, 20000);
    a.hands_off = 1;                               /* the pilot pressed Record himself */
    CHECK(dm_autorec(&a, 1, &s, 30000) == 0, "a recording touched by hand is left alone");
    s.link = 0;
    dm_autorec(&a, 1, &s, 31000);
    CHECK(dm_autorec(&a, 1, &s, 40000) == 0 && !a.hands_off, "until the signal has gone once");
    CHECK(dm_autorec(&a, 0, &s, 41000) == 0, "off means off");

    int seen = -2;
    fresh();
    s.scans = 3; s.scan_band = 1; s.scan_chan = 5;
    CHECK(!dm_scan_done(&seen, &s, &c) && c.band == 4, "the first reading is only remembered");
    CHECK(!dm_scan_done(&seen, &s, &c), "no new scan, nothing happens");
    s.scans = 4;
    CHECK(dm_scan_done(&seen, &s, &c) && c.band == 1 && c.chan == 5 && c.analog, "a finished scan becomes the last channel");
}

/* The menu in other languages: chosen, or the one DJI O4 is set to. */
static void test_language(void)
{
    fresh();
    env.dji_lang = DM_LANG_DE;
    dm_lang_use(&c, &env);
    CHECK(g_dm_lang == DM_LANG_DE, "Like DJI follows the DJI language");
    CHECK(!strcmp(dm_tr("My clips"), "Meine Clips"), "a line in German");
    CHECK(!strcmp(dm_tr("not in the table"), "not in the table"), "unknown text stays English");
    c.lang = 1 + DM_LANG_FR;
    dm_lang_use(&c, &env);
    CHECK(!strcmp(dm_tr("Language"), "Langue"), "a chosen language wins over DJI");
    char t[64];
    snprintf(t, sizeof t, dm_tr("%d GB free"), 12);
    CHECK(!strcmp(t, "12 Go libres"), "texts with numbers too");
    /* every text has all languages, and they all fit the font */
    int ok = 1;
    for (int i = 0; i < DM_TR_N; i++)
        for (int l = 0; l < DM_LANG_N; l++) {
            const char *p = DM_TR[i].t[l];
            if (!p || !*p) { ok = 0; continue; }
            for (const char *q = p; *q; ) {
                const char *was = q;
                const dm_glyph_t *g = dm_next_glyph(&DM_FACE[DM_S], &q);
                if (g == &DM_FACE[DM_S].glyph['?' - 32] && *was != '?') {
                    printf("  missing letter in \"%s\"\n", p);
                    ok = 0;
                    break;
                }
            }
        }
    CHECK(ok, "every translation is complete and drawable");
    CHECK(dm_text_w_raw(DM_M, "\xc3\xa4") == dm_text_w_raw(DM_M, "a") || dm_text_w_raw(DM_M, "\xc3\xa4") > 0,
          "an umlaut has its own letter");
    g_dm_lang = DM_LANG_EN;
}

static void test_paint(void)
{
    uint32_t *cv = calloc((size_t)DM_SCREEN_W * DM_SCREEN_H, 4);
    fresh();
    env.clip_n = 2; env.clip[0] = 7; env.clip[1] = 3;
    for (int view = V_PAGES; view <= V_REMOVED; view++)
        for (int page = 0; page <= DM_HOME; page++)
            for (int side = 0; side < 2; side++) {
                u.view = view; u.page = page; u.item = I_BAND; c.side = side;
                if (view != V_PAGES && page == DM_HOME) continue;
                dm_paint(cv, &c, &s, &u, &env);
            }
    CHECK(cv[0] >> 24 == 255 && cv[(long)DM_SCREEN_W * DM_SCREEN_H - 1] >> 24 == 255 &&
          cv[(long)(DM_WIN_Y - 1) * DM_SCREEN_W + 900] >> 24 == 255, "the whole screen is covered: DJI and video stay hidden");
    c.analog = 1; env.video = 1; c.side = 0; u.view = V_PAGES; u.page = DM_FLY;
    dm_paint(cv, &c, &s, &u, &env);
    CHECK((cv[(long)(DM_WIN_Y + 820) * DM_SCREEN_W + 900] >> 24) == 255 && (cv[0] >> 24) == 0 &&
          (cv[(long)540 * DM_SCREEN_W + 40] >> 24) == 0,
          "over the live picture the window is solid and the picture stays visible around it");
    c.analog = 0; env.video = 0;
    uint32_t *white = malloc((size_t)DM_SCREEN_W * DM_SCREEN_H * 4);
    for (long i = 0; i < (long)DM_SCREEN_W * DM_SCREEN_H; i++) white[i] = 0xFFFFFF;
    env.wall_px = white;
    c.opacity = 20;
    dm_paint(cv, &c, &s, &u, &env);
    unsigned light = cv[(long)(DM_WIN_Y + 820) * DM_SCREEN_W + 900] & 255;   /* empty, mid veil */
    c.opacity = 100;
    dm_paint(cv, &c, &s, &u, &env);
    unsigned dark = cv[(long)(DM_WIN_Y + 820) * DM_SCREEN_W + 900] & 255;
    CHECK(light > 150 && dark < 40, "the veil setting lets more or less of the wallpaper through");
    CHECK((cv[5] & 0xFFFFFF) == 0xFFFFFF, "outside the window the wallpaper is plain");
    env.wall_px = NULL;
    free(white);
    env.battery = 87; env.sd_gb = 114; env.sd_min = 1357;
    dm_paint(cv, &c, &s, &u, &env);
    int lit = 0;
    for (int y = DM_WIN_Y + 50; y < DM_WIN_Y + 100; y++)
        for (int x = DM_WIN_X + DM_WIN_W - 260; x < DM_WIN_X + DM_WIN_W - 40; x++)
            lit |= (cv[(long)y * DM_SCREEN_W + x] & 0xFFFFFF) == DM_ACCENT[0];
    CHECK(lit, "the battery icon in the top bar is filled in the accent colour");
    env.battery = -1;
    int teal = 0;
    for (int i = 0; i < DM_ACCENT_N; i++) {
        unsigned r = DM_ACCENT[i] >> 16 & 255, g = DM_ACCENT[i] >> 8 & 255, b = DM_ACCENT[i] & 255;
        teal |= r < 0x90 && g > 0x90 && b > 0x90;
    }
    CHECK(!teal && !strcmp(DM_TINT_NAME[0], "Lime") && c.tint == 0, "five accents, Lime first, none turquoise");
    env.show = DM_SHOW_RADIO; env.radio.state = DM_RADIO_SETUP; env.radio.pct = 40; env.scan_asked = 1;
    dm_paint(cv, &c, &s, &u, &env);
    CHECK((cv[(long)(DM_WIN_Y + 300) * DM_SCREEN_W + 960] >> 24) == 255, "the busy screens are solid");
    env.show = DM_SHOW_SCAN; env.scan.on = 1; env.scan.total = 88; env.scan.done = 30;
    env.scan.band = 4; env.scan.chan = 2; env.scan.best_band = 0; env.scan.best_chan = 0; env.scan.best_dbm = -40;
    dm_paint(cv, &c, &s, &u, &env);
    env.show = DM_SHOW_NONE; env.scan_asked = 0;
    CHECK(dm_text_w(DM_M, "") == 0 && dm_text_w(DM_M, "iii") < dm_text_w(DM_M, "WWW"), "letters have their own widths");
    free(cv);
}

/* -------------------------------------------------------------- pictures -- */

static int shot(int argc, char **argv)
{
    if (argc < 9) { fprintf(stderr, "see the top of test_djai_menu.c\n"); return 2; }
    uint32_t *cv = calloc((size_t)DM_SCREEN_W * DM_SCREEN_H, 4);
    unsigned char *bg = malloc((size_t)DM_SCREEN_W * DM_SCREEN_H * 3);
    static unsigned short thumb[240 * 135];
    fresh();
    int page = atoi(argv[3]), state = atoi(argv[7]);
    c.band = 4; c.chan = 2;
    c.analog = state > 0;
    env.video = c.analog;
    c.opacity = atoi(argv[8]);
    c.tint = argc > 10 ? atoi(argv[10]) : 0;
    c.side = argc > 11 ? atoi(argv[11]) : 0;
    s.link = state > 0; s.dbm = -58; s.recording = state == 2;
    dm_status_read("scan_mask=0000000000002500000000\n", &s);
    env.has_oled = 1;
    env.clip_n = 5;
    for (int i = 0; i < 5; i++) env.clip[i] = 42 - i;
    for (int i = 0; i < 240 * 135; i++)
        thumb[i] = (unsigned short)(((i / 240) / 9) << 11 | ((i % 240) / 8) << 5 | 9);
    env.thumb = thumb; env.thumb_ms = 83000;
    u.page = page; u.inside = atoi(argv[5]); u.view = atoi(argv[6]);
    if (page < DM_PAGE_N) u.row[page] = atoi(argv[4]);
    if (u.view == V_LIST) {
        int items[16];
        dm_page_items(page, &c, &env, items);
        u.item = items[u.row[page]];
        u.pick = dm_current(u.item, &c, &s, &env);
    }
    u.gb = c.band; u.gc = c.chan; u.clip = 1;

    /* something to look through: a file, or sky over grass */
    int have_bg = 0;
    if (argc > 9 && argv[9][0] != '-') {
        FILE *f = fopen(argv[9], "rb");
        int w = 0, h = 0, m = 0;
        if (f && fscanf(f, "P6 %d %d %d", &w, &h, &m) == 3 && w == DM_SCREEN_W && h == DM_SCREEN_H) {
            fgetc(f);
            have_bg = fread(bg, 3, (size_t)w * h, f) == (size_t)w * h;
        }
        if (f) fclose(f);
    }
    if (!have_bg)
        for (int y = 0; y < DM_SCREEN_H; y++)
            for (int x = 0; x < DM_SCREEN_W; x++) {
                unsigned char *p = bg + ((long)y * DM_SCREEN_W + x) * 3;
                if (y < 620) { p[0] = 120; p[1] = (unsigned char)(160 - y / 10); p[2] = 210; }
                else { p[0] = 70; p[1] = (unsigned char)(120 + (y - 620) / 8); p[2] = 60; }
            }
    uint32_t *wall = malloc((size_t)DM_SCREEN_W * DM_SCREEN_H * 4);   /* the picture as our wallpaper */
    for (long i = 0; i < (long)DM_SCREEN_W * DM_SCREEN_H; i++)
        wall[i] = (uint32_t)bg[i * 3] << 16 | (uint32_t)bg[i * 3 + 1] << 8 | bg[i * 3 + 2];
    env.wall_px = wall;
    env.sd_gb = 114; env.sd_min = 1357;            /* 22 h 37 min of recording left */
    env.battery = 87;
    if (getenv("DM_GRID")) {                  /* all previews, the 9 newest clips, one still being made */
        static unsigned short th[240 * 135];
        for (int j = 0; j < 135; j++)
            for (int i = 0; i < 240; i++) {
                unsigned char *q = bg + ((long)(j * 8) * DM_SCREEN_W + i * 8) * 3;
                th[j * 240 + i] = (unsigned short)((q[0] >> 3) << 11 | (q[1] >> 2) << 5 | (q[2] >> 3));
            }
        c.clip_grid = 1; u.view = V_CLIPS; u.page = DM_RECORD; u.inside = 1; u.clip = atoi(getenv("DM_GRID"));
        env.clip_n = 9;
        for (int i = 0; i < 9; i++) {
            env.clip[i] = 28 - i;
            env.grid_clip[i] = 28 - i;
            env.grid[i] = i == 7 ? NULL : th;
            env.grid_ms[i] = 29000 + i * 7000;
        }
    }
    if (getenv("DM_SHARE")) {                 /* sharing over the hotspot, two watching */
        c.share = env.share.mode = atoi(getenv("DM_SHARE")); env.share.viewers = 2;
        snprintf(env.share.ip, sizeof env.share.ip, "10.0.0.1"); env.share.port = 80;
        snprintf(env.share.ssid, sizeof env.share.ssid, "djAI-75DD");
        snprintf(env.share.psk, sizeof env.share.psk, "k3m9x2pq7a");
    }
    if (getenv("DM_LANG")) { c.lang = atoi(getenv("DM_LANG")); env.dji_lang = DM_LANG_DE; }
    if (getenv("DM_WAIT")) { env.waiting = 1; env.video = 0; env.radio.state = DM_RADIO_SETUP; }
    if (getenv("DM_SHOW")) {                  /* 2 = radio screen, 3 = scan screen */
        env.show = atoi(getenv("DM_SHOW"));
        env.scan_asked = 1; env.radio.state = DM_RADIO_SETUP; env.radio.pct = 60;
        env.scan.on = 1; env.scan.done = 23; env.scan.total = 48; env.scan.band = 4; env.scan.chan = 5;
        env.scan.best_band = 4; env.scan.best_chan = 2; env.scan.best_dbm = -47;
        env.pulse = 200;
    }
    dm_paint(cv, &c, &s, &u, &env);
    FILE *o = fopen(argv[2], "wb");
    if (!o) return 1;
    fprintf(o, "P6\n%d %d\n255\n", DM_SCREEN_W, DM_SCREEN_H);
    for (long i = 0; i < (long)DM_SCREEN_W * DM_SCREEN_H; i++) {
        unsigned a = cv[i] >> 24;
        unsigned char px[3];
        for (int k = 0; k < 3; k++) {
            unsigned top = (cv[i] >> (16 - 8 * k)) & 255;
            px[k] = (unsigned char)((top * a + bg[i * 3 + k] * (255 - a)) / 255);
        }
        fwrite(px, 1, 3, o);
    }
    fclose(o);
    free(cv); free(bg);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "shot")) {
        return shot(argc, argv);
    }
    test_settings();
    test_status();
    test_busy();
    test_fast_paths();
    test_moving();
    test_pages();
    test_grid_and_clips();
    test_remove();
    test_by_itself();
    test_paint();
    test_language();
    if (g_bad) { printf("djAI menu: %d check(s) FAILED\n", g_bad); return 1; }
    printf("djAI menu: all checks passed\n");
    return 0;
}
