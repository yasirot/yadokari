#!/bin/bash
# MSYS2 (MSYSTEM=MSYS) で LKL を上流 CI と同じ手順でビルドする。
# 実行: C:\msys64\usr\bin\bash.exe -lc "bash /c/path/to/yadokari/tools/build/msys2-lkl-build.sh"
set -u
WORK=${WORK:-$HOME/lkl}
OUT=$(cd "$(dirname "$0")/../.." && pwd)/build/msys2
mkdir -p "$WORK" "$OUT"
cd "$WORK"
# MSYS2 の git はファイル作成が遅い(8.7万ファイルのチェックアウトに数時間)ので、
# 通常は WSL 側の clone から `git archive` した tar を展開しておく
if [ ! -f linux/Makefile ]; then
	git clone --depth 1 https://github.com/lkl/linux.git linux || exit 1
fi
cd linux
echo "commit: $(git log -1 --format='%H %cd %s' 2>/dev/null || echo 'from archive')"
echo "start: $(date)"
make -C tools/lkl -j"$(nproc)" "$@" 2>&1
rc=$?
echo "make exit=$rc end: $(date)"
find tools/lkl -maxdepth 3 \( -name '*.exe' -o -name '*.dll' \) -exec cp {} "$OUT"/ \; 2>/dev/null
ls "$OUT"
exit $rc
