#!/bin/sh
# Waydroid のイメージ (system.img / vendor.img) を chroot に組み、32 ビットの bionic のプログラムを単体で動かす (internal/ia32.md)
#   sh android-chroot.sh コマンド [引数...]
set -e
W=/var/lib/waydroid/images
R=/tmp/aroot
mkdir -p /tmp/s /tmp/v
mountpoint -q /tmp/s || mount -o ro,loop $W/system.img /tmp/s
mountpoint -q /tmp/v || mount -o ro,loop $W/vendor.img /tmp/v
if ! mountpoint -q $R/system; then
	mkdir -p $R
	mount -t tmpfs tmpfs $R
	mkdir -p $R/system $R/vendor $R/apex $R/dev $R/proc $R/data/local/tmp $R/tmp $R/linkerconfig
	mount --bind /tmp/s/system $R/system
	mount --bind /tmp/v $R/vendor
	for a in /tmp/s/system/apex/*; do
		[ -d "$a" ] || continue
		n=$(basename "$a")
		mkdir -p $R/apex/$n
		mount --bind "$a" $R/apex/$n
	done
	# linkerconfig が読む有効な APEX の一覧 (Android では apexd が作る)
	{
		echo '<?xml version="1.0" encoding="utf-8"?>'
		echo '<apex-info-list>'
		for a in /tmp/s/system/apex/*; do
			[ -d "$a" ] || continue
			n=$(basename "$a")
			echo "  <apex-info moduleName=\"$n\" modulePath=\"/system/apex/$n\" preinstalledModulePath=\"/system/apex/$n\" versionCode=\"1\" versionName=\"\" isFactory=\"true\" isActive=\"true\" lastUpdateMillis=\"0\" provideSharedApexLibs=\"false\"></apex-info>"
		done
		echo '</apex-info-list>'
	} > $R/apex/apex-info-list.xml
	mount --bind /dev $R/dev
	mount -t proc proc $R/proc
	# 試しのファイル (build/ia32) を /data/local/tmp/host に
	h=$(cd "$(dirname "$0")/../../build/ia32" 2>/dev/null && pwd)
	if [ -n "$h" ]; then mkdir -p $R/data/local/tmp/host; mount --bind "$h" $R/data/local/tmp/host; fi
	cp "$(dirname "$0")/art32.sh" "$(dirname "$0")/app32.sh" $R/data/local/tmp/ 2>/dev/null || true
fi
# Android のログを受けて標準エラーに出す (logd の代わり。LOGDW=1 のとき)
if [ "${LOGDW:-}" = 1 ] && [ ! -S $R/dev/socket/logdw ]; then
	python3 "$(dirname "$0")/logdw.py" $R/dev/socket/logdw &
	sleep 1
fi
exec chroot $R "$@"