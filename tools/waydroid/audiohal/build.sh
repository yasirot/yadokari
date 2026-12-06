#!/bin/bash
# 64 ビットの音声の HAL の入れ物 (audiohal.c) を、Android の bionic 向けにビルドする (gcc だけ。NDK は要らない)。
# 引数は出力のパス (既定 ./android.hardware.audio.service)
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=${1:-android.hardware.audio.service}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
gcc -shared -nostdlib -fPIC -DSTUB_LIBC -Wl,-soname,libc.so -o "$T/libc.so" "$HERE/stubs.c"
gcc -shared -nostdlib -fPIC -Wl,-soname,libdl.so -o "$T/libdl.so" "$HERE/stubs.c"
gcc -O2 -Wall -fPIE -pie -nostdlib -fno-stack-protector -ffreestanding -fno-builtin \
	-Wl,--dynamic-linker=/system/bin/linker64 -Wl,-z,noexecstack -Wl,--hash-style=gnu -Wl,--allow-shlib-undefined \
	-o "$T/out" "$HERE/start.S" "$HERE/audiohal.c" -L"$T" -l:libc.so -l:libdl.so
install -m 755 "$T/out" "$OUT"
