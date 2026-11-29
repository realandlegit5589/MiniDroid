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

# Bionic programs (Android 4.1 = API 16): NDK r23c, as for build-gles.sh
NDK="${GUEST_NDK:-${GLES_NDK:-}}"
if [ -z "$NDK" ] || [ ! -d "$NDK/toolchains/llvm/prebuilt" ]; then
    echo "GUEST_NDK (or GLES_NDK) not set: skipping minidroid-wifid" >&2
    exit 0
fi
TC="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin | head -1)"
"$TC/armv7a-linux-androideabi16-clang" -Os -Wall -Wextra -Wno-unused-parameter \
    -o "$OUT/minidroid-wifid" "$ROOT/exynos4412/guest/minidroid-wifid.c" -llog
"$TC/llvm-strip" "$OUT/minidroid-wifid"
ls -l "$OUT/minidroid-wifid"

# Primary audio HAL: output to QEMU's USB audio card (exynos4412/guest/audio_hw.c)
HW="$ROOT/exynos4412/firmware/overlay/system/lib/hw"
mkdir -p "$HW"
"$TC/armv7a-linux-androideabi16-clang" -Os -Wall -Wextra -shared -fPIC \
    -o "$HW/audio.primary.smdk4x12.so" "$ROOT/exynos4412/guest/audio_hw.c" -llog
"$TC/llvm-strip" "$HW/audio.primary.smdk4x12.so"
ls -l "$HW/audio.primary.smdk4x12.so"
