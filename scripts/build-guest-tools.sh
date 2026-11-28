#!/usr/bin/env bash
# Build the freestanding ARM guest helpers into the SYSTEM overlay.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CROSS="${CROSS:-arm-linux-gnueabi-}"
OUT="$ROOT/exynos4412/firmware/overlay/system/bin"
mkdir -p "$OUT"
"${CROSS}gcc" -Os -static -nostdlib -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pic -march=armv7-a -marm -Wall \
    -o "$OUT/minidroid-netd" "$ROOT/exynos4412/guest/minidroid-netd.c" -lgcc
"${CROSS}strip" "$OUT/minidroid-netd"
ls -l "$OUT/minidroid-netd"
