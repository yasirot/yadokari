#!/bin/sh
# tests/linux の試しを -m32 で build/ia32/linux32 に作る (gcc-multilib のあるディストリで)。WSL2 と出力を比べる
cd "$(dirname "$0")/../linux"
out=../../build/ia32/linux32
mkdir -p $out
for t in compattest sigtest thrtest exectest memfdtest procstattest vforktest maptest clocktest privmaptest sigregtest nettest bindertest; do
	if gcc -m32 -O2 -pthread -D_FILE_OFFSET_BITS=64 -o $out/$t $t.c -lrt 2>$out/$t.build.txt; then
		echo "built $t"
	else
		echo "FAILED $t: $(head -3 $out/$t.build.txt | tr '\n' ' ')"
	fi
done