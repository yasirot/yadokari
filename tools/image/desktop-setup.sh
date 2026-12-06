#!/bin/sh
# LKL の中でデスクトップ環境 (XFCE) を入れて設定する。root で、rootfs (ubuntu.img などのコピー) の中で:
#   ydkd ubuntu-test.img /bin/sh /mnt/c/path/to/yadokari/tools/image/desktop-setup.sh [ユーザー名]
# Windows に出すのは ydk.exe --desktop [xfce|weston|apps]。internal/history/phase4.md の 4-3
#
# - ユーザー (既定 user、uid 1000) を作り、sudo をパスワードなしで使えるようにする (setuid の exec。4i)
# - 日本語: ja_JP.UTF-8 のロケールと Noto CJK のフォント
# - XFCE は Windows の X サーバー (VcXsrv) に TCP で出す。systemd は使わない (D-Bus は ydk-desktop が起動する)
# - Weston (--desktop weston) はシステムディストリ (system.img) のものを使うので、ここでは入れない
set -e
U=${1:-user}
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
# xwayland: gui = win32-rail の Weston に XFCE を出すとき (ydk --desktop xfce)
apt-get install -y -q xfce4 xfce4-terminal mousepad dbus-x11 xauth x11-apps x11-utils xwayland \
	fonts-noto-cjk locales sudo mesa-utils
grep -q '^ja_JP.UTF-8' /etc/locale.gen 2>/dev/null || locale-gen ja_JP.UTF-8
id "$U" >/dev/null 2>&1 || useradd -m -s /bin/bash -G sudo "$U"
echo "$U ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/90-ydk-$U
chmod 440 /etc/sudoers.d/90-ydk-$U
dbus-uuidgen --ensure
# GPU (/dev/dxg。internal/history/phase4.md の 4-3) の部品は ydkd が /usr/lib/wsl に見せる。Mesa の d3d12 ドライバは
# GALLIUM_DRIVER=d3d12 で

cat > /usr/local/bin/ydk-desktop <<'EOF'
#!/bin/sh
# デスクトップのセッションを始める (tools/image/desktop-setup.sh が置いた)。一般ユーザーで動かす:
#   ydk-desktop xfce DISPLAY クッキー   VcXsrv (DISPLAY は 127.0.0.1:1 など) に XFCE を出す
set -e
# 出力はログに (ydk.exe を窓なしで動かすと端末への出力で止まることがある)
mkdir -p "$HOME/.cache"
exec >> "$HOME/.cache/ydk-desktop.log" 2>&1
uid=$(id -u)
export XDG_RUNTIME_DIR=/run/user/$uid
if [ ! -d "$XDG_RUNTIME_DIR" ]; then
	sudo -n mkdir -p "$XDG_RUNTIME_DIR"
	sudo -n chown "$uid:$(id -g)" "$XDG_RUNTIME_DIR"
	chmod 700 "$XDG_RUNTIME_DIR"
fi
# D-Bus のシステムバス (systemd が無いので自分で起動する)
if [ ! -S /run/dbus/system_bus_socket ]; then
	sudo -n mkdir -p /run/dbus
	sudo -n dbus-daemon --system --fork || true
fi
export LANG=${LANG:-ja_JP.UTF-8}
cd
case "$1" in
xfce)
	export DISPLAY=$2
	xauth -f "$HOME/.Xauthority" add "$DISPLAY" MIT-MAGIC-COOKIE-1 "$3"
	exec dbus-launch --exit-with-session startxfce4
	;;
*)
	echo "使い方: ydk-desktop xfce DISPLAY クッキー (Weston は ydk --desktop weston がシステムディストリで動かします)" >&2
	exit 2
	;;
esac
EOF
chmod 755 /usr/local/bin/ydk-desktop
echo "デスクトップを入れました (ユーザー $U)"
