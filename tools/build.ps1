# MSYS2 の bash でビルドスクリプトを動かす (WSL は使わない)。
#   tools\build.ps1                         # 全部 (tools/build/build-all.sh)
#   tools\build.ps1 build-progs.sh          # tools/build/ と tools/image/ のスクリプトを名前で1つ
#   tools\build.ps1 image/mkrootfs-ubuntu.sh # tools/ からのパスでもよい
#   tools\build.ps1 lkl-build.sh -j8        # 後ろの引数はスクリプトに渡す
# MSYS2 の場所は $env:MSYS2_ROOT (既定は MSYS2 のインストーラーの既定の C:\msys64)。パッケージは tools/build/msys2-setup.sh で入れる。
# tools/ の中身は tools/README.md
param(
	[string]$Script = 'build-all.sh',
	[Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest = @()
)
$ErrorActionPreference = 'Stop'
$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' }
$bash = Join-Path $msys 'usr\bin\bash.exe'
if (-not (Test-Path $bash)) { throw "MSYS2 が見つかりません: $bash" }
$path = $null
foreach ($d in '', 'build', 'image') {
	$p = Join-Path (Join-Path $PSScriptRoot $d) $Script
	if (Test-Path $p -PathType Leaf) { $path = $p; break }
}
if (-not $path) { throw "tools/build/ にも tools/image/ にもありません: $Script" }
$env:MSYSTEM = 'MSYS'
$env:CHERE_INVOKING = '1'
# -l: /etc/profile で PATH などを整える。スクリプトと引数は位置引数で渡す ($0 以降)
& $bash -lc 'exec bash "$(cygpath -u "$0")" "$@"' ($path -replace '\\', '/') @Rest
exit $LASTEXITCODE
