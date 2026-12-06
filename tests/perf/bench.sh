#!/bin/bash
# Phase 4f の性能の目安。ydkd rootfs /usr/bin/bash /mnt/.../bench.sh で動かす
# (Linux でも同じスクリプトで比べられる)
t() {
	local label=$1
	shift
	local s e
	s=${EPOCHREALTIME/[.,]/}
	"$@" > /dev/null 2>&1
	e=${EPOCHREALTIME/[.,]/}
	printf '%-40s %8.2f ms\n' "$label" "$(( e - s ))e-3"
}
n=20
t "fork+exec+wait x$n (/bin/true, 動的)" bash -c "for i in \$(seq $n); do /bin/true; done"
if [ -x /bin/busybox ]; then
	t "fork+exec+wait x$n (busybox true, 静的)" bash -c "for i in \$(seq $n); do /bin/busybox true; done"
fi
t "fork x$n (サブシェル)" bash -c "for i in \$(seq $n); do (:); done"
t "date x$n" bash -c "for i in \$(seq $n); do date > /dev/null; done"
t "ls /usr/bin" ls -l /usr/bin
t "sh -c true" sh -c true
