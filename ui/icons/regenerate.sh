#! /bin/sh

# Regenerate bitmaps from the SVG using inkscape CLI export
# and ImageMagick. Don't use ImageMagick for the initial
# SVG conversion, since it merely calls inkscape, but uses
# 96 DPI res resulting in poor quality output.

set -e
test -n "$MESON_SOURCE_ROOT" || {
    echo 'Use "make regenerate-icons" to run this program.' >&2
    exit 1
}

cd "$MESON_SOURCE_ROOT/$MESON_SUBDIR"
for s
do
    inkscape --export-filename=qemu_${s}x${s}.png \
	--export-width=$s --export-height=$s qemu.svg
done
convert qemu_32x32.png qemu_32x32.bmp
