#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="$ROOT/android-app"
IMG="$ROOT/images"
ASSETS="$APP/app/src/main/assets/images"
KEYMAPS="$APP/app/src/main/assets/keymaps"
JNILIBS="$APP/app/src/main/jniLibs/arm64-v8a"

if [ ! -f "$ROOT/build-android/out/arm64-v8a/libqemu.so" ]; then
    echo "Building Android arm64-v8a QEMU binary..."
    "$ROOT/scripts/build-android-deps.sh"
    "$ROOT/scripts/build-android-qemu.sh"
fi

mkdir -p "$JNILIBS" "$ASSETS" "$KEYMAPS"
cp "$ROOT/build-android/out/arm64-v8a/libqemu.so" "$JNILIBS/libqemu.so"
if [ ! -f "$KEYMAPS/en-us" ] && [ -f "$ROOT/qemu-11.1.3/pc-bios/keymaps/en-us" ]; then
    cp "$ROOT/qemu-11.1.3/pc-bios/keymaps/en-us" "$KEYMAPS/en-us"
fi

# Stock Galaxy S3 firmware converted by scripts/s3-firmware.py.  These are
# images of YOUR firmware: keep the resulting APK for personal use.
for f in zImage ramdisk.cpio.gz cmdline emmc.img; do
    if [ ! -f "$IMG/$f" ]; then
        echo "Missing $IMG/$f: run scripts/s3-firmware.py prepare <I9300 .tar.md5> first"
        exit 1
    fi
done
rm -f "$ASSETS"/system.img.z "$ASSETS"/userdata.img.z "$ASSETS"/kernel-qemu "$ASSETS"/ramdisk.img
# AAPT2 strips a .gz suffix and decompresses the file; .z is kept as is
rm -f "$ASSETS/ramdisk.cpio.gz"
cp "$IMG/zImage" "$IMG/cmdline" "$ASSETS/"
cp "$IMG/ramdisk.cpio.gz" "$ASSETS/ramdisk.cpio.z"
if [ ! -f "$ASSETS/emmc.img.z" ] || [ "$IMG/emmc.img" -nt "$ASSETS/emmc.img.z" ]; then
    echo "Packing the Galaxy S3 eMMC image into APK assets..."
    gzip -6 -c "$IMG/emmc.img" > "$ASSETS/emmc.img.z"
fi

cd "$APP"
if [ -x "./gradlew" ]; then
    ./gradlew assembleDebug
else
    gradle assembleDebug
fi

echo "=== MiniDroid APK ready ==="
ls -lh "$APP/app/build/outputs/apk/debug/app-debug.apk"
