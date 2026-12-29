# 使うためのイメージを作る (build\ubuntu.img を元に、大きくして Docker、デスクトップ、CUDA、ROCm を入れる)。
#   tools\image\mkimage.ps1 [-Out build\lkl.img] [-SizeGB 12] [-Docker] [-Desktop] [-Cuda] [-Rocm [-RocmRuntimeOnly]]
#                           [-DockerDisk build\docker.img] [-DockerGB 16]
# 先に tools\build.ps1 (カーネルと ydkd など) と tools\build.ps1 mkrootfs-ubuntu.sh (build\ubuntu.img) を済ませる。
# イメージは疎なファイル (NTFS) なので、使った分しかディスクを使わない。
# - -Docker: docker.io などを入れる (tools/image/docker-setup.sh) と、/var/lib/docker 用の ext4 のイメージを作る
# - -Desktop: XFCE、Weston、日本語、一般ユーザー user (パスワード user、sudo) を入れる (tools/image/desktop-setup.sh)
# - -Cuda: CUDA の Toolkit (nvcc。NVIDIA の WSL-Ubuntu 向けのリポジトリ) を入れる (tools/image/cuda-setup.sh)
# - -Rocm: AMD の WSL 向けの ROCm と hipcc を入れる (tools/image/rocm-setup.sh)。-RocmRuntimeOnly なら hipcc は入れない
# Windows の GPU の部品 (/usr/lib/wsl) は ydkd が起動のたびに見せるので、イメージには入れない。
# -Cuda か -Rocm で -SizeGB を書かなければ 40GB にする (Toolkit がそれぞれ数 GB ある)
# 起動のしかたは docs/features.md
param(
	[string]$Out = "$PSScriptRoot\..\..\build\lkl.img",
	[int]$SizeGB = 12,
	[switch]$Docker,
	[switch]$Desktop,
	[switch]$Cuda,
	[switch]$Rocm,
	[switch]$RocmRuntimeOnly,
	[string]$DockerDisk = "$PSScriptRoot\..\..\build\docker.img",
	[int]$DockerGB = 16
)
$ErrorActionPreference = 'Stop'
if ($RocmRuntimeOnly -and -not $Rocm) { throw '-RocmRuntimeOnly は -Rocm と一緒に使ってください' }
if (($Cuda -or $Rocm) -and -not $PSBoundParameters.ContainsKey('SizeGB')) { $SizeGB = 40 }
$root = [System.IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$ydkd = "$root\build\host\ydkd.exe"
$base = "$root\build\ubuntu.img"
foreach ($f in $ydkd, $base) { if (-not (Test-Path $f)) { throw "$f がありません (tools\build.ps1 と tools\build.ps1 mkrootfs-ubuntu.sh を先に動かしてください)" } }
$Out = [System.IO.Path]::GetFullPath($Out)
if (Test-Path $Out) { throw "$Out はもうあります" }

# ydkd を1回動かす (標準入出力はこのコンソール)
function Run-Lkl([string[]]$A) {
	& $ydkd --no-tty @A
	if ($LASTEXITCODE -ne 0) { throw "失敗しました (終了コード $LASTEXITCODE): $($A -join ' ')" }
}

# 疎なファイルを作って大きさを決める
function New-Sparse([string]$Path, [long]$Bytes, [string]$From = '') {
	if ($From) { Copy-Item $From $Path } else { New-Item -ItemType File $Path | Out-Null }
	fsutil sparse setflag $Path | Out-Null
	fsutil file seteof $Path $Bytes | Out-Null
}

Write-Host "== $Out ($SizeGB GB) を作ります"
New-Sparse $Out ([long]$SizeGB * 1GB) $base
# 大きくする作業の rootfs は ubuntu.img のコピー (ubuntu.img が使われていてもよいように。ubuntu.img も変えない)
$work = Join-Path ([System.IO.Path]::GetTempPath()) "mkimage-$PID.img"
Copy-Item $base $work
# ext4 を大きくする。作るイメージは2つ目のディスク (/dev/vdb) として扱う
$cmd = 'e2fsck -fy /dev/vdb >/dev/null; resize2fs /dev/vdb'
if ($Docker -and -not (Test-Path $DockerDisk)) {
	Write-Host "== $DockerDisk ($DockerGB GB) を作ります"
	New-Sparse $DockerDisk ([long]$DockerGB * 1GB)
	$cmd += ' && mke2fs -F -q -t ext4 -L docker /dev/vdc'
	Run-Lkl @('--disk', $Out, '--disk', $DockerDisk, $work, '/bin/sh', '-c', $cmd)
} else {
	Run-Lkl @('--disk', $Out, $work, '/bin/sh', '-c', $cmd)
}
Remove-Item $work

# LKL の中から見た tools/image (hostfs の /mnt/<ドライブ>/...)
$tools = '/mnt/' + $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/') + '/tools/image'
if ($Docker) {
	Write-Host '== Docker を入れます'
	Run-Lkl @($Out, '/bin/sh', "$tools/docker-setup.sh")
}
if ($Desktop) {
	Write-Host '== デスクトップを入れます'
	Run-Lkl @($Out, '/bin/sh', "$tools/desktop-setup.sh")
	# 一般ユーザーのパスワード (desktop-setup.sh はパスワードを付けない)
	Run-Lkl @($Out, '/bin/sh', '-c', 'echo user:user | chpasswd')
}
if ($Cuda) {
	Write-Host '== CUDA の Toolkit を入れます'
	Run-Lkl @($Out, '/bin/sh', "$tools/cuda-setup.sh")
}
if ($Rocm) {
	Write-Host '== ROCm を入れます'
	$a = @($Out, '/bin/sh', "$tools/rocm-setup.sh")
	if ($RocmRuntimeOnly) { $a += '--runtime-only' }
	Run-Lkl $a
}
# apt のキャッシュ (取得した .deb) を消す。ext4 は -o discard なので、消した分は Windows に返る
if ($Docker -or $Desktop -or $Cuda -or $Rocm) {
	Run-Lkl @($Out, '/bin/sh', '-c', 'apt-get clean')
}
Write-Host "できました: $Out"
