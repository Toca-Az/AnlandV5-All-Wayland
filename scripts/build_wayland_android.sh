#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$ROOT_DIR/build_wayland_android"
NDK_DIR="${NDK_DIR:-/home/Toca/android-ndk/android-ndk-r27c}"
WAYLAND_ROOT="${WAYLAND_ROOT:-$ROOT_DIR/third_party/prebuilt/android-arm64}"

if [ ! -f "$NDK_DIR/build/cmake/android.toolchain.cmake" ]; then
    echo "ERROR: Android NDK toolchain not found at $NDK_DIR" >&2
    exit 1
fi

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR"

cmake -S "$ROOT_DIR" -B "$BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_DIR/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-30 \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF \
    -DWAYLAND_ROOT="$WAYLAND_ROOT"

cmake --build "$BUILD_DIR" --target wayland_core -j"$(nproc)"

echo "Built: $BUILD_DIR/wayland_core/libwayland_core.so"
