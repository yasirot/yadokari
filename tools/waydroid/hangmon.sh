#!/system/bin/sh
# Waydroid の中で、system_server の Watchdog が「半分待った」(WAITED_HALF) を出したら、グラフィックの HAL と
# SurfaceFlinger と system_server のスタックを残す (internal/history/waydroid-log.md の「JIT と AOT、system_server の固まり」の調べもの)。
# debuggerd に答えないスレッド (Windows の関数の中で止まっている) は出ないので、stackwalk.ps1 で見る。
# Waydroid の /data/local/tmp に置いて (~/.local/share/waydroid/data/local/tmp/)、Android の中で:
#   setsid nohup sh /data/local/tmp/hangmon.sh > /dev/null 2>&1 &
# 結果は /data/local/tmp/hang-<時刻>.txt。1 回取ったら終わる
out=/data/local/tmp/hang-$(date +%H%M%S).txt
logcat -c
while :; do
	if logcat -d -s Watchdog:I | grep -q WAITED_HALF; then
		{
			date
			for n in allocator@4.0 surfaceflinger composer@2.1 system_server; do
				for p in $(ps -A -o PID,NAME | grep "$n" | awk '{print $1}'); do
					echo "===== $n pid $p"
					ls /proc/$p/task | tr '\n' ' '
					echo
					timeout 30 debuggerd -b $p 2>&1
				done
			done
		} > "$out" 2>&1
		exit 0
	fi
	sleep 2
done
