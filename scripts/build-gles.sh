#!/usr/bin/env bash
# Build the guest OpenGL ES driver for the Galaxy S3 (Android 4.1) image:
#   - SwiftShader's GLES 1.1/2.0 front end with the Subzero ARMv7 JIT
#     (libEGL/libGLESv1_CM/libGLESv2_swiftshader.so)
#   - the "minidroid" dispatch driver that egl.cfg names
#     (libEGL/libGLESv1_CM/libGLESv2_minidroid.so, see exynos4412/gles/shim)
# into exynos4412/firmware/overlay/system/lib/egl/, where s3-firmware.py
# picks them up.  Run this before `s3-firmware.py prepare`.
#
# Needs: git, cmake (>= 3.13), ninja, python3 and Android NDK r23c (the last
# NDK that targets API 16), e.g.
#   GLES_NDK=~/android-ndk-r23c scripts/build-gles.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GLES="$ROOT/exynos4412/gles"
WORK="${GLES_WORK:-$ROOT/build-gles}"
OUT="${GLES_OUT:-$ROOT/exynos4412/firmware/overlay/system/lib/egl}"
NDK="${GLES_NDK:-${ANDROID_NDK_HOME:-}}"

# Last SwiftShader revision with the GLES front end (removed afterwards in
# favour of ANGLE), and Jelly Bean headers for ANativeWindow / gralloc.
SWIFTSHADER_REV=77edad29990730aba23cffd1eb9462b2c9829fd3
SYSTEM_CORE_REV=50de86cf3d5e7336b9d5059a54d90c69a1d25436       # LineageOS jellybean
LIBHARDWARE_REV=ff2e04855a3d7e7004cda14e5cf1c229556aab38       # LineageOS jellybean

if [ -z "$NDK" ] || [ ! -f "$NDK/build/cmake/android.toolchain.cmake" ]; then
    echo "Set GLES_NDK to an Android NDK r23c directory (API 16 support)." >&2
    exit 1
fi
case "$(cat "$NDK/source.properties" 2>/dev/null)" in
    *"Pkg.Revision = 23."*) ;;
    *) echo "warning: NDK at $NDK is not r23; API 16 needs r23c or older" >&2 ;;
esac

fetch() {   # fetch <url> <rev> <dir> [sparse paths...]
    local url="$1" rev="$2" dir="$3"; shift 3
    if [ ! -d "$dir/.git" ]; then
        git init -q "$dir"
        git -C "$dir" remote add origin "$url"
        if [ $# -gt 0 ]; then
            git -C "$dir" config core.sparseCheckout true
            printf '%s\n' "$@" > "$dir/.git/info/sparse-checkout"
        fi
    fi
    if [ "$(git -C "$dir" rev-parse -q --verify HEAD 2>/dev/null)" != "$rev" ]; then
        git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$rev"
        git -C "$dir" checkout -q --force "$rev"
    fi
}

mkdir -p "$WORK"
fetch https://github.com/google/swiftshader "$SWIFTSHADER_REV" "$WORK/swiftshader" \
    /src/ /include/ /third_party/subzero/ /third_party/llvm-subzero/ \
    /third_party/marl/ /CMakeLists.txt /LICENSE.txt
fetch https://github.com/LineageOS/android_system_core "$SYSTEM_CORE_REV" \
    "$WORK/system_core" /include/
fetch https://github.com/LineageOS/android_hardware_libhardware "$LIBHARDWARE_REV" \
    "$WORK/libhardware" /include/

# ARMv7 without SDIV/UDIV, runtime helpers, CPU hotplug (see the patch header)
git -C "$WORK/swiftshader" checkout -q -- .
git -C "$WORK/swiftshader" apply "$GLES/swiftshader-armv7-android16.patch"

cmake -S "$GLES" -B "$WORK/build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=armeabi-v7a -DANDROID_PLATFORM=android-16 \
    -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
    -DSWIFTSHADER_DIR="$WORK/swiftshader" \
    -DJB_SYSTEM_CORE_INCLUDE="$WORK/system_core/include" \
    -DJB_LIBHARDWARE_INCLUDE="$WORK/libhardware/include"
LIBS="EGL_swiftshader GLESv1_CM_swiftshader GLESv2_swiftshader
      EGL_minidroid GLESv1_CM_minidroid GLESv2_minidroid"
ninja -C "$WORK/build" $LIBS

STRIP="$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/llvm-strip | head -1)"
mkdir -p "$OUT"
for lib in $LIBS; do
    "$STRIP" -o "$OUT/lib$lib.so" "$WORK/build/lib$lib.so"
done
ls -l "$OUT"
