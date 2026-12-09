#!/bin/bash
set -euo pipefail

# Mask systemd-udevd inside a DroidSpace container (net_mode=host).
# Prevents container udev from interfering with Android host ueventd
# ("ueventd: Error reading from Uevent Fd: I/O error"), which otherwise
# drops OnePlus Pad (OPD2413) pogo-pin keyboard charging and contact mode.
# DroidSpace already manages /dev mirroring and mounts /sys read-only,
# and masking udevd does not affect niri / seatd / kgsl rendering.

if [ "$(id -u)" -ne 0 ]; then
    echo "Error: must be run as root inside container" >&2
    exit 1
fi

systemctl mask \
    systemd-udevd.service \
    systemd-udevd-kernel.socket \
    systemd-udevd-control.socket \
    systemd-udev-trigger.service

echo "Masked systemd-udevd units. Restart the container to apply."
