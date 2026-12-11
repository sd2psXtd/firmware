#!/usr/bin/env bash
# Build the host-side GUI renderer. Usage: build.sh <harness.c> <stubs.c> <output binary> [extra cc flags]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
src="$here/../../src"
lv="$here/../../ext/lvgl"
harness="$1" stubs="$2" output="$3"
shift 3
cc -O1 -w -DLV_CONF_INCLUDE_SIMPLE -DWITH_GUI=1 "$@" \
   -I"$here" -I"$here/include" -I"$src/gui" -I"$src" -I"$lv" -I"$lv/src" -I"$here/../../ext/ESP8266SdFatWrapper/include" \
   "$harness" "$stubs" "$src/gui/gui_menu.c" "$src/gui/ui_menu.c" "$src/gui/ui_theme_mono.c" \
   $(find "$lv/src" -name '*.c') -o "$output"
