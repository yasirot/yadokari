# システムディストリ (system.img) を、使う人の PC で組み立てる。MSYS2 も WSL2 も管理者の権限も要らない
#   ydk --setup (配布物。ydk --install なども、system.img が無ければこれを動かす。src/ydk/sysimg.c)
#   powershell -ExecutionPolicy Bypass -File mksystem.ps1 [-Out system.img] [-Force]
# system.img の中身の大部分は Debian のパッケージなので、yadokari からは配らず、使う人が Docker Hub と Debian の
# サーバーから取ってくる形にする (配ると GPL などのソースも一緒に出すことになる)。yadokari が配るのは、自前でビルドした
# Weston と Mesa (MIT、Apache-2.0 など) とスクリプトだけ。することは:
#   1. Docker Hub から busybox:musl と debian:trixie-slim を取ってくる (sha256 で確かめる)
#   2. ydkd --ram-root で ext4 のイメージを作り、Debian を展開する (tools/image/mkrootfs-lkl.sh。mke2fs は、メモリの上に
#      展開した Debian に apt-get で入れて使う)
#   3. そのイメージの中で apt-get などを動かす (tools/image/system-setup.sh)
# Linux 側のスクリプトは tools/image/mksystem.sh (MSYS2 で作るとき) と同じもの。リポジトリと同じ並びのフォルダ (-Tree) から読む
#   -Tree   tools\image、build\*.tar、src\ydk-start-session のあるフォルダ。省くと、このスクリプトの隣の tree か、リポジトリ
#   -Ydkd   使う ydkd.exe。省くと、1 つ上のフォルダのものか、リポジトリの build\host のもの
#   -Work   作業のフォルダ (取得したもので 100MB ほど)。省くと一時フォルダに作り、終わったら消す
#   -ListFiles   -Tree から読むファイルの一覧を出して終わる (tools/mkdist.ps1 が配布物に入れるものを決める)
# Windows PowerShell 5.1 でも動くように書く (BOM 付きの UTF-8 で保存する)
param([string]$Out, [string]$Tree, [string]$Ydkd, [string]$Work, [int64]$Size = 1GB, [switch]$Force, [switch]$ListFiles)
$ErrorActionPreference = 'Stop'

# Linux 側に渡すもの。tar が 1 つでも無いと system-setup.sh は知らせるだけで進むので、下で確かめて止める
$need = @('tools\image\mkrootfs-lkl.sh', 'tools\image\system-setup.sh', 'src\ydk-start-session\ydk-start-session',
	'build\ydkg-rail.tar', 'build\ydk-mesa.tar', 'build\ydk-mesa-native.tar')
$need += @('ydk-docker-pull', 'ydk-fixup', 'ydk-import', 'ydkg-init', 'ydkg-weston' | ForEach-Object { "tools\image\system\$_" })
if ($ListFiles) { return $need }

# 出力は UTF-8 (ydkd と ydk.exe に合わせる)。エラーは理由の 1 行だけを出す
$oldEnc = $null
try { $oldEnc = [Console]::OutputEncoding; [Console]::OutputEncoding = New-Object Text.UTF8Encoding $false } catch { }
function Restore-Encoding { if ($oldEnc) { try { [Console]::OutputEncoding = $oldEnc } catch { } } }
trap {
	[Console]::Error.WriteLine("mksystem: $($_.Exception.Message)")
	Restore-Encoding
	exit 1
}
$here = $PSScriptRoot
$repo = Split-Path -Parent (Split-Path -Parent $here)
if (-not $Tree) {
	$Tree = Join-Path $here 'tree'
	if (-not (Test-Path $Tree)) { $Tree = $repo }
}
if (-not $Ydkd) {
	$Ydkd = Join-Path (Split-Path -Parent $here) 'ydkd.exe'
	if (-not (Test-Path $Ydkd)) { $Ydkd = Join-Path $repo 'build\host\ydkd.exe' }
}
if (-not (Test-Path $Ydkd)) { throw "ydkd.exe がありません: $Ydkd" }
$Ydkd = (Resolve-Path $Ydkd).ProviderPath
if (-not $Out) { $Out = Join-Path (Split-Path -Parent $Ydkd) 'system.img' }
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
if ((Test-Path $Out) -and -not $Force) { throw "$Out がもうあります (作り直すなら -Force)" }

# Windows に入っている curl と tar (PowerShell 5.1 の curl は別のものの別名なので、場所で指す)
$curl = Join-Path $env:SystemRoot 'System32\curl.exe'
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
foreach ($t in $curl, $tar) { if (-not (Test-Path $t)) { throw "$t がありません" } }

foreach ($f in $need) { if (-not (Test-Path (Join-Path $Tree $f))) { throw "ありません: $(Join-Path $Tree $f)" } }

# 同時に 2 つ動かさない (後のほうが、作っている途中の .part を消してしまう)。終わるとファイルも消える
try {
	$lock = [IO.FileStream]::new("$Out.lock", [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None, 1, [IO.FileOptions]::DeleteOnClose)
} catch {
	throw "$Out を作れません (ほかで組み立てている途中か、書けないフォルダです): $($_.Exception.GetBaseException().Message)"
}
# 使っている最中なら、数分かけて作った後でなく、ここで止める
if (Test-Path $Out) {
	try { [IO.File]::Open($Out, 'Open', 'ReadWrite', 'None').Close() } catch {
		throw "$Out を使っているプロセスがあります。動いているディストリを ydk -n 名前 --shutdown で止めてから、やり直してください"
	}
}

$ownWork = -not $Work
if ($ownWork) { $Work = Join-Path ([IO.Path]::GetTempPath()) ('ydk-system-' + [guid]::NewGuid().ToString('N')) }
$Work = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Work)
New-Item -ItemType Directory -Force $Work | Out-Null

function Invoke-Curl {
	$o = & $curl -fsSL --retry 3 --connect-timeout 30 @args
	if ($LASTEXITCODE -ne 0) { throw "取得に失敗しました (curl の終了コード $LASTEXITCODE): $($args[-1])" }
	return ($o -join "`n")
}

# Docker Hub からイメージの層を取り、パスを返す (tools/image/system/ydk-docker-pull と同じ手順)。層は sha256 で確かめる
$registry = 'https://registry-1.docker.io'
$accept = 'Accept: application/vnd.oci.image.index.v1+json,application/vnd.docker.distribution.manifest.list.v2+json,' +
	'application/vnd.oci.image.manifest.v1+json,application/vnd.docker.distribution.manifest.v2+json'
function Get-DockerLayer([string]$name, [string]$tag) {
	Write-Host "Docker Hub から ${name}:$tag を取得します"
	$token = (Invoke-Curl "https://auth.docker.io/token?service=registry.docker.io&scope=repository:library/${name}:pull" | ConvertFrom-Json).token
	$auth = "Authorization: Bearer $token"
	$man = Invoke-Curl -H $auth -H $accept "$registry/v2/library/$name/manifests/$tag" | ConvertFrom-Json
	if ($man.manifests) {
		$m = @($man.manifests | Where-Object { $_.platform.os -eq 'linux' -and $_.platform.architecture -eq 'amd64' })
		if (-not $m.Count) { throw "${name}:$tag に linux/amd64 がありません" }
		$man = Invoke-Curl -H $auth -H $accept "$registry/v2/library/$name/manifests/$($m[0].digest)" | ConvertFrom-Json
	}
	$layers = @($man.layers)
	if ($layers.Count -ne 1) { throw "${name}:$tag の層が 1 つではありません ($($layers.Count) 個)" }
	$dig = $layers[0].digest
	if ($dig -notmatch '^sha256:([0-9a-f]{64})$') { throw "知らないダイジェスト: $dig" }
	$hex = $Matches[1]
	$path = Join-Path $Work "$name-$hex.tar.gz"
	if (-not (Test-Path $path)) {
		Invoke-Curl -H $auth -o "$path.part" "$registry/v2/library/$name/blobs/$dig" | Out-Null
		if ((Get-FileHash -Algorithm SHA256 "$path.part").Hash -ne $hex) {
			Remove-Item -Force "$path.part"
			throw "ダイジェストが合いません: ${name}:$tag $dig"
		}
		Move-Item "$path.part" $path
	}
	return $path
}

# LKL の中から見たパス (C:\x → /mnt/c/x)
function Get-LinuxPath([string]$p) {
	if ($p -notmatch '^([A-Za-z]):\\(.*)$') { throw "Linux から読める形にできません (ドライブの上のフォルダを使ってください): $p" }
	return '/mnt/' + $Matches[1].ToLower() + '/' + ($Matches[2] -replace '\\', '/')
}

$part = "$Out.part"
$sw = [Diagnostics.Stopwatch]::StartNew()
try {
	# 1. 取得する
	$bbTar = Get-DockerLayer 'busybox' 'musl'
	$debian = Get-DockerLayer 'debian' 'trixie-slim'

	# busybox (静的リンク)。層の bin の中は 1 つのファイルへのハードリンクなので、bin を丸ごと展開してから使う
	$bbDir = Join-Path $Work 'busybox'
	if (Test-Path $bbDir) { Remove-Item -Recurse -Force $bbDir }
	New-Item -ItemType Directory $bbDir | Out-Null
	& $tar -xzf $bbTar -C $bbDir bin
	if ($LASTEXITCODE -ne 0) { throw "busybox を展開できません (tar の終了コード $LASTEXITCODE)" }
	$bb = Join-Path $Work 'busybox.bin'
	Copy-Item -Force (Join-Path $bbDir 'bin\busybox') $bb
	Remove-Item -Recurse -Force $bbDir
	$head = New-Object byte[] 4
	$fs = [IO.File]::OpenRead($bb)
	try { $fs.Read($head, 0, 4) | Out-Null } finally { $fs.Close() }
	if ($head[0] -ne 0x7f -or $head[1] -ne 0x45 -or $head[2] -ne 0x4c -or $head[3] -ne 0x46) { throw 'busybox が ELF ではありません' }

	# ydkd.exe のフォルダは Linux から見えない (ydkd のセキュリティ) ので、スクリプトと tar を作業のフォルダにコピーして読ませる
	$tr = Join-Path $Work 'tree'
	if (Test-Path $tr) { Remove-Item -Recurse -Force $tr }
	foreach ($f in $need) {
		$dst = Join-Path $tr $f
		New-Item -ItemType Directory -Force (Split-Path -Parent $dst) | Out-Null
		Copy-Item (Join-Path $Tree $f) $dst
	}
	$img = Join-Path $tr 'tools\image'

	# 2. 空のイメージを作り、ext4 にして Debian を展開する (ydkd がスパースファイルにするので、使った分だけディスクを使う)
	if (Test-Path $part) { Remove-Item -Force $part }
	$fs = [IO.File]::Create($part)
	try { $fs.SetLength($Size) } finally { $fs.Close() }
	$lbb = Get-LinuxPath $bb
	& $Ydkd --no-tty --no-gpu --ram-root --disk $part $lbb sh (Get-LinuxPath (Join-Path $img 'mkrootfs-lkl.sh')) `
		$lbb (Get-LinuxPath $debian) debian (Get-LinuxPath $debian)
	if ($LASTEXITCODE -ne 0) { throw "ext4 のイメージを作れませんでした (終了コード $LASTEXITCODE)" }

	# 3. 中でパッケージを入れる
	Write-Host 'Debian のパッケージを入れます (数分かかります)'
	& $Ydkd --no-tty --no-gpu $part /bin/sh (Get-LinuxPath (Join-Path $img 'system-setup.sh'))
	if ($LASTEXITCODE -ne 0) { throw "system-setup.sh が失敗しました (終了コード $LASTEXITCODE)" }

	# ジャーナルが残っていると、読み取り専用でマウントしたときに中身の一部が見えない (mksystem.sh と同じ確認。
	# ext4 のスーパーブロックの s_feature_incompat の RECOVER)
	$b = New-Object byte[] 4
	$fs = [IO.File]::OpenRead($part)
	try { $fs.Seek(1024 + 0x60, 'Begin') | Out-Null; $fs.Read($b, 0, 4) | Out-Null } finally { $fs.Close() }
	if ([BitConverter]::ToUInt32($b, 0) -band 4) { throw 'イメージにジャーナルが残っています (もう一度実行してください)' }

	$pk = Join-Path $tr 'build\system-packages.txt'
	if (Test-Path $pk) { Copy-Item -Force $pk ([IO.Path]::ChangeExtension($Out, '.packages.txt')) }
	if (Test-Path $Out) {
		try { Remove-Item -Force $Out } catch { throw "$Out を置き換えられません。使っているディストリを ydk -n 名前 --shutdown で止めてください" }
	}
	Move-Item $part $Out
	# どの版の system フォルダから作ったか (ydk.exe が version.txt と比べる)
	$ver = Join-Path $here 'version.txt'
	if (Test-Path $ver) { Copy-Item -Force $ver ([IO.Path]::ChangeExtension($Out, '.version.txt')) }
	Write-Host ("できました: {0} ({1:mm\:ss})" -f $Out, $sw.Elapsed)
} finally {
	if (Test-Path $part) { Remove-Item -Force $part -ErrorAction SilentlyContinue }
	if ($ownWork) { Remove-Item -Recurse -Force $Work -ErrorAction SilentlyContinue }
	$lock.Close()
}
Restore-Encoding
