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

# 32 ビットの Vulkan のブリッジの表 (src/runtime/vk32.c が読む vk32_gen.h)。vk.xml は MSYS2 の vulkan-headers
VKXML=${VKXML:-/mingw64/share/vulkan/registry/vk.xml}
VK32=-I$W/vk32
if [ -f "$VKXML" ]; then
	python3 "$ROOT/tools/vk32/gen.py" "$VKXML" "$W/vk32" >/dev/null
else
	echo "$VKXML がないので、32 ビットの Vulkan のブリッジは入れません (mingw-w64-x86_64-vulkan-headers。tools/build/msys2-setup.sh)" >&2
	VK32=-DYDK_NO_VK32
fi

# YDK_CFLAGS: 足すフラグ (性能の内訳を取る -DYDK_TT など。src/tt.h)
CFLAGS="-O2 -g -Wall -Wno-unused -Wno-pointer-sign -mfsgsbase
	-I$W/include -I$W/include/mingw32 $VK32 -D_WIN32_WINNT=0x0A00 ${YDK_CFLAGS:-}"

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

# Linux 側の道具 (src/lx。ydkpath と interop の中継)。libc を使わない静的な ELF を MSYS2 の clang と ld.lld で作り、ydkd に埋め込む
# (src/boot/boot.c の boot_lxtools が起動のたびに /usr/lib/ydk に書き出す)。clang と lld は msys2-setup.sh が入れる
LX="$W/lx"
mkdir -p "$LX"
LXCC="clang --target=x86_64-linux-gnu -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -nostdlib -static
	-ffreestanding -fno-stack-protector -fno-asynchronous-unwind-tables -fuse-ld=lld -Wl,--build-id=none"
LXTOOLS="ydkpath interop ydkopen"
LXASM="$W/lxbin.S"
: > "$LXASM"
for t in $LXTOOLS; do
	$LXCC -o "$LX/$t" "$ROOT/src/lx/lx.c" "$ROOT/src/lx/lxpath.c" "$ROOT/src/lx/$t.c" || exit 1
	# mingw の as は Windows のプログラムなので、.incbin には Windows の形のパスを渡す
	printf '\t.section .rdata,"dr"\n\t.p2align 4\n\t.globl lxbin_%s\nlxbin_%s:\n\t.incbin "%s"\n\t.globl lxbin_%s_end\nlxbin_%s_end:\n' \
		"$t" "$t" "$(cygpath -m "$LX/$t")" "$t" "$t" >> "$LXASM"
done
# libdxcore.so の代わり (src/lx/dxcore.c。libc を使わない共有ライブラリ。boot_gpu が /usr/lib/wsl/lib の上の層に置く。
# internal/ideas/dxcore.md)
clang --target=x86_64-linux-gnu -O2 -Wall -Wextra -shared -fPIC -nostdlib -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -fvisibility=hidden -fuse-ld=lld -Wl,--build-id=none -Wl,-soname,libdxcore.so \
	-o "$LX/libdxcore.so" "$ROOT/src/lx/dxcore.c" || exit 1
printf '\t.section .rdata,"dr"\n\t.p2align 4\n\t.globl lxbin_libdxcore\nlxbin_libdxcore:\n\t.incbin "%s"\n\t.globl lxbin_libdxcore_end\nlxbin_libdxcore_end:\n' \
	"$(cygpath -m "$LX/libdxcore.so")" >> "$LXASM"
$CC -c "$LXASM" -o "$W/obj/lxbin.o" || exit 1

RUNTIME=$(objs runtime)
BOOT="$(objs boot) $W/obj/lxbin.o"
SRV=$(objs ydkd)
PROC=$(objs ydkproc)
RUN=$(objs ydkrun)
CONF=$(objs conf) # ydk.conf (ydkd serve と ydk.exe)
# LKL (カーネルとホスト側のライブラリ) は lkl.dll (tools/build/host-build.sh が $OUT に置く) を使う
LKLDLL="$W/liblkl.dll.a"

# crashdump.o (host-build.sh が作る): ydkd が落ちたときに例外とレジスタ、呼び出し元を表示する
# ole32: 音を鳴らす WASAPI (src/ydkd/audio.c)。synchronization: WaitOnAddress (src/boot/hostsync.c)
$CC -o "$OUT/ydkd.exe" $SRV $BOOT $CONF "$W/obj/runtime-util.o" "$W/crashdump.o" "$LKLDLL" -lws2_32 -liphlpapi -lbcrypt -lole32 -lshell32 -lsynchronization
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
# i386 の ELF を動かす ydkproc (internal/ia32.md)。中身は同じで、HIGH_ENTROPY_VA を外して TEB を 4GB より下に置く
# (互換モードのコードが %gs:N で TEB を読む)
$CC -o "$OUT/ydkproc32.exe" $PROC $RUNTIME "$W/crashdump.o" "$W/libkernelbase-proc.a" $WINVER_LD -Wl,--disable-high-entropy-va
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
# Waydroid の GPU の道の部品 (ydkd が Waydroid の overlay に置く。src/ydkd/waydroid.c): Android の Mesa (tools/build/mesa-android.sh)
# と 32 ビットの Vulkan のブリッジの HAL (tools/vk32/build-android.sh)。どちらも WSL2 でビルドしたものがあるときだけ
AM=$BUILD/android-mesa/lib64
VKH=$BUILD/vk32/android/vulkan.default.so
if [ -f "$AM/libgallium_dri.so" ] && [ -f "$VKH" ]; then
	A=$OUT/waydroid/vendor
	mkdir -p "$A/lib64/egl" "$A/lib/hw"
	for f in libgallium_dri.so libgbm_mesa.so dri_gbm.so libd3d12.so libdxcore.so; do cp -u "$AM/$f" "$A/lib64/"; done
	for f in libEGL_mesa.so libGLESv1_CM_mesa.so libGLESv2_mesa.so; do cp -u "$AM/egl/$f" "$A/lib64/egl/"; done
	cp -u "$VKH" "$A/lib/hw/vulkan.waydroid.so"
else
	echo "注意: $AM か $VKH が無いので、Waydroid の GPU の部品は置きません" >&2
fi
ls -la "$OUT"/ydkd.exe "$OUT"/ydkproc.exe "$OUT"/ydkrun.exe

# LKL を使う実験プログラム (exp/lkl-*.c)
for s in "$ROOT"/exp/lkl-*.c; do
	[ -f "$s" ] || continue
	n=$(basename "$s" .c)
	$CC $CFLAGS -c "$s" -o "$W/$n.o"
	$CC -o "$OUT/$n.exe" "$W/$n.o" "$LKLDLL" -lws2_32
done
