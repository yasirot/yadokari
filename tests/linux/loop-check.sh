#!/bin/bash
# loop デバイスを本物の道具 (util-linux の mount / losetup、e2fsprogs) で試す。looptest.c は ioctl を直接たたく。
# root で、引数はイメージを置くディレクトリ (既定は /tmp。hostfs の /mnt/c/... も試せる)。Ubuntu のイメージで:
#   ydkd ubuntu-test.img /bin/bash /mnt/c/path/to/yadokari/tests/linux/loop-check.sh [/mnt/c/...]
D=${1:-/tmp}
M=$(mktemp -d)
fails=0
check() {
	if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails + 1)); fi
}

rm -f "$D/loop-check.img"
truncate -s 64M "$D/loop-check.img"
mke2fs -q -t ext4 -F "$D/loop-check.img"
check $? "mke2fs (ファイルの上)"
mount -o loop "$D/loop-check.img" "$M"
check $? "mount -o loop"
echo hello-loop > "$M/a.txt" && dd if=/dev/urandom of="$M/big" bs=1M count=8 status=none
sum1=$(sha256sum "$M/big" | cut -d' ' -f1)
[ "$(findmnt -n -o SOURCE "$M")" = "$(losetup -j "$D/loop-check.img" -O NAME -n)" ]
check $? "findmnt と losetup -j が同じ /dev/loopN"
umount "$M"
check $? "umount"
[ -z "$(losetup -j "$D/loop-check.img")" ]
check $? "umount で loop が外れる (autoclear)"

mount -o loop,ro "$D/loop-check.img" "$M"
check $? "mount -o loop,ro"
[ "$(cat "$M/a.txt")" = hello-loop ] && [ "$(sha256sum "$M/big" | cut -d' ' -f1)" = "$sum1" ]
check $? "書いたものが読める (8MB の sha256)"
! touch "$M/x" 2>/dev/null
check $? "読み取り専用には書けない"
umount "$M"

dev=$(losetup -f --show "$D/loop-check.img")
check $? "losetup -f --show ($dev)"
e2fsck -fn "$dev" >/dev/null 2>&1
check $? "e2fsck -fn $dev"
losetup -d "$dev"
check $? "losetup -d"

# 起動時に作られる 8 個 (loop0〜7) より多くつなぐ (loop8 以降は LOOP_CTL_GET_FREE がカーネルに足させる)
devs=()
for i in $(seq 0 9); do
	truncate -s 1M "$D/loop-check-$i.img"
	d=$(losetup -f --show "$D/loop-check-$i.img") && devs+=("$d")
done
[ ${#devs[@]} = 10 ]
check $? "10 個つなぐ (${devs[*]})"
for d in "${devs[@]}"; do losetup -d "$d"; done
rm -f "$D"/loop-check-*.img "$D/loop-check.img"
rmdir "$M"
echo "$([ $fails = 0 ] && echo ok || echo FAIL) ($fails 件の失敗)"
[ $fails = 0 ]
