#!/bin/sh
# ydkpath (src/lx/ydkpath.c) の試験。ydkd の中で動かす (tests/lx/ydkpath-check.ps1 が呼ぶ)。
# 期待の値は WSL2 の wslpath の出力 (2026-12-10 に yadokari-build で取った)。wslpath と違うようにしたところは「違う」。
#   sh ydkpath-check.sh <hostfs の作業フォルダー (/mnt/x/...)> [ydkpath のパス]
# 作業フォルダーに、名前に Windows で使えない文字や日本語を含むファイルを作り、その -w の結果を win-names.txt に書く
# (Windows 側で本当にその名前で見えるかは ydkpath-check.ps1 が確かめる)
set -u
W=$1
P=${2:-ydkpath}
bad=0
F=$(printf '\357\200\272') # U+F03A (':' を hostfs が置き換えた文字)
Q=$(printf '\357\200\277') # U+F03F ('?')
t() { # 期待 引数...
	want=$1
	shift
	got=$("$P" "$@" 2>/dev/null)
	rc=$?
	[ $rc -ne 0 ] && got="rc=$rc"
	if [ "$got" = "$want" ]; then printf 'ok   %s -> %s\n' "$*" "$got"; else printf 'NG   %s -> %s (期待 %s)\n' "$*" "$got" "$want"; bad=$((bad + 1)); fi
}
cd /mnt/c/Windows || exit 1
# Windows から Linux へ
t /mnt/c/Users 'C:\Users'
t /mnt/c/Users 'c:/Users'
t C: 'C:'
t /mnt/c/ 'C:\'
t /mnt/c/Users -a 'C:\Users'
t foo/bar 'foo\bar'
t /mnt/c/Windows/foo/bar -a 'foo\bar'
t rc=1 '\\server\share\x'
t /mnt/c/Windows 'C:\Users\..\Windows'
t System32 'System32'
t System32 '.\System32'
t /mnt/c/x '..\x'
t /mnt/c/Windows/x -a '.\x'
t '/mnt/c/日本 語' 'C:\日本 語'
t /mnt/c/Users '\\?\C:\Users'
# 違う: U+F03A は ':' に戻す (hostfs の上の Linux の名前)。wslpath は U+F03A のまま
t /mnt/c/a:b "C:\\a${F}b"
# ドライブの /mnt/c を選ぶ (読むだけの /usr/lib/wsl/drivers でなく)
t /mnt/c/WINDOWS/system32/DriverStore/FileRepository 'C:\WINDOWS\system32\DriverStore\FileRepository'
# マウントされていないドライブ
for d in z y x w v u t s q p o n m l k h; do
	grep -q " /mnt/$d " /proc/mounts || { t rc=1 "$(echo $d | tr a-z A-Z):\\x"; break; }
done
# Linux から Windows へ
t 'C:\Users' -w /mnt/c/Users
t 'C:\' -w /mnt/c
t 'C:\' -w /mnt/c/
t 'C:\Users\' -w /mnt/c/Users/
t 'C:/Users' -m /mnt/c/Users
t 'C:\Windows' -w .
t foo -w foo
t 'C:\Windows\foo' -w -a foo
t 'C:\Windows\System32' -w ./Temp/../System32
t 'C:\nonexist\x' -w /mnt/c/nonexist/x
t rc=1 -w /home
t rc=1 -w /proc/cpuinfo
t "C:\\a${F}b${Q}c" -w '/mnt/c/a:b?c'
t . -w ''
t 'C:\Windows\System32' -w System32
t foo -w ./foo
t 'foo\bar' -w foo/bar
t 'C:\Windows' -w ../Windows
t 'C:\Windows\System32\' -w System32/
t 'C:\日本 語' -w '/mnt/c/日本 語'
t 'C:\' -w //mnt/c
ln -sfn /mnt/c/Windows /tmp/ydkpath-link
t 'C:\Windows' -w /tmp/ydkpath-link
# 違う: 途中のリンクもたどる (wslpath は \\wsl.localhost\...\tmp\winlink\System32)
t 'C:\Windows\System32' -w /tmp/ydkpath-link/System32
rm -f /tmp/ydkpath-link
# フォルダーを bind したマウント: mountinfo の root の欄を使う (大文字小文字は hostfs がその時に覚えている綴りになるので、
# 期待も mountinfo から作る)
r=$(grep ' /usr/lib/wsl/drivers ' /proc/self/mountinfo | cut -d' ' -f4)
if [ -n "$r" ]; then
	t "C:$(printf '%s' "$r" | tr / '\\')\\x" -w /usr/lib/wsl/drivers/x
fi
# 使い方の誤り
t rc=1
t rc=1 -x /mnt/c
t rc=1 -w a b
# 作業フォルダーで往復と、Windows から見た名前
cd "$W" || exit 1
: > "$W/win-names.txt"
for n in 'a:b?c' '日本 語' 'sp ace' 'x*y<z>|"q' 'back\slash'; do
	mkdir -p "$W/$n"
	w=$("$P" -w "$W/$n")
	back=$("$P" -u "$w")
	if [ "$back" = "$W/$n" ]; then printf 'ok   往復 %s\n' "$n"; else printf 'NG   往復 %s: %s -> %s\n' "$n" "$w" "$back"; bad=$((bad + 1)); fi
	printf '%s\n' "$w" >> "$W/win-names.txt"
done
# フォルダーの中の相対パス
mkdir -p "$W/sub"
cd "$W/sub" || exit 1
t "$("$P" -w "$W")\\sub\\f" -w -a f
[ $bad -eq 0 ] && echo "全部 ok" || echo "失敗 $bad"
exit $bad
