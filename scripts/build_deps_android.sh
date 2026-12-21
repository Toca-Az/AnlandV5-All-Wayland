#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

resolve_ndk_dir() {
    for candidate in "${NDK_DIR:-}" "${ANDROID_NDK_HOME:-}" "${ANDROID_NDK_ROOT:-}"; do
        if [ -n "$candidate" ] && [ -d "$candidate/toolchains/llvm/prebuilt/linux-x86_64/bin" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    local base
    for base in "${ANDROID_HOME:-}/ndk" "${ANDROID_SDK_ROOT:-}/ndk" "$HOME/Android/Sdk/ndk" "$HOME/android-ndk"; do
        [ -d "$base" ] || continue
        local found
        found=$(find "$base" -maxdepth 1 -mindepth 1 -type d 2>/dev/null | sort -V | tail -n 1)
        if [ -n "$found" ] && [ -d "$found/toolchains/llvm/prebuilt/linux-x86_64/bin" ]; then
            printf '%s\n' "$found"
            return 0
        fi
    done
    return 1
}

NDK_DIR="$(resolve_ndk_dir || true)"
API_LEVEL="${API_LEVEL:-30}"
TOOLCHAIN="${NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin"
PREFIX="$ROOT_DIR/third_party/prebuilt/android-arm64"
BUILD_ROOT="$ROOT_DIR/build_deps_android_arm64"
CROSS_FILE="$BUILD_ROOT/meson-android-arm64.ini"

if [ -z "$NDK_DIR" ] || [ ! -d "$TOOLCHAIN" ]; then
    echo "ERROR: Android NDK toolchain not found. Set NDK_DIR or ANDROID_NDK_HOME." >&2
    exit 1
fi

for tool in ninja pkg-config wayland-scanner; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "Missing host tool: $tool. Please install it first." >&2
        exit 1
    fi
done

export PATH="$HOME/.local/bin:$PATH"

if ! command -v meson >/dev/null 2>&1; then
    echo "Installing meson via pip3..."
    pip3 install --user --break-system-packages meson
fi

mkdir -p "$BUILD_ROOT" "$PREFIX" "$ROOT_DIR/third_party"

LIBFFI_SRC="$ROOT_DIR/third_party/libffi"
if [ ! -d "$LIBFFI_SRC" ]; then
    echo "==> Fetching libffi 3.4.6..."
    rm -rf "$ROOT_DIR/third_party/libffi-3.4.6"
    curl -fsSL https://github.com/libffi/libffi/releases/download/v3.4.6/libffi-3.4.6.tar.gz | tar -xz -C "$ROOT_DIR/third_party"
    mv "$ROOT_DIR/third_party/libffi-3.4.6" "$LIBFFI_SRC"
fi

WAYLAND_SRC="$ROOT_DIR/third_party/wayland"
if [ ! -d "$WAYLAND_SRC" ]; then
    echo "==> Fetching wayland 1.24.0..."
    git clone --depth 1 --branch 1.24.0 https://gitlab.freedesktop.org/wayland/wayland.git "$WAYLAND_SRC"
fi

cat > "$CROSS_FILE" <<EOF
[binaries]
c = '$TOOLCHAIN/aarch64-linux-android${API_LEVEL}-clang'
cpp = '$TOOLCHAIN/aarch64-linux-android${API_LEVEL}-clang++'
ar = '$TOOLCHAIN/llvm-ar'
strip = '$TOOLCHAIN/llvm-strip'
pkg-config = '/usr/bin/pkg-config'
wayland-scanner = '/usr/bin/wayland-scanner'

[built-in options]
c_args = ['-fPIC']
cpp_args = ['-fPIC']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

echo "==> Building libffi for android-arm64..."
LIBFFI_SRC="$ROOT_DIR/third_party/libffi"
if [ -f "$LIBFFI_SRC/meson.build" ]; then
    rm -rf "$BUILD_ROOT/libffi"
    meson setup "$BUILD_ROOT/libffi" "$LIBFFI_SRC" \
        --cross-file "$CROSS_FILE" \
        --prefix="$PREFIX" \
        -Ddefault_library=static \
        -Dtests=false
    ninja -C "$BUILD_ROOT/libffi" install
else
    if [ ! -f "$LIBFFI_SRC/configure" ]; then
        (cd "$LIBFFI_SRC" && sed -i 's/\r$//' autogen.sh configure.ac Makefile.am && sh ./autogen.sh)
    fi
    sed -i 's/\r$//' "$LIBFFI_SRC/config.sub" "$LIBFFI_SRC/config.guess" "$LIBFFI_SRC/configure.host" "$LIBFFI_SRC/libtool-ldflags" "$LIBFFI_SRC/libtool-version" 2>/dev/null || true
    rm -rf "$BUILD_ROOT/libffi"
    mkdir -p "$BUILD_ROOT/libffi"
    pushd "$BUILD_ROOT/libffi" >/dev/null
    CC="$TOOLCHAIN/aarch64-linux-android${API_LEVEL}-clang" \
    CXX="$TOOLCHAIN/aarch64-linux-android${API_LEVEL}-clang++" \
    AR="$TOOLCHAIN/llvm-ar" \
    RANLIB="$TOOLCHAIN/llvm-ranlib" \
    STRIP="$TOOLCHAIN/llvm-strip" \
    CFLAGS="-fPIC -O2" \
    "$LIBFFI_SRC/configure" \
        --host=aarch64-linux-android \
        --prefix="$PREFIX" \
        --enable-static \
        --disable-shared \
        --disable-docs
    make -j"$(nproc)"
    make install
    popd >/dev/null
fi

echo "==> Preparing host wayland-scanner pkg-config shim (1.24.0)..."
mkdir -p "$BUILD_ROOT/host-prefix/lib/pkgconfig"
cat > "$BUILD_ROOT/host-prefix/lib/pkgconfig/wayland-scanner.pc" <<EOF
prefix=/usr
exec_prefix=\${prefix}
datarootdir=\${prefix}/share
pkgdatadir=\${datarootdir}/wayland
wayland_scanner=/usr/bin/wayland-scanner

Name: Wayland Scanner
Description: Wayland scanner
Version: 1.24.0
EOF

echo "==> Building wayland (libwayland-server) for android-arm64..."
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig:$PREFIX/lib64/pkgconfig:$PREFIX/lib/aarch64-linux-gnu/pkgconfig"
rm -rf "$BUILD_ROOT/wayland"
meson setup "$BUILD_ROOT/wayland" "$ROOT_DIR/third_party/wayland" \
    --cross-file "$CROSS_FILE" \
    --prefix="$PREFIX" \
    --build.pkg-config-path="$BUILD_ROOT/host-prefix/lib/pkgconfig" \
    -Ddefault_library=static \
    -Ddocumentation=false \
    -Dtests=false \
    -Ddtd_validation=false \
    -Dscanner=false
ninja -C "$BUILD_ROOT/wayland" install

echo "==> Done! Prebuilt dependencies installed to: $PREFIX"
