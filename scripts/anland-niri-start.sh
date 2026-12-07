#!/bin/bash
set -e
while [ ! -S /run/user/1000/wayland-0 ]; do
    sleep 1
done
if [ ! -S /tmp/dbus-anland ]; then
    /usr/bin/dbus-daemon --session --fork --address=unix:path=/tmp/dbus-anland
fi
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export SHELL=/bin/bash
export XDG_RUNTIME_DIR=/run/user/1000
export PIPEWIRE_RUNTIME_DIR=/tmp/pw-runtime
export WAYLAND_DISPLAY=wayland-0
export MESA_LOADER_DRIVER_OVERRIDE=kgsl
export FD_KGSL_ENABLE_DMABUF=1
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-anland

mkdir -p -m 0700 /tmp/pw-runtime
if ! pgrep -x pipewire >/dev/null 2>&1; then
    /usr/bin/pipewire </dev/null >/tmp/pipewire.log 2>&1 &
    sleep 0.3
    /usr/bin/wireplumber </dev/null >/tmp/wireplumber.log 2>&1 &
    /usr/bin/pipewire-pulse </dev/null >/tmp/pipewire-pulse.log 2>&1 &
fi
/usr/local/bin/anland-wayland-bridge --runtime-dir /run/user/1000 </dev/null >/tmp/anland-bridge.log 2>&1 &

SOCK_INO=$(stat -c %i /run/user/1000/wayland-0 2>/dev/null || echo "")
if [ -f /usr/local/lib/libanland_dmabuf_preload.so ]; then
    ANLAND_PRELOAD_ONCE=1 LD_PRELOAD=/usr/local/lib/libanland_dmabuf_preload.so /usr/local/bin/niri >/tmp/niri.log 2>&1 &
else
    /usr/local/bin/niri >/tmp/niri.log 2>&1 &
fi
NIRI_PID=$!

while kill -0 "$NIRI_PID" 2>/dev/null; do
    sleep 1
    CUR_INO=$(stat -c %i /run/user/1000/wayland-0 2>/dev/null || echo "")
    if [ -z "$CUR_INO" ] || [ "$CUR_INO" != "$SOCK_INO" ]; then
        kill "$NIRI_PID" 2>/dev/null || true
        wait "$NIRI_PID" 2>/dev/null || true
        exit 0
    fi
done
