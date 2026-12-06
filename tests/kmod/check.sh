#!/bin/sh
# ydkd の中で root で動かす: kmod_hello.ko を insmod し、/proc/modules、引数、モジュールの関数、rmmod を確かめる。
#   ydkd.exe --ro-root build\busybox.img /bin/sh /mnt/<ドライブ>/<パス>/tests/kmod/check.sh /mnt/.../kmod_hello.ko
# insmod / rmmod は PATH のもの (kmod か busybox)
KO=${1:?kmod_hello.ko のパス}
fail=0
ng() { echo "NG: $*"; fail=1; }
insmod "$KO" count=4 || ng "insmod"
grep -q "^kmod_hello " /proc/modules || ng "/proc/modules"
[ "$(cat /sys/module/kmod_hello/parameters/count)" = 4 ] || ng "引数"
case "$(cat /proc/kmod_hello)" in "hello sum=17 comm=cat module=kmod_hello") ;; *) ng "/proc/kmod_hello" ;; esac
# 読み込み済みのものをもう一度: EEXIST で失敗し、読み込んだものはそのまま動く (失敗の後片付けの道)
insmod "$KO" 2>/dev/null && ng "2 回目の insmod が通った"
grep -q "^hello sum=17" /proc/kmod_hello || ng "2 回目の insmod の後の /proc/kmod_hello"
rmmod kmod_hello || ng "rmmod"
! grep -q "^kmod_hello " /proc/modules || ng "rmmod の後も残る"
[ $fail = 0 ] && echo "ok"
exit $fail
