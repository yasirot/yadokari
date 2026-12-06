#!/bin/bash
# wslcmp.sh に入っていない項目 (2026-11-21 に足した): 大きな読み書き、パイプ、exec を続けて、静的なバイナリ、go version。
# wslcmp.sh と同じく root で、yadokari と WSL1 の両方で動かす (cmp-run.ps1 -Script wslextra.sh)。出力は cmp-sum.ps1 が
# 読める「項目 値 単位」の形。gcc と go が要る
P=$(cd "$(dirname "$0")" && pwd)
cd /tmp
gcc -O2 -o /tmp/x-bigread "$P/bigread.c" 2>/dev/null &&
	gcc -O2 -o /tmp/x-bigwrite "$P/bigwrite.c" 2>/dev/null &&
	gcc -O2 -o /tmp/x-spawnmed "$P/spawnmed.c" 2>/dev/null &&
	gcc -nostdlib -static -o /tmp/x-exit0 "$P/exit0.S" &&
	gcc -O2 -static -DPADMB='S2M S2M S2M S2M S2M S2M S2M S2M S2M S2M S2M S2M S2M S2M S2M S2M' -o /tmp/x-pad32 "$P/padstatic.c" ||
	exit 1
mkdir -p /tmp/x-go && printf 'package main\n\nfunc main() {}\n' > /tmp/x-go/main.go &&
	(cd /tmp/x-go && HOME=/root GOCACHE=/tmp/x-gocache GO111MODULE=off CGO_ENABLED=0 go build -o /tmp/x-gohello main.go) || exit 1
med() { tr ' ' '\n' | grep . | sort -n | awk '{a[NR]=$1} END {print (NR % 2) ? a[(NR+1)/2] : (a[NR/2] + a[NR/2+1]) / 2}'; }

# 大きな読み書き (キャッシュにあるファイル。bigread は /root/rw32 を読む)
head -c 33554432 /dev/urandom > /root/rw32
/tmp/x-bigread /root/rw32 | awk '/^ *64KB/ {sub("us", "", $3); print "pread 64KB (キャッシュ) " $3 " µs/回"}
	/^ *1024KB/ {sub("us", "", $3); print "pread 1MB (キャッシュ) " $3 " µs/回"}'
rm -f /root/rw32
/tmp/x-bigwrite | awk '/^ *64KB/ {v=$NF; sub("us", "", v); print "pwrite 64KB (キャッシュ) " v " µs/回"}
	/^ *1024KB/ {v=$NF; sub("us", "", v); print "pwrite 1MB (キャッシュ) " v " µs/回"}'

# パイプで大きなデータ (12 回の中央値)
bash "$P/bigpipe.sh" | awk -F'ms:' '/^cat/ {print "PIPE128 " $2} /^dd64k/ {print "PIPE32 " $2}' | while read -r k rest; do
	case $k in
	PIPE128) echo "パイプで 128MB (cat | cat) $(echo "$rest" | med) ms" ;;
	PIPE32) echo "パイプで 32MB (dd bs=64k | dd) $(echo "$rest" | med) ms" ;;
	esac
done

# exec を続けて (dash は vfork で親の中から spawn する)
dash -c 'for i in $(seq 100); do /bin/true; done'
o=""
for r in 1 2 3; do
	s=${EPOCHREALTIME/[.,]/}; dash -c 'for i in $(seq 200); do /bin/true; done'; e=${EPOCHREALTIME/[.,]/}
	o="$o $(( (e - s) / 1000 ))"
done
echo "dash から /bin/true を 200 回 $(echo "$o" | med) ms"

# posix_spawn を続けて 100 回 (中央値と 10%)
sp() {
	local label=$1
	shift
	/tmp/x-spawnmed 100 "$@" | awk -v l="$label" '{for (i = 1; i <= NF; i++) {if ($i == "median") m = $(i+1); if ($i == "p10") p = $(i+1)}
		sub("us", "", m); sub("us", "", p); print "spawn " l " 中央値 " m " µs/回"; print "spawn " l " 10% " p " µs/回"}'
}
sp "exit0 (静的、5KB)" /tmp/x-exit0
sp "/bin/true (動的)" /bin/true
sp "busybox true (静的、2.1MB)" /bin/busybox true
sp "C の静的、34MB" /tmp/x-pad32
sp "Go の hello (静的)" /tmp/x-gohello

# 実際の Go のコマンド (11.7MB の静的リンク)
HOME=/root GOCACHE=/tmp/x-gocache go version > /dev/null
o=""
for i in $(seq 15); do
	s=${EPOCHREALTIME/[.,]/}; HOME=/root GOCACHE=/tmp/x-gocache go version > /dev/null; e=${EPOCHREALTIME/[.,]/}
	o="$o $(( (e - s) / 100 ))"
done
echo "go version $(echo "$o" | med | awk '{print $1 / 10}') ms"
rm -rf /tmp/x-bigread /tmp/x-bigwrite /tmp/x-spawnmed /tmp/x-exit0 /tmp/x-pad32 /tmp/x-go /tmp/x-gohello
