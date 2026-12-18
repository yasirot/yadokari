# LKL のカーネル (lib/lkl.o) を WSL2 の専用インスタンスでビルドし、lkl.dll と ydkd などは MSYS2 でビルドする。
# MSYS2 だけでカーネルをビルドするより速い (2026-11-13 に測った。ファイル 1 つを変えたとき、MSYS2 で 10 分を超えたものが
# 38 秒、最初から全部で 107 秒)。WSL2 は無くてもよい (tools\build.ps1 だけでビルドできる)。
#   tools\wsl-build.ps1 [-Distro yadokari-build] [-KernelOnly]
# インスタンスの用意は tools/build/wsl-setup.sh の先頭。LKL のソースはインスタンスの /root/lkl/linux に置く。
param(
	[string]$Distro = 'yadokari-build',
	[switch]$KernelOnly
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
# -e: wsl の既定のシェルを通さない ($ などが展開されないように)
$wroot = (wsl -d $Distro -u root -e wslpath -a $root).Trim()
if ($LASTEXITCODE -ne 0 -or -not $wroot) { throw "WSL のインスタンス $Distro を使えません (tools/build/wsl-setup.sh)" }
$lklo = '/root/lkl/linux/tools/lkl/lib/lkl.o'
wsl -d $Distro -u root -e bash "$wroot/tools/build/lkl-build.sh" $lklo
if ($LASTEXITCODE -ne 0) { throw "カーネルのビルドが失敗しました ($LASTEXITCODE)" }
# 外部モジュールのビルドに使う linux-headers の .deb (lkl.dll の隣。$env:OUT は host-build.sh と同じ置き場)
$debArgs = @()
# host-build.sh 向けの MSYS2 の形 (/d/...) は、wslpath に渡す前に D:/... に直す (そのままだと /mnt/d/d/... になる)
if ($env:OUT) {
	$out = $env:OUT -replace '^/([a-zA-Z])/', '$1:/'
	$debArgs = @((wsl -d $Distro -u root -e wslpath -a $out).Trim())
}
wsl -d $Distro -u root -e bash "$wroot/tools/build/lkl-extmod.sh" @debArgs
if ($LASTEXITCODE -ne 0) { throw "linux-headers の .deb を作れません ($LASTEXITCODE)" }
if ($KernelOnly) { exit 0 }
# host-build.sh は LKL のホスト側のソースと lkl.o、vmlinux を、インスタンスの中から \\wsl.localhost で読む
$env:LKL = "//wsl.localhost/$Distro/root/lkl/linux/tools/lkl"
& "$PSScriptRoot\build.ps1" host-build.sh
if ($LASTEXITCODE -ne 0) { throw "host-build.sh が失敗しました ($LASTEXITCODE)" }
& "$PSScriptRoot\build.ps1" build-progs.sh
if ($LASTEXITCODE -ne 0) { throw "build-progs.sh が失敗しました ($LASTEXITCODE)" }
