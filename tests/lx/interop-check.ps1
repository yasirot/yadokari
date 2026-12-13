# interop (Linux から Windows の .exe を動かす。src/lx/interop.c、src/ydkd/interop.c) の試験。%TEMP% の下に作業フォルダーを
# 作り、tests/lx/interop-check.sh を 2 通りで動かす。終わったら ydkd を止め、作業フォルダーを消す。
#   1. ydkd --interop で直接
#   2. 専用の ydk.conf (interop = true、split = true) で ydk.exe から (broker が Windows のプロセスを作る道)
# ほかに、interop を入れていなければ .exe を動かせない (ENOEXEC) ことを確かめる。
#   pwsh tests\lx\interop-check.ps1 [-Image build\ubuntu-test.img] [-Bin build\host]
param([string]$Image = "$PSScriptRoot\..\..\build\ubuntu-test.img", [string]$Bin)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$Image = (Resolve-Path $Image).Path
function Lin($w) { '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
$work = Join-Path ([IO.Path]::GetTempPath()) "interop-check-$PID"
$Name = "interopcheck$PID"
$sh = Lin "$root\tests\lx\interop-check.sh"
New-Item -ItemType Directory -Force $work | Out-Null
# 作業フォルダーと引数を、受け取ったとおりに 1 行ずつ出す (Windows PowerShell の -File は引数を CommandLineToArgvW と
# 同じ規則で分ける)
[IO.File]::WriteAllText("$work\args.ps1",
	"[Console]::OutputEncoding = [Text.UTF8Encoding]::new(`$false)`r`n" +
	"`"cwd=`$((Get-Location).ProviderPath)`"`r`n" +
	"foreach (`$a in `$args) { `"[`$a]`" }`r`n", [Text.UTF8Encoding]::new($true))
$fail = 0
$old = $env:YDK_CONFIG
# Windows の PATH の足し方を試すもの (interop-check.sh): 同じフォルダーを 2 通り、無いフォルダー、展開していない %..%
New-Item -ItemType Directory -Force "$work\pathdir" | Out-Null
# アプリ実行エイリアス (interop-check.sh): pwsh.exe (Store のパッケージのアプリ。ジョブに入れられない) か winget.exe。
# 無ければ試さない
$alias = foreach ($n in 'pwsh.exe', 'winget.exe') {
	$f = Get-Item -LiteralPath "$env:LOCALAPPDATA\Microsoft\WindowsApps\$n" -Force -ErrorAction SilentlyContinue
	if ($f -and $f.Length -eq 0 -and ($f.Attributes -band [IO.FileAttributes]::ReparsePoint)) { "$(Lin $f.FullName)`n$($n -replace '\.exe$')"; break }
}
[IO.File]::WriteAllText("$work\alias.txt", "$alias`n", [Text.UTF8Encoding]::new($false))
$oldPath = $env:PATH
$env:PATH = "`"$work\pathdir`";$work\nope;%YDK_NOPE%\x;$work\pathdir\;$oldPath"
try {
	"--- 1. ydkd --interop"
	& "$bin\ydkd.exe" --interop --no-tty $Image /bin/bash $sh (Lin $work) 2>$null
	if ($LASTEXITCODE -ne 0) { $fail++ }

	"--- 2. ydk.conf の interop = true と split = true"
	$log = "$work\ydkd.log"
	[IO.File]::WriteAllText("$work\ydk.conf", "[$Name]`nimage = $Image`nlog = $log`nnet = false`ngui = none`ninterop = true`nsplit = true`n",
		[Text.UTF8Encoding]::new($false))
	$env:YDK_CONFIG = "$work\ydk.conf"
	& "$bin\ydk.exe" -n $Name -u root bash $sh (Lin $work) 2>&1 | Where-Object { "$_" -notmatch '^ydk: ' }
	if ($LASTEXITCODE -ne 0) {
		$fail++
		if (Test-Path $log) { '--- ydkd のログの終わり'; Get-Content $log -Tail 30 }
	}

	"--- 2b. WSLENV (Windows から Linux へ。ydk.exe が渡す)"
	# /p と /l は X:\ と X:/ だけ変換し、できないもの (相対、UNC) は捨てる。知らせるのは UNC だけ (WSL2 と同じ)。
	# /w は渡さない、/u は渡す、Windows に無いものは空で渡す (WSL2 と同じ)、-e が勝つ
	$we = 'YW_A/p:YW_B/p:YW_C/p:YW_D/l:YW_F:YW_G/w:YW_H/u:YW_NONE:YW_E'
	$wv = @{ YW_A = 'C:\Windows'; YW_B = 'rel\dir'; YW_C = '\\srv\share'; YW_D = 'C:\Windows;;rel;D:/x/y'; YW_F = 'plain text'
		YW_G = 'g'; YW_H = 'h'; YW_E = 'e'; WSLENV = $we }
	foreach ($k in $wv.Keys) { Set-Item "env:$k" $wv[$k] }
	$o = & "$bin\ydk.exe" -n $Name -u root -e YW_E=cmdline sh -c 'env | grep -E "^(YW_|WSLENV=)" | LC_ALL=C sort' 2>&1 | ForEach-Object { "$_" }
	foreach ($k in $wv.Keys) { Remove-Item "env:$k" }
	$want = @("WSLENV=$we", 'YW_A=/mnt/c/Windows', 'YW_D=/mnt/c/Windows:/mnt/d/x/y', 'YW_E=cmdline', 'YW_F=plain text', 'YW_H=h',
		'YW_NONE=')
	$got = @($o | Where-Object { $_ -notmatch '^ydk: ' })
	$warn = @($o | Where-Object { $_ -match '^ydk: WSLENV: ' })
	if (($got -join "`n") -eq ($want -join "`n") -and $warn.Count -eq 1 -and $warn[0] -match 'YW_C') { 'ok   WSLENV (Windows から Linux へ)' }
	else { "NG   WSLENV (Windows から Linux へ):`n$($o -join "`n")"; $fail++ }

	& "$bin\ydk.exe" -n $Name --shutdown 2>&1 | Out-Null
	$env:YDK_CONFIG = $old

	"--- 3. interop を入れていないとき"
	$o = & "$bin\ydkd.exe" --no-tty $Image /bin/sh -c '/mnt/c/Windows/System32/cmd.exe /c echo x; echo rc=$?' 2>&1 | Out-String
	if ($o -match 'rc=126' -and $o -match 'Exec format error' -and $o -notmatch '(?m)^x') { 'ok   interop を入れていなければ .exe は ENOEXEC' }
	else { "NG   interop を入れていないのに: $o"; $fail++ }

	"--- 4. --no-interop-path"
	$o = & "$bin\ydkd.exe" --interop --no-interop-path --no-tty $Image /bin/sh -c 'command -v cmd.exe || echo not-found; [ -e /usr/lib/ydk/winpath ] && echo winpath-exists; echo "$PATH"' 2>&1 | Out-String
	if ($o -match 'not-found' -and $o -notmatch 'winpath-exists' -and $o -notmatch '/mnt/') { 'ok   --no-interop-path なら Windows の PATH を足さない' }
	else { "NG   --no-interop-path: $o"; $fail++ }
} finally {
	$env:PATH = $oldPath
	$env:YDK_CONFIG = $old
	for ($i = 0; $i -lt 150; $i++) {
		$p = Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object CommandLine -match "--name $Name( |$)"
		if (-not $p) { break }
		Start-Sleep -Milliseconds 200
	}
	Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
if ($fail) { "失敗あり ($fail)"; exit 1 } else { 'interop: 全部 ok' }
