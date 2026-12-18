# Phase 1 の動作確認: busybox のアプレットをいくつか動かす
# 既定は分離構成 (ydkd + ydkproc)。単一プロセス版は -Exe build\host\ydkrun.exe。ydkproc は既定で閉じ込める
# (docs/security.md)。-NoSandbox で閉じ込めずに (ydkd --no-sandbox)
param(
	[string]$Exe = "$PSScriptRoot\..\build\host\ydkd.exe",
	[string]$Img = "$PSScriptRoot\..\build\rootfs.img",
	[switch]$NoSandbox
)
$tmp = [System.IO.Path]::GetTempPath()
$tolx = { param($w) '/mnt/' + $w.Substring(0, 1).ToLower() + ($w.Substring(2) -replace '\\', '/') }
$bt = [System.IO.Path]::GetFullPath("$PSScriptRoot\..\build\tests")
# busybox の rootfs.img (WSL の tools/image/mkrootfs.sh で作っていた) が無ければ Ubuntu のイメージを使い、
# rootfs.img に入れていたテストのプログラムは tests/linux/build-tests.sh が build/tests に作ったものを hostfs から動かす。
# Ubuntu のイメージには vim が要る (tty の vim.txt。apt-get install vim)
$map = @{}
if (-not $PSBoundParameters.ContainsKey('Img') -and -not (Test-Path $Img)) {
	$Img = [System.IO.Path]::GetFullPath("$PSScriptRoot\..\build\ubuntu-test.img")
	"rootfs.img が無いので $Img と build\tests のプログラムを使う"
	$map = @{
		'/bin/busybox' = 'busybox'; '/bin/sysbench' = 'sysbench'; '/bin/sigtest' = 'sigtest'; '/bin/thrtest' = 'thrtest'
		'/usr/bin/dyntest' = 'dyntest'; '/usr/bin/thrtest-dyn' = 'thrtest-dyn'; '/usr/bin/sigtest-dyn' = 'sigtest-dyn'
		'/bin/nettest' = 'nettest'
	}
}
$cases = @(
	@('/bin/busybox', 'echo', 'hello'),
	@('/bin/busybox', 'uname', '-a'),
	@('/bin/busybox', 'cat', '/etc/motd'),
	@('/bin/busybox', 'ls', '-l', '/'),
	@('/bin/busybox', 'ls', '-la', '/etc'),
	@('/bin/busybox', 'wc', '-c', '/bin/busybox'),
	@('/bin/busybox', 'sh', '-c', 'echo shell builtin; cd /etc; pwd; x=$((6*7)); echo answer=$x'),
	@('/bin/busybox', 'sh', '-c', 'echo hi > /tmp/a; read l < /tmp/a; echo "read back: $l"'),
	@('/bin/busybox', 'mkdir', '-p', '/tmp/d1/d2'),
	@('/bin/busybox', 'ls', '-R', '/tmp'),
	@('/bin/busybox', 'df', '-h', '/'),
	@('/bin/busybox', 'cat', '/proc/version'),
	@('/bin/busybox', 'date'),
	@('/bin/sysbench', '20000')   # syscall の前後でレジスタが保たれるか (速い経路と int3 経路)
)
if ($Exe -notmatch 'ydkrun') {
	# 分離構成だけ: fork / execve / パイプ (Phase 2b)、シグナル (Phase 2c)、スレッド (Phase 2d)
	$cases += , @('/bin/busybox', 'sh', '-c', 'ls / | wc -l; x=$(echo sub); echo $x; sleep 1 & wait; echo waited')
	$cases += , @('/bin/sigtest')
	$cases += , @('/bin/thrtest')
	# 動的リンク (Phase 2e): ld.so、共有ライブラリの mmap(PROT_EXEC)、dlopen
	$cases += , @('/usr/bin/dyntest')
	$cases += , @('/usr/bin/bash', '-c', 'echo $BASH_VERSION; ls -l /proc/version | wc -l; for i in 1 2 3; do echo -n $i; done; echo')
	$cases += , @('/usr/bin/thrtest-dyn')
	$cases += , @('/usr/bin/sigtest-dyn')
	# サーバー機能 (Phase 3): ソケット (Winsock の中継)、epoll、eventfd など、AF_UNIX、共有メモリ、SysV IPC
	$cases += , @('/bin/nettest')
	# hostfs (Phase 4b): Windows のドライブ。%TEMP% の下 (ふつうは NTFS) に Windows 側で用意して、
	# /mnt/<ドライブ>/... から使う
	$hfs = Join-Path ([System.IO.Path]::GetTempPath()) 'lkl-hostfs-test'
	if (Test-Path -LiteralPath $hfs) { Remove-Item -LiteralPath $hfs -Recurse -Force }
	New-Item -ItemType Directory -Force "$hfs\sub" | Out-Null
	Set-Content -LiteralPath "$hfs\hello.txt" -Value 'hello from windows' -Encoding utf8NoBOM
	Set-Content -LiteralPath "$hfs\sub\日本語.txt" -Value 'nihongo' -Encoding utf8NoBOM
	$cases += , @('/usr/bin/bash', (& $tolx ([System.IO.Path]::GetFullPath("$PSScriptRoot\..\tests\hostfs\hostfstest.sh"))), (& $tolx $hfs))
	# Phase 4 から足したテスト (tests/linux/build-tests.sh が build/tests に作る。hostfs から動かす)
	foreach ($t in @('clocktest', 'clocktest-dyn', 'ptracetest', 'ptracetest-dyn', 'nstest', 'nstest-dyn', 'compattest', 'compattest-dyn', 'exectest', 'exectest-dyn', 'phmaptest', 'phmaptest-dyn', 'phhinttest', 'phhinttest-dyn', 'sigregtest', 'memfdtest', 'tunaddrtest', 'looptest', 'bindertest', 'pvmtest', 'pvmtest-dyn', 'segmaptest', 'segmaptest-dyn', 'thrstress')) {
		if (Test-Path (Join-Path $bt $t)) { $cases += , @((& $tolx (Join-Path $bt $t))) }
	}
}
if ($map.Count) {
	$cases = foreach ($c in $cases) {
		, @($c | ForEach-Object {
			if ($map.ContainsKey($_)) { & $tolx (Join-Path $bt $map[$_]) }
			elseif ($_ -eq '/etc/motd') { '/etc/os-release' }   # Ubuntu には /etc/motd が無い
			else { $_ } })
	}
}
$pass = 0
foreach ($c in $cases) {
	$out = Join-Path $tmp 'ydkrun-out.txt'
	$err = Join-Path $tmp 'ydkrun-err.txt'
	$args = @(if ($NoSandbox -and $Exe -notmatch 'ydkrun') { '--no-sandbox' }) + @($Img) + $c | ForEach-Object { if ($_ -match '\s') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ } }
	$p = Start-Process -FilePath $Exe -ArgumentList $args -NoNewWindow -PassThru -RedirectStandardOutput $out -RedirectStandardError $err
	$done = $p.WaitForExit(30000)
	if (-not $done) { $p.Kill() }
	$code = if ($done) { $p.ExitCode } else { 'TIMEOUT' }
	if ($code -eq 0) { $pass++ }
	"=== $($c[1..($c.Count-1)] -join ' ')   [exit $code]"
	Get-Content $out | Where-Object { $_ -notmatch '^\[ *[0-9]+\.[0-9]+\]' } | Select-Object -First 15
	Get-Content $err | Select-Object -First 5 | ForEach-Object { "  (stderr) $_" }
}
$total = $cases.Count
if ($hfs) {
	# hostfs: Linux 側で作ったファイルが Windows から同じ名前と中身で見えるか
	$total++
	$f = Join-Path $hfs '漢字.txt'
	$ok = (Test-Path -LiteralPath $f) -and ((Get-Content -LiteralPath $f -Encoding utf8) -eq 'linux 側で作った')
	if ($ok) { $pass++ }
	"=== hostfs: Linux で作ったファイルを Windows から読む   [$(if ($ok) { 'ok' } else { 'NG' })]"
	Remove-Item -LiteralPath $hfs -Recurse -Force
}
$pty = Join-Path (Split-Path $Exe) 'ptytest.exe'
if ($Exe -notmatch 'ydkrun' -and (Test-Path $pty)) {
	# 端末とジョブ制御 (Phase 2f): 疑似コンソールの中で ydkd を動かし、スクリプト (tests/tty) どおりにキーを送る
	$tty = @(
		@('bash-jobs.txt', '/usr/bin/bash'),
		@('busybox-vi.txt', '/bin/sh'),
		@('vim.txt', '/usr/bin/bash'),
		@('oneshot.txt', '/usr/bin/bash', '-c', '"ls -l --color=always /etc; tty; exit 3"')
	)
	if ($map.Count) {
		# Ubuntu の /bin/sh は dash。busybox の sh は build/tests の busybox を hostfs から
		$tty[1] = @('busybox-vi.txt', (& $tolx (Join-Path $bt 'busybox')), 'sh')
	}
	foreach ($t in $tty) {
		$total++
		$out = Join-Path $tmp 'ptytest-out.txt'
		$script = Join-Path $PSScriptRoot "..\tests\tty\$($t[0])"
		# ptytest は 2 つ目からを空白でつないで動かすので、ydkd のオプションは exe の直後に置ける
		$p = Start-Process -FilePath $pty -ArgumentList (@($script, $Exe) + @(if ($NoSandbox) { '--no-sandbox' }) + @($Img) + $t[1..($t.Count-1)]) -NoNewWindow -PassThru -RedirectStandardOutput $out
		$done = $p.WaitForExit(180000)
		if (-not $done) { $p.Kill() }
		$code = if ($done) { $p.ExitCode } else { 'TIMEOUT' }
		if ($code -eq 0) { $pass++ }
		"=== tty: $($t[0])   [exit $code]"
		Get-Content $out -Encoding utf8 | Where-Object { $_ -match '^FAIL|^---- (すべて|失敗)' }
	}
}
"`n$pass / $total が終了コード 0"
