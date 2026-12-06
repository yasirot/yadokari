# win32-rail の Weston のトークンで何に届くかを測る (tests/probe/w32railtoken.c。internal/gui.md の「守り」)。
# win32-rail の Weston が動いている ydkd (-Name) で、Weston の ydkproc を親にしてプローブを起動し、起動した側
# (ふつうのユーザー) と並べて出す。中身は出さず数だけ。画面がロックされている間は、画面の写しとキーのフックは測れない。
# 窓は出さないが、F24 のキーを 2 回 (起動した側と子の分) SendInput で入れ、そのたびに 1.5 秒ほどキーボードのフックを付ける
# (前面の窓に F24 が届く)
#   pwsh tests\win32rail-token.ps1 -Name w32g [-Ydk build\host\ydk.exe]
param([Parameter(Mandatory)][string]$Name, [string]$Ydk = "$PSScriptRoot\..\build\host\ydk.exe",
	[string]$Exe = "$PSScriptRoot\..\build\w32dev\w32railtoken.exe")
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$Ydk = (Resolve-Path $Ydk).Path
if (-not (Test-Path $Exe)) {
	$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' }
	New-Item -ItemType Directory -Force (Split-Path $Exe) | Out-Null
	$env:MSYSTEM = 'MSYS'; $env:CHERE_INVOKING = '1'
	Push-Location $root
	& (Join-Path $msys 'usr\bin\bash.exe') -lc 'export PATH=/opt/bin:$PATH; x86_64-w64-mingw32-gcc -O2 -Wall -municode -static -o "$(cygpath -u "$0")" tests/probe/w32railtoken.c -lws2_32 -luser32 -lgdi32 -ladvapi32' $Exe
	Pop-Location
	if ($LASTEXITCODE) { throw 'w32railtoken.exe を作れない' }
}
# この ydkd (-Ydk の隣の ydkd.exe で名前が -Name のもの) の子孫の ydkproc から、Weston とほかの 1 つを選ぶ
$yexe = Join-Path (Split-Path $Ydk) 'ydkd.exe'
$d = @(Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object {
	$_.ExecutablePath -eq $yexe -and $_.CommandLine -match "serve --name $([regex]::Escape($Name)) " })
if ($d.Count -ne 1) { throw "ydkd が 1 つに決まらない ($($d.Count) 個)" }
$all = @(Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'")
$mine = @{ $d[0].ProcessId = $true }
do {
	$more = $false
	foreach ($p in $all) {
		if (-not $mine.ContainsKey($p.ProcessId) -and $mine.ContainsKey($p.ParentProcessId)) { $mine[$p.ProcessId] = $true; $more = $true }
	}
} while ($more)
$procs = @($all | Where-Object { $mine.ContainsKey($_.ProcessId) })
$w = @($procs | Where-Object { "$($_.CommandLine)" -like 'weston *' })
$peer = @($procs | Where-Object { "$($_.CommandLine)" -notlike 'weston *' })
if (-not $w.Count) { throw 'win32-rail の Weston が動いていない (ydk --desktop win32-rail)' }
& $Exe launch $w[0].ProcessId $d[0].ProcessId $peer[0].ProcessId $Name (Join-Path $root 'README.md') (Join-Path $root 'build')
exit $LASTEXITCODE
