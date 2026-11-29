#!/usr/bin/env bash
# Build MiniDroid-GalaxyS3-x86_64.AppImage: a desktop Linux (x86-64) build of
# the Galaxy S3 emulator with a GTK window, PulseAudio/PipeWire/ALSA sound and
# the converted firmware images.
#
#   scripts/build-appimage.sh <images-dir> [qemu-build-dir]
#
# <images-dir>      output of scripts/s3-firmware.py prepare (the "full"
#                   profile, i.e. without --lite, is meant for desktops)
# [qemu-build-dir]  a qemu-system-arm build configured with GTK and audio
#                   (default: build-appimage; see README, "AppImage")
#
# Downloads linuxdeploy and its GTK plugin into build-appimage-tools/.  The
# AppImage contains YOUR firmware: keep it for personal use.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMG="$(cd "${1:?usage: $0 <images-dir> [qemu-build-dir]}" && pwd)"
QBUILD="$(cd "${2:-$ROOT/build-appimage}" && pwd)"
TOOLS="$ROOT/build-appimage-tools"
APPDIR="$TOOLS/AppDir"
OUT="${OUT:-$ROOT/MiniDroid-GalaxyS3-x86_64.AppImage}"

for f in zImage ramdisk.cpio.gz cmdline emmc.img; do
    [ -f "$IMG/$f" ] || { echo "missing $IMG/$f" >&2; exit 1; }
done
[ -x "$QBUILD/qemu-system-arm" ] || { echo "no qemu-system-arm in $QBUILD" >&2; exit 1; }

mkdir -p "$TOOLS"
fetch() {
    [ -s "$TOOLS/$1" ] || curl -fL --retry 3 -o "$TOOLS/$1" "$2"
    chmod +x "$TOOLS/$1"
}
fetch linuxdeploy-x86_64.AppImage \
    https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage
fetch linuxdeploy-plugin-gtk.sh \
    https://raw.githubusercontent.com/linuxdeploy/linuxdeploy-plugin-gtk/master/linuxdeploy-plugin-gtk.sh

rm -rf "$APPDIR"
install -Dm755 "$QBUILD/qemu-system-arm" "$APPDIR/usr/bin/qemu-system-arm"
install -Dm755 "$ROOT/appimage/minidroid-s3" "$APPDIR/usr/bin/minidroid-s3"
install -Dm644 "$ROOT/appimage/minidroid-s3.desktop" \
    "$APPDIR/usr/share/applications/minidroid-s3.desktop"
install -Dm644 "$ROOT/appimage/minidroid-s3.png" \
    "$APPDIR/usr/share/icons/hicolor/256x256/apps/minidroid-s3.png"
# QEMU's own data files the GTK UI may look up (keymaps, icons)
mkdir -p "$APPDIR/usr/share/qemu"
cp -r "$QBUILD/pc-bios/keymaps" "$APPDIR/usr/share/qemu/" 2>/dev/null || true

S="$APPDIR/usr/share/minidroid-s3"
mkdir -p "$S/images"
cp "$IMG/zImage" "$IMG/ramdisk.cpio.gz" "$IMG/cmdline" "$S/images/"
cp --sparse=always "$IMG/emmc.img" "$S/images/emmc.img"
# Version of the bundled system image: the launcher refreshes the kernel and
# ramdisk of an existing installation when it changes
sha256sum "$IMG/ramdisk.cpio.gz" "$IMG/zImage" "$IMG/cmdline" | sha256sum | cut -c1-16 \
    > "$S/version"

cd "$TOOLS"
export APPIMAGE_EXTRACT_AND_RUN=1 DEPLOY_GTK_VERSION=3
export LDAI_OUTPUT="$OUT" LDAI_COMP="${LDAI_COMP:-zstd}"
./linuxdeploy-x86_64.AppImage --appdir "$APPDIR" \
    --executable "$APPDIR/usr/bin/qemu-system-arm" \
    --desktop-file "$APPDIR/usr/share/applications/minidroid-s3.desktop" \
    --icon-file "$APPDIR/usr/share/icons/hicolor/256x256/apps/minidroid-s3.png" \
    --plugin gtk --output appimage
ls -lh "$OUT"
