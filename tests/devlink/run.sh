#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
work_dir="$(mktemp -d)"
trap 'rm -rf "$work_dir"' EXIT
for test in bridge cdc cdc_psram; do
    psram=0
    set -- "tests/devlink/test_$test.c"
    if [ "$test" = cdc ] || [ "$test" = cdc_psram ]; then
        set -- tests/devlink/test_cdc.c src/devlink/cdc.c src/devlink/protocol/usb.c
    fi
    [ "$test" = cdc_psram ] && psram=1
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined \
        -DWITH_PSRAM=$psram -DDL_LINK_SLOTS=4 -Itests/devlink/stubs -Isrc -Iext/mce_common/psram -Isrc/devlink -Isrc/devlink/protocol -Isrc/usb \
        "$@" src/devlink/bridge.c src/bigmem.c src/devlink/protocol/frame.c src/devlink/protocol/link.c \
        -o "$work_dir/test_$test"
    "$work_dir/test_$test"
done
