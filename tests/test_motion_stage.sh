#!/bin/sh
set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
make BUILD_DIR="$work/build" DESTDIR="$work/pkg" PREFIX=/usr install
test -x "$work/pkg/usr/bin/kilix-look"
test ! -e "$work/pkg$work"
archive="$work/build/f120-motion/lib/libkilix-motion-detect.a"
touch -r "$archive" "$work/stamp"
touch third_party/kilix-motion-detect/src/kilix_motion_detect.c
make BUILD_DIR="$work/build" all
test "$archive" -nt "$work/stamp"
