#!/bin/bash
# Python の回帰テスト (libpython3.12-testsuite) を動かす (Phase 5b)。LKL と WSL2 の chroot で同じものを。
#   python-run.sh 結果のディレクトリ [並列数] [テスト名...]
# 一般ユーザー tester で動かす (root だと権限まわりのテストが飛ばされる)。結果:
#   <out>/python.xml (junit)、<out>/python.log (途中経過も。root のシェルが書く)
OUT=${1:?結果のディレクトリ}
JOBS=${2:-4}
shift 2 2>/dev/null
mkdir -p "$OUT"
work=$(mktemp -d /tmp/pyt.XXXXXX)
chown tester: "$work"
# 資源: ネットワーク (外への接続)、GUI、音、巨大ファイル、時間のかかる CPU の試験は使わない
RES=all,-gui,-audio,-largefile,-network,-urlfetch,-cpu,-extralargefile
cd "$work"
su tester -s /bin/bash -c "cd '$work' && HOME='$work' LANG=C.UTF-8 timeout -k 30 ${ALL_LIMIT:-14400} \
	python3 -m test -j $JOBS --timeout ${TEST_LIMIT:-900} -u $RES --junit-xml '$work/python.xml' $*" \
	> "$OUT/python.log" 2>&1
echo "終了コード $?" >> "$OUT/python.log"
cp "$work/python.xml" "$OUT/"
tail -40 "$OUT/python.log"
rm -rf "$work"
