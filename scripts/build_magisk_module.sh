#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
MODULE_DIR="$ROOT_DIR/magisk_module"
OUT_DIR="$ROOT_DIR/build_wayland_android"
OUTPUT="$OUT_DIR/wayshim-sepolicy.zip"

mkdir -p "$OUT_DIR"
rm -f "$OUTPUT"
(cd "$MODULE_DIR" && zip -r "$OUTPUT" module.prop sepolicy.rule)

echo "Magisk/KernelSU module: $OUTPUT"
