#!/bin/bash
# LTP のテストを LKL の中で順に動かす (Phase 4g)。tests/ltp/ltp.ps1 が ydkd で動かす。
#   run.sh runtest のファイル 結果のファイル [名前の正規表現] [時間切れ (秒)] [LTP_DEV にするブロックデバイス]
# 結果のファイルに「名前 結果 終了コード 秒」を1行ずつ足す (すでに載っている名前は飛ばす。ydkd が落ちて
# やり直したときに続きから)。結果: PASS (0)、CONF (32。動かせない環境)、TIMEOUT、FAIL (ほか)。
# 失敗したものの出力の末尾と、CONF の理由 (TCONF の行) は 結果のファイル.log に残す
LTPROOT=/opt/ltp
if [ ! -d $LTPROOT/testcases/bin ]; then
	echo "LTP を展開する"
	tar -xf "$(cd "$(dirname "$0")/../.." && pwd)/build/ltp.tar" -C / || exit 1
fi
export LTPROOT PATH=$LTPROOT/testcases/bin:/usr/sbin:/usr/bin:/sbin:/bin
export TMPDIR=/tmp/ltp LTP_TIMEOUT_MUL=4 LTP_COLORIZE_OUTPUT=0
mkdir -p $TMPDIR
list=$1
out=$2
filter=${3:-.}
limit=${4:-120}
# ファイルシステムを作るテストが使う空のディスク (ltp.ps1 の -Dev。ループデバイスの代わり)
[ -n "${5:-}" ] && [ -b "$5" ] && export LTP_DEV=$5
touch "$out"
# 動かしているテストの名前 (ydkd ごと落ちたら、次に動かしたときに CRASH として結果に足す)。結果のファイルは
# 足すだけにする (前は CRASH の行を先に書いて sed -i で消していたが、ltp.ps1 が読んでいる間は置き換えが失敗した)
cur="$out.cur"
if [ -s "$cur" ]; then
	echo "$(cat "$cur") CRASH - -" >> "$out"
fi
rm -f "$cur"
while read -r name cmd; do
	case $name in '' | \#*) continue ;; esac
	[[ $name =~ $filter ]] || continue
	grep -q "^$name " "$out" && continue
	echo "$name" > "$cur"
	s=${EPOCHREALTIME/[.,]/}
	(cd $TMPDIR && timeout -k 5 $limit bash -c "$cmd") > $TMPDIR/out.txt 2>&1 < /dev/null
	rc=$?
	e=${EPOCHREALTIME/[.,]/}
	case $rc in
	0) res=PASS ;;
	32) res=CONF ;;
	124 | 137) res=TIMEOUT ;;
	*) res=FAIL ;;
	esac
	printf '%s %s %s %d.%02d\n' "$name" "$res" "$rc" $(( (e - s) / 1000000 )) $(( (e - s) / 10000 % 100 )) >> "$out"
	rm -f "$cur"
	if [ $res != PASS ] && [ $res != CONF ]; then
		{ echo "==== $name ($res $rc): $cmd"; grep -v -E '^\s*$' $TMPDIR/out.txt | tail -15; } >> "$out.log"
	elif [ $res = CONF ]; then
		# 動かせない理由 (WSL2 との差を分けるのに使う)
		{ echo "==== $name ($res $rc): $cmd"; grep -m 3 TCONF $TMPDIR/out.txt; } >> "$out.log"
	fi
	rm -rf ${TMPDIR:?}/* 2> /dev/null
done < "$list"
echo "完了: $(grep -c ' PASS ' "$out") PASS、$(grep -c ' CONF ' "$out") CONF、$(grep -c -E ' (FAIL|TIMEOUT|CRASH) ' "$out") 失敗"
