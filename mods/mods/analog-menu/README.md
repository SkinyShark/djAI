# djAI menu

The menu inside the goggles, written from scratch for djAI 2.0. Hold the
stick **up** to open it, press **Back** to close it.

One large glass window. On the left the pages and, at the bottom, the way
back to DJI O4; on the right the page itself.
Over the analog picture the window is always solid. Over the DJI home
(the sharkskin wallpaper) it is only lightly see-through, 90 % by default;
that can be set from 20 % to solid.

## Look

No boxes and no badges. One mark carries everything, the **gill**: a short
slanted stroke, taken from the sharkskin.

- one gill: the cursor
- three gills: a switch (lit = on)
- a row of gills: a level, the signal, the eight channels of a band

Letters are Geist (SIL Open Font License, see `font/OFL.txt`). The djAI
wordmark is the same lettering as on the project banner.

## The fast ways

| You want | You press |
|---|---|
| analog on the last channel | Up (open), OK |
| scan and lock | Up, Down, OK |
| record while flying analog | Up, OK |
| back to DJI O4 (leave analog) | Up, Back, Up, OK |

While analog is live the cursor starts on "Record now". The last channel is
shown big at the top of the Fly page. A finished scan becomes the last channel
by itself.

## Pages

- **Fly:** start analog (while it is off), scan and lock, record now, band,
  channel, all 88 channels at once.
- **Back to DJI O4** (last line of the sidebar, Up from Fly gets there):
  leaves analog and shows the DJI home screen. While analog is off it reads
  "DJI O4 home" and just closes the menu.
- **Record:** record now, record by itself (starts after 3 s of signal, stops
  after 8 s without; a clip started or stopped by hand is left alone), my clips
  with a preview picture, play and delete.
- **Picture:** picture mode, shape 4:3 / 16:9, antenna, receiver gain, TV
  standard, receiver width 10 / 20 MHz, fine tune, what a scan covers, info
  line, antenna display, screen refresh (Goggles 3 only).
- **Sound:** menu beeps, volume, beep sound, DJI beeps, DJI warning tones.
- **Look:** window (how solid), colours (Sharkskin, Deep sea, Reef, Dusk),
  home and idle wallpaper (always one of ours), sidebar left or right.
- **System:** what happens after power on, the O4 calibration notice,
  **Remove djAI**, version.

## Remove djAI

System → Remove djAI asks once more ("Keep djAI" is preselected). Then:

1. analog goes off,
2. `DISABLED` is written, so the boot hook stays stock from the next restart on,
3. if SELinux is permissive, the installed `/vendor/odji/uninstall.sh` runs with
   `ODJI_KEEP_UI=1` and restores the stock files (log: `remove.log`).

After a normal boot SELinux is enforcing and no process in the goggles may
write `/vendor`; then the files stay (inert) until Uninstall in the djAI app
deletes them. The screen says which of the two happened.

## Keys

| | Sidebar | Page | List of options |
|---|---|---|---|
| Up / Down | page (wraps round) | line | option |
| OK | into the page | do / switch / show all options | take it |
| Left / Right | into the page | change the value in place | – |
| Back | close | to the sidebar | leave as it is |

## Files (on the goggles, `/data/local/tmp/odji/`)

| File | |
|---|---|
| `analog-on` | exists while the menu is open |
| `analog.conf` | the settings; the receiver program and the boot script read them too |
| `analog.cmd` | one line per command to the receiver program |
| `analog.status` | what the receiver reports once a second |
| `sounds.mode`, `cal-hide.mode`, `bg.conf`, `oled-hz.mode` | for the sound, calibration, wallpaper and screen mods |
| `bg/*.jpg` | our wallpapers |
| `djai-menu.log` | what the menu did |

## Code

| File | |
|---|---|
| `dm_core.h` | settings, status, pages, what each key does; no drawing, no files |
| `dm_paint.h` | how it looks |
| `dm_glyphs.h` | letters and wordmark, made by `font/gen_font.py` |
| `djai_menu.c` | the goggles side: stick, screen, files |
| `test_djai_menu.c` | checks, and pictures of the pages |

```sh
./test_host.sh     # checks on a PC
./previews.sh      # pictures of the pages
./build.sh         # mod_analog_menu.so (Android NDK)
```
