#!/bin/sh
# system.img の中身を入れる。tools/image/mksystem.sh が LKL の中で root で動かす。
# 使うときは読み取り専用でマウントされるので、書き込む場所 (/tmp、/run) は ydkd が起動のたびに用意する
set -e
D=$(dirname "$0")/system
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
# ffmpeg (と x265、flite などで約 120MB) を引き込む 2 つは、中身の無いパッケージで置き換えて入れない。
# libneatvnc0 は libweston の VNC のバックエンド、libasound2-plugins は ALSA のプラグインで、どちらも使わない
# (音は pulseaudio、画面は RDP)
dummy() {
	d=/tmp/ydk-dummy/$1
	mkdir -p "$d/DEBIAN"
	cat > "$d/DEBIAN/control" <<-EOF
	Package: $1
	Version: 99:0+ydk
	Architecture: all
	Maintainer: yadokari
	Description: yadokari の system.img で入れない $1 の代わり (中身は無い)
	EOF
	dpkg-deb -b "$d" "$d.deb" >/dev/null
	dpkg -i "$d.deb" >/dev/null
	apt-mark hold "$1" >/dev/null
}
dummy libneatvnc0
dummy libasound2-plugins
rm -rf /tmp/ydk-dummy
# pulseaudio: 音 (ydkg-init)。weston、xwayland、openssl (RDP の鍵)、procps (pgrep): ydk --desktop weston
# (ydkg-weston)。残りは ydk --import の道具
apt-get install -y -q --no-install-recommends pulseaudio pulseaudio-utils weston xwayland openssl procps \
	e2fsprogs curl jq xz-utils zstd ca-certificates
# libavcodec と libswscale は Debian の FreeRDP 3 (Weston 14 の RDP のバックエンド) が直接リンクするので外せない
if dpkg-query -W -f '${Package}\n' | grep -E '^lib(avformat|avfilter|flite|placebo)'; then
	echo "system-setup: ffmpeg の残りが入りました (上のものを引き込んだパッケージを dummy に足してください)" >&2
	exit 1
fi
# ydkg: システム側のプロセスを動かすユーザー。ユーザーのディストリの最初のユーザーと同じ uid 1000 にして、
# /mnt/ydkg/runtime-dir (Wayland のソケット) を使えるようにする (WSLg の wslg と同じ)
if [ "$(id -un 1000 2>/dev/null)" != ydkg ] && getent passwd 1000 >/dev/null; then
	userdel "$(getent passwd 1000 | cut -d: -f1)"
fi
id ydkg >/dev/null 2>&1 || useradd -u 1000 -U -d /run/ydkg -M -s /usr/sbin/nologin ydkg
# ydkd がマウントする先。/etc は読み取り専用になるので、resolv.conf は ydkd が起動のたびに書く /run のものを指す
mkdir -p /mnt/ydkg
ln -sf /run/resolv.conf /etc/resolv.conf
# ydk --import は system.img を読み取り専用の / にした ydkd で動かす (ydkd --ro-root)。そのとき ydkd が Windows の
# ドライブを /mnt/c などにマウントできるよう、マウント先を作っておく
for d in a b c d e f g h i j k l m n o p q r s t u v w x y z; do
	mkdir -p "/mnt/$d"
done
for f in "$D"/*; do
	install -m 755 "$f" /usr/local/sbin/
done
# アプリ単位の窓 (RAIL) の Weston (ydkg-weston -r)。tools/build/ydkg-rail.sh が作る。依存は上の weston が入れたもので足りる
T=$(dirname "$0")/../../build/ydkg-rail.tar
rm -rf /opt/ydkg-rail
if [ -f "$T" ]; then
	tar -C /opt --no-same-owner -xf "$T"
else
	echo "system-setup: $T が無いので RAIL (gui = rail) は使えません (先に tools/build/ydkg-rail.sh を動かしてください)" >&2
fi
# win32-gpu-rail で絵を読み戻さずに Weston に渡す Mesa (tools/build/mesa-ydk.sh が作る)。ユーザーのディストリからは
# /mnt/ydkg/distro/opt/ydk-mesa に見え、__EGL_VENDOR_LIBRARY_FILENAMES で選んだアプリだけが使う (internal/usage.md)
M=$(dirname "$0")/../../build/ydk-mesa.tar
rm -rf /opt/ydk-mesa
if [ -f "$M" ]; then
	tar -C /opt --no-same-owner -xf "$M"
	chmod -R a+rX /opt/ydk-mesa
else
	echo "system-setup: $M が無いので、読み戻さない Mesa は入りません (先に tools/build/mesa-ydk.sh を動かしてください)" >&2
fi
# native_gpu のディストリに ydkd が差し込む Mesa (Windows の d3d12.dll を直接呼ぶ。tools/build/mesa-ydk-native.sh が作る)。
# ユーザーのディストリからは /mnt/ydkg/distro/opt/ydk-mesa-native に見え、ydkd が glvnd と GBM の置き場から指す
# (src/boot/boot.c の boot_mesa_native)
M=$(dirname "$0")/../../build/ydk-mesa-native.tar
rm -rf /opt/ydk-mesa-native
if [ -f "$M" ]; then
	tar -C / --no-same-owner -xf "$M" opt/ydk-mesa-native
	chmod -R a+rX /opt/ydk-mesa-native
else
	echo "system-setup: $M が無いので、native_gpu の Mesa は入りません (先に tools/build/mesa-ydk-native.sh を動かしてください)" >&2
fi
# ユーザーのディストリで使う道具 (ydk-start-session)。ユーザーのディストリからは /mnt/ydkg/distro/opt/ydk/bin に見え、ydkd が
# PATH の最後に足す (src/ydkd/session.c の SESSION_PATH)
rm -rf /opt/ydk
install -D -m 755 "$(dirname "$0")/../../src/ydk-start-session/ydk-start-session" /opt/ydk/bin/ydk-start-session
apt-get clean
rm -rf /var/lib/apt/lists/*
# ydkd は書ける / で起動すると /etc/localtime を Windows のタイムゾーンにする (src/boot/boot.c の boot_timezone)。
# system.img は読み取り専用で使い、DIST で配るので、作った PC のタイムゾーンを残さず UTC に戻す
rm -rf /var/lib/ydk
if [ -f /usr/share/zoneinfo/Etc/UTC ]; then ln -sf /usr/share/zoneinfo/Etc/UTC /etc/localtime; else rm -f /etc/localtime; fi
if [ -f /etc/timezone ]; then echo Etc/UTC > /etc/timezone; fi
# 同じく、ydkd が置く Linux 側の道具へのリンク (/usr/bin/ydkpath → /usr/lib/ydk/ydkpath。boot_lxtools) も残さない
find /usr/bin -maxdepth 1 -type l -lname '/usr/lib/ydk/*' -delete
echo "yadokari system $(date -u +%Y-%m-%d) ($(cat /etc/debian_version))" > /etc/ydkg-release
# 入れたパッケージとそのソースの版 (配布するときにソースを集める)
dpkg-query -W -f '${Package} ${Version} ${source:Package} ${source:Version}\n' | grep -v ' 99:0+ydk ' \
	> "$(dirname "$0")/../../build/system-packages.txt"
echo "system.img: $(du -sxh / | cut -f1)"
