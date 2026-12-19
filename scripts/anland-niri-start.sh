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
    # Keep compositor/proxy priority elevated without forcing a permanent
    # uclamp.min floor or pinning all threads onto prime cores (4-7).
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

setup_user_runtime_dir() {
    local user_name="$1"
    local uid_val="$2"
    local gid_val="$3"
    local rdir="/tmp/runtime-${user_name}"
    mkdir -p "$rdir"
    chmod 0700 "$rdir" 2>/dev/null || true
    chown "${uid_val}:${gid_val}" "$rdir" 2>/dev/null || true
    ln -sfn /run/user/1000/wayland-1 "${rdir}/wayland-1"
    ln -sfn /run/user/1000/pulse "${rdir}/pulse"
    ln -sfn /tmp/pw-runtime/pipewire-0 "${rdir}/pipewire-0"
    ln -sfn /tmp/pw-runtime/pipewire-0-manager "${rdir}/pipewire-0-manager"
    ln -sfn /run/user/1000/anland-clipboard.sock "${rdir}/anland-clipboard.sock"
}

sync_runtime_permissions() {
    chmod 0755 /tmp/pw-runtime 2>/dev/null || true
    chmod 0777 /run/user/1000/wayland-1 /tmp/.X11-unix/X0 /tmp/pw-runtime/pipewire-0* 2>/dev/null || true
    if command -v xhost >/dev/null 2>&1 && [ -S /tmp/.X11-unix/X0 ]; then
        DISPLAY=:0 xhost +local: >/dev/null 2>&1 || true
    fi
}

ensure_session_services() {
    if [ ! -S /tmp/dbus-anland ]; then
        /usr/bin/dbus-daemon --session --fork --address=unix:path=/tmp/dbus-anland || true
    fi
    mkdir -p -m 0755 /tmp/pw-runtime
    chmod 0755 /tmp/pw-runtime 2>/dev/null || true
    setup_user_runtime_dir root 0 0
    local home_dir user_name user_uid user_gid
    for home_dir in /home/*; do
        [ -d "$home_dir" ] || continue
        user_name=$(basename "$home_dir")
        if user_uid=$(id -u "$user_name" 2>/dev/null) && user_gid=$(id -g "$user_name" 2>/dev/null); then
            setup_user_runtime_dir "$user_name" "$user_uid" "$user_gid"
        fi
    done
    if ! pgrep -x pipewire >/dev/null 2>&1; then
        /usr/bin/pipewire </dev/null >/tmp/pipewire.log 2>&1 9>&- &
        sleep 0.2
        /usr/bin/wireplumber </dev/null >/tmp/wireplumber.log 2>&1 9>&- &
        /usr/bin/pipewire-pulse </dev/null >/tmp/pipewire-pulse.log 2>&1 9>&- &
        sleep 0.2
        /usr/bin/pw-metadata -n settings 0 clock.force-quantum 512 >/dev/null 2>&1 || true
    fi
    sync_runtime_permissions
    if ! pgrep -f "^/usr/local/bin/anland-wayland-bridge" >/dev/null 2>&1; then
        /usr/local/bin/anland-wayland-bridge --runtime-dir /run/user/1000 </dev/null >/tmp/anland-bridge.log 2>&1 9>&- &
    fi
    if [ -x /usr/local/bin/anland-input-udev-sync ] && ! pgrep -f "^/usr/local/bin/anland-input-udev-sync" >/dev/null 2>&1; then
        /usr/local/bin/anland-input-udev-sync </dev/null >/tmp/anland-udev-sync.log 2>&1 9>&- &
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

    NIRI_PRELOAD=""
    if [ -f /usr/local/lib/libanland_niri_env_isolate.so ]; then
        NIRI_PRELOAD="/usr/local/lib/libanland_niri_env_isolate.so"
    fi
    if [ -f /usr/local/lib/libanland_dmabuf_preload.so ]; then
        NIRI_PRELOAD="${NIRI_PRELOAD:+${NIRI_PRELOAD}:}/usr/local/lib/libanland_dmabuf_preload.so"
    fi
    if [ -n "$NIRI_PRELOAD" ]; then
        WAYLAND_DISPLAY=wayland-0 ANLAND_PRELOAD_ONCE=1 LD_PRELOAD="$NIRI_PRELOAD" FD_MESA_DEBUG=sysmem /usr/local/bin/niri >/tmp/niri.log 2>&1 9>&- &
    else
        WAYLAND_DISPLAY=wayland-0 FD_MESA_DEBUG=sysmem /usr/local/bin/niri >/tmp/niri.log 2>&1 9>&- &
    fi
    NIRI_PID=$!
    tune_perf_pid "$NIRI_PID"

    PROXY_PID=$(pgrep -f "^/usr/local/bin/anland-wayland-proxy" 2>/dev/null | head -n 1 || true)
    CLIP_PID=$(pgrep -f "^/usr/local/bin/anland-clipboard-bridge" 2>/dev/null | head -n 1 || true)
    # 每次 niri 启动/重启时重置 portal 对，避免旧 xdg-desktop-portal 残留导致 Camera 接口丢失
    pkill -f "^/usr/libexec/xdg-desktop-portal$" 2>/dev/null || true
    pkill -f "^/usr/libexec/xdg-desktop-portal-gtk" 2>/dev/null || true
    PORTAL_GTK_PID=""
    PORTAL_PID=""
    PERMS_SYNCED=0

    while kill -0 "$NIRI_PID" 2>/dev/null; do
        if [ -S /run/user/1000/wayland-1 ]; then
            if [ -x /usr/local/bin/anland-wayland-proxy ] && \
               { [ -z "$PROXY_PID" ] || ! kill -0 "$PROXY_PID" 2>/dev/null; }; then
                /usr/local/bin/anland-wayland-proxy --runtime-dir /run/user/1000 --upstream wayland-1 --listen wayland-proxy </dev/null >/tmp/anland-proxy.log 2>&1 9>&- &
                PROXY_PID=$!
                tune_perf_pid "$PROXY_PID"
                PERMS_SYNCED=0
            fi
            if [ -S /run/user/1000/anland-clipboard.sock ] && \
               { [ -z "$CLIP_PID" ] || ! kill -0 "$CLIP_PID" 2>/dev/null; }; then
                WAYLAND_DISPLAY=wayland-1 ANLAND_CLIPBOARD_SOCKET=/run/user/1000/anland-clipboard.sock \
                    /usr/local/bin/anland-clipboard-bridge </dev/null >/tmp/anland-clip.log 2>&1 9>&- &
                CLIP_PID=$!
            fi
            if [ -x /usr/libexec/xdg-desktop-portal ]; then
                if [ -x /usr/libexec/xdg-desktop-portal-gtk ] && \
                   { [ -z "$PORTAL_GTK_PID" ] || ! kill -0 "$PORTAL_GTK_PID" 2>/dev/null; }; then
                    if [ -n "$PORTAL_PID" ] && kill -0 "$PORTAL_PID" 2>/dev/null; then
                        kill "$PORTAL_PID" 2>/dev/null || true
                        wait "$PORTAL_PID" 2>/dev/null || true
                        PORTAL_PID=""
                    fi
                    if command -v dbus-update-activation-environment >/dev/null 2>&1; then
                        XDG_RUNTIME_DIR=/tmp/runtime-root dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR XDG_CURRENT_DESKTOP >/dev/null 2>&1 || true
                    fi
                    XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 \
                        /usr/libexec/xdg-desktop-portal-gtk </dev/null >/tmp/xdg-portal-gtk.log 2>&1 9>&- &
                    PORTAL_GTK_PID=$!
                    PORTAL_READY=0
                    for _i in $(seq 1 25); do
                        if dbus-send --session --print-reply --dest=org.freedesktop.DBus \
                            /org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner \
                            string:org.freedesktop.impl.portal.desktop.gtk 2>/dev/null | grep -q "boolean true"; then
                            PORTAL_READY=1
                            break
                        fi
                        sleep 0.2
                    done
                    [ "$PORTAL_READY" -eq 1 ] || sleep 0.5
                fi
                if [ -z "$PORTAL_PID" ] || ! kill -0 "$PORTAL_PID" 2>/dev/null; then
                    if command -v dbus-update-activation-environment >/dev/null 2>&1; then
                        XDG_RUNTIME_DIR=/tmp/runtime-root dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR XDG_CURRENT_DESKTOP >/dev/null 2>&1 || true
                    fi
                    XDG_RUNTIME_DIR=/tmp/runtime-root /usr/libexec/xdg-desktop-portal </dev/null >/tmp/xdg-portal.log 2>&1 9>&- &
                    PORTAL_PID=$!
                fi
            fi
            if [ "$PERMS_SYNCED" -eq 0 ]; then
                sync_runtime_permissions
                PERMS_SYNCED=1
            fi
        fi
        sleep 2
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
