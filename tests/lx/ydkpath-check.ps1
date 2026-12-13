# ydkpath (src/lx/ydkpath.c) の試験。%TEMP% の下に作業フォルダーを作り、ydkd で tests/lx/ydkpath-check.sh を動かし、
# Linux で作った名前 (Windows で使えない文字や日本語を含む) の ydkpath -w の結果が、Windows で本当にその名前で見えるかを
# 確かめる。終わったら作業フォルダーを消す。
#   pwsh tests\lx\ydkpath-check.ps1 [-Image build\ubuntu-test.img] [-Bin build\host] [-Ydkpath /usr/bin/ydkpath]
# -Ydkpath を省くと、ydkd が置いた ydkpath (PATH の上) を使う
param([string]$Image = "$PSScriptRoot\..\..\build\ubuntu-test.img", [string]$Bin, [string]$Ydkpath = 'ydkpath')
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
function Lin($w) { '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
$work = Join-Path ([IO.Path]::GetTempPath()) "ydkpath-check-$PID"
New-Item -ItemType Directory -Force $work | Out-Null
$fail = 0
try {
	& "$bin\ydkd.exe" --no-tty ([IO.Path]::GetFullPath($Image)) /bin/sh (Lin "$root\tests\lx\ydkpath-check.sh") (Lin $work) $Ydkpath 2>$null
	if ($LASTEXITCODE -ne 0) { $fail++ }
	# Linux で作ったフォルダーが、ydkpath -w の名前で Windows から見えるか
	$names = Get-Content -LiteralPath "$work\win-names.txt" -Encoding utf8
	if (-not $names) { "NG   win-names.txt がありません"; $fail++ }
	foreach ($n in $names) {
		if (Test-Path -LiteralPath $n -PathType Container) { "ok   Windows で見える: $n" } else { "NG   Windows で見えない: $n"; $fail++ }
	}
} finally {
	Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
if ($fail) { "失敗あり ($fail)"; exit 1 } else { "ydkpath: 全部 ok" }
