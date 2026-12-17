#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/mca-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM
cd "$root"
flags="-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -pthread -ffunction-sections -fdata-sections ${CFLAGS:-}"
case $(uname -s) in
    Darwin) section_gc=-Wl,-dead_strip ;;
    *) section_gc=-Wl,--gc-sections ;;
esac
${CC:-cc} $flags -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/usb -Isrc/ps2 src/usb/mca_protocol.c src/usb/mca_bridge.c \
    tests/mca/test_comms.c -o "$out/comms"
${CC:-cc} $flags -Itests/mca/stubs -Isrc/usb src/usb/mca_bridge.c tests/mca/test_bridge.c -o "$out/bridge"
${CC:-cc} $flags -Itests/mca/stubs -Isrc/usb src/usb/mca_bridge.c tests/mca/test_bridge_threads.c -o "$out/bridge_threads"
${CC:-cc} $flags -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/usb -Isrc/ps2 src/usb/mca_bridge.c src/ps2/ps2_mca_page.c tests/mca/test_page.c -o "$out/page"
${CC:-cc} $flags -DWITH_DEVLINK=1 -Itests/mca/device_stubs -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/usb \
    src/usb/mca_device.c src/usb/usb_session.c src/usb/usb_reset_itf.c ext/mce_common/usb/usb_dcd_clear_stall.c \
    tests/mca/test_device.c "$section_gc" -o "$out/device"
${CC:-cc} $flags -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/usb -Isrc/ps2 src/usb/mca_protocol.c \
    src/usb/mca_bridge.c tests/mca/test_protocol.c -o "$out/protocol"
${CC:-cc} $flags -DDEBUG_USB_UART -Itests/mca/stubs -Isrc/usb -Isrc/ps2 \
    -Isrc -Iext/mce_common/psram -Iext/mce_common/gui src/usb/mca_protocol.c src/usb/mca_bridge.c \
    tests/mca/test_protocol.c -o "$out/protocol_debug"
${CC:-cc} $flags -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/usb -Isrc/ps1 -Isrc/ps2 src/usb/mca_bridge.c \
    src/ps1/card_emu/ps1_card_backend_mca.c src/ps2/ps2_card_backend_mca.c tests/mca/test_backends.c -o "$out/backends"
${CC:-cc} $flags -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui src/ps2/card_emu/ps2_card_backend.c \
    tests/mca/test_selector.c "$section_gc" -o "$out/selector"
${CC:-cc} $flags -Wno-unused-parameter \
    -Itests/mca/command_stubs -Itests/mca/stubs -Isrc/usb -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/ps2 \
    src/usb/mca_protocol.c src/usb/mca_bridge.c src/ps2/ps2_mca_page.c \
    src/ps2/ps2_card_backend_mca.c src/ps2/card_emu/ps2_mc_commands.c \
    tests/mca/test_ps3mca_commands.c "$section_gc" -o "$out/ps3mca_commands"
${CC:-cc} $flags -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable \
    -Itests/mca/command_stubs -Itests/mca/stubs -Isrc/usb -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/ps1 -Isrc/ps2 \
    src/usb/mca_protocol.c src/usb/mca_bridge.c \
    src/ps1/card_emu/ps1_card_backend_mca.c src/ps1/card_emu/ps1_mc_data_interface.c src/bigmem.c \
    tests/mca/test_ps1_commands.c "$section_gc" -o "$out/ps1_commands"
${CC:-cc} $flags -DWITH_DEVLINK=1 -Itests/mca/device_stubs -Itests/mca/stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/usb \
    src/usb/mca_device.c src/usb/mca_protocol.c src/usb/mca_bridge.c \
    tests/mca/test_device_protocol_roundtrip.c "$section_gc" -o "$out/device_protocol"
${CC:-cc} $flags -Wno-unused-parameter -Wno-unused-function \
    -Itests/mca/command_stubs -Itests/mca/stubs -Isrc/usb -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Isrc/ps1 -Isrc/ps2 \
    tests/mca/test_ps1_dma_order.c "$section_gc" -o "$out/ps1_dma_order"
${CC:-cc} $flags -DWITH_DEVLINK=1 -Wno-unused-parameter -Wno-unused-function \
    -Itests/mca/command_stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Itests/mca/stubs -Isrc/gui -Isrc/ps1 -Isrc/usb -Iext/mce_common/wear_leveling -Iext/mce_common/psram \
    -Iext/inih -Iext/ESP8266SdFatWrapper/include -include stdio.h \
    src/settings.c src/ps1/mmce/ps1_mmce.c tests/mca/test_mode_reset.c "$section_gc" -o "$out/mode_reset"
${CC:-cc} $flags -DWITH_DEVLINK=0 -Wno-unused-parameter -Wno-unused-function \
    -Itests/mca/command_stubs -Isrc -Iext/mce_common/psram -Iext/mce_common/gui -Itests/mca/stubs -Isrc/gui -Isrc/ps1 -Isrc/usb -Iext/mce_common/wear_leveling -Iext/mce_common/psram \
    -Iext/inih -Iext/ESP8266SdFatWrapper/include -include stdio.h \
    src/settings.c src/ps1/mmce/ps1_mmce.c tests/mca/test_mode_reset.c "$section_gc" -o "$out/mode_reset_no_devlink"
if [ "$#" -eq 0 ]; then
    set -- comms bridge bridge_threads page device protocol protocol_debug device_protocol backends selector ps3mca_commands ps1_commands ps1_dma_order mode_reset mode_reset_no_devlink
fi
for test do
    printf 'Running %s\n' "$test"
    "$out/$test"
done
