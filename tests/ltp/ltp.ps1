# LTP を LKL で動かす (Phase 4g)。先に tests/ltp/build-ltp.sh で build/ltp.tar を作っておく。
#   tests/ltp/ltp.ps1 [-Runtest syscalls] [-Filter 正規表現] [-Out 結果のファイル] [-Img イメージ]
# 結果は build/ltp-results/<runtest>.txt (と .log)。ydkd が落ちたら、落ちたテストを CRASH として残して続きから
# やり直す (tests/ltp/run.sh は結果のファイルに載っている名前を飛ばす)。
# 回帰テスト: -Runtest に tests/ltp/regress (通るものの一覧) を渡す (-Runtest はファイルのパスでもよい)
param(
	[string]$Runtest = 'syscalls',
	[string]$Filter = '.',
	[string]$Out = '',
	[string]$Img = "$PSScriptRoot\..\..\build\ubuntu.img",
	[string]$Exe = "$PSScriptRoot\..\..\build\host\ydkd.exe",
	[int]$Limit = 120,
	# ファイルシステムを作るテスト (.needs_device) に渡す空のディスクのイメージ (無ければ 1GB で作る)。ydkd に --disk で
	# 付け (/dev/vdb)、LTP_DEV にする。無ければ LTP がループデバイス (/dev/loop*) を使う
	[string]$Dev = ''
)
if ($Dev) {
	$Dev = [System.IO.Path]::GetFullPath($Dev)
	if (-not (Test-Path $Dev)) {
		$f = [System.IO.File]::Create($Dev)
		$f.SetLength(1GB)
		$f.Close()
	}
}
$root = [System.IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$tolx = { param($w) '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
New-Item -ItemType Directory -Force "$root\build\ltp-results" | Out-Null
if (Test-Path $Runtest) {
	$list = & $tolx ([System.IO.Path]::GetFullPath($Runtest))
	$base = [System.IO.Path]::GetFileName($Runtest)
} else {
	$list = "/opt/ltp/runtest/$Runtest"
	$base = $Runtest
}
if (-not $Out) { $Out = "$root\build\ltp-results\$base.txt" }
$outx = & $tolx ([System.IO.Path]::GetFullPath($Out))
$run = & $tolx "$root\tests\ltp\run.sh"
$tmp = [System.IO.Path]::GetTempPath()
for ($round = 1; $round -le 50; $round++) {
	$args = if ($Dev) { @('--no-tty', '--disk', "`"$Dev`"", $Img, '/usr/bin/bash', $run, $list, $outx, "`"$Filter`"", $Limit, '/dev/vdb') }
		else { @('--no-tty', $Img, '/usr/bin/bash', $run, $list, $outx, "`"$Filter`"", $Limit) }
	$p = Start-Process -FilePath $Exe -ArgumentList $args -NoNewWindow -PassThru `
		-RedirectStandardOutput "$tmp\ltp-out.txt" -RedirectStandardError "$tmp\ltp-err.txt"
	# 1 つのテストの時間切れ (run.sh の timeout) より長く何も進まなければ止まったとみなす
	$last = 0
	$lastChange = Get-Date
	while (-not $p.WaitForExit(5000)) {
		# 進んだかは大きさで見る。run.sh が書いている間も読めるよう、書き込みと削除を許して開く
		$n = $last
		try {
			$fs = [System.IO.File]::Open($Out, 'Open', 'Read', [System.IO.FileShare]'ReadWrite, Delete')
			try { $n = $fs.Length } finally { $fs.Close() }
		} catch {}
		if ($n -ne $last) { $last = $n; $lastChange = Get-Date }
		if (((Get-Date) - $lastChange).TotalSeconds -gt $Limit + 60) {
			"止まった (結果は $n バイト)。ydkd を止めてやり直す"
			$p.Kill()
			break
		}
	}
	# この ydkd から生まれた ydkproc だけを止める (fork の子は ydkproc の子。並行して動くほかの ydkd のものには触らない)
	$all = @(Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'")
	$mine = @{ [int]$p.Id = 1 }
	do {
		$n = $mine.Count
		foreach ($q in $all) { if ($mine.ContainsKey([int]$q.ParentProcessId)) { $mine[[int]$q.ProcessId] = 1 } }
	} while ($mine.Count -ne $n)
	$all | Where-Object { $mine.ContainsKey([int]$_.ProcessId) } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
	$done = Select-String -Path "$tmp\ltp-out.txt" -Pattern '^完了' -Quiet
	if ($done) { Get-Content "$tmp\ltp-out.txt" | Select-String '^完了'; break }
	$crash = (Get-Content "$Out.cur" -ErrorAction SilentlyContinue | Select-Object -First 1)
	"ydkd が終わった (終了コード $($p.ExitCode))。動かしていたもの: $crash。続きから"
	Get-Content "$tmp\ltp-err.txt" -ErrorAction SilentlyContinue | Select-Object -Last 5 | ForEach-Object { "  (stderr) $_" }
}
