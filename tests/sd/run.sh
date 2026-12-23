#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d "${TMPDIR:-/tmp}/sd-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM
# SPI_DRIVER_SELECT=3 selects SdFat's external driver interface, which the
# simulated card implements. PrintBasic.h comes from extras/attic.
${CXX:-c++} -std=c++17 -g -fsanitize=address,undefined \
    -DSPI_DRIVER_SELECT=3 -include ext/ESP8266SdFatWrapper/src/Arduino.h \
    -Itests/sd/stubs -Iext/ESP8266SdFatWrapper/include \
    -Iext/ESP8266SdFat/src -Iext/ESP8266SdFat/extras/attic \
    ext/ESP8266SdFatWrapper/src/sd.cpp ext/ESP8266SdFat/src/SdCard/SdSpiCard.cpp \
    tests/sd/test_raw_access.cpp -o "$out/raw_access"
"$out/raw_access"
