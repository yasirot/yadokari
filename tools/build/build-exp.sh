#!/bin/bash
# exp/*.c を Windows 用にクロスコンパイルして build/exp/ に置く
set -e
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
mkdir -p "$ROOT/build/exp"
for src in "$ROOT"/exp/*.c; do
	# exp/lkl-*.c は LKL とリンクするので tools/build/build-progs.sh で作る
	case "$(basename "$src")" in lkl-*) continue ;; esac
	name=$(basename "$src" .c)
	x86_64-w64-mingw32-gcc -O2 -Wall -static -o "$ROOT/build/exp/$name.exe" "$src"
	echo "built $name.exe"
done
