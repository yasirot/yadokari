#!/bin/bash
# build/android-mesa (tools/build/mesa-android.sh) を Waydroid の /data/local/tmp/ydk に入れ、Android の中で試験を動かす。
# waydroid のディストリの root で (ydk.conf の [waydroid] に native_gpu = true、Waydroid は起動しておく):
#   ydk -n waydroid -- bash /mnt/c/path/to/yadokari/tests/gpu/android-run.sh [vgbench|d3d12native] [引数...]
# vgbench は GALLIUM_DRIVER=d3d12 で、この Mesa を直接リンクして窓なしで描く。Mesa のログは logcat (LOGCAT=1 で出す)
set -u
D=$(cd "$(dirname "$0")/../.." && pwd)/build/android-mesa
C=/home/ubuntu/.local/share/waydroid/data/local/tmp/ydk
A="lxc-attach -P /var/lib/waydroid/lxc -n waydroid --"
mkdir -p $C
cp -f $D/lib64/*.so $D/lib64/egl/*.so $D/test/* $C/
chmod 755 $C/*
T=${1:-vgbench}
shift || true
[ -n "${LOGCAT:-}" ] && $A /system/bin/logcat -c
$A /system/bin/sh -c "cd /data/local/tmp/ydk && LD_LIBRARY_PATH=/data/local/tmp/ydk GALLIUM_DRIVER=d3d12 ./$T $*"
r=$?
if [ -n "${LOGCAT:-}" ]; then
	echo "== logcat"
	$A /system/bin/logcat -d -v brief | grep -E "EGL|MESA|d3d12|DEBUG" | tail -40
fi
exit $r
