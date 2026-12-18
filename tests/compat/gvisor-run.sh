#!/bin/bash
# gVisor の syscall テストを動かす (Phase 5a)。LKL の中と、WSL2 の chroot の両方で同じものを動かす。
#   gvisor-run.sh 結果のディレクトリ [テスト名の正規表現] [並列数]
# テストは /opt/compat/gvisor/bin (tests/compat/compat-gvisor.sh が作る)。結果:
#   <out>/results.txt  1行に1件: "<テスト>/<Suite.Case> PASS|FAIL|SKIP|CRASH|TIMEOUT"
#   <out>/log/<テスト>.log  gtest の出力
# バイナリごとに動かし、落ちたり時間切れになったりしたら、結果の出ていないケースを1つずつ動かし直す。
# 結果のファイルにもう載っているテストは飛ばす (途中から続けられる)。
OUT=${1:?結果のディレクトリ}
# マウントの伝播を private にした別のマウント名前空間で動かす。yadokari は / を rshared にする (systemd のホストと同じ。
# Docker の rslave のため) が、gVisor の mount_test、pivot_root_test、mount_fd_test はコンテナの中の private の / を
# 前提にしていて、shared のままだと pivot_root が EINVAL、伝播の試験が時間切れになる。/ を直接変えないのは、
# WSL2 の chroot で動かしたときにホストの側まで変わるため
if [ -z "$GV_PRIVATE" ] && command -v unshare > /dev/null; then
	export GV_PRIVATE=1
	exec unshare -m --propagation private bash "$0" "$@"
fi
FILTER=${2:-.}
JOBS=${3:-4}
G=/opt/compat/gvisor
BIN_LIMIT=${BIN_LIMIT:-900}
CASE_LIMIT=${CASE_LIMIT:-120}
mkdir -p "$OUT/log" "$OUT/done" "$OUT/start"
export RUNFILES_DIR=$G/runfiles
export TEST_SRCDIR=$G/runfiles
export GVISOR_HOST_KERNEL_VERSION=$(uname -r | cut -d- -f1)

# gtest の出力から結果の行を作る ($1 テスト名、$2 ログ)。最後の RUN に結果が無ければそれを $3 (CRASH など) にする
parse() {
	awk -v t="$1" -v last="$3" '
		/^\[ RUN      \] / { cur = $4; next }
		# 結果の行は "(N ms)" で終わる (終わりのまとめの一覧には付かない)。パラメータ付きは "X/Y.Z/0,"
		/^\[       OK \] .* ms\)$/ { n = $4; sub(/,$/, "", n); print t "/" n " PASS"; if (n == cur) cur = ""; next }
		/^\[  FAILED  \] .* ms\)$/ { n = $4; sub(/,$/, "", n); print t "/" n " FAIL"; if (n == cur) cur = ""; next }
		/^\[  SKIPPED \] .* ms\)$/ { n = $4; sub(/,$/, "", n); print t "/" n " SKIP"; if (n == cur) cur = ""; next }
		END { if (cur != "" && last != "") print t "/" cur " " last }
	' "$2"
}

run_one() {
	local t=$1 bin=$G/bin/$1 log=$OUT/log/$1.log res=$OUT/done/$1
	[ -e "$res" ] && return
	# 始めたのに結果が無い = 前の回で全体 (ydkd) が止まって殺された。2回目も同じなら HANG として飛ばす
	local tries
	tries=$(cat "$OUT/start/$1" 2>/dev/null || echo 0)
	if [ "$tries" -ge 2 ]; then
		echo "$t/* HANG" > "$res"
		echo "$t HANG"
		return
	fi
	echo $((tries + 1)) > "$OUT/start/$1"
	local tmp
	tmp=$(mktemp -d /tmp/gv.XXXXXX)
	TEST_TMPDIR=$tmp timeout -k 10 $BIN_LIMIT "$bin" > "$log" 2>&1 < /dev/null
	local rc=$?
	if [ $rc -eq 0 ] || grep -q '^\[==========\] .* ran\.' "$log"; then
		parse "$t" "$log" "" > "$res.tmp"
	else
		# 落ちた・時間切れ: 結果の無いケースを1つずつ
		local why=CRASH
		[ $rc -eq 124 ] || [ $rc -eq 137 ] && why=TIMEOUT
		parse "$t" "$log" "$why" > "$res.tmp"
		"$bin" --gtest_list_tests 2>/dev/null | awk '
			/^[^ ]/ { s = $1; next }
			/^  / { print s $1 }' > "$tmp/list"
		while read -r c; do
			grep -qF "$t/$c " "$res.tmp" && continue
			rm -rf "$tmp/t"; mkdir -p "$tmp/t"
			TEST_TMPDIR=$tmp/t timeout -k 5 $CASE_LIMIT "$bin" --gtest_filter="$c" > "$tmp/one.log" 2>&1 < /dev/null
			local r=$?
			cat "$tmp/one.log" >> "$log"
			if grep -qF "[       OK ] $c (" "$tmp/one.log"; then echo "$t/$c PASS"
			elif grep -qF "[  SKIPPED ] $c (" "$tmp/one.log"; then echo "$t/$c SKIP"
			elif [ $r -eq 124 ] || [ $r -eq 137 ]; then echo "$t/$c TIMEOUT"
			elif grep -qF "[  FAILED  ] $c " "$tmp/one.log"; then echo "$t/$c FAIL"
			else echo "$t/$c CRASH"
			fi >> "$res.tmp"
		done < "$tmp/list"
	fi
	rm -rf "$tmp"
	# 結果が1件も無い: ケースの一覧や awk が動かなかった (Windows のコミットが足りないときなど)。済んだことにせず、
	# 次の回でやり直す (2026-11-12 に、全部通っていたバイナリを 0 件として記録した)
	if [ ! -s "$res.tmp" ]; then
		rm -f "$res.tmp"
		echo "$t (結果なし。次の回でやり直す)"
		return
	fi
	mv "$res.tmp" "$res"
	echo "$t $(awk '{print $2}' "$res" | sort | uniq -c | tr -s ' ' | tr '\n' ' ')"
}
export -f run_one parse
export OUT G BIN_LIMIT CASE_LIMIT

ls $G/bin | grep -E -- "$FILTER" | xargs -P "$JOBS" -I{} bash -c 'run_one {}'
cat "$OUT"/done/* > "$OUT/results.txt" 2>/dev/null
echo "完了: $(wc -l < "$OUT/results.txt") 件"
awk '{print $2}' "$OUT/results.txt" | sort | uniq -c
