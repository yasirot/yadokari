#!/bin/bash
# posix_spawn / vfork を使うものと、bash の fork を続けて動かす (internal/history/perf-log.md の「vfork / posix_spawn を親のプロセスの中で」)。
# 「名前 X µs/回」の形で出す。WSL1 / WSL2 / yadokari で同じものを動かして比べる (YDK_NOVFORK=1 の ydkd は前の形)。
# Go (go build) と gcc が要る (ff.img)。root で動かす:
#   ydkd ff.img /usr/bin/bash /mnt/c/path/to/yadokari/tests/perf/spawnbench.sh
P=$(cd "$(dirname "$0")" && pwd)
ROOT=$P/../..
cd /tmp
[ -x /tmp/goexec ] || (cp "$P/goexec.go" /tmp/goexec.go && GOCACHE=/tmp/gocache GOPATH=/root/go go build -o /tmp/goexec /tmp/goexec.go) ||
	echo "go build に失敗"
gcc -O2 -pthread -o /tmp/vforktest "$ROOT/tests/linux/vforktest.c" 2>/dev/null
/tmp/vforktest 100 | grep -E '^(NG|posix)'
/tmp/goexec 100 | grep -E '^(NG|go)'
python3 -c '
import subprocess, time
n = 50
t = time.time()
for i in range(n):
    subprocess.run(["/bin/true"])
print("python subprocess.run   %d µs/回" % ((time.time() - t) / n * 1e6))
try:
    subprocess.run(["/nonexistent/x"])
    print("NG python 無いパス")
except FileNotFoundError:
    pass
'
t0=$(date +%s%N); dash -c 'i=0; while [ $i -lt 50 ]; do /bin/true; i=$((i+1)); done'; t1=$(date +%s%N)
echo "dash から /bin/true   $(( (t1 - t0) / 50000 )) µs/回"
echo 'int main(void){return 0;}' > /tmp/h.c
gcc -c -o /tmp/h.o /tmp/h.c
t0=$(date +%s%N); for i in $(seq 10); do gcc -c -o /tmp/h.o /tmp/h.c; done; t1=$(date +%s%N)
echo "gcc -c hello.c  $(( (t1 - t0) / 10000 )) µs/回"
t0=$(date +%s%N); for i in $(seq 10); do gcc -o /tmp/h /tmp/h.c; done; t1=$(date +%s%N)
echo "gcc hello.c (リンクまで)  $(( (t1 - t0) / 10000 )) µs/回"
t0=$(date +%s%N); for ((i = 0; i < 50; i++)); do /bin/true; done; t1=$(date +%s%N)
echo "bash から /bin/true (fork)  $(( (t1 - t0) / 50000 )) µs/回"
