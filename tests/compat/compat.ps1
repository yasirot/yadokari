# Phase 5 の試験を LKL の中で動かす (tests/compat/all.sh)。WSL2 側は tests/compat/compat-wsl.sh。
#   tests\compat\compat.ps1 [-Tests 'gvisor python go stress'] [-Img build\compat.img] [-Side lkl] [-Quiet 1800]
# 結果は build\compat\<試験>\<Side>\ (ydkd の stderr は全部の回の分を build\compat\<Side>-err-all.txt に)。ydkd が終わったり、ログが -Quiet 秒進まなかったりしたら、ydkd を止めて
# 続きから動かし直す (gvisor は済んだテストを飛ばす。python / go / stress は最初からなので、終わった試験は外す)。
param(
	[string]$Tests = 'gvisor python go stress',
	[string]$Img = "$PSScriptRoot\..\..\build\compat.img",
	[string]$Exe = "$PSScriptRoot\..\..\build\host\ydkd.exe",
	[string]$Side = 'lkl',
	[int]$Quiet = 1800,
	[int]$Rounds = 20
)
$root = [System.IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$tolx = { param($w) '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
$allsh = & $tolx "$root\tests\compat\all.sh"
$outDir = "$root\build\compat"
New-Item -ItemType Directory -Force $outDir | Out-Null
$log = "$outDir\$Side-run.log"
$left = @($Tests -split '\s+' | Where-Object { $_ })
for ($round = 1; $round -le $Rounds -and $left.Count; $round++) {
	$a = @('--no-tty', $Img, '/usr/bin/env', '-i', 'PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin',
		'HOME=/root', 'LANG=C.UTF-8', 'TERM=dumb', '/bin/bash', $allsh, $Side) + $left
	"== 回 $round : $($left -join ' ') $(Get-Date -Format 'HH:mm:ss')" | Add-Content $log
	$p = Start-Process -FilePath $Exe -ArgumentList $a -NoNewWindow -PassThru `
		-RedirectStandardOutput "$outDir\$Side-out.txt" -RedirectStandardError "$outDir\$Side-err.txt"
	$null = $p.Handle # 終了コードを読めるように
	$lastLen = -1
	$lastChange = Get-Date
	while (-not $p.WaitForExit(10000)) {
		# 結果のディレクトリの中の更新を進みとみなす (ファイルの数と大きさ。ワイルドカードと -Recurse を一緒に
		# 使うと何も返らない)。書き込み中のファイルの大きさは NTFS のディレクトリの記録に載らない (ydkd の hostfs が
		# 開いたまま書く go.json は 30 分変わらず、進んでいる Go の試験を止めていた) ので、開いて大きさを読む
		$files = Get-ChildItem $outDir -Directory | ForEach-Object { Join-Path $_.FullName $Side } |
			Where-Object { Test-Path $_ } | ForEach-Object { Get-ChildItem -Recurse -File $_ }
		$sum = 0
		foreach ($f in @($files) + @(Get-Item "$outDir\$Side-out.txt")) {
			try {
				$s = [System.IO.File]::Open($f.FullName, 'Open', 'Read', 'ReadWrite, Delete')
				$sum += $s.Length
				$s.Dispose()
			} catch { $sum += $f.Length }
		}
		$len = "$(@($files).Count)/$sum"
		if ($len -ne $lastLen) { $lastLen = $len; $lastChange = Get-Date }
		if (((Get-Date) - $lastChange).TotalSeconds -gt $Quiet) {
			"止まった ($Quiet 秒進まない)。ydkd を止める" | Add-Content $log
			# 調べるために、止める前に ydkd の全スレッドのバックトレースを取る (MSYS2 の gdb)
			$gdb = "$(if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' })\usr\bin\gdb.exe"
			if (Test-Path $gdb) {
				$env:PATH = "$(Split-Path $gdb);$env:PATH"
				$bt = "$outDir\$Side-stall-$(Get-Date -Format 'HHmmss').txt"
				& $gdb -p $p.Id -batch -ex 'thread apply all bt 16' *> $bt
				"  バックトレース: $bt" | Add-Content $log
			}
			$p.Kill()
			break
		}
	}
	# この ydkd から生まれた ydkproc だけを止める (fork の子は ydkproc の子。ほかの ydkd のものには触らない)
	$all = @(Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'")
	$mine = @{ [int]$p.Id = 1 }
	do {
		$n = $mine.Count
		foreach ($q in $all) { if ($mine.ContainsKey([int]$q.ParentProcessId)) { $mine[[int]$q.ProcessId] = 1 } }
	} while ($mine.Count -ne $n)
	$all | Where-Object { $mine.ContainsKey([int]$_.ProcessId) } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
	Get-Content "$outDir\$Side-out.txt" | Add-Content $log
	Get-Content "$outDir\$Side-err.txt" -ErrorAction SilentlyContinue | Select-Object -Last 20 | ForEach-Object { "  (stderr) $_" } | Add-Content $log
	# ydkd と ydkproc の警告 (未対応の syscall や clone など) は回ごとに上書きされるので、全部を別のファイルにも残す
	"== 回 $round" | Add-Content "$outDir\$Side-err-all.txt"
	Get-Content "$outDir\$Side-err.txt" -ErrorAction SilentlyContinue | Add-Content "$outDir\$Side-err-all.txt"
	$out = Get-Content "$outDir\$Side-out.txt" -Raw
	if ($out -match '== 終わり') { break }
	# 終わった試験 (次の "== " が出ているもの) は外す。動いていた試験からやり直す
	"ydkd の終了コード $($p.ExitCode)" | Add-Content $log
	$started = @([regex]::Matches($out, '(?m)^== (\w+) \(') | ForEach-Object { $_.Groups[1].Value })
	if ($started.Count -gt 1) {
		$done = $started[0..($started.Count - 2)]
		$left = @($left | Where-Object { $done -notcontains $_ })
	}
	# gvisor 以外 (途中から続けられないもの) が止まったなら、その試験は飛ばす
	if ($started.Count -and $started[-1] -ne 'gvisor') {
		"$($started[-1]) は途中で止まった。飛ばす" | Add-Content $log
		$left = @($left | Where-Object { $_ -ne $started[-1] })
	}
}
"== compat.ps1 終わり $(Get-Date -Format 'HH:mm:ss')" | Add-Content $log
