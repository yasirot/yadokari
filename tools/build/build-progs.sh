#!/bin/bash
# ydkd / ydkproc / ydkrun と、LKL を使う実験プログラムを mingw でビルドする。
# ydkd と ydkrun は tools/build/host-build.sh が作った lkl.dll (カーネルとホスト側のライブラリ) を使う。
# ydkproc は LKL を含まない (LKL のヘッダだけを使う)。先に tools/build/host-build.sh を実行しておくこと。
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
W=${W:-$WORK/host}
OUT=${OUT:-$BUILD/host}
CC=x86_64-w64-mingw32-gcc
CXX=x86_64-w64-mingw32-g++
CXXFLAGS="-O2 -g -Wall -fno-exceptions -fno-rtti -fno-threadsafe-statics -D_WIN32_WINNT=0x0A00"
mkdir -p "$W/obj" "$OUT"

CFLAGS="-O2 -g -Wall -Wno-unused -Wno-pointer-sign -mfsgsbase
	-I$W/include -I$W/include/mingw32 -D_WIN32_WINNT=0x0A00"

# ディレクトリ名 → オブジェクトファイルの一覧。$(objs ...) の中では set -e が効かないので、コンパイルに失敗したら
# 自分で抜ける (前は古い .o のままリンクして、終了コード 0 で終わっていた)
objs() {
	local d=$1 list=()
	for s in "$ROOT/src/$d"/*.c; do
		local o="$W/obj/$d-$(basename "$s" .c).o"
		$CC $CFLAGS -c "$s" -o "$o" || exit 1
		list+=("$o")
	done
	# C++ (COM のヘッダが C++ でしか使えないもの。src/ydkproc/present.cpp)。例外と RTTI は使わず、libstdc++ に頼らない
	for s in "$ROOT/src/$d"/*.cpp; do
		[ -f "$s" ] || continue
		local o="$W/obj/$d-$(basename "$s" .cpp)-cpp.o"
		$CXX $CXXFLAGS -c "$s" -o "$o" || exit 1
		list+=("$o")
	done
	echo "${list[@]}"
}

RUNTIME=$(objs runtime)
BOOT=$(objs boot)
SRV=$(objs ydkd)
PROC=$(objs ydkproc)
RUN=$(objs ydkrun)
CONF=$(objs conf) # ydk.conf (ydkd serve と ydk.exe)
# LKL (カーネルとホスト側のライブラリ) は lkl.dll (tools/build/host-build.sh が $OUT に置く) を使う
LKLDLL="$W/liblkl.dll.a"

# crashdump.o (host-build.sh が作る): ydkd が落ちたときに例外とレジスタ、呼び出し元を表示する
# ole32: 音を鳴らす WASAPI (src/ydkd/audio.c)。synchronization: WaitOnAddress (src/boot/hostsync.c)
$CC -o "$OUT/ydkd.exe" $SRV $BOOT $CONF "$W/obj/runtime-util.o" "$W/crashdump.o" "$LKLDLL" -lws2_32 -liphlpapi -lbcrypt -lole32 -lsynchronization
# ydkproc は ADVAPI32.dll を取り込まない。使うのはトークンとレジストリの 8 つだけで、どれも kernelbase.dll にある (Windows 8
# 以降)。ADVAPI32 は sechost と RPCRT4 も連れてきて、ydkproc の起動と、Go のプロセスにデバッガを付ける時間 (付けるときに
# 読み込まれている DLL ごとにイベントが出る) が延びていた。mingw に kernelbase の取り込み用ライブラリは無いので作る
printf 'LIBRARY kernelbase.dll\nEXPORTS\nGetTokenInformation\nRevertToSelf\nRegCloseKey\nRegDisablePredefinedCacheEx\nRegEnumKeyExW\nRegGetValueA\nRegGetValueW\nRegOpenKeyExW\n' \
	> "$W/kernelbase-proc.def"
x86_64-w64-mingw32-dlltool -d "$W/kernelbase-proc.def" -l "$W/libkernelbase-proc.a"
# 窓を出す exe はサブシステムの版を 6.0 (Vista) 以上にする。mingw の既定の 5.2 だと、Windows は互換のために枠の余白を 0 に
# した古い寸法の枠で描く (win32-rail の入れ子のコンポジタの窓の題の帯とボタンが小さかった)
WINVER_LD="-Wl,--major-subsystem-version,6,--minor-subsystem-version,0,--major-os-version,6,--minor-os-version,0"
$CC -o "$OUT/ydkproc.exe" $PROC $RUNTIME "$W/crashdump.o" "$W/libkernelbase-proc.a" $WINVER_LD
# 調査用のデバッガ (環境変数 YDK_DBG にパスを入れると ydkproc が自分に付ける)
$CC -O2 -Wall -o "$OUT/ydkdbg.exe" "$ROOT/src/ydkdbg/main.c" -lpsapi
$CC -o "$OUT/ydkrun.exe" $RUN $RUNTIME $BOOT "$LKLDLL" -lws2_32 -liphlpapi -lbcrypt -lsynchronization
# 常駐の ydkd につなぐクライアント (wsl.exe に当たる。LKL を含まない)
YDKC=$(objs ydk)
$CC -o "$OUT/ydk.exe" $YDKC $CONF -lshell32 -liphlpapi -lbcrypt
# ydk --desktop weston の窓 (Windows の RDP の ActiveX を載せる。src/ydkrdp/main.c)
$CC -O2 -g -Wall -municode -mwindows -D_WIN32_WINNT=0x0A00 -o "$OUT/ydkrdp.exe" "$ROOT/src/ydkrdp/main.c" -lole32 -loleaut32 -luuid $WINVER_LD
# 端末の試験用 (疑似コンソールの中で ydkd を動かす。tests/tty/ptytest.c)
$CC -O2 -Wall -D_WIN32_WINNT=0x0A00 -o "$OUT/ptytest.exe" "$ROOT/tests/tty/ptytest.c"
# ydkd を分ける設計の確かめ (tests/split/splitprobe.c)
$CC -O2 -Wall -D_WIN32_WINNT=0x0A00 -o "$OUT/splitprobe.exe" "$ROOT/tests/split/splitprobe.c" -lws2_32 -lntdll
# ydkd --net (src/boot/netslirp.c) が LoadLibrary で読む libslirp と、それが使う DLL。MSYS2 の ucrt64 のもの
# (tools/build/msys2-setup.sh)。ydkd は msvcrt だが、DLL の間でメモリや FILE を渡さないので CRT が違ってよい
UCRT=${UCRT:-/ucrt64/bin}
for d in libslirp-0 libglib-2.0-0 libintl-8 libiconv-2 libpcre2-8-0; do
	if [ -f "$UCRT/$d.dll" ]; then
		cp -u "$UCRT/$d.dll" "$OUT/"
	else
		echo "注意: $UCRT/$d.dll がありません (ydkd --net が使えません。tools/build/msys2-setup.sh)" >&2
	fi
done
ls -la "$OUT"/ydkd.exe "$OUT"/ydkproc.exe "$OUT"/ydkrun.exe

# LKL を使う実験プログラム (exp/lkl-*.c)
for s in "$ROOT"/exp/lkl-*.c; do
	[ -f "$s" ] || continue
	n=$(basename "$s" .c)
	$CC $CFLAGS -c "$s" -o "$W/$n.o"
	$CC -o "$OUT/$n.exe" "$W/$n.o" "$LKLDLL" -lws2_32
done
