# hostfs のフォルダの名前とハンドルの使い回し (patches/lkl/0042、src/boot/hostfs.c の ro_cache) の回帰の試験。
# 使い回しを長くしすぎると、使用中のもの (マウント、開いているファイル、overlayfs の下の層) を無効にしたり、別のファイルの
# 中身を返したり、Windows のプログラムの邪魔をしたりする。
#   pwsh tests\hostfs-cache-check.ps1 -Image build\ubuntu-test.img [-Bin build\host] [-Gpu] [-Busybox build\busybox.img]
# ydk.conf とディストリは使わない。イメージは作業用のフォルダ (既定は %TEMP% の下) に写して使い、終わったら消す。
# -Gpu: /usr/lib/wsl/lib (hostfs の上の overlayfs) の nvidia-smi も見る
# -Busybox: 静的な /bin/busybox の入ったイメージ。渡すと、Windows のフォルダを / にして /proc と /dev が残るかも見る
param([Parameter(Mandatory)] [string]$Image, [string]$Bin, [switch]$Gpu, [string]$Busybox)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$ydkd = Join-Path $bin 'ydkd.exe'
$fail = 0
function Check($ok, $what) {
	if ($ok) { "ok   $what" } else { "FAIL $what"; $script:fail++ }
}
function Lin($w) { '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }

$work = Join-Path ([IO.Path]::GetTempPath()) "ydk-hostfs-cache-$PID"
$w = Join-Path $work 'w'
New-Item -ItemType Directory -Force $w | Out-Null
$job = $null
try {
	Copy-Item (Resolve-Path $Image).Path "$work\t.img"
	New-Item -ItemType Directory "$w\cs", "$w\wd\sub", "$w\e\in", "$w\r\in" | Out-Null
	fsutil.exe file setCaseSensitiveInfo "$w\cs" enable | Out-Null
	$cs = $LASTEXITCODE -eq 0
	if ($cs) {
		[IO.File]::WriteAllText("$w\cs\Name", "UPPER`n")
		[IO.File]::WriteAllText("$w\cs\name", "lower`n")
	}
	[IO.File]::WriteAllText("$w\wd\sub\file", "x`n")
	[IO.File]::WriteAllText("$w\e\in\x", "x`n")
	[IO.File]::WriteAllText("$w\r\in\x", "old`n")
	$data = [byte[]]::new(5000123)
	[Random]::new(7).NextBytes($data)
	[IO.File]::WriteAllBytes("$w\data.bin", $data)
	$hash = (Get-FileHash "$w\data.bin").Hash.ToLower()

	# Windows 側の操作。Linux が req_* を作ると動く。req_win の後は、Linux が hostfs に触らない間 (ハンドルの期限は次の操作を
	# 待たずに切れるはず) に試すので、待ってから動かす
	$job = Start-ThreadJob -ArgumentList $w -ScriptBlock {
		param($w)
		$end = (Get-Date).AddSeconds(120)
		$new = $win = $ren = $false
		while ((Get-Date) -lt $end -and -not ($new -and $win -and $ren)) {
			if (-not $new -and [IO.File]::Exists("$w\req_new")) { $new = $true; [IO.File]::WriteAllText("$w\new", 'x') }
			if (-not $ren -and [IO.File]::Exists("$w\req_ren")) {
				$ren = $true
				[IO.Directory]::Move("$w\e", "$w\e2")
				[IO.Directory]::Delete("$w\r", $true)
				[IO.Directory]::CreateDirectory("$w\r\in") | Out-Null
				[IO.File]::WriteAllText("$w\r\in\y", "new`n")
				[IO.File]::WriteAllText("$w\ack_ren", 'x')
			}
			if (-not $win -and [IO.File]::Exists("$w\req_win")) {
				$win = $true
				Start-Sleep 2
				$o = @()
				try { [IO.File]::Open("$w\wd\sub\file", 'Open', 'ReadWrite', 'None').Close(); $o += 'excl=ok' } catch { $o += 'excl=ng' }
				try { [IO.Directory]::Move("$w\wd\sub", "$w\wd\sub2"); $o += 'move=ok' } catch { $o += 'move=ng' }
				try { [IO.Directory]::Move("$w\wd", "$w\wd2"); $o += 'moveup=ok' } catch { $o += 'moveup=ng' }
				[IO.File]::WriteAllText("$w\win_result", ($o -join ' ') + "`n")
			}
			Start-Sleep -Milliseconds 5
		}
	}

	# 1 行に 1 つ、「名前=値」で答える
	$sh = @'
W=@W@; cd /
mkdir $W/mp; mount -t tmpfs none $W/mp; mkdir $W/mp 2>/dev/null
echo "mount_mkdir=$(grep -c "$W/mp " /proc/mounts)"
sleep 0.7; ls $W/mp >/dev/null; echo "mount_later=$(grep -c "$W/mp " /proc/mounts)"
umount $W/mp 2>/dev/null
echo data > $W/f; exec 3<$W/f; sleep 0.7; stat $W/f >/dev/null
echo "fd_link=$(readlink /proc/self/fd/3)"; echo "fd_reopen=$(cat /proc/self/fd/3 2>&1)"; exec 3<&-
echo data > $W/g; exec 3<$W/g; echo more >> $W/g; echo "fd_creat=$(cat /proc/self/fd/3 2>&1 | head -1)"; exec 3<&-
stat $W/Foo >/dev/null 2>&1; touch $W/foo; echo "case_new=$(stat -c ok $W/Foo 2>&1)"
mkdir $W/d; sleep 0.6; a=$(stat -c %y $W/d); sleep 0.05; touch $W/d/a; b=$(stat -c %y $W/d)
[ "$a" = "$b" ] && echo "dir_mtime=stale" || echo "dir_mtime=ok"
cp /bin/sleep $W/mysleep; $W/mysleep 2 & p=$!; sleep 1; stat $W/mysleep >/dev/null; echo "exe=$(readlink /proc/$p/exe)"; wait $p
stat $W/new >/dev/null 2>&1; : > $W/req_new; while [ ! -e $W/new ]; do sleep 0.01; done
echo "win_new_ms=$(( ($(date +%s%N) - $(date -r $W/new +%s%N)) / 1000000 ))"
[ -e $W/cs/Name ] && echo "case_read=$(cat $W/cs/Name) $(cat $W/cs/name)" && cat $W/cs/Name >/dev/null &&
	echo "case_ino=$([ "$(stat -c %i $W/cs/Name)" != "$(stat -c %i $W/cs/name)" ] && echo ok || echo same)"
for bs in 4096 65536 100000 1048576 3000001; do
	echo "data_$bs=$(dd if=$W/data.bin bs=$bs 2>/dev/null | sha256sum | cut -d' ' -f1)"; done
if [ @GPU@ = 1 ]; then
	nvidia-smi -L >/dev/null 2>&1; sleep 1; echo "smi=$(nvidia-smi -L 2>&1 | head -1)"; fi
cat $W/e/in/x $W/r/in/x >/dev/null; ls $W/e/in $W/r/in >/dev/null; sleep 0.6; : > $W/req_ren
# 開くと Windows が名前を変えられないので、名前を引くだけにして途中のフォルダを覚えさせ続ける
while [ ! -e $W/ack_ren ]; do [ -e $W/e/in/x ]; [ -e $W/r/in/x ]; done
echo "ren_old=$(cat $W/e/in/x 2>&1 | grep -c 'No such file')$([ -e $W/e/in ] && echo stale)$([ -e $W/e ] && echo stale)"; echo "ren_new=$(cat $W/e2/in/x 2>&1)"
echo "recreate=$(ls $W/r/in | tr '\n' ' ')$(cat $W/r/in/y 2>&1)$([ -e $W/r/in/x ] && echo stale)"
mkdir -p $W/k/in; echo k > $W/k/in/x; cat $W/k/in/x >/dev/null; mv $W/k $W/k2
echo "lin_mv=$(cat $W/k2/in/x 2>&1)$([ -e $W/k/in/x ] && echo stale)$([ -e $W/k ] && echo stale)"
stat $W/k2/in >/dev/null; rm -r $W/K2/in; echo "lin_rm=$([ -e $W/k2/in ] && echo stale)$(mkdir $W/k2/in 2>&1)$(mkdir $W/k2/in 2>&1 | grep -c 'File exists')"
sleep 0.5; : > $W/req_win; ls $W/wd $W/wd/sub >/dev/null; cat $W/wd/sub/file >/dev/null; stat $W/wd/sub >/dev/null; sleep 4; echo "win=$(cat $W/win_result 2>&1)"
'@ -replace "`r", '' -replace '@W@', (Lin $w) -replace '@GPU@', [int][bool]$Gpu
	$out = $sh | & $ydkd --no-tty "$work\t.img" /bin/sh -s 2>$null
	$r = @{}
	foreach ($l in $out) { if ("$l" -match '^(\w+)=(.*)$') { $r[$Matches[1]] = $Matches[2] } }
	$lw = Lin $w

	Check ($r.mount_mkdir -eq '1') "hostfs の上のマウントが、同じ場所への mkdir で外れない ($($r.mount_mkdir))"
	Check ($r.mount_later -eq '1') "hostfs の上のマウントが、後で名前を引いても外れない ($($r.mount_later))"
	Check ($r.fd_link -eq "$lw/f") "開いているファイルが (deleted) にならない ($($r.fd_link))"
	Check ($r.fd_reopen -eq 'data') "/proc/self/fd から開き直せる ($($r.fd_reopen))"
	Check ($r.fd_creat -eq 'data') "O_CREAT で開いた後も /proc/self/fd から開き直せる ($($r.fd_creat))"
	Check ($r.exe -eq "$lw/mysleep") "動いているプログラムの /proc/PID/exe ($($r.exe))"
	Check ($r.case_new -eq 'ok') "Foo を探した後に作った foo が Foo で見える ($($r.case_new))"
	Check ($r.dir_mtime -eq 'ok') "中にファイルを作ると、フォルダの更新日時がすぐ変わる ($($r.dir_mtime))"
	# 「無い」は使い回さないので、すぐ見える (使い回していたころは 260〜640ms)
	Check ($r.win_new_ms -and [int]$r.win_new_ms -lt 150) "探した後に Windows が作ったファイルが見えるまで ($($r.win_new_ms) ms)"
	if ($cs) {
		Check ($r.case_read -eq 'UPPER lower') "大文字と小文字を区別するフォルダで Name と name を続けて読む ($($r.case_read))"
		Check ($r.case_ino -eq 'ok') "同じく stat の i ノード番号が違う ($($r.case_ino))"
	} else { 'skip 大文字と小文字を区別するフォルダを作れない (fsutil)' }
	foreach ($k in 4096, 65536, 100000, 1048576, 3000001) { Check ($r."data_$k" -eq $hash) "$k バイトずつ読んだ中身" }
	Check ($r.win -match 'excl=ok') "Linux が読み終えたファイルを Windows が排他で開ける ($($r.win))"
	Check ($r.win -match 'move=ok') "その上のフォルダの名前を Windows が変えられる ($($r.win))"
	Check ($r.win -match 'moveup=ok') "もう 1 つ上のフォルダの名前も Windows が変えられる ($($r.win))"
	Check ($r.ren_old -eq '1') "Windows がフォルダの名前を変えると、前の名前の下はすぐ無くなる ($($r.ren_old))"
	Check ($r.ren_new -eq 'x') "新しい名前の下はすぐ読める ($($r.ren_new))"
	Check ($r.recreate -eq 'y new') "Windows が消して作り直したフォルダの中身がすぐ見える ($($r.recreate))"
	Check ($r.lin_mv -eq 'k') "Linux でフォルダの名前を変えた後 ($($r.lin_mv))"
	Check ($r.lin_rm -eq '1') "大文字と小文字の違う名前で消した後と、作り直し、EEXIST ($($r.lin_rm))"
	if ($Gpu) { Check ($r.smi -match 'GPU 0') "nvidia-smi を 1 秒おいて 2 回 ($($r.smi))" }

	if ($Busybox) {
		Copy-Item (Resolve-Path $Busybox).Path "$work\b.img"
		"cp /bin/busybox $lw/busybox" | & $ydkd --no-tty --no-gpu "$work\b.img" /bin/busybox sh -s 2>$null
		foreach ($d in 'bin', 'proc', 'sys', 'dev', 'tmp', 'etc', 'run', 'mnt', 'usr', 'root') { New-Item -ItemType Directory -Force "$w\root\$d" | Out-Null }
		Copy-Item "$w\busybox" "$w\root\bin\busybox"
		$rs = 'B=/bin/busybox; n=$($B ls /dev | $B wc -l); $B sleep 1; $B cat /proc/uptime >/dev/null && [ $n -gt 5 ] && [ $($B ls /dev | $B wc -l) = $n ] && echo rootok'
		$o = $rs | & $ydkd --no-tty --no-gpu "$w\root" /bin/busybox sh -s 2>$null | Out-String
		Check ($o -match 'rootok') "Windows のフォルダを / にして、1 秒後も /proc と /dev がある"
	}
} finally {
	if ($job) { Stop-Job $job; Remove-Job $job -Force }
	Remove-Item $work -Recurse -Force -Confirm:$false -ErrorAction SilentlyContinue
}
if ($fail) { "$fail 件の失敗"; exit 1 }
'全部通った'
