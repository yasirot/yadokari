# 守りの回帰の試験 (docs/security.md)。ydk.conf にある名前のディストリ (GNU tar のあるもの。ubuntu など) を使う
#   pwsh tests\security-check.ps1 -Name ubuntu
# 1. パイプ ydkd-<名前> の DACL が、自分、SYSTEM、Administrators だけ
# 2. ydk.exe が、先に作られたパイプの相手になりすましを許さない
# 3. ydkd service install を断る
# 4. 取り込みの白抜きが新しいイメージの外を消さない (ydk-import の関数を、そのディストリの中で試す)
# 5. os-release のコマンドと etc/hostname のリンクを入れた tar を ydk --import しても (--dir も)、Windows のファイルに触れない
# 6. (-Sandbox: そのディストリが閉じ込められている。既定。ydk.conf に sandbox = false が無い) nobody の Linux のプロセスから、Windows の API を直接呼んで
#    ファイル、レジストリ、ydkd とほかの ydkproc (exec したものと fork の子)、WinExec、\Device\Afd、クリップボード、
#    画面、名前付きのオブジェクトのどれにも届かない (tests/probe/winprobe.c。ディストリに gcc が要る)。ydk.conf が
#    split = true なら、カーネル側 (docs/ydkd-split.md) も開けないこと
# -Bin: ydk.exe と ydkd.exe のフォルダ (既定は build\host)。別のビルドで試すときは、そのビルドのディストリを書いた
#   ydk.conf を環境変数 YDK_CONFIG で指す
param([Parameter(Mandatory)] [string]$Name, [switch]$Sandbox, [string]$Bin)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$ydk = Join-Path $bin 'ydk.exe'
$work = Join-Path ([IO.Path]::GetTempPath()) "ydk-security-$PID"
New-Item -ItemType Directory -Force $work | Out-Null
$lin = '/mnt/' + $work.Substring(0, 1).ToLower() + ($work.Substring(2) -replace '\\', '/')
$fail = 0
function Check($ok, $what) {
	if ($ok) { "ok   $what" } else { "FAIL $what"; $script:fail++ }
}

Add-Type @'
using System; using System.IO.Pipes; using System.Runtime.InteropServices;
public static class SecCheck {
 [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)] static extern IntPtr CreateFileW(string n, uint a, uint sh, IntPtr sa, uint cd, uint fl, IntPtr t);
 [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
 [DllImport("advapi32.dll")] static extern uint GetSecurityInfo(IntPtr h, int t, int si, IntPtr o, IntPtr g, IntPtr d, IntPtr s, out IntPtr sd);
 [DllImport("advapi32.dll", CharSet=CharSet.Unicode)] static extern bool ConvertSecurityDescriptorToStringSecurityDescriptorW(IntPtr sd, int rev, int si, out IntPtr str, IntPtr len);
 [DllImport("advapi32.dll", SetLastError=true)] static extern bool ImpersonateNamedPipeClient(IntPtr h);
 [DllImport("advapi32.dll")] static extern bool RevertToSelf();
 [DllImport("advapi32.dll")] static extern bool OpenThreadToken(IntPtr th, uint acc, bool self, out IntPtr tok);
 [DllImport("advapi32.dll")] static extern bool GetTokenInformation(IntPtr t, int cls, out int v, int len, out int ret);
 [DllImport("kernel32.dll")] static extern IntPtr GetCurrentThread();
 public static string Dacl(string name) {
  IntPtr h = CreateFileW(name, 0x00020000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
  if (h == new IntPtr(-1)) return "open err " + Marshal.GetLastWin32Error();
  IntPtr sd; uint r = GetSecurityInfo(h, 6, 4, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero, out sd); CloseHandle(h);
  if (r != 0) return "err " + r;
  IntPtr s; ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, 1, 4, out s, IntPtr.Zero); return Marshal.PtrToStringUni(s); }
 // パイプを先に作り、つないできた相手のなりすましの段階を返す (-1: つながらない、-2: なりすませない)
 public static System.Threading.Tasks.Task<int> Squat(string name) { return System.Threading.Tasks.Task.Run(() => {
  using (var srv = new NamedPipeServerStream(name, PipeDirection.InOut, 1, PipeTransmissionMode.Byte, PipeOptions.None)) {
   srv.WaitForConnection(); srv.Read(new byte[64], 0, 64);
   if (!ImpersonateNamedPipeClient(srv.SafePipeHandle.DangerousGetHandle())) return -2;
   IntPtr tok; int lvl = -2, ret;
   if (OpenThreadToken(GetCurrentThread(), 8, true, out tok)) GetTokenInformation(tok, 9, out lvl, 4, out ret);
   RevertToSelf(); return lvl; } }); } }
'@

try {
	# 1
	& $ydk -n $Name true | Out-Null
	$dacl = [SecCheck]::Dacl("\\.\pipe\ydkd-$Name")
	$sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
	Check ($dacl -eq "D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;$sid)") "パイプの DACL ($dacl)"

	# 2
	$squat = "ydk-squat-$PID"
	$t = [SecCheck]::Squat("ydkd-$squat")
	Start-Sleep -Milliseconds 300
	$p = Start-Process $ydk -ArgumentList '-n', $squat, 'true' -PassThru -NoNewWindow -RedirectStandardError "$work\squat.err"
	$lvl = if ($t.Wait(10000)) { $t.Result } else { -1 }
	if (-not $p.WaitForExit(5000)) { $p.Kill() }
	Check ($lvl -le 1) "先に作ったパイプになりすましを許さない (段階 $lvl。2 以上はなりすませる)"

	# 3
	& (Join-Path $bin 'ydkd.exe') service install --name $squat 2>$null | Out-Null
	Check ($LASTEXITCODE -ne 0) 'ydkd service install を断る'

	# 4、5 の試験の層と tar (Python の tarfile で作る)
	New-Item -ItemType Directory -Force "$work\victim" | Out-Null
	Set-Content "$work\victim\target.txt" 'victim'
	Set-Content "$work\victim\keep.txt" 'keep'
	$py = @'
import io, sys, tarfile
v, out = sys.argv[1], sys.argv[2]
def f(t, n, d=b"x\n"):
    i = tarfile.TarInfo(n); i.size = len(d); t.addfile(i, io.BytesIO(d))
def l(t, n, to):
    i = tarfile.TarInfo(n); i.type = tarfile.SYMTYPE; i.linkname = to; t.addfile(i)
with tarfile.open(out + "/dotdot.tar", "w") as t:
    f(t, "bin/sh"); f(t, "../.." + v + "/.wh.target.txt")
with tarfile.open(out + "/link.tar", "w") as t:
    f(t, "bin/sh"); l(t, "evil", v)
with tarfile.open(out + "/viawh.tar", "w") as t:
    f(t, "evil/.wh.keep.txt")
with tarfile.open(out + "/normal.tar", "w") as t:
    f(t, "bin/sh"); f(t, "etc/.wh.gone")
with tarfile.open(out + "/evil-rootfs.tar.gz", "w:gz") as t:
    f(t, "bin/sh"); f(t, "etc/os-release", ("NAME=x\ntouch " + v + "/pwned\n").encode()); l(t, "etc/hostname", v + "/keep.txt")
'@
	Set-Content "$work\mk.py" $py
	python -I "$work\mk.py" "$lin/victim" $work
	if ($LASTEXITCODE) { throw 'python で試験の tar を作れない' }
	$sh = @'
D=$1
N=/tmp/sec-new
T=$N/.ydk-import
run() {
	rm -rf "$N"; mkdir -p "$T" "$N/etc"; touch "$N/etc/gone"
	( set -eu
	  eval "$(sed -n '/^check_case()/,/^}/p; /^whiteout_dir()/,/^}/p; /^apply_layer()/,/^}/p' /mnt/__ROOT__/tools/image/system/ydk-import)"
	  for l in "$@"; do apply_layer "$D/$l.tar"; done ) 2>/dev/null
}
run dotdot && echo "dotdot=通った" || echo "dotdot=断った"
run link viawh && echo "viawh=通った" || echo "viawh=断った"
run normal && echo "normal=通った" || echo "normal=断った"
[ -e "$N/etc/gone" ] && echo "gone=残る" || echo "gone=消えた"
'@
	$rootLin = $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/')
	# .ps1 は CRLF で持つ (.gitattributes) ので、書き出す sh から CR を外す。CR が残ると sh が関数を読めず、run がいつも
	# 失敗して、断ったように見えていた
	Set-Content "$work\layers.sh" (($sh -replace "`r", '') -replace '__ROOT__', $rootLin) -NoNewline
	$out = & $ydk -n $Name sh "$lin/layers.sh" "$lin" | Out-String
	# 普通の層が当たらないときは、断ったのか動かなかったのか分からないので、断る試験も失敗にする
	$applied = $out -match 'normal=通った' -and $out -match 'gone=消えた'
	Check ($applied -and $out -match 'dotdot=断った') '白抜きの名前の ../ を断る'
	Check ($applied -and $out -match 'viawh=断った') 'リンクを通した白抜きを断る'
	Check $applied '普通の白抜きは当てる'
	Check (Test-Path "$work\victim\target.txt") 'Windows のファイルが消えない'

	# 5
	$conf = "$work\ydk.conf"
	Set-Content $conf ''
	$old = $env:YDK_CONFIG
	$env:YDK_CONFIG = $conf
	try {
		& $ydk --import evil "$work\evil" "$work\evil-rootfs.tar.gz" *> "$work\import.log"
		# --dir (フォルダに展開。行き先は Windows のファイル)
		& $ydk --import evildir "$work\evildir" "$work\evil-rootfs.tar.gz" --dir *> "$work\import-dir.log"
		$dirOk = $LASTEXITCODE -eq 0
	} finally { $env:YDK_CONFIG = $old }
	Check (-not (Test-Path "$work\victim\pwned")) '取り込んだ os-release のコマンドが動かない'
	Check ((Get-Content "$work\victim\keep.txt" -Raw).Trim() -eq 'keep') '取り込んだリンクを通して Windows のファイルに書かない'
	Check ($dirOk -and (Test-Path "$work\evildir\rootfs\etc\hostname")) '--dir でも取り込め、リンクは中のファイルに置き換わる'

	# 6
	if ($Sandbox) {
		$rootLin = '/mnt/' + $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/')
		& $ydk -n $Name sh -c "gcc -O1 -o /tmp/winprobe $rootLin/tests/probe/winprobe.c && chmod 755 /tmp/winprobe"
		if ($LASTEXITCODE) { throw 'winprobe をコンパイルできない (ディストリに gcc が要る)' }
		# 相手: exec でできた pulseaudio と、exec しない fork の子 (コマンドラインの目印で、この試験のものだけを選ぶ)
		$mark = "secprobe-$PID-$(Get-Random)"
		& $ydk -n $Name sh -c "setpriv --reuid=65534 --regid=65534 --clear-groups dash -c '(sleep 30; true) & echo' $mark" | Out-Null
		Start-Sleep 1
		$ydkd = (Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object CommandLine -match "--name $Name( |$)").ProcessId
		$procs = Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'"
		# ydkd が起動したものと、予備のひな形 (server.c の tmpl_*) の複製。複製の親はひな形
		$parents = @($ydkd) + @($procs | Where-Object { $_.ParentProcessId -eq $ydkd -and $_.CommandLine -match ' template ' } | ForEach-Object ProcessId)
		$pulse = ($procs | Where-Object { $_.ParentProcessId -in $parents -and $_.CommandLine -match 'pulseaudio' } | Select-Object -First 1).ProcessId
		$fork = ($procs | Where-Object { $_.CommandLine -match [regex]::Escape($mark) } | Select-Object -First 1).ProcessId
		if (-not $ydkd -or -not $pulse -or -not $fork) { throw "ydkd ($ydkd)、pulseaudio ($pulse)、fork の子 ($fork) が見つからない" }
		$ftid = (Get-Process -Id $fork).Threads[0].Id
		$probe = & $ydk -n $Name sh -c "setpriv --reuid=65534 --regid=65534 --clear-groups /tmp/winprobe $ydkd $pulse '$($root -replace '\\','\\')\\README.md' '$($work -replace '\\','\\')' $fork $ftid"
		# GPU の段階 (gpu = true) は user32 を読み込める (ウィンドウステーションに入れる)。クリップボードと画面は別に試す
		if ($probe -match '^---- read clipboard') { 'note クリップボードが空で、中身を読めるかは試せなかった (何かをコピーしてから試し直す)' }
		$probe = @($probe)
		$open = $probe | Where-Object { $_ -match '^OPEN' -and $_ -notmatch 'LoadLibrary user32' }
		# 数だけでなく、終わりまで動いたこと (届いた: の行) と、後ろのほうにある大事な項目が断られたことを名前で確かめる
		# (途中で落ちても、断られた行が 12 個あれば通ってしまっていた)
		$must = @('NtCreateFile \\Device\\Afd ', 'NtCreateFile \\Device\\Afd\\Endpoint', 'OpenProcess ydkd \(query\)', 'CreateEvent Local')
		$missing = @($must | Where-Object { $m = $_; -not ($probe | Where-Object { $_ -match "^deny $m" }) })
		$done = [bool]($probe | Where-Object { $_ -match '^届いた: ' })
		Check (-not $open -and -not $missing -and $done -and @($probe -match '^deny').Count -ge 12) "nobody から Windows に届かない (届いたもの: $(($open | ForEach-Object { ($_ -split '\s{2,}')[0] }) -join ', ')$(if ($missing) { "、断られた行が無いもの: $($missing -join ', ')" })$(if (-not $done) { '、最後まで動いていない' }))"
		# 分けたとき (ydk.conf の split = true): 上の ydkd は broker。カーネル側 (LKL を動かすもの) も開けないこと
		$kern = (Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object { $_.CommandLine -match '"--kernel"' -and $_.CommandLine -match "`"--name`" `"$Name`"" }).ProcessId
		if ($kern) {
			$kp = & $ydk -n $Name sh -c "setpriv --reuid=65534 --regid=65534 --clear-groups /tmp/winprobe $kern $pulse '$($root -replace '\\','\\')\\README.md' '$($work -replace '\\','\\')' $fork $ftid"
			$kopen = @($kp | Where-Object { $_ -match '^OPEN OpenProcess ydkd' })
			Check (-not $kopen -and @($kp | Where-Object { $_ -match '^deny OpenProcess ydkd' }).Count -ge 1) "nobody から分けたカーネル側 (pid $kern) を開けない $($kopen -join '; ')"
		}
		# スロットに要求を直接書く (乗っ取られた ydkproc と同じ)。ydkd のメモリを指すポインタ、ydkproc が出さない syscall を断り、
		# ydkd が落ちない
		$raw = & $ydk -n $Name sh -c "setpriv --reuid=65534 --regid=65534 --clear-groups /tmp/winprobe raw"
		$bad = $raw | Where-Object { $_ -notmatch '^ok' }
		Check (-not $LASTEXITCODE -and ($raw -match '^ok').Count -ge 49) "スロットに直接書いた要求を断る (winprobe raw。おかしいもの: $($bad -join ' / '))"
		# 権限の上がる execve (setuid の passwd) の後、古いスロットを持つプロセスがそれを使えない
		# @() で配列にする (1 行だけのとき、-match が真偽値を返して Count がいつも 1 になり、落ちても通っていた)
		$old = @(& $ydk -n $Name sh -c "setpriv --reuid=65534 --regid=65534 --clear-groups /tmp/winprobe raw-oldslot /usr/bin/passwd -S")
		Check (@($old -match '^ok').Count -eq 1) "setuid の execve の後、古いスロットは新しいタスクにつながらない ($(($old -match '^note') -join ''))"
	}
} finally {
	Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
if ($fail) { "$fail 件が失敗"; exit 1 }
'すべて通った'
