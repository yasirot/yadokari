#!/bin/bash
# dumpable とユーザー名前空間 (patches/lkl/0026)。root で動かす。WSL2 でも同じ結果になるもの:
#   bash tests/linux/dumpable.sh /path/to/tests/linux
# 1. どこかで uid を下げた後でも、exec した root と nobody は dumpable 1、nobody の /proc/self の持ち主は nobody
# 2. exec せずに uid を下げたプロセスは dumpable 0 で /proc の持ち主は root、下げた先の uid からも ptrace できない
# 3. nobody が setuid root のプログラムを動かすと dumpable 0 (/usr/local/bin に置いて消す)
# 4. nobody が exec した自分の子は ptrace できる (WSL2 は Yama の ptrace_scope が 1 で、親子でないものはできない)
# 5. nobody の unshare -rn の中で tc、iptables、nft が通る (rootless のコンテナが自分のネットワークを作る形)
# 6. nobody の unshare -r の中で、dumpable 0 にした子の /proc/子/ns/mnt を親が開ける (runc)。読めないプログラムを exec した子は開けない
# 7. newuidmap (uidmap パッケージ) があれば、nobody が自分の uid を写せる (rootless の Docker や Podman の形)
D=${1:-$(dirname "$0")}
T=$(mktemp -d /tmp/dumpable.XXXX)
chmod 755 "$T"
gcc -O1 -o "$T/dumpable" "$D/dumpable.c" || exit 1
fails=0
check() { if eval "$2"; then echo "ok   $1"; else echo "NG   $1"; fails=$((fails + 1)); fi; }
NB="setpriv --reuid=65534 --regid=65534 --clear-groups"
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

r=$("$T/dumpable" drop 65534)
check "exec せずに uid を下げると dumpable 0、持ち主は root ($r)" '[[ $r == *"dumpable=0 uid_map_owner=0 status_owner=0"* ]]'
r=$("$T/dumpable" show)
check "その後に exec した root は dumpable 1 ($r)" '[[ $r == *"dumpable=1"* ]]'
r=$($NB "$T/dumpable" show)
check "exec した nobody は dumpable 1、持ち主は nobody ($r)" '[[ $r == *"dumpable=1 uid_map_owner=65534 status_owner=65534"* ]]'

exec 3< <("$T/dumpable" victim 65534)
read -r vp <&3
r=$($NB "$T/dumpable" tracer "$vp")
check "uid を下げただけのプロセスは、下げた先の uid から ptrace できない ($r)" '[[ $r == "attach: Operation not permitted" ]]'
kill "$vp" 2>/dev/null
wait 2>/dev/null
exec 3<&-

r=$($NB "$T/dumpable" child)
check "nobody は exec した自分の子を ptrace できる ($r)" '[[ $r == "attach: ok" ]]'

S=/usr/local/bin/ydk-dumpable-suid
cp "$T/dumpable" "$S" && chown root:root "$S" && chmod 4755 "$S"
r=$($NB "$S" show)
rm -f "$S"
check "nobody が動かした setuid root のプログラムは dumpable 0 ($r)" '[[ $r == *"euid=0 dumpable=0"* ]]'

# qdisc は yadokari の LKL にもある fq (netem は入っていない)。nft コマンドが無ければ iptables と tc だけ
if command -v nft >/dev/null; then want="tc iptables nft "; else want="tc iptables "; echo "note nft コマンドが無い"; fi
r=$($NB unshare -rn sh -c 'ip link set lo up; tc qdisc add dev lo root fq && echo tc; iptables -A INPUT -j ACCEPT && echo iptables; ! command -v nft >/dev/null || { nft add table ip t && echo nft; }' 2>&1 | tr '\n' ' ')
check "nobody の unshare -rn の中で ${want% }($r)" '[[ $r == "$want" ]]'

# mm->user_ns は exec した名前空間 (読めないプログラムは、持ち主を写している親の名前空間まで上る。Linux の would_dump)
r=$($NB unshare -r "$T/dumpable" nsopen)
check "nobody の unshare -r の中で、dumpable 0 の子の ns/mnt を開く ($r)" '[[ $r == "nsopen: ok" ]]'
X=/usr/local/bin/ydk-dumpable-noread
cp "$T/dumpable" "$X" && chown root:root "$X" && chmod 711 "$X"
r=$($NB unshare -r "$T/dumpable" nsopen "$X")
rm -f "$X"
check "読めないプログラムを exec した子の ns/mnt は開けない ($r)" '[[ $r == "nsopen: Permission denied" ]]'

if command -v newuidmap >/dev/null; then
	$NB unshare -U sleep 20 &
	up=$!
	sleep 0.5
	r=$($NB newuidmap "$up" 0 65534 1 2>&1 && cat /proc/$up/uid_map | tr -s ' ')
	kill "$up" 2>/dev/null
	check "nobody が newuidmap で自分の uid を写す ($r)" '[[ $r == *"0 65534 1"* ]]'
else
	echo "note newuidmap が無い (uidmap パッケージ)"
fi
rm -rf "$T"
echo "NG: $fails"
exit $((fails != 0))
