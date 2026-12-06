#!/bin/bash
# Waydroid の root の側: システムの D-Bus と container manager を起動する (root で。systemd を PID 1 にしていないとき)
set -u
[ "$(id -u)" = 0 ] || { echo "root で動かしてください"; exit 1; }
mkdir -p /run/dbus
[ -S /run/dbus/system_bus_socket ] || dbus-daemon --system --fork
if ! pgrep -f 'waydroid container start' >/dev/null; then
	setsid -f nohup waydroid container start > /var/log/waydroid-container.log 2>&1
	sleep 3
fi
waydroid status
