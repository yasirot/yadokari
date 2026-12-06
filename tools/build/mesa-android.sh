#!/bin/bash
# Android (Waydroid、x86_64) の Mesa を、Windows の d3d12.dll を直接呼ぶ d3d12 のドライバ付きでビルドする (yadokari の
# native_gpu。internal/android.md)。
# WSL2 のビルド用インスタンス (yadokari-build) で root として、mesa-ydk.sh が作った Ubuntu 24.04 の chroot (/root/noble) で
# 動かす (先に mesa-ydk.sh を 1 度動かしておく):
#   wsl -d yadokari-build -u root -e bash tools/build/mesa-android.sh   (リポジトリのフォルダで)
# NDK は NDK_ZIP (android-ndk-r30-linux.zip の WSL から見たパス。chroot に展開済みなら要らない) を chroot の /opt に展開して
# 使う (Windows のドライブの上の NDK で動かすと遅い)。API で Android の API レベル (既定 33。Waydroid は Android 13)。JOBS で
# 並列の数 (既定 8)。
# 当てるのは patches/mesa-ydk (yadokari の d3d12。dmabuf など) と patches/mesa-android (ms_abi で Windows の D3D12 を呼ぶ)。
# DirectX-Headers (Mesa のサブプロジェクト) は、YDK_MSABI のとき呼び出し規約のマクロを ms_abi にし、構造体を返す
# メソッドを MinGW と同じ形にする (下の python)。
# 出力は build/android-mesa (Waydroid の vendor と同じ並び。tools/waydroid/gpu.sh が overlay に入れる):
#   lib64/egl/libEGL_mesa.so、libGLESv1_CM_mesa.so、libGLESv2_mesa.so、lib64/libgallium_dri.so、lib64/libgbm_mesa.so、
#   lib64/dri_gbm.so、lib64/libd3d12.so、lib64/libdxcore.so (src/android/d3d12shim.c)。lib64/libdrm*.so と libz.so は
#   試験 (test/) のためだけ (Android の中では vendor とシステムのものを使う)。C++ の実行時ライブラリは静的にリンクする
#   (Android のシステムの libc++ と同じプロセスに 2 つ入らないように)
set -eu
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
MESA_TAG=${MESA_TAG:-mesa-25.2.8}
NDK_ZIP=${NDK_ZIP:-}
NDK_VER=${NDK_VER:-r30}
API=${API:-33}
JOBS=${JOBS:-8}
R=/root/noble
OUT=$ROOT/build/android-mesa
[ -x $R/usr/bin/apt-get ] || { echo "先に tools/build/mesa-ydk.sh で chroot ($R) を作ってください" >&2; exit 1; }
mountpoint -q $R/proc || mount -t proc proc $R/proc
mountpoint -q $R/dev || mount --bind /dev $R/dev
cp /etc/resolv.conf $R/etc/resolv.conf
NDK=/opt/android-ndk-$NDK_VER
if [ ! -d $R$NDK ]; then
	[ -f "$NDK_ZIP" ] || { echo "NDK_ZIP に android-ndk-$NDK_VER-linux.zip のパスを渡してください (例: NDK_ZIP=/mnt/c/path/to/android-ndk-$NDK_VER-linux.zip): '$NDK_ZIP'" >&2; exit 1; }
	command -v unzip >/dev/null || { apt-get update -qq; apt-get install -y -qq unzip; }
	mkdir -p $R/opt
	(cd $R/opt && unzip -q "$NDK_ZIP")
fi
W=$R/root/mesa-android-in
rm -rf $W && mkdir -p $W/ydk $W/android
cp "$ROOT"/patches/mesa-ydk/*.patch $W/ydk/
cp "$ROOT"/patches/mesa-android/*.patch $W/android/
cp "$ROOT/src/weston-win32/ydk-gpu-v1.xml" "$ROOT/src/android/d3d12shim.c" "$ROOT/tests/perf/vgbench.c" \
	"$ROOT/tests/gpu/d3d12native.c" $W/
T=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
cat > $W/cross.txt <<EOF
[binaries]
c = '$T/x86_64-linux-android$API-clang'
cpp = '$T/x86_64-linux-android$API-clang++'
ar = '$T/llvm-ar'
strip = '$T/llvm-strip'

[properties]
pkg_config_libdir = '/nonexistent'

[built-in options]
# EGL_FORCE_RENDERNODE: Android の EGL は、ソフトウェアの道 (kms_swrast) で KMS の primary node (card0) を探す。yadokari
# には render node (renderD128、vgem) しか無いので、そちらを使わせる (無いと純粋な swrast になり、gralloc のバッファを
# EGLImage にできず SurfaceFlinger が落ちた)
c_args = ['-DYDK_MSABI', '-DEGL_FORCE_RENDERNODE']
cpp_args = ['-DYDK_MSABI', '-DEGL_FORCE_RENDERNODE']
# C++ の実行時ライブラリは静的に (Android のシステムの libc++ と同じプロセスに 2 つ入らないように)
cpp_link_args = ['-static-libstdc++']

[host_machine]
system = 'android'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF
# DirectX-Headers: YDK_MSABI のとき、呼び出し規約のマクロを ms_abi にし (IUnknown から全部)、構造体を返すメソッドを
# 隠れた引数で返す形 (MinGW と同じ。MSVC の x64 のメンバー関数の規約) にする
cat > $W/dxheaders.py <<'EOF'
import glob, re, sys
d = sys.argv[1]
p = d + '/include/wsl/stubs/basetsd.h'
s = open(p).read()
n = 0
# APIENTRY は OpenGL のヘッダ (glext.h) も使う (空のまま。D3D12 の入口は WINAPI)
for m in ('__stdcall', 'STDMETHODCALLTYPE', 'STDAPICALLTYPE', 'WINAPI'):
    old = '#define %s\n' % m
    if old in s:
        s = s.replace(old, '#ifdef YDK_MSABI\n#define %s __attribute__((ms_abi))\n#else\n#define %s\n#endif\n' % (m, m), 1)
        n += 1
open(p, 'w').write(s)
k = 0
for h in glob.glob(d + '/include/directx/*.h'):
    t = open(h).read()
    u = t.replace('defined(_MSC_VER) || !defined(_WIN32)', 'defined(_MSC_VER) || (!defined(_WIN32) && !defined(YDK_MSABI))')
    if u != t:
        k += t.count('defined(_MSC_VER) || !defined(_WIN32)')
        open(h, 'w').write(u)
print('DirectX-Headers: 呼び出し規約のマクロ %d、構造体を返す形 %d' % (n, k))
if n != 4 or k == 0:
    sys.exit('DirectX-Headers を直せません')
EOF
chroot $R env -i PATH=/usr/local/bin:/usr/bin:/bin HOME=/root bash -ec "
cd /root
[ -d mesa-android ] || git clone -q --depth 1 -b $MESA_TAG https://gitlab.freedesktop.org/mesa/mesa.git mesa-android
cd mesa-android
git reset -q --hard $MESA_TAG
git clean -qfdx -e build-android -e subprojects
for p in /root/mesa-android-in/ydk/*.patch /root/mesa-android-in/android/*.patch; do patch -p1 -s < \$p; done
cp /root/mesa-android-in/ydk-gpu-v1.xml src/egl/wayland/
meson subprojects download DirectX-Headers libdrm zlib >/dev/null
git -C subprojects/DirectX-Headers-1.0 checkout -q -- .
python3 /root/mesa-android-in/dxheaders.py subprojects/DirectX-Headers-1.0
# オプションを変えたときのために、いつも設定し直す。cross file の [built-in options] は --reconfigure では読み直されない
# ので、cross file が変わったら作り直す
RC=
if [ -f build-android/build.ninja ] && cmp -s /root/mesa-android-in/cross.txt build-android/ydk-cross.txt; then
	RC=--reconfigure
else
	rm -rf build-android
fi
meson setup \$RC build-android --cross-file /root/mesa-android-in/cross.txt \
	-Dprefix=/vendor -Dlibdir=lib64 -Dbuildtype=release \
	-Dplatforms=android -Dplatform-sdk-version=$API -Dandroid-stub=true -Dandroid-libbacktrace=disabled \
	-Dgallium-drivers=d3d12,softpipe -Dvulkan-drivers= -Dgallium-d3d12-video=disabled \
	-Degl=enabled -Dgles1=enabled -Dgles2=enabled -Dglx=disabled -Dgbm=enabled -Dgbm-backends-path=/vendor/lib64 \
	-Degl-lib-suffix=_mesa -Dgles-lib-suffix=_mesa \
	-Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dxmlconfig=disabled -Dshader-cache=disabled \
	-Dtools= -Dmicrosoft-clc=disabled -Dgallium-va=disabled -Dvideo-codecs= \
	-Dallow-fallback-for=libdrm --force-fallback-for=libdrm,zlib,DirectX-Headers >/dev/null
cp /root/mesa-android-in/cross.txt build-android/ydk-cross.txt
ninja -C build-android -j$JOBS
rm -rf /root/android-mesa-out
DESTDIR=/root/android-mesa-out meson install -C build-android --no-rebuild >/dev/null
# vendor と同じ並び: EGL と GLES は lib64/egl、GBM の backend (dri_gbm.so) は lib64 (-Dgbm-backends-path)
L=/root/android-mesa-out/vendor/lib64
mkdir -p \$L/egl
mv \$L/libEGL_mesa.so \$L/libGLESv1_CM_mesa.so \$L/libGLESv2_mesa.so \$L/egl/
[ -f \$L/gbm/dri_gbm.so ] && mv \$L/gbm/dri_gbm.so \$L/ && rmdir \$L/gbm
# libd3d12.so と libdxcore.so の代わり (同じもの)
for n in d3d12 dxcore; do
	$T/x86_64-linux-android$API-clang -O2 -shared -fPIC -fvisibility=hidden -Wl,-soname,lib\$n.so \
		-o /root/android-mesa-out/vendor/lib64/lib\$n.so /root/mesa-android-in/d3d12shim.c
done
# 試験 (Waydroid の中で動かす。tests/gpu/android-run.sh): 窓なしの GLES (この Mesa を直接リンク) と、D3D12 を直接
X=subprojects/DirectX-Headers-1.0/include
mkdir -p /root/android-mesa-out/vendor/test
$T/x86_64-linux-android$API-clang -O2 -o /root/android-mesa-out/vendor/test/vgbench /root/mesa-android-in/vgbench.c \
	-L/root/android-mesa-out/vendor/lib64/egl -lEGL_mesa -lGLESv2_mesa
$T/x86_64-linux-android$API-clang -O2 -I\$X -I\$X/wsl/stubs -I\$X/directx -o /root/android-mesa-out/vendor/test/d3d12native \
	/root/mesa-android-in/d3d12native.c
"
rm -rf "$OUT" && mkdir -p "$OUT"
cp -a $R/root/android-mesa-out/vendor/. "$OUT/"
find "$OUT" -name '*.so*' | sed "s|$OUT/||" | sort
