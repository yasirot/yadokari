#!/bin/sh
# ydkd の中で root で動かす (apt の使える Ubuntu のイメージ): linux-headers の .deb (tools/build/lkl-extmod.sh) を入れ、
# DKMS の autoinstall、make M=、check.sh、空きが細切れのときの insmod (パッチ 0030)、purge を確かめる。
#   ydkd.exe --no-tty --no-gpu <イメージ> /bin/sh /mnt/<ドライブ>/.../tests/kmod/deb-check.sh /mnt/.../linux-headers-<版>_amd64.deb
# gcc、make、dkms、busybox-static が無ければ apt で入れる (ネットワークが要る)。イメージに DKMS の kmod_hello を残さない
DEB=${1:?linux-headers-*_amd64.deb のパス}
T=$(cd "$(dirname "$0")" && pwd)
R=$(uname -r)
export DEBIAN_FRONTEND=noninteractive
fail=0
ng() { echo "NG: $*"; fail=1; }
case $DEB in */linux-headers-${R}_amd64.deb) ;; *) echo "エラー: $DEB は動いているカーネル ($R) のものではありません" >&2; exit 1 ;; esac
for p in gcc make dkms busybox; do
	command -v $p >/dev/null || need=1
done
if [ "${need:-0}" = 1 ]; then
	apt-get update -q >/dev/null && apt-get install -y -q --no-install-recommends gcc libc6-dev make dkms kmod binutils busybox-static \
		>/tmp/kmod-apt.log 2>&1 || { tail -20 /tmp/kmod-apt.log; exit 1; }
fi
H=$(mktemp -d)
for f in hello.c Makefile; do tr -d '\r' < "$T/hello/$f" > "$H/$f"; done
S=/usr/src/kmod_hello-1.0
dkms status | grep -q kmod_hello && dkms remove kmod_hello/1.0 --all >/dev/null
dpkg -s "linux-headers-$R" >/dev/null 2>&1 && apt-get purge -y -q "linux-headers-$R" >/dev/null 2>&1
rm -rf "$S"; mkdir -p "$S"; cp "$H/hello.c" "$H/Makefile" "$S/"
printf 'PACKAGE_NAME=kmod_hello\nPACKAGE_VERSION=1.0\nBUILT_MODULE_NAME[0]=kmod_hello\nDEST_MODULE_LOCATION[0]=/updates/dkms\nAUTOINSTALL=yes\n' \
	> "$S/dkms.conf"
dkms add kmod_hello/1.0 >/dev/null || ng "dkms add"

# 入れたときに DKMS が作る (/etc/kernel/header_postinst.d/dkms)
apt-get install -y -q "$DEB" >/tmp/kmod-apt.log 2>&1 || { tail -20 /tmp/kmod-apt.log; ng "apt install"; }
dkms status kmod_hello | grep -q "$R.*installed" || ng "DKMS の autoinstall"
if modprobe kmod_hello count=4; then
	grep -q "^hello sum=17" /proc/kmod_hello || ng "modprobe の後の /proc/kmod_hello"
	modprobe -r kmod_hello || ng "modprobe -r"
else
	ng "modprobe"
fi

# make M= (ARCH などを渡さない)。出てよい警告は、カーネルの設定を評価した gcc と違う版のものだけ
make -C "/lib/modules/$R/build" M="$H" >/tmp/kmod-make.log 2>&1 || { tail -20 /tmp/kmod-make.log; ng "make M="; }
grep 'warning:' /tmp/kmod-make.log | grep -v 'the compiler differs' && ng "make M= の警告"
smp=; grep -q '^CONFIG_SMP=y' "/lib/modules/$R/build/.config" && smp='SMP '
[ "$(modinfo -F vermagic "$H/kmod_hello.ko")" = "$R ${smp}mod_unload " ] || ng "vermagic"
sh "$T/check.sh" "$H/kmod_hello.ko" >/dev/null || ng "check.sh"

# ページキャッシュで空きを細切れにしてから読む: kmod は finit_module、busybox は init_module。0030 の前は、order 6 (hello の
# 150KB) 以上の空きが無いと -ENOMEM だった。/proc/buddyinfo の 11 列目から後が order 6〜10 の空きの数
big_free() { awk '{ s = 0; for (i = 11; i <= NF; i++) s += $i; print s }' /proc/buddyinfo; }
fragment() {
	n=0
	while [ "$(big_free)" != 0 ] && [ $n -lt 10 ]; do
		n=$((n + 1))
		rm -rf /tmp/kmod-frag && cp -a "/usr/src/linux-headers-$R" /tmp/kmod-frag
		find /usr/lib /usr/bin -type f -exec cat {} + >/dev/null 2>&1
	done
	[ "$(big_free)" = 0 ] || echo "注意: order 6 以上の空きを無くせません ($(tail -1 /proc/buddyinfo))"
}
for i in 1 2; do
	fragment
	insmod "$H/kmod_hello.ko" && rmmod kmod_hello || ng "細切れの後の insmod ($i)"
	fragment
	busybox insmod "$H/kmod_hello.ko" && rmmod kmod_hello || ng "細切れの後の busybox insmod ($i)"
done
rm -rf /tmp/kmod-frag

dkms remove kmod_hello/1.0 --all >/dev/null || ng "dkms remove"
rm -rf "$S" "$H"
apt-get purge -y -q "linux-headers-$R" >/tmp/kmod-apt.log 2>&1 || ng "apt purge"
[ -e "/lib/modules/$R" ] && ng "purge の後も /lib/modules/$R が残る"
[ $fail = 0 ] && echo "ok"
exit $fail
