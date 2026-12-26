#!/bin/sh
# Host test of READ_SECTORS_BURST (see test_disc_burst.c). Needs checkouts of
# ps1-mmce (SDK_ROOT) and ps1-mmce-speed (SPEED_ROOT), by default next to pv2-fw.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
fw=$(cd "$here/../../.." && pwd)
sdk=${SDK_ROOT:-$fw/../../ps1-mmce}
speed=${SPEED_ROOT:-$fw/../../ps1-mmce-speed}
work=$(mktemp -d "${TMPDIR:-/tmp}/disc-burst.XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir "$work/sd"
python3 - "$work/sd" <<'PY'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
def sector(s, tag): return bytes(((s * 7 + i + tag) & 0xff) for i in range(2352))
(root / 'Game (Track 1).bin').write_bytes(b''.join(sector(s, 0) for s in range(40)))
(root / 'Game (Track 2).bin').write_bytes(b''.join(sector(s, 0x40) for s in range(10)))
(root / 'g.cue').write_text('FILE "Game (Track 1).bin" BINARY\r\n  TRACK 01 MODE2/2352\r\n    INDEX 01 00:00:00\r\n'
                            'FILE "Game (Track 2).bin" BINARY\r\n  TRACK 02 AUDIO\r\n    INDEX 00 00:00:00\r\n'
                            '    INDEX 01 00:00:02\r\n', newline='')
(root / 'h.bin').write_bytes(b''.join(sector(s, 0x99) for s in range(30)))
(root / 'h.cue').write_text('FILE "h.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')
# sectors whose user data ends in zeros at every place, with and without error correction behind it
def zeros(s):
    b = bytearray(((s * 7 + i) & 0xff) | 1 for i in range(2352))
    b[24 + s * 173 % 2049:2072] = bytes(2048 - s * 173 % 2049)
    if s % 3 == 0: b[2072:] = bytes(280)
    return bytes(b)
(root / 'z.bin').write_bytes(b''.join(zeros(s) for s in range(60)))
(root / 'z.cue').write_text('FILE "z.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')
(root / 'both.m3u').write_text('g.mmcd\nh.mmcd\n')
PY
python3 -I "$here/../mmce_image/sdk/mmce_disc.py" pack "$work/sd/g.cue" -o "$work/sd/g.mmcd" > /dev/null
python3 -I "$here/../mmce_image/sdk/mmce_disc.py" pack "$work/sd/h.cue" -o "$work/sd/h.mmcd" > /dev/null
python3 -I "$here/../mmce_image/sdk/mmce_disc.py" pack "$work/sd/z.cue" -o "$work/sd/z.mmcd" > /dev/null
cc -std=gnu11 -g -O1 -fsanitize=address,undefined -Wall -Wextra -I"$fw/src" "$here/test_sound.c" "$fw/src/ps1/mmce/ps1_mmce_fs_sound.c" -lm -o "$work/sound"
"$work/sound"
for psram in ${PSRAM:-0 1}; do
cc -std=gnu11 -g -O1 -fsanitize=${SAN:-address,undefined} -Wall -Wextra -Wno-unused-parameter -pthread -DWITH_PSRAM=$psram \
   -DDISC_BURST_FAULTS -I"$here/stubs" -I"$speed/src" -I"$sdk/src" -I"$fw/src" -I"$fw/src/ps1" -I"$fw/ext/ESP8266SdFatWrapper/include" \
   "$here/test_disc_burst.c" "$here/../mmce_image/sd_posix.c" "$speed/src/disc_burst.c" "$sdk/src/mmce/mmce_fs.c" \
   "$sdk/src/mmce/mmce_disc.c" "$sdk/src/mmce/mmce.c" "$fw/src/ps1/mmce/ps1_mmce_fs.c" \
   "$fw/src/ps1/mmce/ps1_mmce_fs_commands.c" "$fw/src/ps1/mmce/ps1_mmce_fs_disc.c" "$fw/src/ps1/mmce/ps1_mmce_fs_playlist.c" \
   "$fw/src/ps1/mmce/ps1_mmce_fs_sound.c" -o "$work/test"
MMCE_TEST_ROOT="$work/sd" "$work/test"
done
