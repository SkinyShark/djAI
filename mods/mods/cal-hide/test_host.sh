#!/bin/sh
# Host test: pure VMT slot and string match logic (no device, no NDK).
set -eu
cd "$(dirname "$0")"
CC=${CC:-cc}
out=$(mktemp "${TMPDIR:-/tmp}/odji-test-cal-hide.XXXXXX")
trap 'rm -f "$out"' EXIT
$CC -std=c11 -Wall -Wextra -Werror -I../.. -DODJI_CAL_HIDE_TEST -o "$out" test_cal_hide.c
"$out"
