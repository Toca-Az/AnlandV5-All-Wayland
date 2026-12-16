#!/bin/bash
set -u

exec 9>/tmp/anland-niri-supervisor.lock
if ! flock -n 9; then
    exit 0
fi

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TMPDIR=/tmp
export SHELL=/bin/bash
export XDG_RUNTIME_DIR=/run/user/1000
export PIPEWIRE_RUNTIME_DIR=/tmp/pw-runtime
export PULSE_SERVER=unix:/run/user/1000/pulse/native
export WAYLAND_DISPLAY=wayland-1
export XDG_CURRENT_DESKTOP=gtk
export MESA_LOADER_DRIVER_OVERRIDE=kgsl
export FD_KGSL_ENABLE_DMABUF=1
export WINE_NTSYNC=1
export PROTON_USE_NTSYNC=1
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-anland

NIRI_PID=""
STOP_REQUESTED=0

tune_perf_pid() {
    local pid="$1"
    [ -n "$pid" ] || return 0
    if command -v uclampset >/dev/null 2>&1; then
        uclampset -a -m 256 -p "$pid" >/dev/null 2>&1 || true
    fi
    if command -v taskset >/dev/null 2>&1; then
        taskset -apc 4-7 "$pid" >/dev/null 2>&1 || true
    fi
    if command -v renice >/dev/null 2>&1; then
        renice -n -5 -p "$pid" >/dev/null 2>&1 || true
    fi
}

cleanup() {
    STOP_REQUESTED=1
    if [ -n "$NIRI_PID" ] && kill -0 "$NIRI_PID" 2>/dev/null; then
        kill "$NIRI_PID" 2>/dev/null || true
        wait "$NIRI_PID" 2>/dev/null || true
    fi
    exit 0
}
trap cleanup TERM INT

ensure_session_services() {
    if [ ! -S /tmp/dbus-anland ]; then
        /usr/bin/dbus-daemon --session --fork --address=unix:path=/tmp/dbus-anland || true
    fi
    mkdir -p -m 0700 /tmp/pw-runtime /tmp/runtime-root
    ln -sfn /run/user/1000/wayland-1 /tmp/runtime-root/wayland-1
    ln -sfn /run/user/1000/pulse /tmp/runtime-root/pulse
    ln -sfn /tmp/pw-runtime/pipewire-0 /tmp/runtime-root/pipewire-0
    ln -sfn /tmp/pw-runtime/pipewire-0-manager /tmp/runtime-root/pipewire-0-manager
    ln -sfn /run/user/1000/anland-clipboard.sock /tmp/runtime-root/anland-clipboard.sock
    if ! pgrep -x pipewire >/dev/null 2>&1; then
        /usr/bin/pipewire </dev/null >/tmp/pipewire.log 2>&1 &
        sleep 0.2
        /usr/bin/wireplumber </dev/null >/tmp/wireplumber.log 2>&1 &
        /usr/bin/pipewire-pulse </dev/null >/tmp/pipewire-pulse.log 2>&1 &
        sleep 0.2
        /usr/bin/pw-metadata -n settings 0 clock.force-quantum 512 >/dev/null 2>&1 || true
    fi
    if ! pgrep -f "^/usr/local/bin/anland-wayland-bridge" >/dev/null 2>&1; then
        /usr/local/bin/anland-wayland-bridge --runtime-dir /run/user/1000 </dev/null >/tmp/anland-bridge.log 2>&1 &
    fi
    if [ -x /usr/local/bin/anland-input-udev-sync ] && ! pgrep -f "^/usr/local/bin/anland-input-udev-sync" >/dev/null 2>&1; then
        /usr/local/bin/anland-input-udev-sync </dev/null >/tmp/anland-udev-sync.log 2>&1 &
    fi
    if command -v wpctl >/dev/null 2>&1; then
        local spk_id mic_id
        spk_id=$(wpctl status 2>/dev/null | sed -n 's/.*[^0-9]\([0-9][0-9]*\)\.\s*Anland remote speaker.*/\1/p' | head -n 1)
        mic_id=$(wpctl status 2>/dev/null | sed -n 's/.*[^0-9]\([0-9][0-9]*\)\.\s*Anland remote microphone.*/\1/p' | head -n 1)
        [ -n "$spk_id" ] && wpctl set-mute "$spk_id" 0 >/dev/null 2>&1 || true
        [ -n "$mic_id" ] && wpctl set-default "$mic_id" >/dev/null 2>&1 || true
    fi
}

RAPID_FAILS=0

while [ "$STOP_REQUESTED" -eq 0 ]; do
    while [ ! -S /run/user/1000/wayland-0 ]; do
        [ "$STOP_REQUESTED" -eq 1 ] && exit 0
        sleep 0.2
    done

    ensure_session_services

    SOCK_INO=$(stat -c %i /run/user/1000/wayland-0 2>/dev/null || echo "")
    START_TS=$(date +%s)

    if [ -f /usr/local/lib/libanland_dmabuf_preload.so ]; then
        WAYLAND_DISPLAY=wayland-0 ANLAND_PRELOAD_ONCE=1 LD_PRELOAD=/usr/local/lib/libanland_dmabuf_preload.so /usr/local/bin/niri >/tmp/niri.log 2>&1 &
    else
        WAYLAND_DISPLAY=wayland-0 /usr/local/bin/niri >/tmp/niri.log 2>&1 &
    fi
    NIRI_PID=$!
    tune_perf_pid "$NIRI_PID"

    while kill -0 "$NIRI_PID" 2>/dev/null; do
        if [ -S /run/user/1000/wayland-1 ] && [ -x /usr/local/bin/anland-wayland-proxy ] && \
           ! pgrep -f "^/usr/local/bin/anland-wayland-proxy" >/dev/null 2>&1; then
            /usr/local/bin/anland-wayland-proxy --runtime-dir /run/user/1000 --upstream wayland-1 --listen wayland-proxy </dev/null >/tmp/anland-proxy.log 2>&1 &
            tune_perf_pid "$!"
        fi
        if [ -S /run/user/1000/wayland-1 ] && [ -S /run/user/1000/anland-clipboard.sock ] && \
           ! pgrep -f "^/usr/local/bin/anland-clipboard-bridge" >/dev/null 2>&1; then
            WAYLAND_DISPLAY=wayland-1 ANLAND_CLIPBOARD_SOCKET=/run/user/1000/anland-clipboard.sock \
                /usr/local/bin/anland-clipboard-bridge </dev/null >/tmp/anland-clip.log 2>&1 &
        fi
        if [ -S /run/user/1000/wayland-1 ] && [ -x /usr/libexec/xdg-desktop-portal ]; then
            if [ -x /usr/libexec/xdg-desktop-portal-gtk ] && \
               ! pgrep -f "^/usr/libexec/xdg-desktop-portal-gtk" >/dev/null 2>&1; then
                XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 \
                    /usr/libexec/xdg-desktop-portal-gtk </dev/null >/tmp/xdg-portal-gtk.log 2>&1 &
                sleep 0.3
            fi
            if ! pgrep -f "^/usr/libexec/xdg-desktop-portal$" >/dev/null 2>&1; then
                if command -v dbus-update-activation-environment >/dev/null 2>&1; then
                    XDG_RUNTIME_DIR=/tmp/runtime-root dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR XDG_CURRENT_DESKTOP >/dev/null 2>&1 || true
                fi
                XDG_RUNTIME_DIR=/tmp/runtime-root /usr/libexec/xdg-desktop-portal </dev/null >/tmp/xdg-portal.log 2>&1 &
            fi
        fi
        sleep 0.5
        CUR_INO=$(stat -c %i /run/user/1000/wayland-0 2>/dev/null || echo "")
        if [ -z "$CUR_INO" ] || [ "$CUR_INO" != "$SOCK_INO" ]; then
            kill "$NIRI_PID" 2>/dev/null || true
            break
        fi
    done

    wait "$NIRI_PID" 2>/dev/null || true
    NIRI_PID=""

    END_TS=$(date +%s)
    if [ $((END_TS - START_TS)) -lt 2 ]; then
        RAPID_FAILS=$((RAPID_FAILS + 1))
    else
        RAPID_FAILS=0
    fi

    if [ "$RAPID_FAILS" -ge 5 ]; then
        sleep 1
    else
        sleep 0.1
    fi
done
