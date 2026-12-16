#!/usr/bin/env bash
# Render the GUI screenshots used in doc/. Usage: render.sh [--mx4sio] [output dir]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$here/../.."
mx4sio=0
if [[ "${1:-}" == --mx4sio ]]; then
    mx4sio=1
    shift
fi
out="${1:-$root/doc/images/gui}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir -p "$out"

# Default boot splash and USB splash images straight from the firmware source.
python3 -I - "$root/src/gui/splash.c" "$work/splash_data.inc" <<'PY'
import re, sys
src = open(sys.argv[1]).read()
def array(name):
    m = re.search(r"\b" + name + r"\[[^\]]*\]\s*=\s*\{(.*?)\};", src, re.S)
    return m.group(1)
with open(sys.argv[2], "w") as f:
    f.write("static const uint8_t default_splash[] = {%s};\n" % array("splash_img"))
    f.write("static const uint8_t usb_splash[] = {%s};\n" % array("usb_splash_img"))
PY

version="$(git -C "$root" describe --tags --abbrev=0 --exclude 'nightly*' 2>/dev/null || echo 1.0.0)"
"$here/build.sh" "$here/sim.c" "$here/stubs.c" "$work/sim" -I"$work" \
    -DSIM_VERSION="\"$version\"" -DWITH_DEVLINK=1 -DWITH_MX4SIO="$mx4sio"
"$work/sim" "$work" > /dev/null
python3 -I "$here/pgm2png.py" 4 "$work"/*.pgm
cp "$work"/*.png "$out"/
echo "Rendered $(ls "$work"/*.png | wc -l | tr -d ' ') screenshots to $out"
