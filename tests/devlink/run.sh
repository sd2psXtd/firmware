#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
work_dir="$(mktemp -d)"
trap 'rm -rf "$work_dir"' EXIT
for test in bridge cdc; do
    set -- "tests/devlink/test_$test.c"
    if [ "$test" = cdc ]; then
        set -- "$@" src/devlink/cdc.c src/devlink/protocol/usb.c
    fi
    "${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined \
        -Itests/devlink/stubs -Isrc -Isrc/devlink -Isrc/devlink/protocol -Isrc/usb \
        "$@" src/devlink/bridge.c src/devlink/protocol/frame.c src/devlink/protocol/link.c \
        -o "$work_dir/test_$test"
    "$work_dir/test_$test"
done
