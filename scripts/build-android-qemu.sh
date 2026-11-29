#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEPS="$ROOT/deps-android"
PREFIX="$DEPS/prefix"
BUILD_ROOT="$ROOT/build-android"
SRC="$BUILD_ROOT/qemu-11.1.3"
OUT="$BUILD_ROOT/build"
DIST="$BUILD_ROOT/out/arm64-v8a"

NDK="${ANDROID_NDK_HOME:-$HOME/Library/Android/sdk/ndk/27.1.12297006}"
HOST_TAG="$(uname -s | tr '[:upper:]' '[:lower:]')-x86_64"     # darwin-x86_64 or linux-x86_64
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/$HOST_TAG"
API=28
# Optional CPU tuning for one phone, e.g. Helio G99 (Galaxy A07 4G):
#   ANDROID_QEMU_CFLAGS="-mcpu=cortex-a76"   (ARMv8.2-A: also runs on its A55s)
# Left empty, the binary runs on any arm64 phone.  Changing it needs a fresh
# build directory: rm -rf build-android/build

export PATH="$BUILD_ROOT/bin:/opt/homebrew/bin:$TOOLCHAIN/bin:$PATH"
CC="$TOOLCHAIN/bin/aarch64-linux-android${API}-clang"
CXX="$TOOLCHAIN/bin/aarch64-linux-android${API}-clang++"
AR="$TOOLCHAIN/bin/llvm-ar"
STRIP="$TOOLCHAIN/bin/llvm-strip"
READELF="$TOOLCHAIN/bin/llvm-readelf"

export PKG_CONFIG="$(PATH="/opt/homebrew/bin:$PATH" command -v pkg-config)"
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"
export PKG_CONFIG_PATH=""

mkdir -p "$BUILD_ROOT" "$DIST"

# 1. Prepare clean patched QEMU source tree for Android
if [ ! -d "$SRC" ]; then
    echo "=== Extracting QEMU 11.1.3 for Android build ==="
    tar -xf "$ROOT/qemu-11.1.3.tar.xz" -C "$BUILD_ROOT"
    "$ROOT/scripts/apply-exynos4412.sh" "$SRC"
    patch -d "$SRC" -p1 < "$ROOT/exynos4412/qemu-11.1.3-android-ndk.patch"

    # Keep ONLY the Galaxy S3 (Exynos4412) board in arm-softmmu for minimal APK size
    cat > "$SRC/configs/devices/arm-softmmu/default.mak" << 'EOF'
CONFIG_I2C_DEVICES=n
CONFIG_PCI_DEVICES=n
CONFIG_TEST_DEVICES=n
CONFIG_ARM_VIRT=n
CONFIG_CUBIEBOARD=n
CONFIG_INTEGRATOR=n
CONFIG_FSL_IMX31=n
CONFIG_MUSICPAL=n
CONFIG_MPS3R=n
CONFIG_MUSCA=n
CONFIG_SX1=n
CONFIG_STELLARIS=n
CONFIG_STM32VLDISCOVERY=n
CONFIG_B_L475E_IOT01A=n
CONFIG_REALVIEW=n
CONFIG_VERSATILE=n
CONFIG_VEXPRESS=n
CONFIG_ZYNQ=n
CONFIG_NPCM7XX=n
CONFIG_COLLIE=n
CONFIG_ASPEED_SOC=n
CONFIG_NETDUINO2=n
CONFIG_NETDUINOPLUS2=n
CONFIG_OLIMEX_STM32_H405=n
CONFIG_MPS2=n
CONFIG_RASPI=n
CONFIG_DIGIC=n
CONFIG_SABRELITE=n
CONFIG_EMCRAFT_SF2=n
CONFIG_MICROBIT=n
CONFIG_FSL_IMX25=n
CONFIG_FSL_IMX7=n
CONFIG_FSL_IMX6UL=n
CONFIG_ALLWINNER_H3=n
CONFIG_ALLWINNER_R40=n
CONFIG_MAX78000_SOC=n
CONFIG_MAX78000FTHR=n
CONFIG_FSL_IMX8MP_EVK=n
CONFIG_FSL_IMX8MM_EVK=n
CONFIG_NPCM8XX=n
CONFIG_XLNX_ZYNQMP_ARM=n
CONFIG_XLNX_VERSAL=n
CONFIG_SBSA_REF=n
CONFIG_ARM_GICV5=y
CONFIG_EXYNOS4412_GALAXYS3=y
EOF
else
    # Always refresh Exynos4412 sources in case we edited them
    cp "$ROOT"/exynos4412/hw/arm/exynos4412/* "$SRC/hw/arm/exynos4412/"
fi

# 2. Configure QEMU for Android aarch64
if [ ! -f "$OUT/build.ninja" ]; then
    echo "=== Configuring QEMU 11.1.3 for Android arm64-v8a ==="
    rm -rf "$OUT"
    mkdir -p "$OUT"

    # Create cross-prefixed tool shims so QEMU configure finds llvm-* tools & static pkg-config
    mkdir -p "$BUILD_ROOT/bin"
    ln -sf "$TOOLCHAIN/bin/llvm-ar" "$BUILD_ROOT/bin/aarch64-linux-android-ar"
    ln -sf "$TOOLCHAIN/bin/llvm-ranlib" "$BUILD_ROOT/bin/aarch64-linux-android-ranlib"
    ln -sf "$TOOLCHAIN/bin/llvm-nm" "$BUILD_ROOT/bin/aarch64-linux-android-nm"
    ln -sf "$TOOLCHAIN/bin/llvm-strip" "$BUILD_ROOT/bin/aarch64-linux-android-strip"
    ln -sf "$TOOLCHAIN/bin/llvm-objcopy" "$BUILD_ROOT/bin/aarch64-linux-android-objcopy"
    ln -sf "$TOOLCHAIN/bin/ld.lld" "$BUILD_ROOT/bin/aarch64-linux-android-ld"
    cat > "$BUILD_ROOT/bin/aarch64-linux-android-pkg-config" << EOF
#!/bin/sh
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"
export PKG_CONFIG_PATH=""
exec "$PKG_CONFIG" --static "\$@"
EOF
    chmod +x "$BUILD_ROOT/bin/aarch64-linux-android-pkg-config"

    (
        cd "$OUT"
        PATH="$BUILD_ROOT/bin:$PATH" \
        PKG_CONFIG="$BUILD_ROOT/bin/aarch64-linux-android-pkg-config" \
        "$SRC/configure" \
            --python="$(command -v python3)" \
            --disable-download \
            --cross-prefix="aarch64-linux-android-" \
            --cc="$CC" \
            --cxx="$CXX" \
            --host-cc="/usr/bin/cc" \
            --target-list=arm-softmmu \
            --enable-pie \
            --enable-tcg \
            --enable-vnc \
            --enable-slirp \
            --enable-fdt=system \
            --enable-coroutine-pool \
            --enable-trace-backends=nop \
            --audio-drv-list= \
            --disable-plugins \
            --disable-docs \
            --disable-tools \
            --disable-guest-agent \
            --disable-cocoa \
            --disable-dbus-display \
            --disable-sdl \
            --disable-gtk \
            --disable-spice \
            --disable-curl \
            --disable-libssh \
            --disable-libusb \
            --disable-gnutls \
            --disable-nettle \
            --disable-gcrypt \
            --disable-curses \
            --disable-capstone \
            --disable-vnc-sasl \
            --disable-vnc-jpeg \
            --disable-png \
            --disable-zstd \
            --disable-bzip2 \
            --disable-lzo \
            --disable-snappy \
            --disable-seccomp \
            --disable-kvm \
            --disable-xen \
            --disable-vhost-user \
            --disable-vhost-user-blk-server \
            --disable-virtfs \
            --disable-tpm \
            --disable-user \
            --disable-bsd-user \
            --disable-linux-user \
            --disable-qom-cast-debug \
            --extra-cflags="-O2 ${ANDROID_QEMU_CFLAGS:-} -I$PREFIX/include" \
            --extra-ldflags="-L$PREFIX/lib -l:libandroid-setjmp.a -lintl -llog"
    )
fi

echo "=== Compiling qemu-system-arm for Android arm64-v8a ==="
ninja -C "$OUT" qemu-system-arm

cp "$OUT/qemu-system-arm" "$DIST/libqemu.so"
"$STRIP" --strip-unneeded "$DIST/libqemu.so"

echo "=== Built Android arm64-v8a binary ==="
ls -lh "$DIST/libqemu.so"
echo "=== Dynamic library dependencies (must be Android system libs only!) ==="
"$READELF" -d "$DIST/libqemu.so" | grep NEEDED
