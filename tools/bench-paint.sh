#!/bin/sh
# Usage: sh tools/bench-paint.sh <lumen source> <matching glyph source>
# Run this same script/driver for both source pairs, not the old tree's tests.
set -eu
here=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
src=${1:?Lumen source directory}/src
g=${2:?matching Glyph source directory}/lib
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
font=$1/assets/LoricaSans-Regular.ttf
if [ -f "$src/scene.c" ]; then
    set -- "$src/scene.c" "$g/glyph/controls.c" "$g/glyph/layout.c"
    if [ -f "$src/client_damage.h" ]; then set -- "$@" -DSNAPSHOT; fi
else
    font=$1/assets/Inter-Regular.ttf
    set -- -DLEGACY
fi
"${CC:-cc}" -O2 -Wall -Wextra -I"$src" -I"$g/glyph" -I"$g/citadel" \
    "$here/tests/paint_cost.c" "$src/compositor.c" "$@" "$g/glyph/window.c" \
    "$g/glyph/draw.c" "$g/glyph/font.c" "$g/glyph/theme.c" -lm -o "$tmp/bench"
"$tmp/bench" "$font"
