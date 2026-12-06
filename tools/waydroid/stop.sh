#!/bin/bash
# Waydroid を止める (root で。引数はセッションのユーザー、既定 uid 1000 の人)。ydk --shutdown の前に呼ぶ
# (コンテナが動いたままだと ydkd が止まらない)
set -u
[ "$(id -u)" = 0 ] || { echo "root で動かしてください"; exit 1; }
u=${1:-$(getent passwd 1000 | cut -d: -f1)}
[ -n "$u" ] && su - "$u" -c 'waydroid session stop' 2>&1 | tail -1
waydroid container stop 2>&1 | tail -1
sleep 2
pkill -f 'waydroid container start' 2>/dev/null
sleep 1
pgrep -af 'waydroid (container|session)|lxc-start' || echo "止まりました"
