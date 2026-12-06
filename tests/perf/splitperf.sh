#!/bin/bash
# ydkd を分ける前と後の速さ (docs/ydkd-split.md の「速さ」)。ydk.exe から常駐の ydkd で動かす
#   splitperf.sh [回数]
# share の下の find (3000 個)、fork + exec 200 回、/mnt/d への書き込みと読み込み、小さな書き込み 2000 回
# build\perfdir に 30 個のフォルダ d0〜d29 を作り、それぞれに f0.txt〜f99.txt を置いておく (splitperf2.sh、3 も同じ)
B=$(cd "$(dirname "$0")/../.." && pwd)/build
D=$B/perfdir
F=$B/perf.bin
ms() { local s=$(date +%s%N); "$@" >/dev/null 2>&1; echo $(( ($(date +%s%N) - s) / 1000000 )); }
for r in $(seq 1 ${1:-3}); do
	a=$(ms find $D)
	b=$(ms find $D -printf '%s %m\n')
	c=$(ms bash -c 'for i in $(seq 200); do /bin/true; done')
	d=$(ms dd if=/dev/zero of=$F bs=64k count=1024 conv=fsync)
	e=$(ms dd if=$F of=/dev/null bs=64k)
	f=$(ms bash -c "for i in \$(seq 2000); do echo x > $D/small.txt; done")
	g=$(ms bash -c "for i in \$(seq 2000); do [ -e $D/d0/f1.txt ]; done")
	echo "run $r: find ${a}ms  find-stat ${b}ms  fork+exec200 ${c}ms  write64M ${d}ms  read64M ${e}ms  smallwrite2000 ${f}ms  stat2000 ${g}ms"
done
rm -f $F $D/small.txt
