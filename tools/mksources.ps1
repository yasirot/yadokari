# 配布物 (DIST.zip) と同じ Releases のページに置くソースを、build\sources に集める
#   tools\mksources.ps1 [-Dist build\DIST.zip] [-Out build\sources]
# 何の、どの版かは、DIST.zip の licenses\SOURCES.txt (tools\mkdist.ps1 が書く) の「名前 版」の行から決める。集めるもの:
#   lkl         LKL_COMMIT のカーネルのソース (MSYS2 の lkl\linux から git archive。lkl.dll と linux-headers の .deb。GPL-2.0)
#   mingw-w64-* 同梱の DLL の MSYS2 のソースのパッケージ (glib、libintl、libiconv は LGPL、libstdc++ と libgcc は GPL-3.0 と例外)
#   glibc       linux-headers の .deb の中の、静的にリンクした道具に入っている glibc (LGPL)。Ubuntu のソースのパッケージ
# yadokari 自身とパッチは、公開のリポジトリの同じタグにある (GitHub が Releases のページに付ける Source code)。
# もうあるファイルは取り直さない
param([string]$Dist, [string]$Out)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $Dist) { $Dist = Join-Path $root 'build\DIST.zip' }
if (-not $Out) { $Out = Join-Path $root 'build\sources' }
$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' }
$curl = Join-Path $env:SystemRoot 'System32\curl.exe'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).ProviderPath

Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path $Dist).ProviderPath)
try {
	$e = $zip.Entries | Where-Object { ($_.FullName -replace '\\', '/') -eq 'yadokari/licenses/SOURCES.txt' }
	if (-not $e) { throw "$Dist に licenses\SOURCES.txt がありません (tools\mkdist.ps1 で作り直してください)" }
	$r = New-Object IO.StreamReader $e.Open(), ([Text.Encoding]::UTF8)
	$lines = $r.ReadToEnd() -split "`r?`n"
	$r.Close()
} finally { $zip.Dispose() }

function Get-Source([string]$url, [string]$name) {
	$to = Join-Path $Out $name
	if (-not (Test-Path $to)) {
		Write-Host "取得: $url"
		& $curl -fsSL --retry 3 --connect-timeout 30 -o "$to.part" $url
		if ($LASTEXITCODE -ne 0) { throw "取得に失敗しました (curl の終了コード $LASTEXITCODE): $url" }
		Move-Item "$to.part" $to
	}
	return $to
}

$keep = @()
foreach ($l in $lines) {
	if ($l -match '^lkl ([0-9a-f]{40})$') {
		$c = $Matches[1]
		$name = "sources-lkl-$($c.Substring(0, 12)).tar.xz"
		$to = Join-Path $Out $name
		if (-not (Test-Path $to)) {
			Write-Host "LKL のソース: $name"
			# shallow の clone でも、そのコミットの木は全部ある
			& "$msys\usr\bin\bash.exe" -lc ('set -eo pipefail; cd /home/$(id -un)/lkl/linux; t=$(cygpath -u "$0"); ' +
				'git archive --format=tar --prefix="lkl-linux-$1/" "$1" | xz -T0 -6 > "$t.part"; mv "$t.part" "$t"') $to $c
			if ($LASTEXITCODE -ne 0) { throw "LKL のソースをまとめられません (終了コード $LASTEXITCODE)" }
		}
		$keep += $name
	} elseif ($l -match '^(mingw-w64-\S+) (\S+)$') {
		$file = "$($Matches[1])-$($Matches[2]).src.tar.zst"
		Get-Source "https://repo.msys2.org/mingw/sources/$file" "sources-$file" | Out-Null
		$keep += "sources-$file"
	} elseif ($l -match '^glibc (([^-\s]+)-\S+)$') {
		$full = $Matches[1]
		$up = $Matches[2]
		$base = "https://launchpad.net/ubuntu/+archive/primary/+sourcefiles/glibc/$full"
		$dsc = Get-Source "$base/glibc_$full.dsc" "sources-glibc_$full.dsc"
		$keep += "sources-glibc_$full.dsc"
		# .dsc の Checksums-Sha256 で確かめる
		$sums = @{}
		foreach ($m in [regex]::Matches([IO.File]::ReadAllText($dsc), '(?m)^ ([0-9a-f]{64}) \d+ (\S+)\r?$')) { $sums[$m.Groups[2].Value] = $m.Groups[1].Value }
		foreach ($f in "glibc_$up.orig.tar.xz", "glibc_$full.debian.tar.xz") {
			$to = Get-Source "$base/$f" "sources-$f"
			if ((Get-FileHash $to).Hash -ne $sums[$f]) { throw "$f が .dsc の sha256 と合いません" }
			$keep += "sources-$f"
		}
	}
}
foreach ($n in 'sources-lkl-', 'sources-mingw-w64-glib2-', 'sources-mingw-w64-gettext-', 'sources-mingw-w64-libiconv-') {
	if (-not ($keep | Where-Object { $_.StartsWith($n) })) { throw "SOURCES.txt に $n のものがありません" }
}
$sha = $keep | Sort-Object | ForEach-Object { "$((Get-FileHash (Join-Path $Out $_)).Hash.ToLower())  $_" }
[IO.File]::WriteAllText((Join-Path $Out 'sources-SHA256SUMS.txt'), ($sha -join "`n") + "`n")
$old = @(Get-ChildItem $Out -File | Where-Object { $_.Name -notin $keep -and $_.Name -ne 'sources-SHA256SUMS.txt' })
if ($old) { Write-Warning "この DIST.zip のものではないファイルがあります: $($old.Name -join ', ')" }
Get-ChildItem $Out -File | Select-Object Name, @{ n = 'MB'; e = { [math]::Round($_.Length / 1MB, 1) } } | Format-Table -AutoSize
