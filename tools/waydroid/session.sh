#!/bin/bash
# Waydroid のセッションを起動し、Android の起動が終わるまで待つ (一般ユーザーで。引数は待つ秒数、既定 600)。
# セッションは自分の D-Bus (dbus-run-session) の中で動かし、その番地を ~/.waydroid-bus に残す (show.sh が使う。
# ydk ではほかのプロセスの /proc/<pid>/environ を読めない)
set -u
[ "$(id -u)" != 0 ] || { echo "一般ユーザーで動かしてください (ydk -u <ユーザー>)"; exit 1; }
cd ~
# 音: ydk の PulseAudio のソケットは /mnt/ydkg/PulseServer。Waydroid は $PULSE_RUNTIME_PATH/native をコンテナに渡す
if [ -S /mnt/ydkg/PulseServer ]; then
	mkdir -p ~/.ydk-pulse
	ln -sfn /mnt/ydkg/PulseServer ~/.ydk-pulse/native
	export PULSE_RUNTIME_PATH=$HOME/.ydk-pulse
fi
log=~/waydroid-session.log
if ! pgrep -u "$(id -u)" -f 'waydroid session start' >/dev/null; then
	rm -f ~/.waydroid-bus
	setsid -f nohup dbus-run-session -- sh -c 'echo "$DBUS_SESSION_BUS_ADDRESS" > ~/.waydroid-bus; exec waydroid session start' \
		> $log 2>&1
fi
for _ in $(seq "${1:-600}"); do
	grep -q 'Android with user 0 is ready' $log 2>/dev/null && { echo "Android の起動が終わりました"; exit 0; }
	sleep 1
done
echo "まだ起動が終わっていません (tools/waydroid/logcat.sh で様子を見られます)"
tail -5 $log
exit 1
