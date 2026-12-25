#!/bin/sh
set -eu
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(CDPATH= cd -- "$script_dir/../../../../../../.." && pwd)
: "${CC:=gcc}"
: "${SANITIZE_FLAGS:=-fsanitize=address,undefined -fno-omit-frame-pointer}"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT INT TERM
mkdir -p "$work/android"
cat > "$work/android/log.h" <<'HEADER'
#define ANDROID_LOG_ERROR 6
#define ANDROID_LOG_INFO 4
static inline int __android_log_print(int priority, const char *tag, const char *format, ...) {
    (void)priority; (void)tag; (void)format;
    return 0;
}
HEADER

jni_dir="$repo_dir/consumers/wayshim_v5/android_consumer/app/src/main/jni"
wc_inc="$repo_dir/wayland_core/include"
cflags="-std=c11 -O1 -g -Wall -Wextra -Werror $SANITIZE_FLAGS"

echo "=== [1/4] input_grab_ready_test ==="
$CC $cflags -I "$work" -I "$jni_dir" \
    "$script_dir/input_grab_ready_test.c" \
    "$jni_dir/input_grab_wire.c" \
    "$jni_dir/input_grab_devices.c" \
    "$jni_dir/input_grab_lease.c" \
    "$jni_dir/socket_utils.c" \
    -o "$work/input_grab_ready_test"
"$work/input_grab_ready_test"

echo "=== [2/4] input_grab_unit_test ==="
$CC $cflags -I "$work" -I "$jni_dir" \
    "$script_dir/input_grab_unit_test.c" \
    "$jni_dir/input_grab_wire.c" \
    "$jni_dir/input_grab_devices.c" \
    "$jni_dir/input_grab_lease.c" \
    "$jni_dir/socket_utils.c" \
    -o "$work/input_grab_unit_test"
"$work/input_grab_unit_test"

echo "=== [3/4] socket_utils_test ==="
$CC $cflags -I "$work" -I "$jni_dir" \
    "$script_dir/socket_utils_test.c" \
    "$jni_dir/socket_utils.c" \
    -o "$work/socket_utils_test"
"$work/socket_utils_test"

echo "=== [4/4] clipboard_bridge_test ==="
$CC $cflags -I "$work" -I "$jni_dir" -I "$wc_inc" \
    "$script_dir/clipboard_bridge_test.c" \
    "$jni_dir/clipboard_bridge.c" \
    "$jni_dir/socket_utils.c" \
    -lpthread -o "$work/clipboard_bridge_test"
"$work/clipboard_bridge_test"

echo "=== ALL NATIVE JNI HOST TESTS PASSED ==="
