#!/bin/sh
# Host test of the single-file disc image and blob views (see test_mmce_image.c).
# Default to tools/mmce_disc.py from sd2psXtd/ps1-mmce at 2bce8cd83a3e4969693e6a754cb7a46bdbf26600.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
fw=$(cd "$here/../../.." && pwd)
tool=${MMCE_DISC_TOOL:-$here/sdk/mmce_disc.py}
work=$(mktemp -d "${TMPDIR:-/tmp}/mmce-image.XXXXXX")
trap 'rm -rf "$work"' EXIT
python3 - "$work" <<'PY'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
def sector(s, tag): return bytes(((s * 7 + i + tag) & 0xff) for i in range(2352))
(root / 'Game (Track 1).bin').write_bytes(b''.join(sector(s, 0) for s in range(40)))
(root / 'Game (Track 2).bin').write_bytes(b''.join(sector(s, 0x40) for s in range(10)))
(root / 'g.cue').write_text('FILE "Game (Track 1).bin" BINARY\r\n  TRACK 01 MODE2/2352\r\n    INDEX 01 00:00:00\r\n'
                            'FILE "Game (Track 2).bin" BINARY\r\n  TRACK 02 AUDIO\r\n    INDEX 00 00:00:00\r\n'
                            '    INDEX 01 00:00:02\r\n', newline='')
(root / 'g.sbi').write_bytes(b'SBI\0' + bytes([0, 2, 0x20, 1, 0x41, 1, 1, 0, 0, 0x23, 0, 0, 2, 0x20,
                                              0, 2, 0x40, 1, 0x41, 1, 1, 0, 0, 0x43, 0, 0, 2, 0x40]))
# a second disc and playlists
(root / 'set').mkdir()
(root / 'h.bin').write_bytes(b''.join(sector(s, 0x99) for s in range(30)))
(root / 'h.cue').write_text('FILE "h.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')
(root / 'set' / 'both.m3u').write_bytes(b'\xef\xbb\xbf#EXTM3U\r\n\r\n  /g.mmcd \r\n# the other one\r\nDisc 2 of the game with a rather long name, longer than one part that is read.mmcd')
(root / 'hole.m3u').write_bytes(b'g.mmcd\nmissing.mmcd\nset\\Disc 2 of the game with a rather long name, longer than one part that is read.mmcd\n')
(root / 'none.m3u').write_bytes(b'#EXTM3U\n\n')
(root / 'long.m3u').write_bytes(b'x' * 300 + b'\n\xef\xbc\xa6.mmcd\n')
PY
for psram in 0 1; do
python3 -I "$tool" pack "$work/g.cue" -o "$work/g.mmcd" > /dev/null
python3 -I "$tool" pack "$work/h.cue" -o "$work/set/Disc 2 of the game with a rather long name, longer than one part that is read.mmcd" > /dev/null
cc -DWITH_PSRAM=$psram -std=gnu11 -g -fsanitize=address,undefined -Wall -Wextra -Wno-unused-parameter \
   -I"$here/stubs" -I"$fw/src/ps1/mmce" -I"$fw/src" -I"$fw/ext/ESP8266SdFatWrapper/include" \
   "$here/test_mmce_image.c" "$here/sd_posix.c" "$fw/src/ps1/mmce/ps1_mmce_fs.c" "$fw/src/ps1/mmce/ps1_mmce_fs_views.c" \
   "$fw/src/ps1/mmce/ps1_mmce_fs_disc_ops.c" "$fw/src/ps1/mmce/ps1_mmce_fs_disc.c" "$fw/src/ps1/mmce/ps1_mmce_fs_overlay.c" \
   "$fw/src/ps1/mmce/ps1_mmce_fs_burst.c" "$fw/src/ps1/mmce/ps1_mmce_fs_playlist.c" "$fw/src/ps1/mmce/ps1_mmce_fs_sound.c" \
   -o "$work/test"
MMCE_TEST_ROOT="$work/" "$work/test"
python3 -I "$tool" verify "$work/g.mmcd" > /dev/null
python3 -I "$tool" get "$work/g.mmcd" XAPP "$work/xapp.bin" > /dev/null
python3 - "$work/xapp.bin" <<'PY'
import sys
b = open(sys.argv[1], 'rb').read()
d = bytes(((i * 13 + 5) & 0xff) for i in range(6000))
assert len(b) == 6000 and b[:5000] == d[:5000] and b[5000:6000] == d[:1000], 'XAPP content'
PY
echo "host tool agrees (verify, XAPP content, PSRAM=$psram)"
rm -f "$work/g.mmcd" "$work/xapp.bin" "$work/accepted.bin"
done
