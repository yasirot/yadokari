#!/bin/sh
# tests/tz/tzcheck.c が書いた TZif を、この Linux の libc で読んで確かめる。
# 1. 1 月と 7 月の正午 (UTC) の UTC からのずれが期待どおりか
# 2. tzdata があれば、同じ規則の本物のゾーンと、2026〜2027 年の 1 時間ごとと夏時間の切り替わりの前後 1 秒で同じか
#    (glibc の date -d が要る。busybox の date では 1 だけ)
#   sh tests/tz/tzcheck.sh build/tests/tz        (WSL2 の glibc で。ydkd の busybox.img なら musl)
set -u
D=${1:-build/tests/tz}
bad=0
off() { TZ="$1" date -d "@$2" +%z; }
check() { # 名前 1 月 7 月
	a=$(off "$D/$1" 1768478400) # 2026-01-15 12:00 UTC
	b=$(off "$D/$1" 1784116800) # 2026-07-15 12:00 UTC
	if [ "$a $b" = "$2 $3" ]; then echo "ok $1: $a $b"; else echo "NG $1: $a $b (期待 $2 $3)"; bad=$((bad + 1)); fi
}
check tokyo +0900 +0900
check india +0530 +0530
check nepal +0545 +0545
check newfoundland -0330 -0230
check pacific -0800 -0700
check pacific-nodst -0800 -0800
check berlin +0100 +0200
check sydney +1100 +1000
check endofday +0000 +0100
check absolute +0200 +0300
check utc +0000 +0000

# 本物のゾーンと比べる (GNU の date と tzdata があるとき)
if date --version >/dev/null 2>&1 && [ -f /usr/share/zoneinfo/America/Los_Angeles ]; then
	for pair in pacific:America/Los_Angeles berlin:Europe/Berlin sydney:Australia/Sydney \
		newfoundland:America/St_Johns tokyo:Asia/Tokyo; do
		f=${pair%%:*} z=${pair#*:}
		n=0 diff=0
		t=1767225600 # 2026-01-01 00:00 UTC
		while [ $t -lt 1830297600 ]; do # 2028-01-01
			if [ "$(off "$D/$f" $t)" != "$(off "$z" $t)" ]; then
				diff=$((diff + 1))
				[ $diff -le 3 ] && echo "  違い $f $(date -u -d @$t +%FT%T): $(off "$D/$f" $t) / $z $(off "$z" $t)"
			fi
			n=$((n + 1))
			t=$((t + 21600)) # 6 時間ごと (date を 1 回ずつ起動するので、細かくすると遅い)
		done
		# 切り替わりの前後 1 秒: 本物のゾーンでずれが変わる時刻を 6 時間ごとの中から探して、二分探索で秒まで詰め、
		# その前後を比べる
		edges=0
		t=1767225600
		prev=$(off "$z" $t)
		while [ $t -lt 1830297600 ]; do
			t2=$((t + 21600))
			cur=$(off "$z" $t2)
			if [ "$cur" != "$prev" ]; then
				# t と t2 の間で切り替わる。秒単位で探す
				lo=$t hi=$t2
				while [ $((hi - lo)) -gt 1 ]; do
					mid=$(((lo + hi) / 2))
					if [ "$(off "$z" $mid)" = "$prev" ]; then lo=$mid; else hi=$mid; fi
				done
				for s in $lo $hi; do
					if [ "$(off "$D/$f" $s)" != "$(off "$z" $s)" ]; then
						diff=$((diff + 1))
						echo "  違い (切り替わり) $f $(date -u -d @$s +%FT%T): $(off "$D/$f" $s) / $z $(off "$z" $s)"
					fi
				done
				edges=$((edges + 1))
			fi
			prev=$cur
			t=$t2
		done
		if [ $diff -eq 0 ]; then echo "ok $f = $z ($n 点、切り替わり $edges 回)"; else echo "NG $f と $z が $diff 点違う"; bad=$((bad + 1)); fi
	done
else
	echo "(GNU の date か tzdata が無いので、本物のゾーンとは比べない)"
fi
[ $bad -eq 0 ] && echo "全部 ok" || echo "失敗 $bad"
exit $bad
