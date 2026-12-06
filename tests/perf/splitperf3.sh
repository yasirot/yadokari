#!/bin/bash
# hostfs の stat と、hostfs を通らない stat (/tmp) を比べる (分けたことで遅くなる所を切り分ける)
B=$(cd "$(dirname "$0")/../.." && pwd)/build
D=$B/perfdir
echo x > /tmp/f1.txt
ms() { local s=$(date +%s%N); "$@" >/dev/null 2>&1; echo $(( ($(date +%s%N) - s) / 1000000 )); }
for r in $(seq 1 ${1:-5}); do
	a=$(ms bash -c "for i in \$(seq 5000); do [ -e /tmp/f1.txt ]; done")
	b=$(ms bash -c "for i in \$(seq 5000); do [ -e $D/d0/f1.txt ]; done")
	c=$(ms bash -c "for i in \$(seq 5000); do [ -e $D/d0/nosuch ]; done")
	echo "run $r: tmp-stat5000 ${a}ms  hostfs-stat5000 ${b}ms  hostfs-noent5000 ${c}ms"
done
