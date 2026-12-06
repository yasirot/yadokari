#!/bin/bash
# アプリ単位の窓 (RAIL) の Weston をビルドする。WSLg と同じく Microsoft の weston-mirror と FreeRDP-mirror の
# working を使う (上流の Weston と Ubuntu の FreeRDP には RAIL のシェルが無い。internal/gui.md)。
# WSL2 のビルド用インスタンス (yadokari-build) で root として動かす。system.img と同じ Debian 13 (trixie) の
# chroot (/root/trixie) で /opt/ydkg-rail にビルドし、リポジトリの build/ydkg-rail.tar にする。
# tools/image/system-setup.sh がそれを system.img の /opt/ydkg-rail に入れる。weston-mirror には
# patches/weston-mirror/*.patch を当て、win32-rail のバックエンド (src/weston-win32。internal/gui.md) を
# libweston/backend-win32 に写して win32-backend.so も作る。
#   wsl -d yadokari-build -u root -e bash tools/build/ydkg-rail.sh   (リポジトリのフォルダで)
#   ONLY=weston なら、前の回の FreeRDP をそのまま使い、weston-mirror だけを作り直す (前の回の build も使い回す)
set -eu
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# 試したコミット (2026-11-14 の working と main)。上げるときは internal/history/rdp-log.md に試した結果を書く
WESTON_REF=${WESTON_REF:-7fbf69314f8a74450c265650232f66f59a4e0630}
FREERDP_REF=${FREERDP_REF:-f31f15e7cc3dd3c84916ca5241f67fcb74c915cb}
WSLG_REF=${WSLG_REF:-6942bb534b537302a7a22617261d9274db3cfa37}
R=/root/trixie
P=/opt/ydkg-rail
if [ ! -x $R/usr/bin/apt-get ]; then
	command -v debootstrap >/dev/null || { apt-get update -qq; apt-get install -y -qq debootstrap; }
	debootstrap --variant=minbase trixie $R http://deb.debian.org/debian
fi
mountpoint -q $R/proc || mount -t proc proc $R/proc
mountpoint -q $R/dev || mount --bind /dev $R/dev
cp /etc/resolv.conf $R/etc/resolv.conf
cat > $R/etc/apt/sources.list <<EOF
deb http://deb.debian.org/debian trixie main
deb http://deb.debian.org/debian trixie-updates main
deb http://deb.debian.org/debian-security trixie-security main
EOF
C="chroot $R env DEBIAN_FRONTEND=noninteractive"
$C dpkg --configure -a
$C apt-get update -qq
# trixie には freerdp2 が無いので build-dep は使えない。下の cmake の設定 (サーバーだけ) で要るものを並べる
$C apt-get install -y -qq --no-install-recommends build-essential git ca-certificates cmake ninja-build meson \
	pkg-config file libssl-dev zlib1g-dev uuid-dev libkrb5-dev libx11-dev libxkbfile-dev libicu-dev librsvg2-dev \
	libwayland-dev wayland-protocols libxkbcommon-dev libpixman-1-dev libcairo2-dev libpango1.0-dev libinput-dev \
	libdrm-dev libegl-dev libgles-dev libgbm-dev libjpeg-dev libwebp-dev libpam0g-dev libevdev-dev libudev-dev \
	libdbus-1-dev libpng-dev libx11-xcb-dev libxcb1-dev libxcb-xfixes0-dev libxcb-composite0-dev libxcb-xkb-dev \
	libxcb-render0-dev libxcb-shape0-dev libxcb-cursor-dev libxcursor-dev xwayland >/dev/null
rm -rf $R/root/patches-weston && cp -r "$ROOT/patches/weston-mirror" $R/root/patches-weston
rm -rf $R/root/weston-win32 && cp -r "$ROOT/src/weston-win32" $R/root/weston-win32
$C bash -ec "
cd /root
mkdir -p rail && cd rail
# git clone -b はコミットを取れないので、コミットを fetch する (手元に同じコミットがあれば取り直さない)
get() {
	[ -d \$1 ] || git init -q \$1
	if [ \"\$(git -C \$1 rev-parse -q --verify HEAD 2>/dev/null)\" = \$2 ]; then
		git -C \$1 checkout -q --force HEAD
	else
		git -C \$1 fetch -q --depth 1 https://github.com/microsoft/\$1.git \$2
		git -C \$1 checkout -q --force FETCH_HEAD
	fi
	git -C \$1 log -1 --format='\$1 %H %cd'
}
get FreeRDP-mirror $FREERDP_REF
get weston-mirror $WESTON_REF
for p in /root/patches-weston/*.patch; do git -C weston-mirror apply \$p; done
mkdir -p weston-mirror/libweston/backend-win32
cp /root/weston-win32/*.c /root/weston-win32/*.h /root/weston-win32/*.xml /root/weston-win32/meson.build weston-mirror/libweston/backend-win32/
cp /root/weston-win32/backend-win32.h weston-mirror/include/libweston/
get wslg $WSLG_REF
export PKG_CONFIG_PATH=$P/lib/pkgconfig
export LDFLAGS='-Wl,-rpath,$P/lib'
export C_INCLUDE_PATH=$P/include/freerdp2:$P/include/winpr2
if [ '${ONLY:-}' != weston ] || [ ! -f $P/lib/pkgconfig/freerdp2.pc ]; then
rm -rf $P

cd FreeRDP-mirror
rm -rf build
cmake -G Ninja -B build -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=RelWithDebInfo \
	-DCMAKE_INSTALL_RPATH=$P/lib -DWITH_ICU=ON -DWITH_SERVER=ON -DWITH_CHANNEL_GFXREDIR=ON -DWITH_CHANNEL_RDPAPPLIST=ON \
	-DWITH_CLIENT=OFF -DWITH_CLIENT_COMMON=OFF -DWITH_CLIENT_CHANNELS=OFF -DWITH_CLIENT_INTERFACE=OFF \
	-DWITH_LIBSYSTEMD=OFF -DWITH_WAYLAND=OFF -DWITH_X11=OFF -DWITH_PROXY=OFF -DWITH_SHADOW=OFF -DWITH_SAMPLE=OFF \
	-DWITH_FFMPEG=OFF -DWITH_SWSCALE=OFF -DWITH_CUPS=OFF -DWITH_PCSC=OFF -DWITH_PULSE=OFF -DWITH_ALSA=OFF -DWITH_OSS=OFF >/dev/null
ninja -C build install >/dev/null

cd ../wslg/rdpapplist
rm -rf build
meson setup build --prefix=$P --libdir=lib --buildtype=release >/dev/null
ninja -C build install >/dev/null
cd ../..
fi

cd /root/rail/weston-mirror
if [ '${ONLY:-}' != weston ] || [ ! -d build ]; then
rm -rf build
meson setup build --prefix=$P --libdir=lib --buildtype=debugoptimized -Dbackend-default=rdp -Dbackend-win32=true \
	-Dbackend-drm=false -Dbackend-drm-screencast-vaapi=false -Dbackend-headless=false -Dbackend-wayland=false \
	-Dbackend-x11=false -Dbackend-fbdev=false -Dcolor-management-colord=false -Dscreenshare=false -Dsystemd=false \
	-Dwslgd=false -Dremoting=false -Dpipewire=false -Dshell-fullscreen=false -Dcolor-management-lcms=false \
	-Dshell-ivi=false -Dshell-kiosk=false -Ddemo-clients=false -Dsimple-clients=[] -Dtools=[] -Dresize-pool=false \
	-Dwcap-decode=false -Dtest-junit-xml=false -Dlauncher-logind=false >/dev/null
else
	# 使い回す build が win32 のバックエンドを足す前の設定のままだと、win32-backend.so の無いまま終わる
	meson configure build -Dbackend-win32=true >/dev/null
fi
ninja -C build install >/dev/null
[ -f $P/lib/libweston-9/win32-backend.so ] || { echo 'win32-backend.so ができていません' >&2; exit 1; }
# 入れる分は写しで作る ($P はヘッダーごと残し、ONLY=weston で使い回す)。使うときに要らないもの (ヘッダー、開発用) を
# 消し、デバッグ情報を落とす (system.img を小さくする)
rm -rf /root/stage && mkdir -p /root/stage && cp -a $P /root/stage/
P=/root/stage/ydkg-rail
rm -rf \$P/include \$P/lib/pkgconfig \$P/lib/cmake \$P/share/man
# ライセンスと出どころ (tools/mkdist.ps1 が DIST.zip の licenses にもコピーする)
D=\$P/share/doc/ydkg-rail
mkdir -p \$D
cp /root/rail/FreeRDP-mirror/LICENSE \$D/FreeRDP-LICENSE
cp /root/rail/weston-mirror/COPYING \$D/weston-COPYING
cp /root/rail/wslg/LICENSE \$D/wslg-LICENSE
{
	echo 'yadokari の /opt/ydkg-rail (アプリ単位の窓の Weston) は、次のソースからビルドしたもの'
	echo 'FreeRDP-mirror (Apache-2.0): https://github.com/microsoft/FreeRDP-mirror $FREERDP_REF'
	echo 'weston-mirror (MIT): https://github.com/microsoft/weston-mirror $WESTON_REF'
	echo '  yadokari の patches/weston-mirror/*.patch を当て、win32-backend.so (yadokari の src/weston-win32、MIT) を足した'
	echo 'wslg の rdpapplist (MIT): https://github.com/microsoft/wslg $WSLG_REF'
} > \$D/SOURCES.txt
find \$P -type f \( -name '*.so*' -o -perm -u+x \) -exec sh -c 'file -b \"\$1\" | grep -q ELF && strip --strip-unneeded \"\$1\"' _ {} \;
"
# Windows のフォルダは WSL2 のシンボリックリンクを yadokari の hostfs と同じには扱わないので、tar で渡す
mkdir -p "$ROOT/build"
tar -C $R/root/stage -cf "$ROOT/build/ydkg-rail.tar" ydkg-rail
rm -rf "$ROOT/build/ydkg-rail-licenses"
cp -r $R/root/stage/ydkg-rail/share/doc/ydkg-rail "$ROOT/build/ydkg-rail-licenses"
ls -l "$ROOT/build/ydkg-rail.tar"
