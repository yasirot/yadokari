#!/bin/sh
# build/ia32/linux32 の試しを順に動かし、出力を $1 に置く (WSL2 と yadokari で比べる)
d=$(cd "$(dirname "$0")/../../build/ia32/linux32" && pwd)
o=${1:?出力先}
mkdir -p "$o" /tmp/l32
cd /tmp/l32
for t in compattest sigtest thrtest exectest memfdtest procstattest vforktest maptest clocktest privmaptest nettest bindertest; do
	[ -x "$d/$t" ] || continue
	timeout 120 "$d/$t" /tmp/l32 > "$o/$t.txt" 2>&1
	echo "exit $?" >> "$o/$t.txt"
	echo "$t: $(tail -1 "$o/$t.txt")"
done