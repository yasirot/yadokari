#!/bin/bash
# x86dec を、手元にある静的リンクのバイナリで objdump と突き合わせる (WSL2 上で実行)
set -u
T=/tmp/x86dec-test
mkdir -p "$T"
# glibc を静的リンクしたテストプログラム (AVX/AVX-512 版の文字列関数などを含む)
printf '#include <stdio.h>\n#include <string.h>\n#include <math.h>\nint main(int c,char**v){char b[64];strcpy(b,v[0]);printf("%%s %%f\\n",b,sin(c));return strlen(b);}\n' > "$T/t.c"
gcc -O2 -static -o "$T/t-static" "$T/t.c" -lm
targets=(/bin/busybox "$T/t-static")
for f in /usr/sbin/ldconfig.real /sbin/ldconfig.real; do
	[ -f "$f" ] && targets+=("$f") && break
done
# 動的リンクのものも境界の検証には使える (実行はしない)
for f in /usr/bin/python3 /usr/lib/x86_64-linux-gnu/libc.so.6 /usr/bin/clang-18 /usr/lib/llvm-18/lib/libLLVM.so.18.1; do
	[ -f "$f" ] && targets+=("$(readlink -f "$f")")
done
python3 "$(dirname "${BASH_SOURCE[0]}")/x86dec-check.py" "${targets[@]}"
