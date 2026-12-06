#!/bin/bash
# 全部ビルドする: LKL カーネル (clang) → ホスト側と boot テスト → ydkd/ydkproc/ydkrun
# MSYS2 (MSYSTEM=MSYS) で動かす。PowerShell からは tools/build.ps1 (既定でこれを実行する)。
# ログは $WORK/lkl-build.log、$WORK/host-build.log (tools/build/env.sh)
set -euo pipefail
T=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$T/env.sh"
mkdir -p "$WORK"
echo "== LKL"
# カーネル (lib/lkl.o) だけを作る。上流のホスト側ライブラリは clang ではビルドできないし使わない
bash "$T/lkl-build.sh" "$WORK/linux/tools/lkl/lib/lkl.o" > "$WORK/lkl-build.log" 2>&1 ||
	{ tail -20 "$WORK/lkl-build.log"; exit 1; }
grep -E 'make exit' "$WORK/lkl-build.log"
echo "== host"
bash "$T/host-build.sh" > "$WORK/host-build.log" 2>&1 || { tail -20 "$WORK/host-build.log"; exit 1; }
grep -E '弱い関数' "$WORK/host-build.log"
echo "== ydkd / ydkproc / ydkrun"
bash "$T/build-progs.sh" 2>&1 | tail -3
