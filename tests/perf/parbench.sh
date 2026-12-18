#!/bin/bash
# 並列の作業で、速さの伸び方と LKL の CPU の使用率を見る (internal/smp-plan.md のフェーズ 0)。yadokari と WSL1 で同じものを流す:
#   ydkd --no-tty イメージ /bin/bash -c "bash /mnt/c/path/to/parbench.sh /mnt/c/path/to/lua-5.4.7.tar.gz"
#   wsl -d <WSL1 のディストリ> -u root -e bash /mnt/c/path/to/parbench.sh /mnt/c/path/to/lua-5.4.7.tar.gz
# 要るもの: gcc、ar、tar、grep。データは Lua 5.4.7 のソース (www.lua.org) を /tmp に 96 個コピーしたもの。
# LKL の CPU の使用率は、LKL の /proc/stat の cpu の行 (CPU のオーナーがいない時間は steal。パッチ 0032) から出す。
# /proc/./stat で開くと ydkproc の置き換え (Windows の CPU の時間) を通らない。WSL1 では Windows 全体の値で、参考にならない。
# 測りの間は、WSL1 と yadokari を同時に動かさない (交互に流す)
TGZ=${1:?Lua のソースの tar.gz を指してください}
cd /tmp
rm -rf parbench && mkdir parbench && cd parbench
tar xzf "$TGZ" || exit 1
mkdir g
for ((i = 0; i < 96; i++)); do cp -r lua-5.4.7 g/$i; done

now() { date +%s%N; }
stat_cpu() { head -1 /proc/./stat; }
# 2 つの cpu の行 ("cpu" と 10 個の数) から、CPU が埋まっていた割合 (user + nice + system + irq + softirq) を出す
busy() {
	set -- $1 $2
	local a=("$@")
	local u=$((a[12] - a[1])) n=$((a[13] - a[2])) s=$((a[14] - a[3])) i=$((a[15] - a[4])) w=$((a[16] - a[5]))
	local q=$((a[17] - a[6])) sq=$((a[18] - a[7])) st=$((a[19] - a[8]))
	local b=$((u + n + s + q + sq)) t=$((u + n + s + i + w + q + sq + st))
	[ $t -gt 0 ] && echo "$((b * 100 / t))% ($t ticks)" || echo "-"
}
run() { # 名前 コマンド...
	local name=$1; shift
	local s0 t0 t1 s1
	s0=$(stat_cpu); t0=$(now)
	"$@" > /dev/null 2>&1
	t1=$(now); s1=$(stat_cpu)
	printf '%-24s %6d ms  LKL の CPU %s\n' "$name" $(((t1 - t0) / 1000000)) "$(busy "$s0" "$s1")"
}
dirs_of() { # ワーカーの番号 本数
	local i
	for ((i = $1; i < 96; i += $2)); do echo /tmp/parbench/g/$i; done
}
par() { # 本数 関数 (関数はワーカーの番号と本数を受け取る)
	local k
	for ((k = 0; k < $1; k++)); do "$2" $k $1 & done
	wait
}
# Lua のビルド (make の代わりに xargs -P で gcc を並列に。リンクは 1 本)
build() {
	cd /tmp/parbench/lua-5.4.7/src || return 1
	rm -f *.o *.a lua
	ls *.c | xargs -P"$1" -n1 gcc -std=gnu99 -O2 -Wall -DLUA_COMPAT_5_3 -DLUA_USE_LINUX -c || return 1
	ar rcs liblua.a $(ls *.o | grep -v -e '^lua.o$' -e '^luac.o$') && gcc -o lua lua.o liblua.a -lm -ldl
}
w_grep() { local r; for r in 1 2 3 4 5; do grep -r -c zzzqqq $(dirs_of $1 $2); done; }
w_spawn() { local i; for ((i = 0; i < 800 / $2; i++)); do /bin/true; done; }
w_tar() { local r; for r in 1 2 3; do tar cf - $(dirs_of $1 $2) | cat > /dev/null; done; }

# 温める
build 8 > /dev/null 2>&1
par 8 w_grep > /dev/null 2>&1
for rep in 1 2; do
	for j in 1 4 8; do run "build -P$j (lua)" build $j; done
	for j in 1 4 8; do run "grep -r x5 周 P$j" par $j w_grep; done
	for j in 1 4 8; do run "/bin/true 800 回 P$j" par $j w_spawn; done
	for j in 1 4 8; do run "tar | cat x3 周 P$j" par $j w_tar; done
done
