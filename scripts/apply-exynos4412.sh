#!/usr/bin/env bash
# Copy the Exynos4412 / Galaxy S3 board into a QEMU 11.1.3 tree and wire it
# into Kconfig + meson.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
QEMU_DIR="${1:-$ROOT/qemu-11.1.3}"

if [ ! -d "$QEMU_DIR/hw/arm" ]; then
    echo "Usage: $0 [path/to/qemu-11.1.3]"
    exit 1
fi

mkdir -p "$QEMU_DIR/hw/arm/exynos4412"
cp -v "$ROOT"/exynos4412/hw/arm/exynos4412/* "$QEMU_DIR/hw/arm/exynos4412/"

if ! grep -q "CONFIG_EXYNOS4412_GALAXYS3" "$QEMU_DIR/hw/arm/meson.build"; then
    patch -d "$QEMU_DIR" -p1 < "$ROOT/exynos4412/qemu-11.1.3-wire-exynos4412.patch"
else
    echo "Exynos4412 already wired in Kconfig/meson.build"
fi

if ! grep -q "R1b busy period" "$QEMU_DIR/hw/sd/sdhci.c"; then
    patch -d "$QEMU_DIR" -p1 < "$ROOT/exynos4412/qemu-11.1.3-s3c-sdhci-busy.patch"
fi

if ! grep -q "swap-red-blue" "$QEMU_DIR/hw/display/exynos4210_fimd.c"; then
    patch -d "$QEMU_DIR" -p1 < "$ROOT/exynos4412/qemu-11.1.3-fimd-swap-red-blue.patch"
fi
