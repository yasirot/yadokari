#!/bin/bash
# Bench.java を dex にして Waydroid の /data/local/tmp に置く (Waydroid のディストリの root で。internal/android.md)。
# javac と dx は apt の openjdk-17-jdk-headless と dalvik-exchange。dx はラムダを扱えないので Bench.java は無名クラスで書く。
# 動かすのは Android の中で: lxc-attach -P /var/lib/waydroid/lxc -n waydroid -- /system/bin/sh /data/local/tmp/run.sh int|aot|jit 2
set -eu
here=$(cd "$(dirname "$0")" && pwd)
data=${WAYDROID_DATA:-$(ls -d /home/*/.local/share/waydroid/data | head -1)}
tmp=$(mktemp -d)
javac --release 8 -nowarn -d "$tmp/cls" "$here/Bench.java" 2>&1 | grep -v '^warning: \[options\]' || true
dalvik-exchange --dex --output="$tmp/bench.dex" "$tmp/cls"
install -m 644 "$tmp/bench.dex" "$data/local/tmp/bench.dex"
tr -d '\r' < "$here/run.sh" > "$data/local/tmp/run.sh"
chmod 755 "$data/local/tmp/run.sh"
rm -rf "$tmp"
echo "置きました: $data/local/tmp/bench.dex と run.sh"
