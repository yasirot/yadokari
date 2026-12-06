#!/bin/bash
# システムディストリ (WSLg の system.vhd に当たるもの) を作る。出力: build/host/system.img (OUT、SIZE で変えられる)
#   tools\build.ps1 mksystem.sh
# ydkd は自分と同じフォルダの system.img を読み取り専用で /mnt/ydkg/distro にマウントし、中の
# /usr/local/sbin/ydkg-init (音の pulseaudio など) を動かす。ユーザーのディストリには GUI や音の部品が要らない。
# 中身は Debian 13 (trixie) の minbase (Docker Hub の debian:trixie-slim) に tools/image/system-setup.sh で
# 入れたものと、tools/image/system/ のスクリプト
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/rootfs-lib.sh"
OUT=${OUT:-$BUILD/host/system.img}
# 疎なファイルなので使った分しかディスクは使わない。入れる間は apt が落とした .deb の分も要る
mkrootfs_lkl "$OUT" "${SIZE:-1G}" debian
# 作る間は読み書きできる rootfs として動かす
MSYS2_ARG_CONV_EXCL='*' "$YDKD" --no-tty --no-gpu "$(cygpath -w "$OUT")" \
	/bin/sh "$(lkpath "$ROOT/tools/image/system-setup.sh")"
# ydkd は system.img を noload (ジャーナルを再生しない) でマウントするので、ジャーナルが残っていると中身の一部が見えない。
# ydkd が終わるときに / を読み取り専用にし直して消すが、外せなかったときは配らないよう止める
# (スーパーブロックの s_feature_incompat の RECOVER。直すなら mkimage.ps1 と同じく --disk で e2fsck -fy)
INCOMPAT=$(od -An -tu4 -j $((1024 + 0x60)) -N4 "$OUT" | tr -d ' ')
if (( INCOMPAT & 4 )); then
	echo "$OUT にジャーナルが残っている (needs_recovery)。ydkd が / を外せなかった" >&2
	exit 1
fi
ls -la "$OUT"
