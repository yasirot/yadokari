#!/usr/bin/bash
# hostfs (Windows のドライブ、/mnt/c など) の確認 (Phase 4b)。
# 使い方: hostfstest.sh ディレクトリ
#   ディレクトリは /mnt/<ドライブ>/... の空のディレクトリに、Windows 側で hello.txt ("hello from windows")
#   と sub/日本語.txt ("nihongo") を置いたもの (tests/phase1-smoke.ps1 が %TEMP% の下に用意し、終わったら
#   後の確認をする)。NTFS の上で使う (FAT / exFAT にはシンボリックリンク、ハードリンク、POSIX の削除が無い)
# NG の項目と最後の集計を出し、NG の数を終了コードにする
D=$1
cd "$D" || exit 100
fails=0
n=0
check() {
	n=$((n + 1))
	local what=$1
	shift
	if "$@" >/dev/null 2>&1; then
		:
	else
		echo "NG   $what"
		fails=$((fails + 1))
	fi
}
eq() { [ "$1" = "$2" ]; }

drive=${D#/mnt/}
drive=${drive%%/*}
check "マウント (/proc/mounts に /mnt/$drive の hostfs)" grep -q " /mnt/$drive hostfs " /proc/mounts
check "Windows で作ったファイルを読む" eq "$(tr -d '\r' < hello.txt)" "hello from windows"
check "日本語の名前の一覧と読み込み" eq "$(cd sub && echo *):$(tr -d '\r' < sub/日本語.txt)" "日本語.txt:nihongo"

echo 'from linux' > new.txt
check "作成と読み込み" eq "$(cat new.txt)" "from linux"
echo more >> new.txt
check "追記" eq "$(tail -1 new.txt):$(wc -l < new.txt)" "more:2"
check "大きさ" eq "$(stat -c %s new.txt)" 16
: > new.txt
check "切り詰め (O_TRUNC)" eq "$(stat -c %s new.txt)" 0

mkdir d1 && echo x > d1/f && mv d1 d2
check "mkdir と、中身のあるディレクトリの mv" eq "$(cat d2/f)" x
rm d2/f && rmdir d2
check "rm と rmdir" eval '[ ! -e d2 ]'
check "空でないディレクトリの rmdir は ENOTEMPTY" eval 'mkdir d3 && touch d3/f && ! rmdir d3 2>/dev/null && rm -r d3'

ln -s hello.txt link
check "シンボリックリンク (readlink と、たどって読む)" eq "$(readlink link):$(tr -d '\r' < link)" "hello.txt:hello from windows"
check "シンボリックリンクの lstat" eq "$(stat -c %F link)" "symbolic link"
ln -s /etc/hostname abslink
check "Linux の絶対パスへのリンク" eq "$(readlink abslink):$(cat abslink)" "/etc/hostname:$(cat /etc/hostname)"
rm link abslink

echo f > hl1 && ln hl1 hl2
check "ハードリンク (リンク数 2、同じ inode)" eq "$(stat -c %h hl1):$(stat -c %i hl1)" "2:$(stat -c %i hl2)"
rm hl1 hl2

echo keep > open.txt
exec 3< open.txt
rm open.txt
check "開いたまま消す (名前はすぐ消え、読める)" eq "$([ -e open.txt ] && echo exists):$(cat <&3)" ":keep"
exec 3<&-

echo old > tgt.txt
echo new > src.txt
exec 4< tgt.txt
mv src.txt tgt.txt
check "開いたファイルの上への mv" eq "$(cat tgt.txt):$(cat <&4)" "new:old"
exec 4<&-
rm tgt.txt

# 時刻は UTC で読ませる (ydkd は /etc/localtime を Windows のタイムゾーンにする)。FAT / exFAT は2秒単位なので偶数秒にする
TZ=UTC0 touch -d '2020-01-02 03:04:06' new.txt
check "touch -d (mtime)" eq "$(stat -c %Y new.txt)" 1577934246
# 見えるモードは 0777 (読み取り専用なら 0555) から umask (ydk.conf の automount。既定 077) を引いたもの
base=$(stat -c %a new.txt)
chmod 444 new.txt
check "chmod 444 (読み取り専用)" eq "$(stat -c %a new.txt)" "$(printf %o $((0$base & 0555)))"
check "読み取り専用のファイルには書けない" eval '! (echo x > new.txt) 2>/dev/null'
chmod 644 new.txt
check "chmod 644 (読み取り専用を外す)" eq "$(stat -c %a new.txt)" "$base"
rm new.txt

echo colon > 'a:b?*.txt'
check "Windows で使えない文字の名前" eq "$(ls | grep -c 'a:b?\*\.txt'):$(cat 'a:b?*.txt')" "1:colon"
rm 'a:b?*.txt'

cp /usr/bin/bash ./bash2
check "動的リンクのプログラムを実行 (ld.so と mmap)" eq "$(./bash2 -c 'echo $((6*7))')" 42
printf '#!/bin/sh\necho shebang\n' > s.sh && chmod +x s.sh
check "#! のスクリプトを実行" eq "$(./s.sh)" shebang
rm bash2 s.sh

dd if=/dev/urandom of=/tmp/rnd bs=1M count=8 2>/dev/null
cp /tmp/rnd big
check "8MB の書き込みと読み込み (md5 が一致)" eq "$(md5sum < big)" "$(md5sum < /tmp/rnd)"
check "seek して途中を読む" eq "$(dd if=big bs=4096 skip=1000 count=1 2>/dev/null | md5sum)" \
	"$(dd if=/tmp/rnd bs=4096 skip=1000 count=1 2>/dev/null | md5sum)"
rm big /tmp/rnd

mkdir many && (cd many && for i in $(seq 1 1000); do : > f$i; done)
check "1000 個のファイルの一覧 (getdents を何度かに分けて読む)" eq "$(ls many | wc -l):$(ls -a many | head -2 | tr '\n' ' ')" "1000:. .. "
# 引数 1000 個の execve (ydkproc が argv を固定長の配列に積んでいて、256 個を超えると落ちていた)
check "rm many/f* (引数 1000 個) と rmdir" eval 'rm many/f* && rmdir many'
check "df" eval "df /mnt/$drive | grep -q /mnt/$drive"

# Windows 側で確かめるもの (smoke テストが読む)
echo 'linux 側で作った' > 漢字.txt

echo "hostfs: $n 項目、NG $fails"
exit $fails
