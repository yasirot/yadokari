# Waydroid (ydkd/ydkproc) を動かす間、ホストのメモリを見張り、危なくなったら ydkd と ydkproc を強制終了する (試すときの
# 安全策。2026-12-01 に GPU の道の Waydroid がホストの commit を使い切って画面が止まった。internal/history/waydroid-log.md の「ホストの commit を使い切った件」)
#   Start-Process pwsh -ArgumentList '-File','tools\waydroid\watchdog.ps1','-Out','<log>' -WindowStyle Hidden
#   止めるときは <log>.stop を作る。1 行に commit、空き、プール、ydkproc の数と Private の合計、ydkd、GPU の専用と共有、
#   GPU の専用の多い ydkproc (g<winpid>)、Private の多いプロセスを出す
# GPU の専用の値は性能カウンター (GPU Process Memory の Dedicated Usage) で、共有の資源を開き直すと実際より大きくなる
# (exp/gpushare.c)。止める判断には使っていない
param(
	[Parameter(Mandatory)][string]$Out,
	[double]$KillCommitGB = 0,     # 0 なら 起動時の commit + 30GB と 上限の 55% の小さい方
	[int]$MinAvailMB = 16000,      # 空き物理メモリがこれを切ったら止める
	[double]$KillGpuSharedGB = 24, # GPU の共有メモリ (システム RAM) の合計がこれを超えたら止める
	[int]$IntervalMs = 1000,
	[string]$Dir                   # 数えて止める ydkd / ydkproc の置き場 (既定は build\host。ほかのビルドのものは触らない)
)
if (-not $Dir) { $Dir = (Join-Path (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path 'build\host') + '\' }
$ErrorActionPreference = 'Continue'
$w = [System.IO.StreamWriter]::new($Out, $true, [System.Text.UTF8Encoding]::new($false))
$w.AutoFlush = $true
function Write-Line([string]$s) { $w.WriteLine(('{0:HH:mm:ss.f} ' -f (Get-Date)) + $s) }

$os = Get-CimInstance Win32_OperatingSystem
$limitGB = $os.TotalVirtualMemorySize / 1MB
$baseGB = ($os.TotalVirtualMemorySize - $os.FreeVirtualMemory) / 1MB
if (-not $KillCommitGB) { $KillCommitGB = [math]::Min($baseGB + 30, $limitGB * 0.55) }
Write-Line ("start: commit {0:N1}GB / limit {1:N1}GB, kill at commit>{2:N1}GB or avail<{3}MB or gpu_shared>{4}GB" -f $baseGB, $limitGB, $KillCommitGB, $MinAvailMB, $KillGpuSharedGB)
Write-Line 'cols: commitGB availMB poolNP_MB poolP_MB | ydkproc n privMB thr hnd | ydkd privMB | gpu dedGB shrGB (ydkproc ded/shr MB) | top3'

$gpuAd = [System.Diagnostics.PerformanceCounterCategory]::new('GPU Adapter Memory')
$gpuProc = [System.Diagnostics.PerformanceCounterCategory]::new('GPU Process Memory')
$killed = $null
while ($true) {
	if (Test-Path "$Out.stop") { Write-Line 'stop file'; break }
	try {
		$m = Get-CimInstance Win32_PerfFormattedData_PerfOS_Memory
		$commitGB = $m.CommittedBytes / 1GB
		$ps = Get-Process
		$yp = @($ps | Where-Object { $_.Name -eq 'ydkproc' -and $_.Path -and $_.Path.StartsWith($Dir, 'OrdinalIgnoreCase') })
		$yd = @($ps | Where-Object { $_.Name -eq 'ydkd' -and $_.Path -and $_.Path.StartsWith($Dir, 'OrdinalIgnoreCase') })
		$ypPriv = ($yp | Measure-Object PrivateMemorySize64 -Sum).Sum / 1MB
		$ypThr = ($yp | ForEach-Object { $_.Threads.Count } | Measure-Object -Sum).Sum
		$ypHnd = ($yp | Measure-Object HandleCount -Sum).Sum
		$ydPriv = ($yd | Measure-Object PrivateMemorySize64 -Sum).Sum / 1MB
		$top = ($ps | Sort-Object PrivateMemorySize64 -Descending | Select-Object -First 3 | ForEach-Object { '{0}:{1}:{2:N0}MB' -f $_.Name, $_.Id, ($_.PrivateMemorySize64 / 1MB) }) -join ' '
		# GPU
		$ded = 0; $shr = 0; $ypDed = 0; $ypShr = 0
		$pids = @{}; foreach ($p in $yp) { $pids["pid_$($p.Id)_"] = 1 }
		$ga = $gpuAd.ReadCategory()
		foreach ($v in $ga['dedicated usage'].Values) { $ded += $v.RawValue }
		foreach ($v in $ga['shared usage'].Values) { $shr += $v.RawValue }
		$gtop = ''
		if ($pids.Count) {
			$gp = $gpuProc.ReadCategory()
			$per = @{}
			foreach ($v in $gp['dedicated usage'].Values) { if ($v.InstanceName -match '^(pid_(\d+)_)' -and $pids.ContainsKey($Matches[1])) { $ypDed += $v.RawValue; $per[$Matches[2]] += $v.RawValue } }
			foreach ($v in $gp['shared usage'].Values) { if ($v.InstanceName -match '^(pid_\d+_)' -and $pids.ContainsKey($Matches[1])) { $ypShr += $v.RawValue } }
			$gtop = ($per.GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 2 | ForEach-Object { 'g{0}:{1:N0}MB' -f $_.Key, ($_.Value / 1MB) }) -join ' '
		}
		Write-Line ('{0,6:N1} {1,6} {2,5:N0} {3,5:N0} | {4,3} {5,7:N0} {6,5} {7,6} | {8,6:N0} | {9,5:N1} {10,5:N1} ({11:N0}/{12:N0}) {14} | {13}' -f `
				$commitGB, $m.AvailableMBytes, ($m.PoolNonpagedBytes / 1MB), ($m.PoolPagedBytes / 1MB), $yp.Count, $ypPriv, $ypThr, $ypHnd, $ydPriv, ($ded / 1GB), ($shr / 1GB), ($ypDed / 1MB), ($ypShr / 1MB), $top, $gtop)
		$why = $null
		if ($commitGB -gt $KillCommitGB) { $why = "commit {0:N1}GB" -f $commitGB }
		elseif ($m.AvailableMBytes -lt $MinAvailMB) { $why = "avail $($m.AvailableMBytes)MB" }
		elseif ($shr / 1GB -gt $KillGpuSharedGB) { $why = "gpu shared {0:N1}GB" -f ($shr / 1GB) }
		if ($why -and -not $killed) {
			Write-Line "KILL ($why): top10 = $(($ps | Sort-Object PrivateMemorySize64 -Descending | Select-Object -First 10 | ForEach-Object { '{0}:{1}:{2:N0}MB' -f $_.Name, $_.Id, ($_.PrivateMemorySize64 / 1MB) }) -join ' ')"
			Write-Line "  ydkproc detail: $(($yp | Sort-Object PrivateMemorySize64 -Descending | Select-Object -First 15 | ForEach-Object { '{0}:{1:N0}MB/t{2}' -f $_.Id, ($_.PrivateMemorySize64 / 1MB), $_.Threads.Count }) -join ' ')"
			($yd + $yp) | Stop-Process -Force -ErrorAction SilentlyContinue
			$killed = Get-Date
		}
		if ($killed -and ((Get-Date) - $killed).TotalSeconds -gt 30) { Write-Line 'done after kill'; break }
	} catch { Write-Line "err: $_" }
	Start-Sleep -Milliseconds $IntervalMs
}
$w.Close()
