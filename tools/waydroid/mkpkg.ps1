# Waydroid の一式 (Linux の中で完結する) を build\ydk-waydroid.tar.gz にまとめる。使う側はディストリの中で展開して
# install.sh を動かす (internal/android.md の「用意」)。
#   tools\waydroid\mkpkg.ps1 [-Out build\ydk-waydroid.tar.gz]
# 中身: install.sh、ydk-waydroid (コマンド)、lib (手当てと起動のスクリプト、音声の HAL の入れ物のソース)。改行は LF にする
param([string]$Out)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = Split-Path -Parent (Split-Path -Parent $here)
if (-not $Out) { $Out = Join-Path $root 'build\ydk-waydroid.tar.gz' }
$stage = Join-Path $root 'build\ydk-waydroid-stage'
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
$top = Join-Path $stage 'ydk-waydroid'
New-Item -ItemType Directory -Force (Join-Path $top 'lib\audiohal') | Out-Null

function Copy-Lf([string]$src, [string]$dst) {
	$t = [IO.File]::ReadAllText($src) -replace "`r`n", "`n"
	[IO.File]::WriteAllText($dst, $t, [Text.UTF8Encoding]::new($false))
}
Copy-Lf (Join-Path $here 'install.sh') (Join-Path $top 'install.sh')
Copy-Lf (Join-Path $here 'ydk-waydroid.sh') (Join-Path $top 'ydk-waydroid')
foreach ($f in 'setup.sh', 'start.sh', 'session.sh', 'show.sh', 'stop.sh', 'logcat.sh', 'hangmon.sh', 'pkgabi.py') {
	Copy-Lf (Join-Path $here $f) (Join-Path $top "lib\$f")
}
foreach ($f in 'audiohal.c', 'build.sh', 'start.S', 'stubs.c') {
	Copy-Lf (Join-Path $here "audiohal\$f") (Join-Path $top "lib\audiohal\$f")
}
$ver = (git -C $root log -1 --format='%h %cs' -- tools/waydroid) 2>$null
$readme = @"
yadokari の Waydroid の一式 ($ver)

ディストリ (Ubuntu か Debian) の中で、root で:
  tar xzf /mnt/c/path/to/ydk-waydroid.tar.gz -C /tmp
  bash /tmp/ydk-waydroid/install.sh

入れた後は Windows から:
  ydk -n 名前 ydk-waydroid start | show | stop | compile

Windows の .ydk.conf のその節に net = true、gui = win32-rail、memory-max = 8G を書いておきます。
詳しくは install.sh --help と、yadokari の internal/android.md。
"@
[IO.File]::WriteAllText((Join-Path $top 'README.txt'), ($readme -replace "`r`n", "`n"), [Text.UTF8Encoding]::new($false))
if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out -Force }
tar.exe -C $stage -czf $Out ydk-waydroid
if ($LASTEXITCODE -ne 0) { throw "tar が失敗しました ($LASTEXITCODE)" }
Remove-Item -LiteralPath $stage -Recurse -Force
Get-Item $Out | Select-Object FullName, Length
