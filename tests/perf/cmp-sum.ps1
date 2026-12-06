# cmp-run.ps1 の結果を項目ごとの中央値にまとめる (yadokari、WSL1、yadokari / WSL1 の倍率。毎秒の数の項目は逆にする)
#   tests\perf\cmp-sum.ps1 -A 名前 [-B 比べる名前] [-Out build\ffbench\cmp]
# -B を渡すと、B の yadokari の中央値も並べる (WSL1 は A のもの)
param(
	[Parameter(Mandatory)][string]$A,
	[string]$B = '',
	[string]$Out = "$PSScriptRoot\..\..\build\ffbench\cmp"
)
function Parse($files) {
	$d = [ordered]@{}
	foreach ($f in $files) {
		foreach ($l in Get-Content $f) {
			if ($l -match '^pthread create\+join 2000 回: .*中央 (\d+)') { $k = 'thrtime 中央 (µs)'; $v = [double]$matches[1] }
			elseif ($l -match '^(.*?)\s+([0-9.]+)\s*(µs/回|ms|µs|万回/秒|万往復/秒)') { $k = ($matches[1].Trim() -replace '\s+', ' ') + " ($($matches[3]))"; $v = [double]$matches[2] }
			else { continue }
			if (-not $d.Contains($k)) { $d[$k] = New-Object System.Collections.ArrayList }
			[void]$d[$k].Add($v)
		}
	}
	$d
}
function Median($xs) { $s = @($xs | Sort-Object); $n = $s.Count; if ($n -eq 0) { return $null }; if ($n % 2) { $s[[int][Math]::Floor($n / 2)] } else { ($s[$n / 2 - 1] + $s[$n / 2]) / 2 } }
$ya = Parse (Get-ChildItem "$Out\cmp-$A-ydk-*.txt")
$wa = Parse (Get-ChildItem "$Out\cmp-$A-wsl1-*.txt" -ErrorAction SilentlyContinue)
$yb = if ($B) { Parse (Get-ChildItem "$Out\cmp-$B-ydk-*.txt") } else { $null }
$rows = foreach ($k in $ya.Keys) {
	$y = Median $ya[$k]; $w = if ($wa.Contains($k)) { Median $wa[$k] } else { $null }
	$higherBetter = $k -match '\(万(回|往復)/秒\)$'
	$ratio = if ($w) { if ($higherBetter) { $w / $y } else { $y / $w } } else { $null }
	$o = [ordered]@{ item = $k; ydk = $y }
	if ($yb) { $o['ydk_' + $B] = if ($yb.Contains($k)) { Median $yb[$k] } else { $null } }
	$o['wsl1'] = $w; $o['ydk/wsl1'] = if ($ratio) { [Math]::Round($ratio, 2) } else { $null }
	[pscustomobject]$o
}
$rows | Format-Table -AutoSize | Out-String -Width 220
