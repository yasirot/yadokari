# hostfs の許可の一覧 (ydk.conf の share。src/boot/hostfs.c、docs/security.md) の試験。作業用のフォルダ (既定は %TEMP% の下) に
# 専用の ydk.conf を作り、そこに書いたディストリ (既定は build\ubuntu-test.img) で ydkd を起動して試す。ふだんの ydk.conf と
# 動いている ydkd には触れない。終わったら ydkd を止め、作業用のフォルダを消す
#   pwsh tests\share-check.ps1 [-Image build\ubuntu-test.img] [-Bin build\host-dev] [-Split]
# -Bin: ydk.exe と ydkd.exe のフォルダ (既定は build\host)。-Split: ydkd を broker とカーネル側に分けて動かす
#   (ydk.conf の split = true。docs/ydkd-split.md)
param([string]$Image = "$PSScriptRoot\..\build\ubuntu-test.img", [string]$Bin, [switch]$Split)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$ydk = Join-Path $bin 'ydk.exe'
$Image = (Resolve-Path $Image).Path
$Name = "sharecheck$PID"
$fail = 0
function Check($ok, $what) {
	if ($ok) { "ok   $what" } else { "FAIL $what"; $script:fail++ }
}
function Lin($w) { '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
# root で sh -c。終了コードと出力 (標準エラーも) を返す。ydk.exe 自身の注意 (VcXsrv が無いなど) は落とす
function Sh($cmd, $user = 'root') {
	$o = & $ydk -n $Name -u $user sh -c $cmd 2>&1 | Where-Object { "$_" -notmatch '^ydk: ' } | Out-String
	[pscustomobject]@{ Code = $LASTEXITCODE; Out = $o.Trim() }
}
function Conf($shares) {
	# ログは共有の中に置く (共有の中にある、断るファイルとして試す)
	$body = "[$Name]`nimage = $Image`nlog = $log`nnet = false`ngui = none`n$(if ($Split) { "split = true`n" })"
	$i = 0
	foreach ($s in $shares) {
		$i++
		$body += "$(if ($i -eq 1) { 'share' } else { "share$i" }) = $s`n"
	}
	[IO.File]::WriteAllText("$work\ydk.conf", $body, [Text.UTF8Encoding]::new($false))
}
# 止まらなければ (前からある、止めるときにまれに固まる問題) 失敗に数え、この試験の ydkd と ydkproc を終わらせて続ける
# (残るとイメージを使ったままになり、後の起動がみな失敗する)
function Stop-Ydkd {
	& $ydk -n $Name --shutdown 2>&1 | Out-Null
	$p = $null
	for ($i = 0; $i -lt 150; $i++) {
		$p = Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object CommandLine -match "--name $Name( |$)"
		if (-not $p) { return }
		Start-Sleep -Milliseconds 200
	}
	Check $false "ydkd が 30 秒で止まる (止まらなかったので終わらせた)"
	Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'" | Where-Object ParentProcessId -eq $p.ProcessId |
		ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
	Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue
	Start-Sleep 1
}

$work = Join-Path ([IO.Path]::GetTempPath()) "ydk-share-$PID"
$log = "$work\shared\ydkd-share-check.log"
New-Item -ItemType Directory -Force "$work\shared\sub", "$work\ro", "$work\outside", "$work\meta" | Out-Null
Set-Content "$work\shared\a.txt" 'in-share'
Set-Content "$work\ro\b.txt" 'read-only'
Set-Content "$work\outside\c.txt" 'outside'
New-Item -ItemType Directory -Force "$work\outside\deep" | Out-Null
Set-Content "$work\outside\deep\d.txt" 'deepdata'
New-Item -ItemType Junction -Path "$work\shared\j" -Target "$work\outside" | Out-Null
$lad = Join-Path $env:LOCALAPPDATA 'ydk'
$old = $env:YDK_CONFIG
$oldMeta = $env:YDK_HOSTFS_META
$env:YDK_CONFIG = "$work\ydk.conf"
$inS = Lin "$work\shared"; $inR = Lin "$work\ro"; $inO = Lin "$work\outside"; $inW = Lin $work; $inM = Lin "$work\meta"
try {
	# 書いた場所が無いか、値が空なら起動しない
	Conf @("$work\no-such-dir")
	$o = & $ydk -n $Name true 2>&1 | Out-String
	Check ($LASTEXITCODE -ne 0 -and $o -match 'share') "共有に書いた場所が無ければ起動しない"
	Stop-Ydkd
	Conf @('')
	$o = & $ydk -n $Name true 2>&1 | Out-String
	Check ($LASTEXITCODE -ne 0 -and $o -match 'share') "share の値が空なら起動しない"
	Stop-Ydkd

	# meta は持ち主とモードを拡張属性に持つ場所 (ディレクトリの rootfs と同じ扱い)。照らさない場所なので、そこと
	# 共有との間の ln と mv で、共有の守りを外せないかを見る
	$env:YDK_HOSTFS_META = "$work\meta"
	Conf @("$work\shared", "$work\ro:ro", $lad)
	& $ydk -n $Name true
	if ($LASTEXITCODE) { throw "ydkd を起動できない (ログ $log)" }

	# 共有の中: 読む、作る、名前を変える、消す
	$r = Sh "cat '$inS/a.txt' && mkdir '$inS/d' && echo hi > '$inS/d/f' && mv '$inS/d/f' '$inS/d/g' && cat '$inS/d/g' && rm -r '$inS/d' && ls '$inS'"
	Check ($r.Code -eq 0 -and $r.Out -match 'in-share' -and $r.Out -match 'hi') "共有の中では読む、作る、名前を変える、消すができる"
	$r = Sh "cat '$inR/b.txt'"
	Check ($r.Code -eq 0 -and $r.Out -match 'read-only') ":ro の共有は読める"
	$r = Sh "touch '$inR/new' 2>&1; echo x >> '$inR/b.txt' 2>&1; true"
	Check ($r.Out -match 'Read-only' -and -not (Test-Path "$work\ro\new") -and (Get-Content "$work\ro\b.txt" -Raw).Trim() -eq 'read-only') ":ro の共有には書けない (EROFS)"

	# 共有の外: 読めない、一覧を見られない、作れない。無い名前も同じエラー
	$r = Sh "cat '$inO/c.txt' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "共有の外は読めない"
	$r = Sh "stat '$inO/c.txt' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "共有の外は stat もできない"
	$r = Sh "cat '$inO/no-such' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "共有の外の無い名前も、無いではなく断る ($($r.Out))"
	$r = Sh "ls '$inO' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "共有の外の一覧を見られない"
	$r = Sh "touch '$inO/new' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied' -and -not (Test-Path "$work\outside\new")) "共有の外に作れない"

	# 祖先はたどれるが、一覧は見られない
	$r = Sh "cd '$inS' && pwd && stat -c %F '$inW'"
	Check ($r.Code -eq 0 -and $r.Out -match 'directory') "共有の祖先はたどれる"
	$r = Sh "ls '$inW' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "共有の祖先の一覧は見られない"
	$drv = $work.Substring(0, 1).ToLower()
	$r = Sh "ls /mnt/$drv 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "ドライブのルートの一覧は見られない"

	# 運び出し、運び込み
	$r = Sh "mv '$inS/a.txt' '$inO/' 2>&1"
	Check ($r.Code -ne 0 -and (Test-Path "$work\shared\a.txt")) "共有の外へ名前を変えて運び出せない"
	$r = Sh "ln '$inS/a.txt' '$inO/l' 2>&1"
	Check ($r.Code -ne 0 -and -not (Test-Path "$work\outside\l")) "共有の外にハードリンクを作れない"
	$r = Sh "ln '$inO/c.txt' '$inS/l' 2>&1"
	Check ($r.Code -ne 0 -and -not (Test-Path "$work\shared\l")) "共有の外のファイルに共有の中から名前を付けられない"
	$r = Sh "mv '$inR/b.txt' '$inS/' 2>&1"
	Check ($r.Code -ne 0 -and (Test-Path "$work\ro\b.txt")) ":ro の共有から運び出せない"
	$r = Sh "mv '$inS' '$inS-moved' 2>&1"
	Check ($r.Code -ne 0 -and (Test-Path "$work\shared")) "共有そのものを名前を変えて動かせない"

	# 共有の中の、外を指すジャンクション (Windows の側で作ったもの)
	$r = Sh "cat '$inS/j/c.txt' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -notmatch 'outside') "共有の中のジャンクションから外を読めない"
	$r = Sh "ls '$inS/j' 2>&1"
	Check ($r.Code -ne 0) "共有の中のジャンクションから外の一覧を見られない"
	$r = Sh "stat -c '%F %s' '$inS/j/c.txt' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "共有の中のジャンクションの先を stat できない"

	# 対照: 共有の中は hostfs でマウントし直せる (下のマウントし直しの試験が、mount そのものの失敗で通っていないこと)
	$r = Sh "mkdir -p /tmp/hs && mount -t hostfs none /tmp/hs -o '$("$work\shared" -replace '\\','/')' && cat /tmp/hs/a.txt; r=`$?; umount /tmp/hs 2>/dev/null; exit `$r"
	Check ($r.Code -eq 0 -and $r.Out -match 'in-share') "共有の中は hostfs でマウントし直せる"
	# 共有の中のジャンクションを途中に含むパスを hostfs のマウントの data にしても (Windows はジャンクションをたどる)、
	# 外のものの有無と大きさは分からない
	$r = Sh "mkdir -p /tmp/hj && mount -t hostfs none /tmp/hj -o '$("$work\shared\j\deep" -replace '\\','/')' 2>&1 || { echo mount-refused; exit 0; }; stat -c %s /tmp/hj/d.txt 2>&1; cat /tmp/hj/d.txt 2>&1; cat /tmp/hj/no-such 2>&1; umount /tmp/hj 2>/dev/null; true"
	Check ($r.Out -match 'mount-refused' -or ($r.Out -notmatch '(?m)^\d+$' -and $r.Out -notmatch 'No such file' -and $r.Out -notmatch 'deepdata')) "ジャンクションを通るパスにマウントし直しても外の有無と大きさが分からない ($(($r.Out -split "`r?`n")[-1]))"

	# meta の下との間でも、:ro の共有と共有の外は守る。対照: meta の中には書け、meta から RW の共有へは動かせる
	# (下の断る項目が、meta に届かないせいで通っていないこと)
	$r = Sh "echo ctl > '$inM/ctl' && mv '$inM/ctl' '$inS/ctl' && cat '$inS/ctl' && rm '$inS/ctl'"
	Check ($r.Code -eq 0 -and $r.Out -match 'ctl') "meta の中に書け、meta から RW の共有へ動かせる"
	$r = Sh "ln '$inR/b.txt' '$inM/x' 2>&1"
	Check ($r.Code -ne 0 -and -not (Test-Path "$work\meta\x")) "meta の下から :ro の共有のファイルにハードリンクを付けられない"
	$r = Sh "echo evil > '$inM/evil' && mv '$inM/evil' '$inR/b.txt' 2>&1"
	Check ($r.Code -ne 0 -and (Test-Path "$work\meta\evil") -and (Get-Content "$work\ro\b.txt" -Raw).Trim() -eq 'read-only') "meta の下から :ro の共有に名前を変えて置けない"
	$r = Sh "mv '$inM/evil' '$inO/' 2>&1"
	Check ($r.Code -ne 0 -and -not (Test-Path "$work\outside\evil")) "meta の下から共有の外に運び出せない"

	# 共有の中にある断るファイル (ydkd のログ) は、共有の中でも断る。8.3 の名前で置き換えることもできない
	$r = Sh "cat '$(Lin $log)' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "共有の中の断るファイル (ログ) は読めない"
	$short = (cmd /c "for %I in (`"$log`") do @echo %~nxsI").Trim()
	if ($short -and $short -ne (Split-Path $log -Leaf)) {
		$before = (Get-Item $log).Length
		$r = Sh "echo x > '$inS/x.tmp' && mv '$inS/x.tmp' '$inS/$short' 2>&1"
		Check ($r.Code -ne 0 -and (Get-Item $log).Length -ge $before) "断るファイルを 8.3 の名前 ($short) で置き換えられない"
	} else {
		'note 8.3 の名前が無いボリュームなので、8.3 の名前での置き換えは試していない'
	}

	# hostfs をマウントし直しても外は見えない
	$r = Sh "mkdir -p /tmp/hm && mount -t hostfs none /tmp/hm -o '$("$work\outside" -replace '\\','/')' && ls /tmp/hm; r=`$?; umount /tmp/hm 2>/dev/null; exit `$r"
	Check ($r.Code -ne 0) "共有の外を hostfs でマウントし直しても見られない"

	# 断る場所を共有に書いても断る
	$r = Sh "ls '$(Lin $lad)' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "%LOCALAPPDATA%\ydk を共有に書いても見られない"
	$r = Sh "cat '$(Lin "$work\ydk.conf")' 2>&1"
	Check ($r.Code -ne 0) "ydk.conf は読めない"

	# 既定の例外は今までどおり: 状態のフォルダ、Xauthority-、GPU の部品
	$o = & $ydk -n $Name --system sh -c 'touch /mnt/ydkg/state/.sharecheck && rm /mnt/ydkg/state/.sharecheck && echo state-ok' 2>&1 | Out-String
	Check ($o -match 'state-ok') "状態のフォルダはシステムディストリから読み書きできる"
	$xa = Join-Path $lad "Xauthority-sharecheck-$PID"
	Set-Content $xa 'cookie'
	$r = Sh "cat '$(Lin $xa)'"
	Remove-Item $xa
	Check ($r.Code -eq 0 -and $r.Out -match 'cookie') "Xauthority- で始まるものは読める"
	if ((Test-Path "$env:ProgramFiles\WSL\lib") -or (Test-Path "$env:windir\System32\lxss\lib")) {
		$r = Sh 'ls /usr/lib/wsl/lib | head -3'
		Check ($r.Code -eq 0 -and $r.Out) "GPU の部品 (/usr/lib/wsl/lib) は見える"
	}
	Stop-Ydkd
	$env:YDK_HOSTFS_META = $oldMeta

	# ドライブ全体の共有 (読むだけ。ルートは "\\?\D:\" と区切りで終わる)
	$drive = $work.Substring(0, 3)
	Conf @("$($drive):ro")
	& $ydk -n $Name true
	$r = Sh "cat '$inS/a.txt' && ls /mnt/$($drive.Substring(0,1).ToLower()) >/dev/null && echo listed"
	Check ($r.Code -eq 0 -and $r.Out -match 'in-share' -and $r.Out -match 'listed') "ドライブ全体の共有 ($drive) では、中を読めてルートの一覧も見える"
	$r = Sh "touch '$inS/new' 2>&1"
	Check ($r.Out -match 'Read-only' -and -not (Test-Path "$work\shared\new")) "ドライブ全体の :ro の共有には書けない"
	$r = Sh "cat '$(Lin $log)' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "ドライブ全体を共有しても断るファイル (ログ) は読めない"
	Stop-Ydkd

	# share = none: Windows のファイルを何も見せない
	Conf @('none')
	& $ydk -n $Name true
	$r = Sh "cat '$inS/a.txt' 2>&1"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "share = none では共有したものも見えない"
	Stop-Ydkd

	# 共有を書かなければ今までどおり
	Conf @()
	& $ydk -n $Name true
	$r = Sh "cat '$inO/c.txt'"
	Check ($r.Code -eq 0 -and $r.Out -match 'outside') "share が無ければ今までどおり見える"
	$r = Sh "cat '$inO/no-such' 2>&1"
	Check ($r.Out -match 'No such file') "share が無ければ、無いものは無い (ENOENT)"
} finally {
	Stop-Ydkd
	if ($fail -and (Test-Path $log)) {
		"--- ydkd のログの終わり"
		Get-Content $log -Tail 30
	}
	$env:YDK_CONFIG = $old
	$env:YDK_HOSTFS_META = $oldMeta
	if (Test-Path "$work\shared\j") { (Get-Item "$work\shared\j").Delete() }
	Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
if ($fail) { "$fail 件が失敗"; exit 1 }
'すべて通った'
