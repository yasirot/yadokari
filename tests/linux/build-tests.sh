#!/bin/bash
# Phase 4 から足したテスト (tests/linux/*.c) を build/tests にビルドする (静的リンクと、名前-dyn の動的リンク)。
# rootfs を作り直さずに、LKL の中から /mnt/c/path/to/yadokari/build/tests/... (hostfs) で動かす。
# smoke テスト (tests/phase1-smoke.ps1) が使う。
# LKL の中の Ubuntu の gcc でビルドする (WSL は使わない。gcc は apt-get install gcc libc6-dev で入れる):
#   ydkd ubuntu-test.img /bin/bash /mnt/c/path/to/yadokari/tests/linux/build-tests.sh
set -eu
ROOT=${ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
OUT=$ROOT/build/tests
mkdir -p "$OUT"
# hostfs (Windows のファイル) の上で直接リンクすると遅いので /tmp で作ってコピーする
T=$(mktemp -d)
for n in clocktest ptracetest nstest maptest dxgtest compattest sigtest thrtest gstest memfdtest privmaptest vforktest keymaptest exectest phmaptest phhinttest sigregtest tunaddrtest procstattest looptest bindertest pvmtest segmaptest jittest kvmtest thrstress robusttest shmfixtest; do
	gcc -O2 -static -pthread -o "$T/$n" "$ROOT/tests/linux/$n.c"
	gcc -O2 -pthread -o "$T/$n-dyn" "$ROOT/tests/linux/$n.c"
done
# Phase 1〜3 のテスト。もとは busybox の rootfs.img (WSL で作っていた。いまは作れない) に入れていたもの
gcc -O2 -static -pthread -o "$T/nettest" "$ROOT/tests/linux/nettest.c"
gcc -O2 -static -o "$T/sysbench" "$ROOT/tests/linux/sysbench.c"
gcc -O2 -pthread -o "$T/dyntest" "$ROOT/tests/linux/dyntest.c" -ldl
# CUDA のメモリプールを 1 段ずつ確かめる (libcuda.so.1 を dlopen する。NVIDIA の GPU がある PC で。smoke には入れない。internal/usage.md)
gcc -O2 -o "$T/cupool" "$ROOT/tests/linux/cupool.c" -ldl
# ymm がシグナルの前後で保たれるか (AVX2 の CPU だけ。smoke には入れない)
gcc -O2 -mavx2 -pthread -o "$T/avxsig" "$ROOT/tests/linux/avxsig.c"
# 静的リンクの busybox (tools/image/mkrootfs-ubuntu.sh が Docker Hub から取ったもの。MSYS2 の作業ディレクトリ。
# MSYS2 を別の名前の場所に置いたときは YDK_BUSYBOX に busybox のパスを入れる)
for bb in ${YDK_BUSYBOX:-} /mnt/?/msys64/home/*/lkl/cache/busybox/busybox /mnt/?/MSYS2/home/*/lkl/cache/busybox/busybox; do
	[ -f "$bb" ] && cp "$bb" "$T/busybox" && chmod +x "$T/busybox" && break
done
# d3d12test は C++ (g++ と directx-headers-dev、WSL の libdxcore / libd3d12)
if command -v g++ >/dev/null && [ -d /usr/include/wsl/stubs ] && [ -e /usr/lib/wsl/lib/libd3d12.so ]; then
	g++ -O2 -I/usr/include/wsl/stubs -o "$T/d3d12test" "$ROOT/tests/linux/d3d12test.cpp" -L/usr/lib/wsl/lib -ldxcore -ld3d12
	g++ -O2 -I/usr/include/wsl/stubs -o "$T/d3d12share" "$ROOT/tests/linux/d3d12share.cpp" -L/usr/lib/wsl/lib -ldxcore -ld3d12
	# win32-gpu-rail の ydk_gpu_v1 の試し (libwayland-dev と wayland-protocols も要る)
	X=/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml G=$ROOT/src/weston-win32/ydk-gpu-v1.xml
	if command -v wayland-scanner >/dev/null && [ -f "$X" ]; then
		wayland-scanner client-header "$X" "$T/xdg-shell-client-protocol.h"
		wayland-scanner private-code "$X" "$T/xdg-shell-protocol.c"
		wayland-scanner client-header "$G" "$T/ydk-gpu-v1-client-protocol.h"
		wayland-scanner private-code "$G" "$T/ydk-gpu-v1-protocol.c"
		g++ -O2 -I"$T" -I/usr/include/wsl/stubs -o "$T/wlgpubuf" "$ROOT/tests/linux/wlgpubuf.cpp" -x c "$T/xdg-shell-protocol.c" \
			"$T/ydk-gpu-v1-protocol.c" -L/usr/lib/wsl/lib -ldxcore -ld3d12 -lwayland-client
		# EGL の窓の速さ (libegl-dev と libgles-dev も要る)
		if [ -f /usr/include/EGL/egl.h ] && [ -f /usr/include/GLES2/gl2.h ]; then
			gcc -O2 -I"$T" -o "$T/eglbench" "$ROOT/tests/linux/eglbench.c" "$T/xdg-shell-protocol.c" -lwayland-client \
				-lwayland-egl -lEGL -lGLESv2
		fi
		rm -f "$T"/*-protocol.h "$T"/*-protocol.c
	fi
fi
cp "$T"/* "$OUT/"
rm -rf "$T"
ls -la "$OUT"
