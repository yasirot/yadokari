#!/bin/sh
# 32 ビットの Vulkan のブリッジの i386 の側 (libvulkan_ydk32.so) と、試しの tri32 (exp/vk32/tri.c) を作る。
# gcc-multilib のある Linux で (yadokari のディストリでも WSL2 でも)。先に gen.py の出力と Vulkan のヘッダが要る:
#   python3 tools/vk32/gen.py <vk.xml> build/vk32gen
#   (ヘッダは build/vk32inc/vulkan と vk_video。MSYS2 の mingw64/include からコピーしたもの)
set -eu
R=$(cd "$(dirname "$0")/../.." && pwd)
INC=${VKINC:-$R/build/vk32inc}
GEN=${GEN:-$R/build/vk32gen}
OUT=${OUT:-$R/build/vk32}
mkdir -p "$OUT"
# libc に頼らない (glibc でも bionic でも読めるように、getauxval / mmap / strcmp は読み込んだプロセスの libc から引く)
gcc -m32 -O2 -fPIC -shared -nostdlib -ffreestanding -fvisibility=hidden -Wall -I"$INC" -I"$GEN" \
	-Wl,-soname,libvulkan_ydk32.so -o "$OUT/libvulkan_ydk32.so" "$R/tools/vk32/icd.c"
gcc -m32 -O2 -Wall -I"$INC" -I"$R/exp/vk32" -o "$OUT/tri32" "$R/exp/vk32/tri.c" \
	-L"$OUT" -lvulkan_ydk32 -Wl,-rpath,'$ORIGIN'
ls -la "$OUT"
