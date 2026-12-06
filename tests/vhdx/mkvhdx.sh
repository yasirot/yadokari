#!/bin/bash
# VHDX の読み書き (src/boot/vhdx.c) の試験に使う ext4 の VHDX を作る (WSL2 の yadokari-build で。qemu-utils が要る)。
#   bash tests/vhdx/mkvhdx.sh 出力のフォルダ
# 中身: /hello.txt と、決まった中身の 40MB の /big.bin (ブロックをまたぐ)。ext4 の生のイメージを作って qemu-img で
# 形を変えたものを並べる:
#   dyn-1m.vhdx    可変長、ブロック 1MB (ブロックの表が大きい。空きのブロックが多い)
#   dyn-32m.vhdx   可変長、ブロック 32MB
#   fixed.vhdx     固定長 (すべてのブロックがある)
#   sparse.vhdx    可変長、ブロック 1MB、中身はほぼ空 (書き込みで新しいブロックを足す試験)
# 確かめるときは verify-vhdx.sh
set -eu
out=${1:?出力のフォルダ}
mkdir -p "$out"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
raw=$work/disk.raw
truncate -s 256M "$raw"
mkfs.ext4 -q -F -L vhdxtest "$raw"
mnt=$work/mnt
mkdir "$mnt"
# ループデバイスを使わずに中身を入れる (debugfs)
echo 'hello from vhdx' > "$work/hello.txt"
python3 -c 'import sys
b = bytes((i * 7 + 3) & 0xff for i in range(1 << 20))
with open(sys.argv[1], "wb") as f:
    for k in range(40):
        f.write(bytes([k]) + b[1:])' "$work/big.bin"
debugfs -w -R "write $work/hello.txt hello.txt" "$raw" >/dev/null
debugfs -w -R "write $work/big.bin big.bin" "$raw" >/dev/null
sha256sum "$work/big.bin" | cut -d' ' -f1 > "$out/big.sha256"
qemu-img convert -f raw -O vhdx -o subformat=dynamic,block_size=1M "$raw" "$out/dyn-1m.vhdx"
qemu-img convert -f raw -O vhdx -o subformat=dynamic,block_size=32M "$raw" "$out/dyn-32m.vhdx"
qemu-img convert -f raw -O vhdx -o subformat=fixed "$raw" "$out/fixed.vhdx"
truncate -s 256M "$work/empty.raw"
mkfs.ext4 -q -F -L vhdxsparse "$work/empty.raw"
qemu-img convert -f raw -O vhdx -o subformat=dynamic,block_size=1M "$work/empty.raw" "$out/sparse.vhdx"
for f in "$out"/*.vhdx; do
	printf '%-16s %s\n' "$(basename "$f")" "$(qemu-img check -f vhdx "$f" 2>&1 | tail -1)"
done
