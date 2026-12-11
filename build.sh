#!/bin/sh
# Usage: ./build.sh [x86_64|aarch64|all]   (default all). Output goes to ../bin
# Needs zig: pip install ziglang   (or offline: pip install --no-index --find-links ../toolchain ziglang)
set -e
cd "$(dirname "$0")"; mkdir -p ../bin
build() {
  python3 -m ziglang cc -target $1-windows-gnu -std=c99 -Wall -Wextra -O2 -s -Wl,--subsystem,windows \
    ttf.c fontwizard.c fontwizard.rc -lcomctl32 -lcomdlg32 -lshell32 -ladvapi32 -lgdi32 -luser32 \
    -o ../bin/UniversalFontChanger-$1.exe && echo "built bin/UniversalFontChanger-$1.exe"
}
case "${1:-all}" in all) build x86_64; build aarch64;; x86_64|aarch64) build "$1";; *) echo "usage: $0 [x86_64|aarch64|all]"; exit 1;; esac
