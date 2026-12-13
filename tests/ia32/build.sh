#!/bin/sh
# i386 の試しを作る (gcc-multilib のあるディストリで)。出力は build/ia32
set -e
cd "$(dirname "$0")"
out=../../build/ia32
mkdir -p $out
gcc -m32 -nostdlib -static -o $out/raw raw.S
gcc -m32 -O2 -static -pthread -o $out/hello-static hello.c
gcc -m32 -O2 -pthread -o $out/hello-dyn hello.c
gcc -m32 -O2 -o $out/sig sig.c
gcc -m32 -O2 -pthread -o $out/robust robust.c
gcc -m32 -O2 -o $out/sysbench32 sysbench32.c
gcc -m32 -O2 -o $out/ifreq ifreq.c
gcc -m32 -O2 -o $out/sc32 sc32.c
file $out/raw $out/hello-static $out/hello-dyn $out/sig