#!/bin/bash
# Android の画面を出す (waydroid show-full-ui。session.sh と同じユーザーで)。gui = win32-rail なら Windows の窓になる
set -u
[ -s ~/.waydroid-bus ] || { echo "セッションがありません (session.sh)"; exit 1; }
export DBUS_SESSION_BUS_ADDRESS=$(cat ~/.waydroid-bus)
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
export WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-wayland-0}
setsid -f nohup waydroid show-full-ui > ~/waydroid-show.log 2>&1
sleep 3
cat ~/waydroid-show.log
