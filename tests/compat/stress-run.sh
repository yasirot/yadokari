#!/bin/bash
# stress-ng を1つずつ動かす (Phase 5c)。LKL と WSL2 の chroot で同じものを。root で。
#   stress-run.sh 結果のディレクトリ [秒 (既定 10)] [ストレッサーの正規表現]
# まず関係の深いもの (signal、futex、mmap、fork など) を 60 秒ずつ、続けてほかの全部を 10 秒ずつ。
# 結果: <out>/results.txt  1行に1件 "<名前> PASS|FAIL|SKIP|TIMEOUT"、<out>/log/<名前>.log
# 結果のファイルに載っているものは飛ばす (途中から続けられる)。
OUT=${1:?結果のディレクトリ}
SEC=${2:-10}
FILTER=${3:-.}
mkdir -p "$OUT/log"
touch "$OUT/results.txt"
cd /tmp
FIRST="signal sigq sigsegv futex mmap mremap fork vfork clone pthread pipe sock epoll timer tee"
# WSL2 の VM 自体を変えてしまうもの (CPU のオフライン、スワップ、ウォッチドッグ、sysfs への書き込み、SMI) は動かさない
EXCL='^(cpu-online|swap|watchdog|sysfs|smi|reboot)$'
ALL=$(stress-ng --stressors 2>/dev/null | tr ' ' '\n' | grep -v '^$' | grep -vE "$EXCL")
run() {
	local s=$1 sec=$2 key=$3
	grep -q "^$key " "$OUT/results.txt" && return
	# 前の回で始めて結果が無い = 全体 (ydkd や WSL2 の VM) ごと止まった。CRASH として飛ばす
	if [ "$(cat "$OUT/current" 2>/dev/null)" = "$key" ]; then
		echo "$key CRASH" >> "$OUT/results.txt"
		echo "$key CRASH (前の回で止まった)"
		return
	fi
	echo "$key" > "$OUT/current"
	timeout -k 10 $((sec * 3 + 60)) stress-ng --$s 4 --timeout ${sec}s --verify --metrics-brief \
		--temp-path /tmp > "$OUT/log/$key.log" 2>&1 < /dev/null
	local rc=$? st
	case $rc in
	0) st=PASS ;;
	3 | 4) st=SKIP ;;
	124 | 137) st=TIMEOUT ;;
	*) st=FAIL ;;
	esac
	echo "$key $st" >> "$OUT/results.txt"
	echo "$key $st ($rc)"
}
for s in $FIRST; do
	echo "$s" | grep -qE -- "$FILTER" && run $s 60 "long-$s"
done
for s in $ALL; do
	echo "$s" | grep -qE -- "$FILTER" && run $s $SEC "$s"
done
echo "完了: $(wc -l < "$OUT/results.txt") 件"
awk '{print $2}' "$OUT/results.txt" | sort | uniq -c
