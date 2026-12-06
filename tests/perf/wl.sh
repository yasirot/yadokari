#!/bin/bash
# 実際の作業に近いもの。WSL1 / WSL2 / yadokari で同じ ff.img の中身で比べる (root で動かす。internal/perf.md)
t() {
	local label=$1
	shift
	local s e
	s=${EPOCHREALTIME/[.,]/}
	"$@" > /dev/null 2>&1
	e=${EPOCHREALTIME/[.,]/}
	printf '%-36s %9.1f ms\n' "$label" "$(( e - s ))e-3"
}
cd /tmp
cp "$(dirname "$0")/mb.c" /tmp/wl-mb.c
t "gcc -O2 mb.c (1 ファイル)" gcc -O2 -c -o /tmp/wl-mb.o /tmp/wl-mb.c
t "python3 -c pass x10" bash -c 'for i in $(seq 10); do python3 -c pass; done'
t "python3 import json,email,http" python3 -c 'import json, email, http.client, urllib.request, asyncio'
# /tmp/wl-common.txt (比べる両側にある同じファイルの一覧) があれば、それで tar、grep、stat を測る。ディレクトリの木は
# 両側で同じとは限らない (WSL1 の ubuntu-wsl1 は 11-16 の ff.img から作ったもので、/usr/include が 25MB しかない)
if [ -f /tmp/wl-common.txt ]; then
	t "tar c (同じファイル)" tar cf /dev/null -T /tmp/wl-common.txt
	t "grep PATH_MAX (同じファイル)" bash -c 'xargs -a /tmp/wl-common.txt grep -l PATH_MAX'
	t "stat (同じファイル)" bash -c 'xargs -a /tmp/wl-common.txt stat -c "%s %Y" > /dev/null'
	t "find /usr/lib/python3.12 | wc" bash -c 'find /usr/lib/python3.12 | wc -l'
fi
t "find /usr | wc" bash -c 'find /usr | wc -l'
t "tar c /usr/include > /dev/null" tar cf /dev/null /usr/include
t "grep -r PATH_MAX /usr/include" grep -r PATH_MAX /usr/include
t "dd bs=1 count=200000" dd if=/dev/zero of=/dev/null bs=1 count=200000
t "dd bs=1M 1GB (/dev/zero)" dd if=/dev/zero of=/dev/null bs=1M count=1024
t "cp 200MB + rm (/tmp)" bash -c 'dd if=/dev/zero of=/tmp/wl-big bs=1M count=200 && cp /tmp/wl-big /tmp/wl-big2 && rm -f /tmp/wl-big /tmp/wl-big2'
t "sort 50 万行" bash -c 'seq 500000 | sort -R | sort -n | tail -1'
t "sh の for 1 万回 (fork なし)" bash -c 'i=0; while [ $i -lt 10000 ]; do i=$((i+1)); done'
t "make 風: sh -c x 100" bash -c 'for i in $(seq 100); do sh -c "echo $i" ; done'
rm -f /tmp/wl-mb.c /tmp/wl-mb.o
