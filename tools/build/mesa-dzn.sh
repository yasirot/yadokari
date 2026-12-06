#!/bin/bash
# Mesa の dzn (D3D12 の上の Vulkan) をビルドする。Ubuntu の Mesa には入っていない。
# WSL2 のビルド用インスタンス (yadokari-build) で root として動かす。Ubuntu 24.04 (noble) の chroot を
# /root/noble に作り (ubuntu.img と同じ glibc で動くように)、そこで patches/mesa/*.patch を当てた
# Mesa (MESA_TAG) を /opt/mesa-dzn にビルドし、リポジトリの build/mesa-dzn にコピーする。
#   wsl -d yadokari-build -u root -e bash tools/build/mesa-dzn.sh   (リポジトリのフォルダで)
# 使い方は internal/usage.md の「Vulkan」
set -eu
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
MESA_TAG=${MESA_TAG:-mesa-25.2.8}
R=/root/noble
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
$C pip3 install -q --break-system-packages 'meson>=1.4'
rm -rf $R/root/patches && cp -r "$ROOT/patches/mesa" $R/root/patches
$C bash -ec "
cd /root
[ -d mesa ] || git clone -q --depth 1 -b $MESA_TAG https://gitlab.freedesktop.org/mesa/mesa.git
cd mesa
git checkout -q -- .
for p in /root/patches/*.patch; do patch -p1 -s < \$p; done
[ -d build ] || meson setup build -Dprefix=/opt/mesa-dzn -Dbuildtype=release \
	-Dvulkan-drivers=microsoft-experimental -Dgallium-drivers= -Dplatforms=x11,wayland \
	-Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false -Dllvm=disabled \
	-Dvideo-codecs= -Dtools= -Dmicrosoft-clc=disabled
ninja -C build
rm -rf /root/out && DESTDIR=/root/out ninja -C build install >/dev/null
"
rm -rf "$ROOT/build/mesa-dzn"
cp -r $R/root/out/opt/mesa-dzn "$ROOT/build/mesa-dzn"
ls "$ROOT/build/mesa-dzn/lib/x86_64-linux-gnu"
