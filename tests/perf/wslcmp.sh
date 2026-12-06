#!/bin/bash
# WSL1 / WSL2 と yadokari で同じものを測る (internal/perf.md の「WSL1 との比べ」)。root で動かす:
#   ydkd ff.img /usr/bin/bash /mnt/c/path/to/yadokari/tests/perf/wslcmp.sh
#   wsl -d ubuntu-wsl1 -u root -- bash /mnt/c/path/to/yadokari/tests/perf/wslcmp.sh
# 小さな測り (mb、rt、thrtime) と実際の作業 (wl.sh、exec)。yadokari は起動のたびに LKL のキャッシュが空で、ff.img の
# Windows のキャッシュも押し出されやすいので、同じ起動の中で一度流して温めてから測る。比べるときは Defender の
# リアルタイム保護の状態をそろえる (保護があるとプロセスの作成が数 ms 遅い)
P=$(cd "$(dirname "$0")" && pwd)
cd /tmp
# 環境変数 WL_COMMON: 両側にある同じファイルの一覧 (wl.sh が tar、grep、stat に使う。cmp-run.ps1 の -Common)
rm -f /tmp/wl-common.txt
[ -n "${WL_COMMON:-}" ] && [ -f "$WL_COMMON" ] && tr -d '\r' < "$WL_COMMON" > /tmp/wl-common.txt
gcc -O2 -fPIC -shared -o /tmp/libmbtls.so "$P/mbtls.c" &&
	gcc -O2 -o /tmp/mb "$P/mb.c" -L/tmp -lmbtls -Wl,-rpath,/tmp -lpthread || exit 1
gcc -O2 -o /tmp/rt "$P/rt.c" || exit 1
gcc -O2 -pthread -o /tmp/thrtime "$P/thrtime.c" || exit 1

exec_items() {
	local t0 t1 t2 i
	t0=$(date +%s%N); for ((i = 0; i < 30; i++)); do /bin/true; done; t1=$(date +%s%N)
	for ((i = 30; i < 300; i++)); do /bin/true; done; t2=$(date +%s%N)
	echo "bash /bin/true 最初の30回   $(( (t1 - t0) / 30000 )) µs/回"
	echo "bash /bin/true 続き         $(( (t2 - t1) / 270000 )) µs/回"
	t0=$(date +%s%N); for i in $(seq 20); do python3 -c pass; done; t1=$(date +%s%N)
	echo "python3 -c pass  $(( (t1 - t0) / 20000 )) µs/回"
	t0=$(date +%s%N); for i in $(seq 20); do perl -e 1; done; t1=$(date +%s%N)
	echo "perl -e 1        $(( (t1 - t0) / 20000 )) µs/回"
	t0=$(date +%s%N); for i in $(seq 20); do bash -c :; done; t1=$(date +%s%N)
	echo "bash -c :        $(( (t1 - t0) / 20000 )) µs/回"
	echo 'int main(void){return 0;}' > /tmp/h.c
	t0=$(date +%s%N); for i in $(seq 10); do gcc -c -o /tmp/h.o /tmp/h.c; done; t1=$(date +%s%N)
	echo "gcc -c hello.c  $(( (t1 - t0) / 10000 )) µs/回"
	t0=$(date +%s%N); for i in $(seq 10); do gcc -o /tmp/h /tmp/h.c; done; t1=$(date +%s%N)
	echo "gcc hello.c (リンクまで)  $(( (t1 - t0) / 10000 )) µs/回"
}

# 温める
bash "$P/wl.sh" > /dev/null 2>&1
exec_items > /dev/null 2>&1
echo '=== mb'
/tmp/mb 2>&1
echo '=== rt'
/tmp/rt 2>&1
echo '=== thrtime'
/tmp/thrtime 500 > /dev/null
/tmp/thrtime 2000
echo '=== wl'
bash "$P/wl.sh"
echo '=== exec'
exec_items
