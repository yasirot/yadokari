#!/bin/bash
# renderD128 を virtio-gpu (virgl) に見せる試し (src/runtime/virtgpu.c、internal/history/virgl.md) の速さを、窓なしの GLES
# (vgbench.c) で d3d12 を直接使うものと比べる。一般ユーザーで動かす (ydk -n <distro> -u <user> -- bash virgl.sh)。
# 要るもの: virgl-server (virgl_test_server)、gcc、libc6-dev、libegl-dev、libgles-dev
#   MODES="d3d12 virgl" (既定)、SECS=2.5 (場面ごとの秒)、SCENES=heavy,tex (場面を絞る)
set -u
D=$(cd "$(dirname "$0")" && pwd)
B=${TMPDIR:-/tmp}/vgbench-$(id -u)
gcc -O2 -o "$B" "$D/vgbench.c" -lEGL -lGLESv2 || exit 1
S=${TMPDIR:-/tmp}/vtest-$(id -u).sock
pkill -u "$(id -u)" -f "^virgl_test_server.*$S" 2>/dev/null
sleep 0.5
rm -f "$S"
# 受け側: Mesa の d3d12 (/dev/dxg) を surfaceless の EGL で使う。接続ごとに fork した子が受ける
GALLIUM_DRIVER=d3d12 EGL_PLATFORM=surfaceless setsid -f virgl_test_server --use-egl-surfaceless --socket-path "$S" \
	> "$S.log" 2>&1
for i in $(seq 50); do
	[ -S "$S" ] && break
	sleep 0.1
done
for m in ${MODES:-d3d12 virgl}; do
	echo "== $m"
	case $m in
	d3d12) GALLIUM_DRIVER=d3d12 timeout 120 "$B" "${SECS:-2.5}" ${SCENES:-} 2>&1 | grep -E "GL_RENDERER|FPS|平均" ;;
	virgl) YDK_VIRGL=$S timeout 120 "$B" "${SECS:-2.5}" ${SCENES:-} 2>&1 | grep -E "GL_RENDERER|FPS|平均" ;;
	esac
done
pkill -u "$(id -u)" -f "^virgl_test_server.*$S"
