#!/bin/bash
# sshfs (FUSE) の確かめ: LKL の中の sshd (127.0.0.1:2222。hostsock なので Windows の 127.0.0.1) に、root と一般ユーザー
# (fusermount3) で sshfs し、一覧と 2MB の書き込みを見る。sshfs と openssh-server が無ければ apt で入れる。root で動かす:
#   ydkd ubuntu-test.img /bin/bash /mnt/c/path/to/yadokari/tests/linux/sshfs-check.sh
command -v sshfs >/dev/null && command -v sshd >/dev/null || DEBIAN_FRONTEND=noninteractive apt-get install -y -qq sshfs openssh-server >/dev/null 2>&1
command -v sshfs >/dev/null || { echo "sshfs を入れられない"; exit 1; }
mkdir -p /run/sshd
ssh-keygen -A >/dev/null 2>&1
pkill -x sshd 2>/dev/null
/usr/sbin/sshd -p 2222 -o ListenAddress=127.0.0.1 -o PermitRootLogin=yes
for u in root user; do
	h=$(getent passwd $u | cut -d: -f6)
	[ -f $h/.ssh/id_ed25519 ] || su -s /bin/sh $u -c "mkdir -p ~/.ssh && ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519"
	grep -qf $h/.ssh/id_ed25519.pub $h/.ssh/authorized_keys 2>/dev/null || cat $h/.ssh/id_ed25519.pub >> $h/.ssh/authorized_keys
	chown -R $u: $h/.ssh; chmod 700 $h/.ssh; chmod 600 $h/.ssh/authorized_keys
	m=/tmp/sshfs-$u
	mkdir -p $m; chown $u $m
	echo "== $u"
	su -s /bin/sh $u -c "sshfs -p 2222 -o StrictHostKeyChecking=no,UserKnownHostsFile=/dev/null $u@127.0.0.1:/var/tmp $m -d >/tmp/sshfs-$u.log 2>&1 &"
	sleep 4
	ls $m 2>&1 | head -3
	head -c 2000000 /dev/urandom > /tmp/big-$u 2>/dev/null; chown $u /tmp/big-$u
	su -s /bin/sh $u -c "cp /tmp/big-$u $m/big-$u 2>&1" | head -2; cmp /tmp/big-$u /var/tmp/big-$u && echo "2MB の書き込み ok"
	grep -n -E 'INIT|max_write|max_pages|opcode: (INIT|WRITE)|reading device' /tmp/sshfs-$u.log | head -12; tail -6 /tmp/sshfs-$u.log
	su -s /bin/sh $u -c "fusermount3 -u $m" 2>&1 | head -2
done
pkill -x sshd
