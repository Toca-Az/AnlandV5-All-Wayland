#!/bin/bash
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MODULE_DIR="$SCRIPT_DIR/magisk_module"
OUTPUT="$SCRIPT_DIR/anland-daemon.zip"

bash "$SCRIPT_DIR/build_daemon_android.sh"

cp "$SCRIPT_DIR/build_daemon_android/display_daemon" "$MODULE_DIR/"
cp "$SCRIPT_DIR/build_daemon_android/wayland_core/libwayland_core.so" "$MODULE_DIR/"
chmod 755 "$MODULE_DIR/display_daemon" "$MODULE_DIR/libwayland_core.so"

rm -f "$OUTPUT"
cd "$MODULE_DIR"
zip -r "$OUTPUT" module.prop customize.sh service.sh sepolicy.rule display_daemon libwayland_core.so

echo "Magisk module: $OUTPUT"
