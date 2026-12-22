#!/bin/bash
# yadokari の Mesa (native_gpu のディストリに差し込むもの。internal/ideas/mesa-native.md) をビルドする。Mesa の d3d12 を
# WSL の libd3d12.so でなく Windows の d3d12.dll を直接呼ぶ形 (YDK_MSABI) にし、Waydroid 向けの mesa-android.sh と同じ
# パッチ (patches/mesa-ydk と patches/mesa-android) と DirectX-Headers の直しを当てる。
#
# - Ubuntu 22.04 (jammy) の chroot (/root/jammy) で作る。glibc と libstdc++ はそれより新しいディストリで読める
# - ディストリの Mesa とぶつからない名前にする: libEGL_ydk.so.0 (glvnd の vendor の名前)、libgallium-ydk-版.so、
#   取り次ぎの libydk_d3d12.so (src/android/d3d12shim.c。/dev/dxg から Windows の関数の番地を受け取る)。libgbm は
#   持ち込まない (アプリと同じディストリのものを使う。バックエンドの gbm/dri_gbm.so だけを ydkd が vgem_gbm.so として見せる)
# - 置き場は system.img の /opt/ydk-mesa-native。ユーザーのディストリからは /mnt/ydkg/distro/opt/ydk-mesa-native に見えるので、
#   prefix と RUNPATH (絶対パス。ケーパビリティ付きのプログラムの AT_SECURE でも効く) はそちらにする
# - vgem (yadokari の render node。src/runtime/drm.c) で kms_swrast を選ぶのは、環境変数でなく driconf (share/drirc.d)
# 出力は build/ydk-mesa-native.tar (opt/ydk-mesa-native)。tools/image/system-setup.sh が system.img に入れる
#   wsl -d yadokari-build -u root -e bash tools/build/mesa-ydk-native.sh   (リポジトリのフォルダで)
set -eu
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
MESA_TAG=${MESA_TAG:-mesa-25.2.8}
JOBS=${JOBS:-8}
R=/root/jammy
P=/opt/ydk-mesa-native
V=/mnt/ydkg/distro$P
if [ ! -x $R/usr/bin/apt-get ]; then
	command -v debootstrap >/dev/null || { apt-get update -qq; apt-get install -y -qq debootstrap; }
	debootstrap jammy $R http://archive.ubuntu.com/ubuntu
fi
mountpoint -q $R/proc || mount -t proc proc $R/proc
mountpoint -q $R/dev || mount --bind /dev $R/dev
cp /etc/resolv.conf $R/etc/resolv.conf
cat > $R/etc/apt/sources.list <<EOF
deb http://archive.ubuntu.com/ubuntu jammy main universe
deb http://archive.ubuntu.com/ubuntu jammy-updates main universe
EOF
C="chroot $R env DEBIAN_FRONTEND=noninteractive"
if [ ! -f $R/root/.ydk-deps ]; then
	$C apt-get update -qq
	$C apt-get install -y -qq git ca-certificates python3-pip python3-mako python3-yaml python3-ply pkg-config \
		build-essential bison flex glslang-tools libdrm-dev libexpat1-dev zlib1g-dev libzstd-dev libx11-dev \
		libx11-xcb-dev libxext-dev libxxf86vm-dev libxfixes-dev libxrandr-dev libxshmfence-dev libxcb1-dev \
		libxcb-glx0-dev libxcb-dri2-0-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev libxcb-shm0-dev \
		libxcb-randr0-dev libxcb-xfixes0-dev libwayland-dev libwayland-egl-backend-dev libglvnd-dev ninja-build \
		>/dev/null
	# Mesa 25.2 は jammy の meson (0.61) より新しいものが要る
	$C pip3 install -q 'meson>=1.4,<1.8' packaging
	touch $R/root/.ydk-deps
fi
W=$R/root/mesa-native-in
rm -rf $W && mkdir -p $W/ydk $W/android
cp "$ROOT"/patches/mesa-ydk/*.patch $W/ydk/
cp "$ROOT"/patches/mesa-android/*.patch $W/android/
cp "$ROOT/src/weston-win32/ydk-gpu-v1.xml" "$ROOT/src/android/d3d12shim.c" $W/
# DirectX-Headers を YDK_MSABI で ms_abi にする (mesa-android.sh と同じ)
cat > $W/dxheaders.py <<'EOF'
import glob, sys
d = sys.argv[1]
p = d + '/include/wsl/stubs/basetsd.h'
s = open(p).read()
n = 0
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
# vgem の render node では kms_swrast (その中で GALLIUM_DRIVER の既定の順の d3d12) を使う。Mesa の loader は、
# driconf の dri_driver を MESA_LOADER_DRIVER_OVERRIDE の次に見る
cat > $W/10-ydk-vgem.conf <<'EOF'
<?xml version="1.0" standalone="yes"?>
<!-- yadokari: /dev/dri/renderD128 (vgem と名乗る) では kms_swrast を使う (d3d12 の共有テクスチャを dmabuf として配る) -->
<driconf>
    <device driver="loader" kernel_driver="vgem">
        <application name="all">
            <option name="dri_driver" value="kms_swrast" />
        </application>
    </device>
</driconf>
EOF
chroot $R env -i PATH=/usr/local/bin:/usr/bin:/bin HOME=/root bash -ec "
cd /root
[ -d mesa-native ] || git clone -q --depth 1 -b $MESA_TAG https://gitlab.freedesktop.org/mesa/mesa.git mesa-native
cd mesa-native
git reset -q --hard $MESA_TAG
git clean -qfdx -e build -e subprojects
for p in /root/mesa-native-in/ydk/*.patch /root/mesa-native-in/android/*.patch; do patch -p1 -s < \$p; done
cp /root/mesa-native-in/ydk-gpu-v1.xml src/egl/wayland/
# libgallium をディストリの Mesa と別の名前にする (同じ版のディストリでも、同じ soname は 1 つのプロセスに 1 つ)
sed -i \"s/libgallium_name = 'gallium-@0@'/libgallium_name = 'gallium-ydk-@0@'/\" src/gallium/targets/dri/meson.build
grep -q \"gallium-ydk-@0@\" src/gallium/targets/dri/meson.build
meson subprojects download DirectX-Headers wayland-protocols >/dev/null
git -C subprojects/DirectX-Headers-1.0 checkout -q -- . 2>/dev/null || true
python3 /root/mesa-native-in/dxheaders.py subprojects/DirectX-Headers-1.0
# GLX は作らない: glvnd は GLX の vendor を X サーバーが返す名前 (mesa) で選ぶので、差し込みには別の仕組みが要る
# (後の段)。jammy の libX11 (1.7.5) は Mesa の GLX の要る 1.8 より古い
[ -f build/build.ninja ] || { rm -rf build; meson setup build -Dprefix=$V -Dbuildtype=release \
	-Dgallium-drivers=d3d12,softpipe -Dvulkan-drivers= -Dplatforms=x11,wayland -Dgallium-d3d12-video=disabled \
	-Degl=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true -Dglx=disabled -Dglvnd=enabled -Dglvnd-vendor-name=ydk \
	-Dgbm=enabled -Dllvm=disabled -Dvideo-codecs= -Dgallium-va=disabled -Dgallium-vdpau=disabled -Dtools= \
	-Dmicrosoft-clc=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled \
	--force-fallback-for=DirectX-Headers,wayland-protocols \
	-Dc_args=-DYDK_MSABI -Dcpp_args=-DYDK_MSABI \
	-Dc_link_args=-Wl,-rpath,$V/lib/x86_64-linux-gnu -Dcpp_link_args=-Wl,-rpath,$V/lib/x86_64-linux-gnu; }
ninja -C build -j $JOBS
rm -rf /root/out-native && DESTDIR=/root/out-native ninja -C build install >/dev/null
L=/root/out-native$V/lib/x86_64-linux-gnu
gcc -O2 -shared -fPIC -fvisibility=hidden -Wl,-soname,libydk_d3d12.so -o \$L/libydk_d3d12.so /root/mesa-native-in/d3d12shim.c
cp /root/mesa-native-in/10-ydk-vgem.conf /root/out-native$V/share/drirc.d/
# アプリと共有するもの (libgbm) と、要らないもの (ヘッダー、静的ライブラリ、相対の名前の glvnd の json) は入れない
cd /root/out-native$V
rm -rf include lib/x86_64-linux-gnu/pkgconfig lib/x86_64-linux-gnu/*.a lib/x86_64-linux-gnu/libgbm.so* share/glvnd \
	share/pkgconfig share/wayland-protocols
"
O=$R/root/out-native$V
# 確かめ: GLIBC と GLIBCXX の最大の版、NEEDED と RUNPATH
for f in $O/lib/x86_64-linux-gnu/*.so* $O/lib/x86_64-linux-gnu/gbm/*.so; do
	[ -L "$f" ] && continue
	g=$(objdump -T "$f" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
	x=$(objdump -T "$f" | grep -o 'GLIBCXX_[0-9.]*' | sort -uV | tail -1)
	echo "$(basename "$f"): $g $x $(readelf -d "$f" | grep -c NEEDED) NEEDED, RUNPATH $(readelf -d "$f" | sed -n 's/.*runpath: \[\(.*\)\]/\1/p')"
done
cp $R/root/mesa-native/docs/license.rst "$ROOT/build/ydk-mesa-native-license.rst" # 配布物の licenses に入れる (tools/mkdist.ps1)
rm -rf $R/root/out-tar && mkdir -p $R/root/out-tar/opt && cp -a $O $R/root/out-tar/opt/
tar -C $R/root/out-tar -cf "$ROOT/build/ydk-mesa-native.tar" opt/ydk-mesa-native
tar -tvf "$ROOT/build/ydk-mesa-native.tar" | grep -v /$
