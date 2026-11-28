#!/usr/bin/env bash
# Run stock Galaxy S3 firmware (prepared by scripts/s3-firmware.py) on the
# QEMU -M galaxys3 board.
#
#   scripts/run-galaxys3.sh [images-dir]     (default: ./images)
#   HEADLESS=1 ...      VNC on 127.0.0.1:5900 instead of a window
#   SMP=1 ...           number of Cortex-A9 cores (1-4, default 4)
#   QEMU=path ...       qemu-system-arm to use
#
# Host keys: Home = Home, F7 = Power, F9/PgUp = Volume up, F8/PgDn = Volume
# down, Esc = Back, Menu/Insert = Menu (via the USB keyboard).  The mouse is
# the touchscreen.  Kernel console (ttySAC2) is printed on stdio.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMG="$(cd "${1:-$ROOT/images}" && pwd)"
QEMU="${QEMU:-}"
if [ -z "$QEMU" ]; then
    for c in "$ROOT/build-mac/qemu-system-arm" "$ROOT/build-linux/qemu-system-arm" \
             "$ROOT/build/qemu-system-arm"; do
        [ -x "$c" ] && QEMU="$c" && break
    done
fi
[ -n "$QEMU" ] || { echo "qemu-system-arm not found; set QEMU=..."; exit 1; }

for f in zImage ramdisk.cpio.gz emmc.img; do
    [ -f "$IMG/$f" ] || { echo "Missing $IMG/$f (run scripts/s3-firmware.py prepare)"; exit 1; }
done
CMDLINE="$(cat "$IMG/cmdline" 2>/dev/null || echo "console=ttySAC2,115200")"

DISPLAY_ARGS=()
if [ "${HEADLESS:-0}" = "1" ]; then
    DISPLAY_ARGS=(-display none -vnc 127.0.0.1:0)
fi

exec "$QEMU" \
    -M galaxys3 -m 1G -smp "${SMP:-4}" \
    -kernel "$IMG/zImage" \
    -initrd "$IMG/ramdisk.cpio.gz" \
    -append "$CMDLINE" \
    -drive "if=sd,index=0,format=raw,file=$IMG/emmc.img" \
    -device usb-touchscreen \
    -device usb-kbd \
    -serial null -serial null -serial stdio \
    "${DISPLAY_ARGS[@]}" \
    "$@"
