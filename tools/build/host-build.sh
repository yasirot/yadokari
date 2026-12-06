#!/bin/bash
# LKLのホスト側 (nt-host.c など) を mingw gcc (LLP64) でビルドし、LP64 でビルドした lkl.o と合わせて
# lkl.dll にする。boot テスト (boot.exe) は lkl.dll を使う。
#   出力: $OUT/lkl.dll、$OUT/lkl.dll.debug (デバッグ情報。gdb は lkl.dll の debuglink でたどる)、
#         $OUT/boot.exe、$W/liblkl.dll.a (インポートライブラリ。tools/build/build-progs.sh が使う)
#
# ソースとヘッダは作業ディレクトリへコピーしてから tools/build/llp64.py で long を long long に直す。
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
LKL=${LKL:-$WORK/linux/tools/lkl}
# カーネル本体 (tools/build/lkl-build.sh が clang でビルドしたもの)
LKLO=${LKLO:-$LKL/lib/lkl.o}
W=${W:-$WORK/host}
OUT=${OUT:-$BUILD/host}
CC=x86_64-w64-mingw32-gcc

rm -rf "$W"
mkdir -p "$W/lib" "$W/tests" "$OUT"
cp -r "$LKL/include" "$W/include"
cp "$LKL"/lib/*.c "$LKL"/lib/*.h "$W/lib/"
cp "$LKL"/tests/*.c "$LKL"/tests/*.h "$W/tests/"

# 差し替えるホスト側ソース (理由は各ファイルの先頭)
cp "$ROOT/host/jmp_buf.c" "$W/lib/jmp_buf.c"

find "$W" -name '*.[ch]' -print0 | xargs -0 python3 "$ROOT/tools/build/llp64.py"

CFLAGS="-O2 -g -Wall -Wno-unused -Wno-pointer-sign -Wno-format
	-I$W/include -I$W/include/mingw32 -I$W/lib
	-D_WIN32_WINNT=0x0600"

LIBSRC="fs iomem jmp_buf net nt-host utils virtio virtio_blk virtio_net config"
objs=()
for s in $LIBSRC; do
	$CC $CFLAGS -c "$W/lib/$s.c" -o "$W/lib/$s.o"
	objs+=("$W/lib/$s.o")
done

for t in boot test cla; do
	$CC $CFLAGS -c "$W/tests/$t.c" -o "$W/tests/$t.o"
done

$CC -O2 -g -Wall -c "$ROOT/host/crashdump.c" -o "$W/crashdump.o"

# 弱いシンボルの修正には、objcopy を通す前の vmlinux も使う (lkl.o と同じビルドのもの)
VMLINUX=${VMLINUX:-$(dirname "$LKLO")/../../../vmlinux}
python3 "$ROOT/tools/build/pe-weak-fixup.py" "$LKLO" "$VMLINUX" "$W/lkl.o"

# lkl.dll: カーネル (lkl.o) とホスト側のライブラリ。公開するのは両方の大域のシンボル。ただし
# pe-weak-fixup.py が足した __lklweak_* (カーネルの中の弱い関数の行き先) は除く。
# 変数は DATA にする (exe 側からは mingw の auto-import で使う。lkl_host_ops など)
DEF=$W/lkl.def
{
	echo "LIBRARY lkl.dll"
	echo "EXPORTS"
	x86_64-w64-mingw32-nm -g --defined-only "$W/lkl.o" "${objs[@]}" |
		awk 'NF == 3 && $3 !~ /^(__lklweak_|\.)/ { print $3 ($2 ~ /^[DBRC]$/ ? " DATA" : "") }' | sort -u
} > "$DEF"
$CC -shared -o "$OUT/lkl.dll" "$DEF" "${objs[@]}" "$W/lkl.o" -lws2_32 -Wl,--out-implib,"$W/liblkl.dll.a"
# デバッグ情報 (大半がカーネルの DWARF) を lkl.dll.debug に分ける。debuglink はファイル名だけを持つので
# 同じディレクトリに置く (gdb と addr2line -e lkl.dll.debug で使う)
(cd "$OUT" && x86_64-w64-mingw32-objcopy --only-keep-debug lkl.dll lkl.dll.debug &&
	x86_64-w64-mingw32-objcopy --strip-debug --add-gnu-debuglink=lkl.dll.debug lkl.dll)

$CC -o "$OUT/boot.exe" "$W/tests/boot.o" "$W/tests/test.o" "$W/tests/cla.o" \
	"$W/crashdump.o" "$W/liblkl.dll.a" -lws2_32
echo "lkl.dll: 公開 $(($(wc -l < "$DEF") - 2)) 個"
ls -la "$OUT"
