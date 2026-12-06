#!/bin/sh
# RAIL の PoC: weston-mirror (Weston 9) を rdprail-shell で、ydkg-weston と同じ名前空間・ポート (3390)・ソケット
# (wayland-0、:0) で起動する。動いている weston は止める。システムディストリで root として動かす
#   ydk --system sh /run/rail-start.sh      (install.sh が /run にコピーする)
# VAIL (共有メモリ)、音、RDPAPPLIST は使わない。DBG=1〜5 でログの量を変える。RAIL_ENV に足す環境変数を書ける
# (例: RAIL_ENV=WESTON_RDP_FRACTIONAL_HI_DPI_SCALING=true)。PROTO=1 で Wayland のやり取り (wl_keyboard の key、modifiers
# など) もログに出す (weston-mirror の RDP の入力の処理はキーをログに出さない。tests/rail-keys.ps1)
set -eu
H=/run/ydkg
R=/mnt/ydkg/runtime-dir
N=$H/rdp-netns
K=/mnt/ydkg/state
pkill -x weston || true
sleep 1
L=$H/rail.log
: > $L
chown ydkg:ydkg $L
setsid -f nsenter --net="$N" setpriv --reuid=ydkg --regid=ydkg --init-groups env -i HOME="$H" XDG_RUNTIME_DIR="$R" \
	PATH=/opt/ydkg-rail/bin:/usr/bin:/bin \
	WESTON_RDP_SHARED_MEMORY=false WESTON_RDP_AUDIO_PLAYBACK=false WESTON_RDP_AUDIO_CAPTURE=false WESTON_RDP_APPLIST=false \
	WESTON_RDP_COPY_WARNING_TITLE=false ${RAIL_ENV:-} \
	WESTON_RDP_DEBUG_LEVEL=${DBG:-3} WESTON_RDPRAIL_SHELL_DEBUG_LEVEL=${DBG:-3} \
	stdbuf -oL -eL /opt/ydkg-rail/bin/weston --backend=rdp-backend.so --shell=rdprail-shell.so --xwayland --socket=wayland-0 \
	--address=127.0.0.1 --port=3390 --rdp-tls-cert="$K/rdp.crt" --rdp-tls-key="$K/rdp.key" \
	--log=$L --logger-scopes=log,rdp-backend${PROTO:+,proto} </dev/null >>$L 2>&1
sleep 3
pgrep -a weston
