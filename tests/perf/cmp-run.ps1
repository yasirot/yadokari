# tests/perf/wslcmp.sh を yadokari (ydk.conf の 1 つの節) と WSL1 で n 回ずつ交互に流し、結果を
# <Out>\cmp-<Tag>-ydk-<i>.txt と cmp-<Tag>-wsl1-<i>.txt に置く。まとめるのは cmp-sum.ps1。
#   tests\perf\cmp-run.ps1 -Tag 名前 [-N 3] -Conf build\ffbench\gs\ydk-ff.conf [-Ydk build\host-dev\ydk.exe] [-Name ff]
#                          [-Wsl ubuntu-wsl1] [-Out build\ffbench\cmp] [-NoWsl1] [-Common 一覧.txt] [-Script wslextra.sh]
# -Common: 両側にある同じファイルの (Linux の) パスの一覧。wl.sh が tar、grep、stat をそのファイルで測る (ディレクトリの木は
# 両側で同じとは限らない。作り方の例: WSL1 で find /usr/include -type f | sort)
# 動いているインスタンスは前の設定のままなので、初めに止める (ydk.conf の memory などを効かせる)。この PC は続けて負荷を
# かけると遅くなるので、比べるビルドどうしも交互に流す。Defender のリアルタイム保護の状態は結果の先頭に書く
param(
	[Parameter(Mandatory)][string]$Tag,
	[int]$N = 3,
	[Parameter(Mandatory)][string]$Conf,
	[string]$Ydk = "$PSScriptRoot\..\..\build\host-dev\ydk.exe",
	[string]$Name = 'ff',
	[string]$Wsl = 'ubuntu-wsl1',
	[string]$Out = "$PSScriptRoot\..\..\build\ffbench\cmp",
	[switch]$NoWsl1,
	[string]$Common = '',
	[string]$Script = 'wslcmp.sh'
)
function ConvertTo-Lx([string]$w) { '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
$root = [System.IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$lx = (ConvertTo-Lx $root) + "/tests/perf/$Script"
$cm = if ($Common) { ConvertTo-Lx ([System.IO.Path]::GetFullPath($Common)) } else { '' }
New-Item -ItemType Directory -Force $Out | Out-Null
$env:YDK_CONFIG = [System.IO.Path]::GetFullPath($Conf)
$Ydk = [System.IO.Path]::GetFullPath($Ydk)
"Defender RTP: $((Get-MpComputerStatus).RealTimeProtectionEnabled)"
& $Ydk -n $Name --shutdown 2>&1 | Out-Null
$dir = Split-Path $Ydk
for ($i = 0; $i -lt 60 -and (Get-Process ydkd -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$dir\*" }); $i++) { Start-Sleep 1 }
for ($i = 1; $i -le $N; $i++) {
	& $Ydk -n $Name -u root -e "WL_COMMON=$cm" bash $lx > "$Out\cmp-$Tag-ydk-$i.txt" 2>&1
	"ydk $i done"
	if (-not $NoWsl1) {
		wsl -d $Wsl -u root -- env "WL_COMMON=$cm" bash $lx > "$Out\cmp-$Tag-wsl1-$i.txt" 2>&1
		"wsl1 $i done"
	}
}
