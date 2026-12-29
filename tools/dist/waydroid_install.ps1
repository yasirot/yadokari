# Waydroid (Android) をディストリに入れる (waydroid_install.bat から。DIST の waydroid フォルダーに置く)。
#   waydroid_install.bat [名前] [-Yes]
# 名前を省くと既定のディストリ (.ydk.conf の [ydk] default。ydk --list の *)。することは:
#   1. ディストリが Ubuntu か Debian かを確かめる (Waydroid の一式の install.sh がこの 2 つだけ)
#   2. .ydk.conf を控えてから、そのディストリの節に net = true、gpu = true、native_gpu = true、gui = win32-gpu-rail、
#      memory-max = 8G (今の値のほうが大きければそのまま) を書く
#   3. ディストリを起動し直し、中で一式 (ydk-waydroid.tar.gz) の install.sh を root で動かす (Waydroid の apt のリポジトリと
#      waydroid、Android のイメージ (約 1GB) を取ってくる)
#   4. もう一度起動し直す (ydkd が GPU の部品を Android に置く)
# Windows PowerShell 5.1 でも動くように書く (BOM 付きの UTF-8 で保存する)
param([string]$Name, [switch]$Yes)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$ydk = Join-Path (Split-Path -Parent $here) 'ydk.exe'
$pkg = Join-Path $here 'ydk-waydroid.tar.gz'
if (-not (Test-Path $ydk)) { throw "ydk.exe がありません: $ydk (DIST のフォルダの中の waydroid_install.bat を使ってください)" }
if (-not (Test-Path $pkg)) { throw "Waydroid の一式がありません: $pkg" }
# 画面を出す Weston は system.img の中にある (無ければ組み立てる)
& $ydk --setup
if ($LASTEXITCODE -ne 0) { throw 'system.img を用意できませんでした' }
$conf = if ($env:YDK_CONFIG) { $env:YDK_CONFIG } else { Join-Path $env:USERPROFILE '.ydk.conf' }

function Get-Distros {
	# ydk --list: "* 名前 状態 イメージ" (* は既定)
	$list = @()
	foreach ($l in (& $ydk --list 2>$null)) {
		if ($l -match '^(\*| )\s+(\S+)\s+(Running|Stopped)\s') {
			$list += [pscustomobject]@{ Name = $Matches[2]; Default = ($Matches[1] -eq '*'); State = $Matches[3] }
		}
	}
	return $list
}

function Stop-Distro([string]$n) {
	& $ydk -n $n --shutdown 2>$null | Out-Null
	for ($i = 0; $i -lt 120; $i++) {
		$d = Get-Distros | Where-Object { $_.Name -eq $n }
		if (-not $d -or $d.State -ne 'Running') { return }
		Start-Sleep 1
	}
	throw "$n が止まりません (Waydroid が動いていれば ydk -n $n ydk-waydroid stop で止めてから、もう一度実行してください)"
}

# .ydk.conf の節 [sec] の key を value にする (無ければ節の終わりに足す。コメントの行は触らない)
function Set-ConfKey([System.Collections.Generic.List[string]]$lines, [string]$sec, [string]$key, [string]$value) {
	$in = $false; $last = -1; $hit = -1
	for ($i = 0; $i -lt $lines.Count; $i++) {
		$t = $lines[$i].Trim()
		if ($t -match '^\[(.+)\]$') { $in = ($Matches[1] -eq $sec); if ($in) { $last = $i }; continue }
		if (-not $in) { continue }
		if ($t -ne '' -and -not $t.StartsWith('#') -and -not $t.StartsWith(';')) { $last = $i }
		if ($t -match "^$([regex]::Escape($key))\s*=") { $hit = $i }
	}
	if ($last -lt 0) { throw ".ydk.conf に [$sec] がありません" }
	if ($hit -ge 0) { $lines[$hit] = "$key = $value" } else { $lines.Insert($last + 1, "$key = $value") }
}

function Get-ConfKey([System.Collections.Generic.List[string]]$lines, [string]$sec, [string]$key) {
	$in = $false; $v = $null
	foreach ($l in $lines) {
		$t = $l.Trim()
		if ($t -match '^\[(.+)\]$') { $in = ($Matches[1] -eq $sec); continue }
		if ($in -and $t -match "^$([regex]::Escape($key))\s*=\s*(.*)$") { $v = $Matches[1].Trim() }
	}
	return $v
}

function Get-Bytes([string]$s) {
	if ($s -match '^(\d+)\s*([KMGT]?)B?$') {
		$n = [int64]$Matches[1]
		switch ($Matches[2]) { 'K' { return $n * 1KB } 'M' { return $n * 1MB } 'G' { return $n * 1GB } 'T' { return $n * 1TB } default { return $n } }
	}
	return 0
}

# 1. ディストリを決める
$all = Get-Distros
if (-not $Name) {
	$def = $all | Where-Object { $_.Default } | Select-Object -First 1
	if (-not $def) { throw "既定のディストリがありません。waydroid_install.bat 名前 で指すか、先に ydk --install ubuntu で入れてください" }
	$Name = $def.Name
}
if (-not (Test-Path $conf)) { throw "$conf がありません" }
$lines = New-Object 'System.Collections.Generic.List[string]'
foreach ($l in [IO.File]::ReadAllLines($conf)) { $lines.Add($l) }
if (-not ($lines | Where-Object { $_.Trim() -eq "[$Name]" })) {
	throw "$conf に [$Name] がありません (ydk --list で名前を確かめてください)"
}
Write-Host "ディストリ $Name を確かめています..."
$os = (& $ydk -n $Name -u root -- cat /etc/os-release 2>$null) -join "`n"
if ($os -notmatch '(?m)^(ID|ID_LIKE)=.*\b(ubuntu|debian)\b') {
	throw "$Name は Ubuntu でも Debian でもありません (Waydroid の一式はこの 2 つだけです)。ydk --install ubuntu で別に入れて、waydroid_install.bat 名前 で指してください"
}

# 2. 変えることを見せて聞く
$want = [ordered]@{ 'net' = 'true'; 'gpu' = 'true'; 'native_gpu' = 'true'; 'gui' = 'win32-gpu-rail' }
$mm = Get-ConfKey $lines $Name 'memory-max'
if (-not $mm -or (Get-Bytes $mm) -lt 8GB) { $want['memory-max'] = '8G' }
Write-Host ""
Write-Host "$Name に Waydroid (Android) を入れます。$conf の [$Name] を次のようにします:"
foreach ($k in $want.Keys) {
	$cur = Get-ConfKey $lines $Name $k
	$shown = if ($cur) { $cur } else { '(無し)' }
	Write-Host ("  {0} = {1}    (今: {2})" -f $k, $want[$k], $shown)
}
Write-Host ""
Write-Host "  - native_gpu = true: このディストリの Linux のプログラムが Windows の d3d12.dll を直接呼べるようになり、"
Write-Host "    サンドボックスが少し緩くなります (Android を GPU で描くのに使います)"
Write-Host "  - gui = win32-gpu-rail: このディストリの GUI のアプリのウィンドウを GPU で出す形になります"
Write-Host "  - ディストリの中に waydroid などのパッケージと Android のイメージ (約 1GB) が入り、数 GB 増えます"
Write-Host "  - $conf は $conf.bak に控えます"
Write-Host ""
if (-not $Yes) {
	$a = Read-Host "続けますか (y/N)"
	if ($a -notmatch '^[yY]') { Write-Host "やめました"; exit 1 }
}

# 3. 書き換えて、起動し直して入れる
Stop-Distro $Name
Copy-Item -Force $conf "$conf.bak"
foreach ($k in $want.Keys) { Set-ConfKey $lines $Name $k $want[$k] }
[IO.File]::WriteAllLines($conf, $lines, (New-Object System.Text.UTF8Encoding($false)))
Write-Host "$conf を書き換えました"

# ydk.exe のフォルダは Linux から見えない (ydkd のセキュリティ。Linux のプログラムに yadokari 自身を書き換えさせない) ので、
# 一式を一時フォルダにコピーして読ませる
$full = Join-Path ([IO.Path]::GetTempPath()) ("ydk-waydroid-" + [guid]::NewGuid().ToString('N') + ".tar.gz")
Copy-Item $pkg $full
if ($full -notmatch '^([A-Za-z]):\\(.*)$') { throw "一式のパスを Linux から読める形にできません: $full" }
$lpkg = "/mnt/" + $Matches[1].ToLower() + "/" + ($Matches[2] -replace '\\', '/')
Write-Host "Waydroid を入れます (数分かかります)..."
& $ydk -n $Name -u root -- bash -c "rm -rf /tmp/ydk-waydroid && tar xzf '$lpkg' -C /tmp && YDK_WAYDROID_INSTALLER=1 bash /tmp/ydk-waydroid/install.sh"
$rc = $LASTEXITCODE
Remove-Item -Force $full -ErrorAction SilentlyContinue
if ($rc -ne 0) { throw "install.sh が失敗しました (終了コード $rc)" }

# 4. 起動し直す (GPU の部品は ydkd が起動するときに Android に置く)
Stop-Distro $Name
Write-Host ""
Write-Host "入れ終わりました。使い方:"
$nopt = if (($all | Where-Object { $_.Name -eq $Name }).Default) { '' } else { "-n $Name " }
Write-Host "  waydroid.bat ${nopt}           起動して Android の画面を出す (初回は数分)"
Write-Host "  waydroid.bat ${nopt}compile    最初に 1 回。アプリを AOT でコンパイルして速くする"
Write-Host "  waydroid.bat ${nopt}install C:\path\to\app.apk   アプリを入れる"
Write-Host "  waydroid.bat ${nopt}stop       止める"
