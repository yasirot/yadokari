#!/bin/bash
# Phase 5 の基準: build/compat.img のコピーを WSL2 で loop マウントし、chroot で試験を動かす。WSL2 の root で:
#   wsl -d <ディストリ> -u root -- bash -c 'export YDK_REPO=/mnt/c/path/to/yadokari; tr -d "\r" < $YDK_REPO/tests/compat/compat-wsl.sh | bash -s -- コマンド...'
# 例: ... | bash -s -- bash $YDK_REPO/tests/compat/gvisor-run.sh $YDK_REPO/build/compat/gvisor/wsl
# (YDK_REPO はリポジトリの WSL から見たパス。標準入力で流すので、スクリプトの場所からは求められない)
# - コピーは /root/p5/compat.img (無いときと COMPAT_RECOPY=1 のときにコピーする。LKL が使っている間はコピーしない。LKL が使った ext4 を外から書き換えると
#   次の LKL の起動のジャーナルの再生で壊れるので、元のイメージは使わない)
# - リポジトリは LKL の中と同じパス ($YDK_REPO) に bind する (結果をそこに書く)
# - コマンドを省けば、マウントだけして終わる。umount は `compat-wsl.sh --umount`
set -e
REPO=${COMPAT_REPO:-${YDK_REPO:?YDK_REPO にリポジトリのパスを入れる (例 /mnt/c/path/to/yadokari)}}
SRC=${COMPAT_IMG:-$REPO/build/compat.img}
W=/root/p5
IMG=$W/compat.img
R=$W/root
mkdir -p $W $R

umount_all() {
	for m in $(awk -v r="$R" '$2 == r || index($2, r "/") == 1 { print $2 }' /proc/mounts | sort -r); do
		umount -l "$m" || true
	done
}
if [ "$1" = --umount ]; then
	umount_all
	exit 0
fi

if ! mountpoint -q $R; then
	if [ ! -f $IMG ] || [ "${COMPAT_RECOPY:-0}" = 1 ]; then
		echo "コピー: $SRC -> $IMG"
		cp --sparse=always "$SRC" $IMG.tmp
		mv $IMG.tmp $IMG
	fi
	mount -o loop $IMG $R
fi
for d in proc sys dev dev/pts dev/shm; do
	mkdir -p $R/$d
	mountpoint -q $R/$d || mount --bind /$d $R/$d
done
mkdir -p $R$REPO
mountpoint -q $R$REPO || mount --bind $REPO $R$REPO
# LKL と同じく /tmp は tmpfs ではなく ext4 の上 (イメージの中)
cp /etc/resolv.conf $R/etc/resolv.conf 2>/dev/null || true
[ $# -eq 0 ] && exit 0
# WSL2 のネットワーク (networkingMode=mirrored) の loopback は Windows を通り、閉じたポートへの connect が
# 拒否されずに待つなど、ふつうの Linux と違う (Python の test_epoll や test_ftplib が止まった)。基準は新しい
# ネットワーク名前空間 (lo だけ) の中で取る。COMPAT_NETNS=0 で外す
if [ "${COMPAT_NETNS:-1}" = 1 ]; then
	exec unshare -n -- sh -c 'ip link set lo up && exec "$@"' sh chroot $R /usr/bin/env -i \
		PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root TERM=dumb LANG=C.UTF-8 "$@"
fi
exec chroot $R /usr/bin/env -i PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root \
	TERM=dumb LANG=C.UTF-8 "$@"
