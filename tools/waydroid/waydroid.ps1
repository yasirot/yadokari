# Waydroid を ydk のディストリで動かす入口 (internal/android.md)。中で tools/waydroid の *.sh を ydk で動かす
#   tools\waydroid\waydroid.ps1 setup     # waydroid init の後に 1 回 (Android のイメージの手当て)
#   tools\waydroid\waydroid.ps1 start     # 起動して、終わったら画面を出す
#   tools\waydroid\waydroid.ps1 show      # 画面をもう一度出す
#   tools\waydroid\waydroid.ps1 logcat    # Android の logcat
#   tools\waydroid\waydroid.ps1 compile   # アプリを全部 AOT (speed) でコンパイルし直す (動いているときに。JIT が無いので)
#   tools\waydroid\waydroid.ps1 stop      # 止めてから ydkd も止める
param(
	[Parameter(Position = 0)][ValidateSet('setup', 'start', 'show', 'logcat', 'compile', 'stop')][string]$Cmd = 'start',
	[string]$Name = 'waydroid',   # ディストリの名前
	[string]$User = 'ubuntu',     # セッションを動かす一般ユーザー
	[string]$Ydk                  # ydk.exe (既定は build\host\ydk.exe、無ければ PATH の ydk)
)
$ErrorActionPreference = 'Stop'
if (-not $Ydk) {
	$b = Join-Path $PSScriptRoot '..\..\build\host\ydk.exe'
	$Ydk = if (Test-Path $b) { (Resolve-Path $b).Path } else { 'ydk' }
}
# このフォルダを hostfs のパスに (C:\a\b → /mnt/c/a/b)
$w = (Resolve-Path $PSScriptRoot).Path
$dir = '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/')
function Invoke-Root([string]$s, [string[]]$a = @()) { & $Ydk -n $Name -- bash "$dir/$s" @a }
function Invoke-User([string]$s, [string[]]$a = @()) { & $Ydk -n $Name -u $User -- bash "$dir/$s" @a }

switch ($Cmd) {
	'setup' { Invoke-Root 'setup.sh' }
	'start' {
		Invoke-Root 'start.sh'
		Invoke-User 'session.sh'
		if ($LASTEXITCODE -eq 0) { Invoke-User 'show.sh' }
	}
	'show' { Invoke-User 'show.sh' }
	'logcat' { Invoke-Root 'logcat.sh' }
	'compile' { & $Ydk -n $Name -- lxc-attach -P /var/lib/waydroid/lxc -n waydroid -- /system/bin/cmd package compile -m speed -f -a }
	'stop' {
		Invoke-Root 'stop.sh' @($User)
		& $Ydk -n $Name --shutdown
	}
}
