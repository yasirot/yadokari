#!/bin/bash
# yadokari が読み書きした VHDX を確かめる (WSL2 の yadokari-build で)。qemu-img check で形が壊れていないか、生の
# イメージに戻して e2fsck で ext4 が壊れていないかを見て、ファイルの中身を出す。
#   bash tests/vhdx/verify-vhdx.sh VHDX [ファイル...]
set -eu
v=${1:?VHDX}
shift
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
echo "qemu-img check: $(qemu-img check -f vhdx "$v" 2>&1 | tail -1)"
qemu-img convert -f vhdx -O raw "$v" "$work/disk.raw"
if e2fsck -fn "$work/disk.raw" >"$work/fsck.txt" 2>&1; then
	echo "e2fsck: 壊れていない"
else
	echo "e2fsck: 問題がある"
	tail -5 "$work/fsck.txt"
fi
for f in "$@"; do
	if debugfs -R "dump $f $work/out" "$work/disk.raw" >/dev/null 2>&1 && [ -f "$work/out" ]; then
		echo "$f: $(sha256sum "$work/out" | cut -d' ' -f1) $(head -c 60 "$work/out" | tr -c '[:print:]' '.')"
		rm -f "$work/out"
	else
		echo "$f: 無い"
	fi
done
