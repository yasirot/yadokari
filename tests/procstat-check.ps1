# CPU 時間、プロセスの状態、メモリの統計 (top、ps が読む /proc) の確かめ。tests/linux/procstattest.c (build\tests に
# tests/linux/build-tests.sh がビルドする) を静的リンクと動的リンクで動かし、出した値 (info 行) を Windows の値と比べる:
# CPU の数、ページファイル (Linux の swap) の大きさと使っている量、物理メモリ。終了コードは NG の数
param(
	[string]$Exe = "$PSScriptRoot\..\build\host\ydkd.exe",
	[string]$Img = "$PSScriptRoot\..\build\ubuntu-test.img",
	[string]$Tests = "$PSScriptRoot\..\build\tests"
)
$tolx = { param($w) '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
$tmp = [System.IO.Path]::GetTempPath()
$ng = 0
function Report($ok, $what) {
	if ($ok) { "ok   $what" } else { "NG   $what"; $script:ng++ }
}
foreach ($t in @('procstattest', 'procstattest-dyn')) {
	$bin = Join-Path ([System.IO.Path]::GetFullPath($Tests)) $t
	if (-not (Test-Path $bin)) { Report $false "$bin がある"; continue }
	$out = Join-Path $tmp 'procstat-out.txt'
	$p = Start-Process -FilePath $Exe -ArgumentList @($Img, (& $tolx $bin)) -NoNewWindow -PassThru -RedirectStandardOutput $out -RedirectStandardError (Join-Path $tmp 'procstat-err.txt')
	if (-not $p.WaitForExit(120000)) { $p.Kill() }
	$lines = Get-Content $out -Encoding utf8 | Where-Object { $_ -notmatch '^\[ *[0-9]+\.[0-9]+\]' }
	"=== $t   [exit $($p.ExitCode)]"
	$lines | Where-Object { $_ -notmatch '^info ' }
	Report ($p.ExitCode -eq 0) "$t の確かめがすべて ok"
	$info = @{}
	foreach ($l in $lines) { if ($l -match '^info (\w+)=(-?\d+)') { $info[$Matches[1]] = [long]$Matches[2] } }
	# Windows の値 (Linux から読んだ時点との差を許す)
	$ncpu = (Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
	Report ($info['ncpu'] -eq $ncpu) "/proc/stat の CPU の数 ($($info['ncpu'])) が Windows の論理 CPU の数 ($ncpu)"
	$pf = @(Get-CimInstance Win32_PageFileUsage)
	$pfTotal = ($pf | Measure-Object AllocatedBaseSize -Sum).Sum * 1024
	$pfUsed = ($pf | Measure-Object CurrentUsage -Sum).Sum * 1024
	$swUsed = $info['swap_total_kb'] - $info['swap_free_kb']
	Report ([math]::Abs($info['swap_total_kb'] - $pfTotal) -le 1024) "SwapTotal ($($info['swap_total_kb']) kB) がページファイルの大きさ ($pfTotal kB)"
	Report ([math]::Abs($swUsed - $pfUsed) -le 131072) "使っている swap ($swUsed kB) がページファイルの使用量 ($pfUsed kB)"
	$phys = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1024
	Report ([math]::Abs($info['mem_total_kb'] - $phys) -le 1024) "MemTotal ($($info['mem_total_kb']) kB) が物理メモリ ($([long]$phys) kB)"
}
"`nNG: $ng"
exit $ng
