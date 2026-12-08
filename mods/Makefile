# odji-mods build — cross-compile loader + UI/SDR mods for aarch64 (the
# goggles' CPU) against BIONIC (the device's libc).
#
# Preferred: `make docker` (no host toolchain needed; builds with the NDK in
# Docker). A glibc cross gcc is NOT usable for device artifacts: its output
# has DT_NEEDED "libc.so.6" + GLIBC_* symbol versions, which the Android
# linker refuses to load.
# Fallback:  `make CC=aarch64-linux-android28-clang` with the NDK on PATH.
# Check only:`make check-host` (host gcc -fsyntax-only; no cross compiler).

CROSS   ?= aarch64-linux-android28-
CC      ?= $(CROSS)clang
HOSTCC  ?= gcc
BUILD   := build
CFLAGS  := -O2 -Wall -Wextra -fPIC -fvisibility=hidden -I.
# Bionic folds dlopen + pthread into libc.so; -ldl/-lpthread would only add
# needless DT_NEEDED entries on-device.
LDFLAGS := -shared

LOADER  := $(BUILD)/libodji_loader.so
MODS    := $(BUILD)/mod_menu_inject.so \
           $(BUILD)/mod_analog_menu.so \
           $(BUILD)/mod_sdr_view.so \
           $(BUILD)/mod_input_guard.so \
           $(BUILD)/mod_display_hook.so \
           $(BUILD)/mod_switch_aircraft.so \
           $(BUILD)/mod_sounds.so \
           $(BUILD)/mod_background.so \
           $(BUILD)/mod_cal_hide.so

BUILD_H := build_host

.PHONY: all loader mods clean docker check-host test-host test-menu test-analog \
	test-sdr-view test-input test-display-hook test-sounds test-background \
	test-cal-hide test-health

all: loader mods

loader: $(LOADER)
mods: $(MODS)

$(BUILD):
	mkdir -p $(BUILD)

$(LOADER): loader/loader.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_menu_inject.so: mods/menu-inject/menu_inject.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -DODJI_LOADER -o $@ $< $(LDFLAGS)

$(BUILD)/mod_analog_menu.so: mods/analog-menu/analog_menu.c mods/analog-menu/log_cleaner.h api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_sdr_view.so: mods/sdr-view/sdr_view.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_input_guard.so: mods/input-guard/input_guard.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_display_hook.so: mods/display-hook/display_hook.c mods/display-hook/mjpeg_enc.h api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_switch_aircraft.so: mods/switch-aircraft/switch_aircraft.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_sounds.so: mods/sounds/sounds.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_background.so: mods/background/background.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(BUILD)/mod_cal_hide.so: mods/cal-hide/cal_hide.c api.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# Host syntax check when no cross compiler is available:
check-host:
	$(HOSTCC) -fsyntax-only -I. loader/loader.c \
	    mods/menu-inject/menu_inject.c \
	    mods/analog-menu/analog_menu.c \
	    mods/sdr-view/sdr_view.c \
	    mods/input-guard/input_guard.c \
	    mods/display-hook/display_hook.c \
	    mods/switch-aircraft/switch_aircraft.c \
	    mods/sounds/sounds.c \
	    mods/background/background.c \
	    mods/cal-hide/cal_hide.c
	@echo "host syntax OK"

test-host: test-health test-menu test-analog test-sdr-view test-input \
	   test-display-hook test-sounds test-background test-cal-hide

# Standalone host test for the menu-inject mod (fake EW data source).
test-menu:
	sh mods/menu-inject/test_host.sh
	python3 host/menu_actions.py --self-test

test-analog:
	sh mods/analog-menu/test_host.sh
	for t in mods/analog-menu/themes/*/theme.json; do \
	    python3 host/analog_theme.py --check $$t; \
	done
	rm -rf /tmp/odji-theme-smoke
	python3 host/analog_theme.py --new "Smoke" --base dji-dark \
	    --out /tmp/odji-theme-smoke
	python3 host/analog_theme.py --check /tmp/odji-theme-smoke/smoke/theme.json
	rm -rf /tmp/odji-theme-smoke

test-sdr-view:
	sh mods/sdr-view/test_host.sh

# input-guard: absolute-jump/trampoline/patch encoding + suppression decision.
test-input:
	sh mods/input-guard/test_host.sh

# display-hook: pass-through, counter and exported interposition.
test-display-hook:
	sh mods/display-hook/test_host.sh

# sounds: mode parsing, navigation-name set and sink decisions.
test-sounds:
	sh mods/sounds/test_host.sh

# background: stock-path mapping, per-slot fallback and stock pass-through.
test-background:
	sh mods/background/test_host.sh
	python3 host/background.py --self-test

# cal-hide: HMS VMT slot scan and surgical O4 camera-calibration capsule filter.
test-cal-hide:
	sh mods/cal-hide/test_host.sh

# render health: api.h signal/flag helpers + field_daemon frames parsing.
test-health:
	sh loader/test_host.sh
	python3 host/test_field_health.py
	python3 host/mod_toggle.py --self-test

# Docker cross-build: image contains the NDK r27c aarch64 toolchain.
docker:
	docker build -t opendji-mods-builder -f Dockerfile .
	@mkdir -p $(BUILD)
	docker run --rm -v "$(CURDIR)/$(BUILD)":/out opendji-mods-builder \
	    sh -c "cp /src/build/*.so /out/"
	@echo "artifacts in $(BUILD)/ (verify: file $(BUILD)/*.so => ARM aarch64)"

clean:
	rm -rf $(BUILD) $(BUILD_H)
