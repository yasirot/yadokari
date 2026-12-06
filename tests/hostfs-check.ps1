# hostfs の守り (src/boot/hostfs.c、docs/security.md) の試験。ydk.conf にある名前のディストリを使う (ubuntu など。
# www-data のユーザーがあるもの)。作業用のフォルダ (既定は %TEMP% の下) にファイルとジャンクションを作って試し、終わったら消す
#   pwsh tests\hostfs-check.ps1 -Name ubuntu [-Gpu]
# -Bin: ydk.exe と ydkd.exe のフォルダ (既定は build\host)。別のビルドで試すときは、そのビルドのディストリを書いた
#   ydk.conf を環境変数 YDK_CONFIG で指す (security-check.ps1 と同じ)
param([Parameter(Mandatory)] [string]$Name, [switch]$Gpu, [string]$Bin)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$ydk = Join-Path $bin 'ydk.exe'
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

$work = Join-Path ([IO.Path]::GetTempPath()) "ydk-hostfs-$PID"
New-Item -ItemType Directory -Force $work | Out-Null
$conf = if ($env:YDK_CONFIG) { $env:YDK_CONFIG } else { "$env:USERPROFILE\.ydk.conf" }
$install = $bin
$lad = Join-Path $env:LOCALAPPDATA 'ydk'
try {
	& $ydk -n $Name true
	$ydkd = Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object CommandLine -match "--name $Name( |$)"
	$log = $ydkd.CommandLine -replace '.*--log "([^"]+)".*', '$1'
	Set-Content "$work\plain.txt" 'plain'

	# 断る場所を読む
	foreach ($p in @($conf, (Join-Path $install 'ydkd.exe'), $log)) {
		$r = Sh "head -c 1 '$(Lin $p)' >/dev/null"
		Check ($r.Code -ne 0 -and $r.Out -match 'denied') "読めない: $p"
	}
	$r = Sh "ls '$(Lin $install)'"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "yadokari を置いたフォルダの中を見られない"
	$r = Sh "ls '$(Lin $lad)'"
	Check ($r.Code -ne 0 -and $r.Out -match 'denied') "%LOCALAPPDATA%\ydk の中を見られない"
	# 大文字と小文字を変えても同じ
	$li = Lin $install
	$r = Sh "ls '$($li.Substring(0, 7) + $li.Substring(7).ToUpper())'"
	Check ($r.Code -ne 0) "大文字にしたパスでも見られない"
	# 例外: Xauthority- で始まるものは読める (読むだけ)
	$xa = Join-Path $lad "Xauthority-hostfscheck-$PID"
	if (Test-Path $lad) {
		Set-Content $xa 'cookie'
		$r = Sh "cat '$(Lin $xa)'"
		Check ($r.Code -eq 0 -and $r.Out -match 'cookie') "Xauthority- で始まるものは読める"
		$r = Sh "echo x >> '$(Lin $xa)'"
		Check ($r.Code -ne 0) "Xauthority- で始まるものに書けない"
		Remove-Item $xa
	}

	# 例外: 状態のフォルダ (%LOCALAPPDATA%\ydk\ydkg。/mnt/ydkg/state) はシステムディストリから読み書きできる
	$o = & $ydk -n $Name --system sh -c 'touch /mnt/ydkg/state/.hostfscheck && rm /mnt/ydkg/state/.hostfscheck && stat -c "%u %a" /mnt/ydkg/state' 2>&1 | Where-Object { "$_" -notmatch '^ydk: ' } | Out-String
	Check ($LASTEXITCODE -eq 0 -and $o -match '1000 700') "状態のフォルダはシステムディストリから読み書きでき、1000 の 700 ($($o.Trim()))"

	# 作る、リンク、名前の変更
	$r = Sh "touch '$(Lin $install)/hostfscheck.tmp'"
	Check ($r.Code -ne 0 -and -not (Test-Path "$install\hostfscheck.tmp")) "断る場所に作れない"
	$r = Sh "ln '$(Lin $conf)' '$(Lin $work)/conf-link'"
	Check ($r.Code -ne 0 -and -not (Test-Path "$work\conf-link")) "断るファイルにハードリンクを作れない"
	$r = Sh "cp '$(Lin $work)/plain.txt' '$(Lin $work)/x' && mv '$(Lin $work)/x' '$(Lin $conf)'"
	Check ($r.Code -ne 0 -and (Get-Content $conf -Raw) -notmatch '^plain') "断るファイルの上に名前を変えて置けない"
	# 祖先ごと運び出せない: ydk.conf があるフォルダ (断る規則の祖先)
	$cdir = Split-Path $conf
	$r = Sh "mv '$(Lin $cdir)' '$(Lin $cdir)-moved'"
	Check ($r.Code -ne 0 -and (Test-Path $conf)) "断るものを含むフォルダを丸ごと名前を変えて運び出せない"

	# ジャンクション (Windows の側で作ったもの) をたどっても断る
	New-Item -ItemType Junction -Path "$work\junc" -Target $install | Out-Null
	$r = Sh "ls '$(Lin $work)/junc/'"
	Check ($r.Code -ne 0) "断る場所を指すジャンクションをたどれない"
	# 手で hostfs をマウントし直しても断る (ジャンクションの中を data にしたものも)
	$r = Sh "mkdir -p /tmp/hm && mount -t hostfs none /tmp/hm -o '$($install -replace '\\','/')' && ls /tmp/hm; r=`$?; umount /tmp/hm 2>/dev/null; exit `$r"
	Check ($r.Code -ne 0) "断る場所を hostfs でマウントし直しても見られない"
	# ジャンクションそのものを根にすると mount が失敗する (根が Linux からはリンクに見える) ので、ジャンクションを途中に
	# 含むパスを根にする (Windows はたどる)。中身と一覧は見えない。stat は名前で照らすので、大きさと有無は分かる (残る穴。
	# docs/security.md)
	New-Item -ItemType Junction -Path "$work\juncp" -Target (Split-Path $install) | Out-Null
	$jp = ("$work\juncp\$(Split-Path $install -Leaf)" -replace '\\', '/')
	$r = Sh "mkdir -p /tmp/hm2 && mount -t hostfs none /tmp/hm2 -o '$jp' && { head -c 2 /tmp/hm2/ydkd.exe; r=`$?; ls /tmp/hm2 >/dev/null 2>&1 && r=0; stat -c 'note stat: %s' /tmp/hm2/ydkd.exe; umount /tmp/hm2; exit `$r; }"
	Check ($r.Out -match 'stat:' -and $r.Code -ne 0 -and $r.Out -notmatch 'MZ') "ジャンクションを途中に含むパスに hostfs でマウントしても中身と一覧は見られない"
	($r.Out -split "`r?`n") -match '^note' | ForEach-Object { "$_ (名前で照らすので大きさは見える。残る穴)" }
	$r = Sh "mkdir -p /tmp/hm3 && mount -t hostfs none /tmp/hm3 -o '$($work -replace '\\','/')/../$(Split-Path $work -Leaf)' && ls /tmp/hm3; r=`$?; umount /tmp/hm3 2>/dev/null; exit `$r"
	Check ($r.Code -ne 0) "マウントの data の .. を断る"

	# 持ち主とモード: ふつうのファイルは既定のユーザーの 0600、www-data は読めない、GPU の部品は root の 0555
	$r = Sh "stat -c '%u %a' '$(Lin $work)/plain.txt'"
	# Windows のファイルには実行のビットが無いので 0777 から umask 077 を引いて 700 (WSL と同じ見え方)
	Check ($r.Out -match '^1000 700') "ふつうのファイルは 1000 の 700 に見える ($($r.Out))"
	$r = Sh "cat '$(Lin $work)/plain.txt'" 'www-data'
	Check ($r.Code -ne 0) "www-data はユーザーのファイルを読めない"
	$u = (Sh "getent passwd 1000 | cut -d: -f1").Out
	$r = Sh "cat '$(Lin $work)/plain.txt'" $u
	Check ($r.Code -eq 0 -and $r.Out -match 'plain') "既定のユーザー ($u) は読める"
	if ($Gpu) {
		$r = Sh 'stat -c "%u %a" /usr/lib/wsl/lib/nvidia-smi'
		Check ($r.Out -match '^0 555') "GPU の部品は root の 555 ($($r.Out))"
		$r = Sh 'nvidia-smi -L | head -1' 'www-data'
		Check ($r.Out -match 'GPU 0') "既定でないユーザー (www-data) でも nvidia-smi ($($r.Out))"
		$r = Sh 'touch /usr/lib/wsl/lib/x 2>&1; echo > /usr/lib/wsl/drivers/x 2>&1; true'
		Check ($r.Out -match 'Read-only|denied') "GPU の部品に書けない"
	}
	# ふつうの読み書きは今までどおり
	$r = Sh "mkdir '$(Lin $work)/d' && echo hi > '$(Lin $work)/d/f' && mv '$(Lin $work)/d/f' '$(Lin $work)/d/g' && cat '$(Lin $work)/d/g' && rm -r '$(Lin $work)/d'"
	Check ($r.Code -eq 0 -and $r.Out -match 'hi') "許した場所では作る、名前を変える、読む、消すができる"
} finally {
	if (Test-Path "$work\junc") { (Get-Item "$work\junc").Delete() }
	if (Test-Path "$work\juncp") { (Get-Item "$work\juncp").Delete() }
	Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
if ($fail) { "$fail 件が失敗"; exit 1 }
'すべて通った'
