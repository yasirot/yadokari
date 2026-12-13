#!/bin/sh
# i386 の試しを繰り返し回し、たまにだけ落ちるものを探す。$1: 回数
n=${1:-10}
B=/mnt/d/projects/LKL/build/ia32
fail=0
i=0
while [ $i -lt $n ]; do
	for t in hello-dyn hello-static sig robust; do
		out=$($B/$t 2>&1); rc=$?
		case $t in hello-*) want=3 ;; *) want=0 ;; esac
		if [ $rc != $want ]; then fail=$((fail+1)); echo "FAIL $t #$i rc=$rc: $(echo "$out" | tail -2 | tr '\n' ' ')"; fi
	done
	for t in sigtest thrtest; do
		$B/linux32/$t /tmp > /tmp/rep.$t.txt 2>&1; rc=$?
		ng=$(grep -c '^NG\|^FAIL' /tmp/rep.$t.txt)
		if [ $rc != 0 ] || [ $ng != 0 ]; then fail=$((fail+1)); echo "FAIL $t #$i rc=$rc: $(grep '^NG\|^FAIL' /tmp/rep.$t.txt | head -3 | tr '\n' ' ')"; fi
	done
	i=$((i+1))
done
echo "repeat done: $n 回、失敗 $fail"