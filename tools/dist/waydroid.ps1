# Waydroid (Android) を動かす (waydroid.bat から。DIST の waydroid フォルダーに置く)。waydroid_install.bat で入れた後に:
#   waydroid.bat [-n 名前] [start]        起動して Android の画面を出す (動いていれば画面を出す)
#   waydroid.bat [-n 名前] show           画面をもう一度出す
#   waydroid.bat [-n 名前] install APK    アプリを入れる (Windows のパスでよい)
#   waydroid.bat [-n 名前] compile        アプリを AOT でコンパイルする (最初に 1 回)
#   waydroid.bat [-n 名前] stop           止める (Android を止めてから、ディストリも止める)
#   waydroid.bat [-n 名前] status | logcat | setup
# 名前を省くと既定のディストリ (ydk --list の *)。Windows PowerShell 5.1 でも動くように書く (BOM 付きの UTF-8 で保存する)
$ErrorActionPreference = 'Stop'
$ydk = Join-Path (Split-Path -Parent $PSScriptRoot) 'ydk.exe'
if (-not (Test-Path $ydk)) { throw "ydk.exe がありません: $ydk" }
$rest = @($args)
$name = $null
if ($rest.Count -ge 2 -and $rest[0] -eq '-n') { $name = $rest[1]; $rest = @($rest | Select-Object -Skip 2) }
if (-not $name) {
	foreach ($l in (& $ydk --list 2>$null)) {
		if ($l -match '^\*\s+(\S+)\s') { $name = $Matches[1] }
	}
	if (-not $name) { throw "既定のディストリがありません。waydroid.bat -n 名前 で指してください" }
}
$cmd = if ($rest.Count -ge 1) { [string]$rest[0] } else { 'start' }
$more = @($rest | Select-Object -Skip 1)

# Windows のパスを Linux から見えるパス (/mnt/c/...) にする
function ConvertTo-LinuxPath([string]$p) {
	if (Test-Path $p) { $p = (Resolve-Path $p).Path }
	if ($p -match '^([A-Za-z]):\\(.*)$') { return "/mnt/" + $Matches[1].ToLower() + "/" + ($Matches[2] -replace '\\', '/') }
	return $p
}

switch ($cmd) {
	'install' {
		if ($more.Count -lt 1) { throw "使い方: waydroid.bat install C:\path\to\app.apk" }
		if (-not (Test-Path $more[0])) { throw "ファイルがありません: $($more[0])" }
		# Linux から見えない場所 (yadokari のフォルダなど) にあっても読めるように、一時フォルダにコピーして渡す
		$tmp = Join-Path ([IO.Path]::GetTempPath()) ("ydk-apk-" + [guid]::NewGuid().ToString('N') + ".apk")
		Copy-Item $more[0] $tmp
		& $ydk -n $name -u root -- ydk-waydroid install (ConvertTo-LinuxPath $tmp)
		$rc = $LASTEXITCODE
		Remove-Item -Force $tmp -ErrorAction SilentlyContinue
		exit $rc
	}
	'stop' {
		& $ydk -n $name -u root -- ydk-waydroid stop
		& $ydk -n $name --shutdown 2>$null | Out-Null
		# ydkd が止まり終わるまで待つ (ydk --list の状態)
		for ($i = 0; $i -lt 120; $i++) {
			$up = $false
			foreach ($l in (& $ydk --list 2>$null)) { if ($l -match "^[* ]\s+$([regex]::Escape($name))\s+Running\s") { $up = $true } }
			if (-not $up) { Write-Host "$name を止めました"; exit 0 }
			Start-Sleep 1
		}
		Write-Host "$name が止まりません (ydk -n $name --ps で動いているものを見てください)"
		exit 1
	}
	{ $_ -in 'start', 'show', 'status', 'logcat', 'compile', 'setup' } {
		& $ydk -n $name -u root -- ydk-waydroid $cmd @more
		exit $LASTEXITCODE
	}
	default {
		Write-Host "使い方: waydroid.bat [-n 名前] [start | show | install APK | compile | stop | status | logcat | setup]"
		exit 2
	}
}
