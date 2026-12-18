#!/bin/bash
# tests/kmod/hello を外部モジュールとしてビルドする (LKL をビルドした WSL2 の専用インスタンスの木で。MSYS2 には ELF の ld が無い)。
#   tests/kmod/build.sh [出力のディレクトリ]   # 既定は $WORK/kmod-hello。kmod_hello.ko ができる
# カーネルは tools/build/lkl-build.sh で CONFIG_MODULES=y (tools/build/lkl.config) のものを先にビルドしておく。
# モジュールは ELF で、tools/build/lkl-cc が -DMODULE を見て tools/build/lkl-mcc (gcc の -mabi=ms) に渡す。.ko のリンクは ELF の ld
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/../../tools/build/env.sh"
OUTD=${1:-$WORK/kmod-hello}
LD_ELF=${LD_ELF:-$(command -v x86_64-linux-gnu-ld || command -v ld.lld || true)}
[ -n "$LD_ELF" ] || { echo "エラー: ELF の ld (x86_64-linux-gnu-ld か ld.lld) がありません" >&2; exit 1; }
mkdir -p "$OUTD" "$WORK/bin"
for f in hello.c Makefile; do tr -d '\r' < "$ROOT/tests/kmod/hello/$f" > "$OUTD/$f"; done
tr -d '\r' < "$ROOT/tools/build/lkl-cc" > "$WORK/bin/lkl-cc"
tr -d '\r' < "$ROOT/tools/build/lkl-mcc" > "$WORK/bin/lkl-mcc"
chmod +x "$WORK/bin/lkl-cc" "$WORK/bin/lkl-mcc"
KV=(ARCH=lkl CROSS_COMPILE=x86_64-w64-mingw32- CC="$WORK/bin/lkl-cc" CLANG_TARGET_FLAGS=x86_64-pc-cygwin LLVM_IAS=0
	LOCALVERSION="$(lkl_localversion)")
cd "$WORK/linux"
make "${KV[@]}" modules_prepare
make "${KV[@]}" LD="$LD_ELF" M="$OUTD" modules
ls -la "$OUTD/kmod_hello.ko"
