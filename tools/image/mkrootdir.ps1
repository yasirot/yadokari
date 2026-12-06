# ext4 のイメージ (build\ubuntu.img など) の中身を Windows のディレクトリにコピーし、hostfs を / にする rootfs を作る。
#   tools\image\mkrootdir.ps1 -Dir C:\path\to\rootfs [-Image build\ubuntu.img]
# 使うときは ydkd や ydk.conf の image にディレクトリを書く (ydkd C:\path\to\rootfs /bin/bash)。
# 持ち主・モード・デバイスファイルは NTFS の拡張属性 ($LXUID / $LXGID / $LXMOD / $LXDEV。WSL の DrvFs の
# metadata と同じ) に持つ。大文字と小文字は、Windows でディレクトリに区別の印を付けられるとき (WSL の機能か
# 管理者の権限が要る) だけ区別する
param(
	[Parameter(Mandatory)][string]$Dir,
	[string]$Image = "$PSScriptRoot\..\..\build\ubuntu.img",
	[string]$Exe = "$PSScriptRoot\..\..\build\host\ydkd.exe"
)
$ErrorActionPreference = 'Stop'
$Dir = [System.IO.Path]::GetFullPath($Dir)
if ((Test-Path $Dir) -and (Get-ChildItem $Dir -Force | Select-Object -First 1)) { throw "$Dir が空ではありません" }
New-Item -ItemType Directory -Force $Dir | Out-Null
& fsutil.exe file setCaseSensitiveInfo $Dir enable 2>&1 | Out-Null
# hostfs から見たパス (/mnt/c/...)
$lx = '/mnt/' + $Dir.Substring(0, 1).ToLower() + ($Dir.Substring(2) -replace '\\', '/')
$env:YDK_HOSTFS_META = $Dir
try {
	$sh = "cd / && tar --one-file-system -cf - --exclude=./proc --exclude=./sys --exclude=./dev --exclude=./run " +
		"--exclude=./mnt --exclude=./tmp . | tar -C '$lx' -xpf - && cd '$lx' && mkdir -p proc sys dev run mnt && " +
		"mkdir -m 1777 tmp && echo done"
	& $Exe --no-tty ([System.IO.Path]::GetFullPath($Image)) /bin/sh -c $sh
} finally {
	Remove-Item Env:YDK_HOSTFS_META
}
