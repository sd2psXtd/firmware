#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/ps1-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM
cd "$root"
flags="-std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -fsanitize=address,undefined -pthread -DWITH_MX4SIO=1"
includes="-Itests/ps1/stubs -Itests/mca/command_stubs -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Isrc/ps1 -Isrc/ps2"
${CC:-cc} $flags $includes tests/ps1/test_lifecycle.c -o "$out/lifecycle"
${CC:-cc} $flags $includes -Iext/ESP8266SdFatWrapper/include tests/ps1/test_ps2_lifecycle.c -o "$out/ps2_lifecycle"
${CC:-cc} $flags $includes tests/ps1/test_pio.c -o "$out/pio"
sed -n '/^% c-sdk {$/,/^%}$/ { /^%/d; p; }' src/ps2/card_emu/ps2_mc_spi.pio > "$out/ps2_mc_spi_init.h"
${CC:-cc} $flags $includes -I"$out" tests/ps1/test_mode_switch.c -o "$out/mode_switch"
"$out/lifecycle"
"$out/ps2_lifecycle"
"$out/pio"
"$out/mode_switch"
