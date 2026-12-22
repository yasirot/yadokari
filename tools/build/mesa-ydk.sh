#!/bin/bash
# Mesa の d3d12 の OpenGL と EGL を、win32-gpu-rail の Weston に絵を読み戻さずに渡す形 (Wayland の ydk_gpu_v1。
# internal/gui.md) でビルドする。Ubuntu の Mesa は d3d12 の絵を CPU に読み戻して wl_shm で渡す。
# WSL2 のビルド用インスタンス (yadokari-build) で root として動かす。mesa-dzn.sh と同じ Ubuntu 24.04 (noble) の
# chroot (/root/noble) で、patches/mesa-ydk/*.patch を当てた Mesa (MESA_TAG) を /opt/ydk-mesa にビルドし、
# リポジトリの build/ydk-mesa にコピーする。
#   wsl -d yadokari-build -u root -e bash tools/build/mesa-ydk.sh   (リポジトリのフォルダで)
#   PATCH=0 なら当てずにビルドする (比べる用)。JOBS で並列の数 (既定 8)
# 使い方は internal/usage.md の「GPU の絵を読み戻さない」
set -eu
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
MESA_TAG=${MESA_TAG:-mesa-25.2.8}
PATCH=${PATCH:-1}
JOBS=${JOBS:-8}
R=/root/noble
P=/opt/ydk-mesa
if [ ! -x $R/usr/bin/apt-get ]; then
	command -v debootstrap >/dev/null || { apt-get update -qq; apt-get install -y -qq debootstrap; }
	debootstrap noble $R http://archive.ubuntu.com/ubuntu
fi
mountpoint -q $R/proc || mount -t proc proc $R/proc
mountpoint -q $R/dev || mount --bind /dev $R/dev
cp /etc/resolv.conf $R/etc/resolv.conf
cat > $R/etc/apt/sources.list <<EOF
deb http://archive.ubuntu.com/ubuntu noble main universe
deb-src http://archive.ubuntu.com/ubuntu noble main universe
deb http://archive.ubuntu.com/ubuntu noble-updates main universe
deb-src http://archive.ubuntu.com/ubuntu noble-updates main universe
EOF
C="chroot $R env DEBIAN_FRONTEND=noninteractive"
$C dpkg --configure -a
$C apt-get update -qq
$C apt-get build-dep -y -qq mesa >/dev/null
$C apt-get install -y -qq git ca-certificates python3-pip pkg-config >/dev/null
# Mesa 25.2 は noble の meson (1.3) より新しいものが要る
$C sh -c "meson --version | grep -qv '^1\.[0-3]\.' || pip3 install -q --break-system-packages 'meson>=1.4'"
rm -rf $R/root/patches-mesa-ydk && mkdir -p $R/root/patches-mesa-ydk
if [ "$PATCH" = 1 ] && ls "$ROOT"/patches/mesa-ydk/*.patch >/dev/null 2>&1; then
	cp "$ROOT"/patches/mesa-ydk/*.patch $R/root/patches-mesa-ydk/
fi
cp "$ROOT/src/weston-win32/ydk-gpu-v1.xml" $R/root/patches-mesa-ydk/
# 入れ子のコンポジタを動かす ydk-nest (src/ydk-nest)。同じ Ubuntu 24.04 で作り、$P/bin に入れる
rm -rf $R/root/ydk-nest-src && mkdir -p $R/root/ydk-nest-src/ydk-nest $R/root/ydk-nest-src/weston-win32
cp "$ROOT"/src/ydk-nest/* $R/root/ydk-nest-src/ydk-nest/
cp "$ROOT/src/weston-win32/ydk-nest-v1.xml" "$ROOT/src/weston-win32/ydk-gpu-v1.xml" $R/root/ydk-nest-src/weston-win32/
$C bash -ec "
cd /root
[ -d mesa-ydk ] || git clone -q --depth 1 -b $MESA_TAG https://gitlab.freedesktop.org/mesa/mesa.git mesa-ydk
cd mesa-ydk
git checkout -q -- . && git clean -qfd -e build
for p in /root/patches-mesa-ydk/*.patch; do [ -f \$p ] && patch -p1 -s < \$p; done
cp /root/patches-mesa-ydk/ydk-gpu-v1.xml src/egl/wayland/
[ -d build ] || meson setup build -Dprefix=$P -Dbuildtype=release \
	-Dgallium-drivers=d3d12,softpipe -Dvulkan-drivers= -Dplatforms=x11,wayland \
	-Degl=enabled -Dgles1=disabled -Dgles2=enabled -Dopengl=true -Dglx=dri -Dglvnd=enabled -Dgbm=enabled \
	-Dllvm=disabled -Dvideo-codecs= -Dgallium-va=disabled -Dgallium-vdpau=disabled -Dtools= -Dmicrosoft-clc=disabled -Dvalgrind=disabled \
	-Dlibunwind=disabled -Dlmsensors=disabled
# libEGL_mesa と libGLX_mesa が libgallium を自分と同じフォルダから読むように (ディストリの Mesa と混ざらない。
# system.img の中のものは、ユーザーのディストリからは /mnt/ydkg/distro/opt/ydk-mesa に見える)
# GBM (libgbm): DRM の render node (/dev/dri/renderD128) の上で、d3d12 の共有テクスチャを dmabuf として配る
# (patches/mesa-ydk/0004。Hyprland などのコンポジタが使う)
meson configure build -Dgallium-vdpau=disabled -Dgbm=enabled -Dc_link_args=-Wl,-rpath,\\\$ORIGIN -Dcpp_link_args=-Wl,-rpath,\\\$ORIGIN
ninja -C build -j $JOBS
rm -rf /root/out-ydk && DESTDIR=/root/out-ydk ninja -C build install >/dev/null
mkdir -p /root/out-ydk$P/bin
sh /root/ydk-nest-src/ydk-nest/build.sh /root/out-ydk$P/bin/ydk-nest
"
# glvnd の EGL の選び先 (__EGL_VENDOR_LIBRARY_FILENAMES に渡す)。ydk-egl.json は system.img の中のもの
# (ユーザーのディストリからは /mnt/ydkg/distro/opt/ydk-mesa。tools/image/system-setup.sh が入れる)、
# ydk-egl-opt.json はディストリの /opt/ydk-mesa に展開したとき
for j in ydk-egl.json:/mnt/ydkg/distro$P ydk-egl-opt.json:$P; do
	cat > $R/root/out-ydk$P/${j%%:*} <<EOF
{
    "file_format_version" : "1.0.0",
    "ICD" : {
        "library_path" : "${j#*:}/lib/x86_64-linux-gnu/libEGL_mesa.so.0"
    }
}
EOF
done
readelf -d $R/root/out-ydk$P/lib/x86_64-linux-gnu/libEGL_mesa.so.0 | grep -i runpath
rm -rf $R/root/out-ydk$P/include $R/root/out-ydk$P/lib/x86_64-linux-gnu/pkgconfig
cp $R/root/mesa-ydk/docs/license.rst "$ROOT/build/ydk-mesa-license.rst" # 配布物の licenses に入れる (tools/mkdist.ps1)
# Windows のフォルダは WSL2 のシンボリックリンクを yadokari の hostfs と同じには扱わないので、tar で渡す
rm -rf "$ROOT/build/ydk-mesa"
tar -C $R/root/out-ydk/opt -cf "$ROOT/build/ydk-mesa.tar" ydk-mesa
tar -tvf "$ROOT/build/ydk-mesa.tar" | grep -v /$
