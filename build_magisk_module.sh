#!/bin/bash
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MODULE_DIR="$SCRIPT_DIR/magisk_module"
OUTPUT="$SCRIPT_DIR/anland-wayland-sepolicy.zip"

rm -f "$OUTPUT"
cd "$MODULE_DIR"
zip -r "$OUTPUT" module.prop customize.sh service.sh sepolicy.rule

echo "Magisk module: $OUTPUT"
