#!/bin/bash
# Android の logcat (全部のバッファ) を出す (root で)。引数があれば logcat にそのまま渡す (既定は -d -b all)
set -u
[ "$(id -u)" = 0 ] || { echo "root で動かしてください"; exit 1; }
if [ $# -eq 0 ]; then
	set -- -d -b all
fi
exec lxc-attach -P /var/lib/waydroid/lxc -n waydroid -- /system/bin/logcat "$@"
