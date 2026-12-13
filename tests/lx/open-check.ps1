# ydkopen (Linux から URL とファイルを Windows の既定のアプリで開く。src/lx/ydkopen.c、src/ydkd/open.c) の試験。
# ブラウザを開かずに確かめるため、試験の間だけ HKCU に URL の種類 ydkopentest: と拡張子 .ydkopentest を登録する。開くと
# 受け取った値を mark.txt に 1 行足す PowerShell が動く。終わったら登録と作業フォルダーを消す。
#   pwsh tests\lx\open-check.ps1 [-Image build\ubuntu-test.img] [-Bin build\host]
param([string]$Image = "$PSScriptRoot\..\..\build\ubuntu-test.img", [string]$Bin)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$Image = (Resolve-Path $Image).Path
function Lin($w) { '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
$work = Join-Path ([IO.Path]::GetTempPath()) "open-check-$PID"
$Name = "opencheck$PID"
New-Item -ItemType Directory -Force $work | Out-Null
$mark = "$work\mark.txt"
[IO.File]::WriteAllText("$work\handler.ps1",
	"[IO.File]::AppendAllText('$mark', `$args[0] + `"``n`", [Text.UTF8Encoding]::new(`$false))`r`n", [Text.UTF8Encoding]::new($true))
New-Item -ItemType File "$work\t.ydkopentest" | Out-Null
New-Item -ItemType File "$work\t x.ydkopentest" | Out-Null
$cmd = "`"$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe`" -NoProfile -ExecutionPolicy Bypass -File `"$work\handler.ps1`" `"%1`""
$cls = 'HKCU:\Software\Classes'
$fail = 0
function Check($what, $ok, $detail) { if ($ok) { "ok   $what" } else { "NG   $what $detail"; $script:fail++ } }
# 開かれたもの (非同期なので、来るまで待つ)
function Marks($n) {
	for ($i = 0; $i -lt 100; $i++) {
		$l = if (Test-Path $mark) { @(Get-Content -LiteralPath $mark -Encoding utf8) } else { @() }
		if ($l.Count -ge $n) { break }
		Start-Sleep -Milliseconds 150
	}
	Start-Sleep -Milliseconds 500 # 余計に開かれていないか
	$r = if (Test-Path $mark) { @(Get-Content -LiteralPath $mark -Encoding utf8 | Sort-Object) } else { @() }
	Remove-Item -LiteralPath $mark -ErrorAction SilentlyContinue
	, $r
}
$old = $env:YDK_CONFIG
try {
	New-Item -Force "$cls\ydkopentest\shell\open\command" | Out-Null
	Set-ItemProperty "$cls\ydkopentest" '(default)' 'URL:ydkopentest'
	Set-ItemProperty "$cls\ydkopentest" 'URL Protocol' ''
	Set-ItemProperty "$cls\ydkopentest\shell\open\command" '(default)' $cmd
	New-Item -Force "$cls\.ydkopentest" | Out-Null
	Set-ItemProperty "$cls\.ydkopentest" '(default)' 'ydkopentest.file'
	New-Item -Force "$cls\ydkopentest.file\shell\open\command" | Out-Null
	Set-ItemProperty "$cls\ydkopentest.file\shell\open\command" '(default)' $cmd

	$w = Lin $work
	# URL は決まった文字のほかを %XX にする (" と空白でブラウザの引数を足させない)。ファイルは Windows のパスで
	$url = 'ydkopentest:a b"c<>|^\`{}日本'
	$want = @('ydkopentest:a%20b%22c%3C%3E%7C%5E%5C%60%7B%7D%E6%97%A5%E6%9C%AC', "$work\t x.ydkopentest", "$work\t.ydkopentest") | Sort-Object
	# スクリプトはファイルで渡す (ydkd.exe のコマンド行は ANSI のコードページになり、日本語が変わる)
	$sh = @"
ydkopen '$url'; echo rc=`$?
ydkopen '$w/t.ydkopentest'; echo rc=`$?
ydkopen 'file://$($w -replace ' ', '%20')/t%20x.ydkopentest'; echo rc=`$?
ydkopen '$w/nope.ydkopentest'; echo rc=`$?
touch /tmp/x.ydkopentest; ydkopen /tmp/x.ydkopentest; echo rc=`$?
ydkopen; echo rc=`$?
if [ "`$(readlink /usr/bin/xdg-open)" = /usr/lib/ydk/ydkopen ]; then echo xdg=link; xdg-open 'ydkopentest:viaxdg'; echo xrc=`$?
elif [ -e /usr/bin/xdg-open ]; then echo xdg=other; else echo xdg=none; fi
"@
	[IO.File]::WriteAllText("$work\t1.sh", ($sh -replace "`r", ''), [Text.UTF8Encoding]::new($false))
	[IO.File]::WriteAllText("$work\t4.sh", "ydkopen '$url'; echo rc=`$?`nydkopen '$w/t.ydkopentest'; echo rc=`$?`n", [Text.UTF8Encoding]::new($false))
	"--- 1. interop = true"
	$o = & "$bin\ydkd.exe" --interop --no-tty $Image /bin/sh "$w/t1.sh" 2>&1 | ForEach-Object { "$_" }
	$rc = @($o | Where-Object { $_ -match '^rc=' })
	Check 'URL、ファイル、file: の URL を開く' (($rc[0..2] -join ',') -eq 'rc=0,rc=0,rc=0') ($o -join "`n")
	# xdg-open: xdg-utils の無いイメージでは ydkopen へのリンクで、その名前でも開ける。xdg-utils があれば (other) 試さない
	$x = ($o | Where-Object { $_ -match '^xdg=' })
	$viaxdg = $x -eq 'xdg=link'
	$m = Marks ($viaxdg ? 4 : 3)
	$wantm = @($want + $(if ($viaxdg) { 'ydkopentest:viaxdg' }) | Sort-Object)
	Check '開いたもの (URL の %XX、Windows のパス)' (($m -join "`n") -eq ($wantm -join "`n")) "`n  得た: $($m -join ' | ')`n  期待: $($wantm -join ' | ')"
	Check '無いファイルは 2' ($rc[3] -eq 'rc=2') $rc[3]
	Check 'Windows から見えないファイルは 4' ($rc[4] -eq 'rc=4') $rc[4]
	Check '引数が無ければ 1' ($rc[5] -eq 'rc=1') $rc[5]
	if ($x -eq 'xdg=other') { 'skip xdg-open (xdg-utils の xdg-open がある)' }
	else { Check 'xdg-open は ydkopen へのリンクで、その名前で開ける' ($viaxdg -and ($o -contains 'xrc=0')) ($o -join "`n") }

	"--- 2. interop を入れていないとき"
	$o = & "$bin\ydkd.exe" --no-tty $Image /bin/sh -c "ydkopen '$w/t.ydkopentest'; echo rc=`$?; ydkopen 'ydkopentest:x'; echo rc=`$?" 2>&1 | ForEach-Object { "$_" }
	$rc = @($o | Where-Object { $_ -match '^rc=' })
	Check 'ファイルと、http、https、mailto 以外の URL は断る (4)' (($rc -join ',') -eq 'rc=4,rc=4' -and ($o -join "`n") -match 'interop = true が要ります') ($o -join "`n")
	$m = Marks 0
	Check '断ったものは開かない' ($m.Count -eq 0) ($m -join ' | ')

	"--- 3. --no-open"
	$o = & "$bin\ydkd.exe" --interop --no-open --no-tty $Image /bin/sh -c "ydkopen '$w/t.ydkopentest'; echo rc=`$?" 2>&1 | ForEach-Object { "$_" }
	Check '受け付けなければ 3' (($o -join "`n") -match 'rc=3') ($o -join "`n")

	"--- 4. ydk.conf の interop = true と split = true (broker が開く)"
	$log = "$work\ydkd.log"
	[IO.File]::WriteAllText("$work\ydk.conf", "[$Name]`nimage = $Image`nlog = $log`nnet = false`ngui = none`ninterop = true`nsplit = true`n",
		[Text.UTF8Encoding]::new($false))
	$env:YDK_CONFIG = "$work\ydk.conf"
	$o = & "$bin\ydk.exe" -n $Name -u root sh "$w/t4.sh" 2>&1 | ForEach-Object { "$_" }
	$b = & "$bin\ydk.exe" -n $Name -u root sh -c 'echo "B=$BROWSER"' 2>&1 | ForEach-Object { "$_" }
	Check 'ydk のコマンドの BROWSER は ydkopen' ($b -contains 'B=/usr/lib/ydk/ydkopen') ($b -join ' | ')
	$m = Marks 2
	$want2 = @($want | Where-Object { $_ -notmatch ' x\.' })
	Check 'URL とファイルを開く' (($o -join ',') -match 'rc=0.*rc=0' -and ($m -join "`n") -eq ($want2 -join "`n")) "$($o -join ' | ') / $($m -join ' | ')"
	"--- 5. split = true で interop を入れていないとき (broker が断る)"
	& "$bin\ydk.exe" -n $Name --shutdown 2>&1 | Out-Null
	Start-Sleep 2
	[IO.File]::WriteAllText("$work\ydk.conf", "[$Name]`nimage = $Image`nlog = $log`nnet = false`ngui = none`nsplit = true`n",
		[Text.UTF8Encoding]::new($false))
	$o = & "$bin\ydk.exe" -n $Name -u root sh -c "ydkopen '$w/t.ydkopentest'; echo rc=`$?" 2>&1 | ForEach-Object { "$_" }
	$m = Marks 0
	Check 'ファイルは断る' (($o -join "`n") -match 'rc=4' -and $m.Count -eq 0) "$($o -join ' | ') / $($m -join ' | ')"
	& "$bin\ydk.exe" -n $Name --shutdown 2>&1 | Out-Null
} finally {
	$env:YDK_CONFIG = $old
	Remove-Item -Recurse -Force "$cls\ydkopentest", "$cls\.ydkopentest", "$cls\ydkopentest.file" -ErrorAction SilentlyContinue
	for ($i = 0; $i -lt 150; $i++) {
		$p = Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object CommandLine -match "--name $Name( |$)"
		if (-not $p) { break }
		Start-Sleep -Milliseconds 200
	}
	Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
if ($fail) { "失敗あり ($fail)"; exit 1 } else { 'ydkopen: 全部 ok' }
