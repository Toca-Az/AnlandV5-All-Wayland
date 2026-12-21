#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$ROOT_DIR/build_wayland_android"
resolve_ndk_dir() {
    for candidate in "${NDK_DIR:-}" "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}"; do
        if [ -n "$candidate" ] && [ -f "$candidate/build/cmake/android.toolchain.cmake" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    local base
    for base in "${ANDROID_HOME:-}/ndk" "${ANDROID_SDK_ROOT:-}/ndk" "$HOME/Android/Sdk/ndk" "$HOME/android-ndk"; do
        [ -d "$base" ] || continue
        local found
        found=$(find "$base" -maxdepth 1 -mindepth 1 -type d 2>/dev/null | sort -V | tail -n 1)
        if [ -n "$found" ] && [ -f "$found/build/cmake/android.toolchain.cmake" ]; then
            printf '%s\n' "$found"
            return 0
        fi
    done
    return 1
}

NDK_DIR="$(resolve_ndk_dir || true)"
DEFAULT_WAYLAND_ROOT="$ROOT_DIR/third_party/prebuilt/android-arm64"
WAYLAND_ROOT="${WAYLAND_ROOT:-$DEFAULT_WAYLAND_ROOT}"

if [ -z "$NDK_DIR" ] || [ ! -f "$NDK_DIR/build/cmake/android.toolchain.cmake" ]; then
    echo "ERROR: Android NDK toolchain not found. Set NDK_DIR or ANDROID_NDK_HOME." >&2
    exit 1
fi

if [ "$WAYLAND_ROOT" = "$DEFAULT_WAYLAND_ROOT" ] && [ ! -f "$WAYLAND_ROOT/lib/libwayland-server.a" ]; then
    echo "==> Prebuilt wayland-server not found, building third_party dependencies..."
    NDK_DIR="$NDK_DIR" bash "$SCRIPT_DIR/build_deps_android.sh"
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
