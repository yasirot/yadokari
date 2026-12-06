#!/bin/bash
# Go の標準ライブラリのテスト (go test -short std) を動かす (Phase 5b)。LKL と WSL2 の chroot で同じものを。
#   go-run.sh 結果のディレクトリ [パッケージ...]   (省けば std)
# 一般ユーザー tester で動かす。結果: <out>/go.json (go test -json。途中経過も。root のシェルが書く)、<out>/go.log
OUT=${1:?結果のディレクトリ}
shift
PKGS=${*:-std}
mkdir -p "$OUT"
work=$(mktemp -d /tmp/got.XXXXXX)
chown tester: "$work"
su tester -s /bin/bash -c "cd '$work' && HOME='$work' GOCACHE='$work/cache' GOPATH='$work/gopath' GOTOOLCHAIN=local \
	GOFLAGS=-count=1 timeout -k 30 ${ALL_LIMIT:-14400} go test -short -json -timeout ${TEST_LIMIT:-20m} $PKGS" \
	> "$OUT/go.json" 2> "$OUT/go.log"
echo "終了コード $?" >> "$OUT/go.log"
go version >> "$OUT/go.log"
grep -E '"Action":"fail"' "$OUT/go.json" | grep -v '"Test"' | head -50
rm -rf "$work"
