# build\host のビルドの結果から、配布用の build\DIST.zip を作る (使う側に要るものだけ)
#   tools\mkdist.ps1 [-Out build\DIST.zip] [-Src build\host-dev] [-NoSystem]   (-Src は使う側に渡すビルドのフォルダ。既定は build\host)
# 先に tools\build.ps1 (ydkd など) と tools\build.ps1 mksystem.sh (system.img) を済ませておく。
# -NoSystem は system.img を入れない (使う側がもう持っている system.img をそのまま使うとき。2GB を運ばずに済む)
param([string]$Out, [string]$Src, [switch]$NoSystem)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$src = if ($Src) { (Resolve-Path $Src).Path } else { Join-Path $root 'build\host' }
if (-not $Out) { $Out = Join-Path $root 'build\DIST.zip' }
$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' }

$files = @('ydk.exe', 'ydkd.exe', 'ydkproc.exe', 'ydkproc32.exe', 'ydkrdp.exe', 'lkl.dll', 'system.img',
	'libslirp-0.dll', 'libglib-2.0-0.dll', 'libintl-8.dll', 'libiconv-2.dll', 'libpcre2-8-0.dll')
if ($NoSystem) { $files = $files | Where-Object { $_ -ne 'system.img' } }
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
"LKL: https://github.com/lkl/linux $(Get-Content (Join-Path $root 'LKL_COMMIT'))" |
	Set-Content (Join-Path $stage 'licenses\LKL_COMMIT.txt')
# system.img の /opt/ydkg-rail (gui = rail の Weston。tools/build/ydkg-rail.sh が作る)
$rail = Join-Path $root 'build\ydkg-rail-licenses'
if ($NoSystem) {
	# RAIL の Weston は system.img の中のものなので、そのライセンスも入れない
} elseif (Test-Path $rail) {
	Get-ChildItem $rail | ForEach-Object { Copy-Item $_.FullName (Join-Path $stage "licenses\ydkg-rail-$($_.Name)") }
} else {
	Write-Warning "build\ydkg-rail-licenses がありません (system.img に RAIL の Weston が入っていれば、tools/build/ydkg-rail.sh をやり直してください)"
}

# system.img の /opt/ydk-mesa (win32-gpu-rail で絵を読み戻さずに渡す Mesa。tools/build/mesa-ydk.sh が作り、
# tools/image/system-setup.sh が入れる) のライセンス
$ml = Join-Path $root 'build\ydk-mesa-license.rst'
if (-not $NoSystem -and (Test-Path $ml)) {
	Copy-Item $ml (Join-Path $stage 'licenses\ydk-mesa-license.rst')
	"system.img の /opt/ydk-mesa: Mesa 25.2.8 (https://gitlab.freedesktop.org/mesa/mesa) に yadokari の patches/mesa-ydk を当てたもの" |
		Set-Content (Join-Path $stage 'licenses\ydk-mesa-SOURCE.txt')
}
# system.img の /opt/ydk-mesa-native (native_gpu のディストリに ydkd が差し込む Mesa。tools/build/mesa-ydk-native.sh)
$mn = Join-Path $root 'build\ydk-mesa-native-license.rst'
if (-not $NoSystem -and (Test-Path $mn)) {
	Copy-Item $mn (Join-Path $stage 'licenses\ydk-mesa-native-license.rst')
	"system.img の /opt/ydk-mesa-native: Mesa 25.2.8 (https://gitlab.freedesktop.org/mesa/mesa) に yadokari の patches/mesa-ydk と patches/mesa-android を当て、Windows の d3d12.dll を直接呼ぶ形 (YDK_MSABI) でビルドしたもの" |
		Set-Content (Join-Path $stage 'licenses\ydk-mesa-native-SOURCE.txt')
}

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
	foreach ($rel in $wl.Keys) {
		$file = Join-Path "$msys\mingw64\share\licenses" $rel
		if (-not (Test-Path $file)) { throw "ライセンスがありません: $file" }
		Copy-Item $file (Join-Path $stage "licenses\$($wl[$rel])")
	}
	$mesa = Join-Path $root 'build\mesa-win\docs\license.rst'
	if (Test-Path $mesa) { Copy-Item $mesa (Join-Path $stage 'licenses\waydroid-mesa-license.rst') }
	@(
		"waydroid\vk32\vulkan_dzn.dll: Mesa 25.2.8 (https://gitlab.freedesktop.org/mesa/mesa) の dzn に yadokari の patches/mesa-win を当てたもの"
		"waydroid\vendor\lib64: Mesa 25.2.8 の d3d12 に yadokari の patches/mesa-ydk と patches/mesa-android を当て、Android 向けにビルドしたもの (tools/build/mesa-android.sh)"
		"waydroid\vendor\lib\hw\vulkan.waydroid.so: yadokari の tools/vk32/icd.c (MIT)"
	) | Set-Content (Join-Path $stage 'licenses\waydroid-SOURCE.txt')
} else {
	Write-Warning "$wd がありません (Waydroid の GPU の道の部品。tools/build/mesa-win.sh と build-progs.sh が置きます)"
}

if (Test-Path $Out) { Remove-Item -Force $Out }
Add-Type -AssemblyName System.IO.Compression.FileSystem
# system.img が 2GB あるので Compress-Archive ではなく ZipFile (Zip64 になる) を使う
[IO.Compression.ZipFile]::CreateFromDirectory((Split-Path $stage), $Out, [IO.Compression.CompressionLevel]::Optimal, $false)
Remove-Item -Recurse -Force (Split-Path $stage)
$z = Get-Item $Out
"{0} ({1:N0} MB)" -f $z.FullName, ($z.Length / 1MB)
