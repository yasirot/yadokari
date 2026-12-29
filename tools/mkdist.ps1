# build\host のビルドの結果から、配布用の build\DIST.zip を作る (使う側に要るものだけ)
#   tools\mkdist.ps1 [-Out build\DIST.zip] [-Src build\host-dev]   (-Src は使う側に渡すビルドのフォルダ。既定は build\host)
# 先に tools\build.ps1 (ydkd など) と、WSL2 で作るもの (docs/build.md の「WSL2 が要るもの」) を済ませておく。
# system.img は入れない。中身の大部分は Debian のパッケージで、配ると GPL などのソース (約 1GB) も出すことになる。代わりに、
# 使う人の PC で組み立てるもの (system フォルダ。tools/dist/mksystem.ps1、自前の Weston と Mesa) を入れる。
# 配るときは、tools\mksources.ps1 が作るソースも同じ場所に置く
param([string]$Out, [string]$Src)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$src = if ($Src) { (Resolve-Path $Src).Path } else { Join-Path $root 'build\host' }
if (-not $Out) { $Out = Join-Path $root 'build\DIST.zip' }
$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' }

$files = @('ydk.exe', 'ydkd.exe', 'ydkproc.exe', 'ydkproc32.exe', 'ydkrdp.exe', 'lkl.dll',
	'libslirp-0.dll', 'libglib-2.0-0.dll', 'libintl-8.dll', 'libiconv-2.dll', 'libpcre2-8-0.dll')
$missing = $files | Where-Object { -not (Test-Path (Join-Path $src $_)) }
if ($missing) { throw "$src にありません: $($missing -join ', ')" }
# 外部モジュールのビルドに使う linux-headers の .deb (tools/build/lkl-extmod.sh。WSL2 が要る)。lkl.dll と同じカーネルの
# ものだけを入れる
$debs = @(Get-ChildItem $src -Filter 'linux-headers-*_amd64.deb')
if ($debs.Count -gt 1) { throw "$src に linux-headers-*_amd64.deb が $($debs.Count) 個あります" }
if ($debs.Count -eq 0) {
	Write-Warning "$src に linux-headers-*_amd64.deb がありません (外部モジュールのビルドに使うもの。tools\wsl-build.ps1 が作ります)"
} else {
	$rel = $debs[0].Name -replace '^linux-headers-(.*)_amd64\.deb$', '$1'
	if (-not (Select-String -Path (Join-Path $src 'lkl.dll') -SimpleMatch $rel -Quiet)) {
		throw "$($debs[0].Name) は lkl.dll のカーネルのもの ($rel) ではありません (tools\wsl-build.ps1 でそろえてください)"
	}
	$files += $debs[0].Name
}

# DLL のライセンス (MSYS2 の ucrt64 のパッケージのもの)
$licenses = @{
	'libslirp\COPYRIGHT'                = 'libslirp-COPYRIGHT'
	'glib2\COPYING'                     = 'glib2-COPYING'
	'gettext-runtime\intl\COPYING.LIB'  = 'libintl-COPYING.LIB'
	'libiconv\COPYING.LIB'              = 'libiconv-COPYING.LIB'
	'pcre2\LICENCE.md'                  = 'pcre2-LICENCE.md'
}

$stage = Join-Path $root 'build\dist\yadokari'
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force (Join-Path $stage 'licenses') | Out-Null
foreach ($f in $files) { Copy-Item (Join-Path $src $f) $stage }
# デバッグ情報を落とす (ビルドした PC のパスとユーザー名が入っている。番地は変わらないので、落ちたときは $src の exe で調べる)
foreach ($f in $files | Where-Object { $_ -like '*.exe' }) {
	& "$msys\usr\bin\bash.exe" -lc '/opt/bin/x86_64-w64-mingw32-strip --strip-debug "$(cygpath -u "$0")"' (Join-Path $stage $f)
	if ($LASTEXITCODE -ne 0) { throw "strip が失敗しました: $f" }
}
Copy-Item (Join-Path $root 'tools\dist\README.txt') $stage
Copy-Item (Join-Path $root 'tools\dist\ydk.conf') (Join-Path $stage 'ydk.conf.sample')
# yadokari は MIT、lkl.dll (LKL) は GPL-2.0。lkl.dll を読み込む ydkd.exe と、src/runtime/seccomp.c (GPL-2.0) を含む
# ydkproc.exe も GPL-2.0 の条件に従う。どのファイルが何かは NOTICE.md
Copy-Item (Join-Path $root 'LICENSE') (Join-Path $stage 'licenses\LICENSE')
Copy-Item (Join-Path $root 'LICENSES\GPL-2.0.txt') (Join-Path $stage 'licenses\GPL-2.0.txt')
Copy-Item (Join-Path $root 'NOTICE.md') (Join-Path $stage 'licenses\NOTICE.md')
foreach ($rel in $licenses.Keys) {
	$file = Join-Path "$msys\ucrt64\share\licenses" $rel
	if (-not (Test-Path $file)) { throw "ライセンスがありません: $file" }
	Copy-Item $file (Join-Path $stage "licenses\$($licenses[$rel])")
}

# MSYS2 からコピーした DLL の、パッケージの版。SOURCES.txt に書くので、入っているパッケージのものと同じか確かめる
$versions = @{}
function Add-Msys2Dll([string]$dir, [string]$prefix, [hashtable]$dlls) {
	foreach ($dll in $dlls.Keys) {
		$name = "$prefix-$($dlls[$dll])"
		$desc = @(Get-ChildItem "$msys\var\lib\pacman\local" -Directory -Filter "$name-*" | ForEach-Object {
			$d = Get-Content (Join-Path $_.FullName 'desc')
			if ($d[[array]::IndexOf($d, '%NAME%') + 1] -eq $name) { , $d } })
		if ($desc.Count -ne 1) { throw "MSYS2 のパッケージ $name が見つかりません" }
		$d = $desc[0]
		if ((Get-FileHash (Join-Path $dir $dll)).Hash -ne (Get-FileHash "$msys\$(if ($prefix -match 'ucrt') { 'ucrt64' } else { 'mingw64' })\bin\$dll").Hash) {
			throw "$dir\$dll は、今の MSYS2 の $name のものと違います (ビルドし直してください)"
		}
		$base = $d[[array]::IndexOf($d, '%BASE%') + 1]
		$ver = $d[[array]::IndexOf($d, '%VERSION%') + 1]
		if ($versions[$base] -and $versions[$base] -ne $ver) { throw "$base の版が 2 つあります: $($versions[$base])、$ver" }
		$versions[$base] = $ver
	}
}
Add-Msys2Dll $src 'mingw-w64-ucrt-x86_64' @{ 'libslirp-0.dll' = 'libslirp'; 'libglib-2.0-0.dll' = 'glib2'
	'libintl-8.dll' = 'gettext-runtime'; 'libiconv-2.dll' = 'libiconv'; 'libpcre2-8-0.dll' = 'pcre2' }

# system.img を組み立てるもの (ydk --setup。src/ydk/sysimg.c)。version.txt は中身から決め、変わったら ydk が知らせる
$sys = Join-Path $stage 'system'
New-Item -ItemType Directory $sys | Out-Null
$mk = Join-Path $root 'tools\dist\mksystem.ps1'
Copy-Item $mk $sys
$sum = "mksystem.ps1 $((Get-FileHash $mk).Hash)`n"
foreach ($f in (& $mk -ListFiles)) {
	$from = Join-Path $root $f
	if (-not (Test-Path $from)) { throw "$from がありません (docs/build.md の「WSL2 が要るもの」)" }
	$to = Join-Path "$sys\tree" $f
	New-Item -ItemType Directory -Force (Split-Path $to) | Out-Null
	Copy-Item $from $to
	$sum += "$f $((Get-FileHash $from).Hash)`n"
}
$sha = [Security.Cryptography.SHA256]::Create().ComputeHash([Text.Encoding]::UTF8.GetBytes($sum))
[IO.File]::WriteAllText("$sys\version.txt", (-join ($sha[0..5] | ForEach-Object { $_.ToString('x2') })) + "`n")
# その中の自前の Weston と Mesa のライセンス (tools/build の ydkg-rail.sh、mesa-ydk.sh、mesa-ydk-native.sh が置く)
$rail = Join-Path $root 'build\ydkg-rail-licenses'
foreach ($f in 'FreeRDP-LICENSE', 'weston-COPYING', 'wslg-LICENSE', 'SOURCES.txt') { Copy-Item "$rail\$f" "$stage\licenses\ydkg-rail-$f" }
Copy-Item (Join-Path $root 'build\ydk-mesa-license.rst') "$stage\licenses\ydk-mesa-license.rst"
Copy-Item (Join-Path $root 'build\ydk-mesa-native-license.rst') "$stage\licenses\ydk-mesa-native-license.rst"
$srcs = @(
	"system\tree\build\ydkg-rail.tar: ydkg-rail-SOURCES.txt"
	"system\tree\build\ydk-mesa.tar: Mesa 25.2.8 (https://gitlab.freedesktop.org/mesa/mesa) に yadokari の patches/mesa-ydk を当てたもの。ydk-nest は yadokari の src/ydk-nest (MIT)"
	"system\tree\build\ydk-mesa-native.tar: Mesa 25.2.8 に yadokari の patches/mesa-ydk と patches/mesa-android を当て、Windows の d3d12.dll を直接呼ぶ形 (YDK_MSABI) でビルドしたもの"
)

# Waydroid の GPU の道の部品 (ydkd.exe と同じフォルダの waydroid。tools/build/build-progs.sh と mesa-win.sh が置く):
#   waydroid\vendor  ydkd が Waydroid の overlay に置く Android の Mesa と 32 ビットの Vulkan のブリッジの HAL (src/ydkd/waydroid.c)
#   waydroid\vk32    32 ビットのブリッジが ydkproc32 で読む dzn (Mesa の Vulkan on D3D12) と、それが使う MSYS2 の mingw64 の DLL
$wd = Join-Path $src 'waydroid'
if (Test-Path (Join-Path $wd 'vk32\vulkan_dzn.dll')) {
	Copy-Item -Recurse $wd (Join-Path $stage 'waydroid')
	# Waydroid を入れる一式 (ディストリの中で展開して install.sh。tools/waydroid/mkpkg.ps1)
	& (Join-Path $root 'tools\waydroid\mkpkg.ps1') -Out (Join-Path $stage 'waydroid\ydk-waydroid.tar.gz') | Out-Null
	# 入れる・動かす入口 (waydroid_install.bat、waydroid.bat。中身は waydroid フォルダーの PowerShell)
	foreach ($f in 'waydroid_install.bat', 'waydroid.bat') { Copy-Item (Join-Path $root "tools\dist\$f") $stage }
	foreach ($f in 'waydroid_install.ps1', 'waydroid.ps1') { Copy-Item (Join-Path $root "tools\dist\$f") (Join-Path $stage 'waydroid') }
	$wl = @{
		'libgcc\COPYING.RUNTIME'   = 'libgcc-COPYING.RUNTIME'
		'libgcc\COPYING3'          = 'libgcc-COPYING3'
		'libwinpthread\COPYING'    = 'libwinpthread-COPYING'
		'spirv-tools\LICENSE'      = 'spirv-tools-LICENSE'
		'libsystre\LICENSE'        = 'libsystre-LICENSE'
		'libtre\LICENSE'           = 'libtre-LICENSE'
	}
	Add-Msys2Dll (Join-Path $wd 'vk32') 'mingw-w64-x86_64' @{ 'libintl-8.dll' = 'gettext-runtime'; 'libiconv-2.dll' = 'libiconv'
		'libstdc++-6.dll' = 'libstdc++'; 'libgcc_s_seh-1.dll' = 'libgcc'; 'libwinpthread-1.dll' = 'libwinpthread'
		'libSPIRV-Tools.dll' = 'spirv-tools'; 'libsystre-0.dll' = 'libsystre'; 'libtre-5.dll' = 'libtre' }
	foreach ($rel in $wl.Keys) {
		$file = Join-Path "$msys\mingw64\share\licenses" $rel
		if (-not (Test-Path $file)) { throw "ライセンスがありません: $file" }
		Copy-Item $file (Join-Path $stage "licenses\$($wl[$rel])")
	}
	Copy-Item (Join-Path $root 'build\mesa-win-license.rst') (Join-Path $stage 'licenses\waydroid-mesa-license.rst')
	$srcs += @(
		"waydroid\vk32\vulkan_dzn.dll: Mesa 25.2.8 (https://gitlab.freedesktop.org/mesa/mesa) の dzn に yadokari の patches/mesa-win を当てたもの"
		"waydroid\vendor\lib64: Mesa 25.2.8 の d3d12 に yadokari の patches/mesa-ydk と patches/mesa-android を当て、Android 向けにビルドしたもの (tools/build/mesa-android.sh)"
		"waydroid\vendor\lib\hw\vulkan.waydroid.so: yadokari の tools/vk32/icd.c (MIT)"
	)
} else {
	Write-Warning "$wd がありません (Waydroid の GPU の道の部品。tools/build/mesa-win.sh と build-progs.sh が置きます)"
}

# どのソースから作ったか。tools\mksources.ps1 はこの中の「名前 版」の行を読んで、ソースを集める
$commit = git -C $root log -1 --format='%cs %h'
if (git -C $root status --porcelain) { Write-Warning 'コミットしていない変更があります (SOURCES.txt のコミットと中身が合いません)' }
$glibc = @()
if ($debs.Count) {
	$ctl = (& "$msys\usr\bin\bash.exe" -lc 'ar p "$(cygpath -u "$0")" control.tar.gz | tar -xzO ./control' $debs[0].FullName) -join "`n"
	if ($ctl -notmatch '(?m)^Built-Using: glibc \(= (\S+)\)$') { throw "$($debs[0].Name) に Built-Using がありません (tools\wsl-build.ps1 で作り直してください)" }
	$glibc = @("glibc $($Matches[1])")
}
$nl = [Environment]::NewLine
$text = @(
	"yadokari ($commit) の配布物のソース"
	''
	"yadokari: https://github.com/yasirot/yadokari の、この配布物と同じ Releases のタグ。下の patches と src もその中にある"
	"DIST.zip と同じ Releases のページに、次のソースを置いてある。名前は sources- で始まる"
	''
	"lkl $((Get-Content (Join-Path $root 'LKL_COMMIT')).Trim())"
) + @($versions.Keys | Where-Object { $_ -match '-(glib2|gettext|libiconv|gcc)$' } | Sort-Object | ForEach-Object { "$_ $($versions[$_])" }) + $glibc + @(
	''
	'lkl は lkl.dll と linux-headers の .deb (GPL-2.0)。https://github.com/lkl/linux に patches/lkl を当てる'
	'mingw-w64-* は DLL (LGPL など) の MSYS2 のソースのパッケージ。glibc は linux-headers の .deb の中の道具に入っている (LGPL)'
	''
	'ソースを添えなくてよいもの (BSD や MIT など)'
	''
) + @($versions.Keys | Where-Object { $_ -notmatch '-(glib2|gettext|libiconv|gcc)$' } | Sort-Object | ForEach-Object { "$_ $($versions[$_]) (https://packages.msys2.org/base/$_)" }) + $srcs
[IO.File]::WriteAllText("$stage\licenses\SOURCES.txt", ($text -join $nl) + $nl, (New-Object Text.UTF8Encoding $true))

# 公開に出したくない語 (tools\export-public.ps1 と同じ download\export-deny.txt) と、この PC のパスが入っていれば止める
$words = @((Split-Path -Leaf $root), "home/$env:USERNAME", "Users\$env:USERNAME") | Where-Object { $_ -ne 'yadokari' }
$denyFile = Join-Path $root 'download\export-deny.txt'
if (Test-Path $denyFile) { $words += Get-Content $denyFile | Where-Object { $_.Trim().Length -ge 4 -and $_ -notmatch '^\s*#' } | ForEach-Object { $_.Trim() } }
$latin = [Text.Encoding]::GetEncoding(28591)
foreach ($f in Get-ChildItem $stage -Recurse -File) {
	$body = $latin.GetString([IO.File]::ReadAllBytes($f.FullName))
	foreach ($w in $words) {
		foreach ($enc in [Text.Encoding]::UTF8, [Text.Encoding]::Unicode) {
			if ($body.IndexOf($latin.GetString($enc.GetBytes($w)), [StringComparison]::OrdinalIgnoreCase) -ge 0) {
				throw "出したくない語かこの PC のパスが入っています: $($f.FullName.Substring($stage.Length + 1)) ($($w.Substring(0, 2))…)"
			}
		}
	}
}

if (Test-Path $Out) { Remove-Item -Force $Out }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::CreateFromDirectory((Split-Path $stage), $Out, [IO.Compression.CompressionLevel]::Optimal, $false)
Remove-Item -Recurse -Force (Split-Path $stage)
$z = Get-Item $Out
"{0} ({1:N0} MB)" -f $z.FullName, ($z.Length / 1MB)
