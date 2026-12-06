#!/bin/bash
# 分ける前と後の、hostfs の名前を引く操作の速さ (splitperf.sh の短いもの。小さな書き込みは USB の HDD で遅すぎるので 200 回)
#   splitperf2.sh [回数]
B=$(cd "$(dirname "$0")/../.." && pwd)/build
D=$B/perfdir
ms() { local s=$(date +%s%N); "$@" >/dev/null 2>&1; echo $(( ($(date +%s%N) - s) / 1000000 )); }
for r in $(seq 1 ${1:-3}); do
	a=$(ms find $D -printf '%s %m\n')
	b=$(ms bash -c "for i in \$(seq 2000); do [ -e $D/d0/f1.txt ]; done")
	c=$(ms bash -c "for i in \$(seq 2000); do read x < $D/d0/f1.txt; done")
	d=$(ms bash -c "for i in \$(seq 200); do echo x > $D/small.txt; done")
	e=$(ms bash -c 'for i in $(seq 200); do /bin/true; done')
	echo "run $r: find-stat3000 ${a}ms  stat2000 ${b}ms  open-read2000 ${c}ms  smallwrite200 ${d}ms  fork+exec200 ${e}ms"
done
rm -f $D/small.txt
