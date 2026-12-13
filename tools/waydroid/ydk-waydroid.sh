#!/bin/bash
# yadokari の Waydroid を動かすコマンド (install.sh が /usr/local/bin/ydk-waydroid に入れる。root で)。Windows から:
#   ydk -n 名前 ydk-waydroid start|show|stop|status|logcat|compile|install|setup
# 一般ユーザーの側 (セッションと画面) は /etc/ydk-waydroid.conf の YW_USER で動かす。ydk が付ける WAYLAND_DISPLAY と
# XDG_RUNTIME_DIR (/mnt/ydkg/runtime-dir)、PULSE_SERVER はそのまま渡す (runuser は環境を残す)
set -u
L=/opt/ydk-waydroid
YW_USER=
[ -f /etc/ydk-waydroid.conf ] && . /etc/ydk-waydroid.conf
[ -n "$YW_USER" ] || YW_USER=$(getent passwd 1000 | cut -d: -f1)
[ "$(id -u)" = 0 ] || { echo "ydk-waydroid: root で動かしてください" >&2; exit 1; }
as_user() { local s=$1; shift; runuser -u "$YW_USER" -- bash "$L/$s" "$@"; }

case "${1:-}" in
start)
	bash "$L/start.sh" || exit
	as_user session.sh "${2:-600}" && as_user show.sh
	;;
show) as_user show.sh ;;
stop) bash "$L/stop.sh" "$YW_USER" ;;
status) waydroid status ;;
logcat) shift; bash "$L/logcat.sh" "$@" ;;
compile)
	echo "アプリを AOT (speed) でコンパイルします (1〜2 分)"
	lxc-attach -P /var/lib/waydroid/lxc -n waydroid -- /system/bin/cmd package compile -m speed -f -a
	;;
install)
	# Android の /data/local/tmp に写して pm install する (waydroid app install はセッションのユーザーの D-Bus が要る)
	f=${2:-}
	[ -f "$f" ] || { echo "ydk-waydroid install: APK のファイルを指してください (例: /mnt/c/Users/me/Downloads/a.apk)" >&2; exit 2; }
	d=$(getent passwd "$YW_USER" | cut -d: -f6)/.local/share/waydroid/data/local/tmp
	[ -d "$d" ] || { echo "ydk-waydroid install: $d がありません (先に ydk-waydroid start)" >&2; exit 1; }
	waydroid container unfreeze >/dev/null 2>&1
	cp "$f" "$d/ydk-install.apk" && chmod 644 "$d/ydk-install.apk" || exit 1
	lxc-attach -P /var/lib/waydroid/lxc -n waydroid -- /system/bin/pm install -r /data/local/tmp/ydk-install.apk </dev/null
	r=$?
	rm -f "$d/ydk-install.apk"
	exit $r
	;;
setup) bash "$L/setup.sh" ;;
*)
	cat <<EOF
使い方: ydk-waydroid コマンド (root で。Windows からは ydk -n 名前 ydk-waydroid コマンド)
  start [秒]   起動して、終わったら Android の画面を出す (待つ秒数、既定 600)
  show         画面をもう一度出す
  stop         止める (ydk --shutdown の前に。動いたままだと ydkd が止まらない)
  status       waydroid status
  logcat [...] Android の logcat (既定 -d -b all)
  compile      アプリを AOT でコンパイルし直す (動いているときに)
  install APK  アプリを入れる (動いているときに。32 ビットのアプリも入る)
  setup        yadokari の手当てをやり直す (waydroid upgrade や init -f の後に)
セッションのユーザー: $YW_USER
EOF
	[ -n "${1:-}" ] && exit 2
	;;
esac
