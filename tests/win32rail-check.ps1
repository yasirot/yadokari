# win32-rail (gui = win32-rail、ydk --desktop win32-rail。internal/gui.md) の試験。動いている ydkd (-Name、既定は
# ydk.conf の既定の名前) で次を見る。窓は画面に出てすぐ閉じる。入力は窓のメッセージで送る (SendInput はユーザーの
# 入力に混ざるので使わない。本物のマウスとキーボードは人の手で試す)
# - Weston を ydkd が起動し、X のアプリ (-XApp。ユーザーのディストリに要る) と Wayland のアプリ (システムディストリの
#   weston-terminal) が Windows の窓 (クラス ydk-weston) に出る
# - ログオンの SID と win32k を持つ ydkproc は Weston だけ (-Gpu なら、ほかの ydkproc も win32k を使えるので見ない)
# - マウス: X のアプリの題の帯をドラッグすると窓が動き、閉じるボタンでアプリが終わる。キー: weston-terminal で exit
# - ユーザーのディストリの nobody は user32 を読めない (-Gpu なら飛ばす。ディストリに gcc が要る)
# - システムディストリの root から: Weston のメモリは ptrace で読めない。トレースして続けると Weston が止まる
# - 同じ ydkd の中で起動し直せる。gui = rail とは同時に動かない (最後に ydk --shutdown で ydkd を 2 回止める)
# - -GpuRail なら win32-gpu-rail (窓を DirectComposition で GPU に出す) で同じことを見る。Weston が DirectComposition を
#   使い、窓がリダイレクトの絵を持たないこと、win32-rail とは同時に動かないことも見る
#   pwsh tests\win32rail-check.ps1 -User user [-Name lkl] [-XApp xclock] [-Ydk build\host\ydk.exe] [-Gpu] [-GpuRail]
param([Parameter(Mandatory)][string]$User, [string]$Name, [string]$XApp = 'xclock',
	[string]$Ydk = "$PSScriptRoot\..\build\host\ydk.exe", [switch]$Gpu, [switch]$GpuRail)
$ErrorActionPreference = 'Stop'
$mode = if ($GpuRail) { 'win32-gpu-rail' } else { 'win32-rail' }
$Ydk = (Resolve-Path $Ydk).Path
$root = Split-Path -Parent $PSScriptRoot
$lin = '/mnt/' + $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/')
$n = if ($Name) { @('-n', $Name) } else { @() }
$fail = 0
function Check($ok, $what) {
	if ($ok) { "ok   $what" } else { "FAIL $what"; $script:fail++ }
}
function Sys($cmd) { (& $Ydk @n --system sh -c $cmd 2>&1 | Out-String).Trim() }
function Usr($cmd) { (& $Ydk @n -u $User sh -c $cmd 2>&1 | Out-String).Trim() }
Add-Type @'
using System; using System.Collections.Generic; using System.Runtime.InteropServices; using System.Security.Principal; using System.Text;
public static class W32R {
	public delegate bool EnumProc(IntPtr h, IntPtr l);
	[DllImport("user32.dll")] static extern bool EnumWindows(EnumProc f, IntPtr l);
	[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
	[DllImport("user32.dll")] public static extern bool IsWindow(IntPtr h);
	[DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
	[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
	[DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
	[DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
	[DllImport("user32.dll")] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
	[DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr c);
	[DllImport("user32.dll")] public static extern int GetWindowLongW(IntPtr h, int i);
	public struct RECT { public int L, T, R, B; }
	// 見える ydk-weston の窓のうち、持ち主が pid のもの (ほかの ydkd の Weston の窓は数えない)
	public static List<IntPtr> Find(int pid) { var r = new List<IntPtr>(); EnumWindows((h, l) => { var c = new StringBuilder(64); GetClassNameW(h, c, 64);
		int p; GetWindowThreadProcessId(h, out p);
		if (c.ToString() == "ydk-weston" && IsWindowVisible(h) && p == pid) r.Add(h); return true; }, IntPtr.Zero); return r; }
	public static string Title(IntPtr h) { var s = new StringBuilder(256); GetWindowTextW(h, s, 256); return s.ToString(); }
	[DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint a, bool i, int pid);
	[DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
	[DllImport("advapi32.dll")] static extern bool OpenProcessToken(IntPtr p, uint a, out IntPtr t);
	[DllImport("advapi32.dll")] static extern bool GetTokenInformation(IntPtr t, int c, IntPtr b, int n, out int r);
	[DllImport("kernel32.dll")] static extern bool GetProcessMitigationPolicy(IntPtr p, int pol, out uint v, int n);
	// 制限の SID の数、win32k の syscall を切っているか、AppContainer か、整合性レベル (0x1000 が Low)。開けなければ -1
	public static int[] Token(int pid) {
		IntPtr p = OpenProcess(0x1000, false, pid); if (p == IntPtr.Zero) return new int[] { -1, -1, -1, -1 };
		uint w = 0; GetProcessMitigationPolicy(p, 4 /* ProcessSystemCallDisablePolicy */, out w, 4);
		int cnt = -1, appc = -1, il = -1; IntPtr t;
		if (OpenProcessToken(p, 8, out t)) { int n; GetTokenInformation(t, 11 /* TokenRestrictedSids */, IntPtr.Zero, 0, out n);
			IntPtr b = Marshal.AllocHGlobal(Math.Max(n, 4)); if (GetTokenInformation(t, 11, b, n, out n)) cnt = Marshal.ReadInt32(b);
			Marshal.FreeHGlobal(b);
			b = Marshal.AllocHGlobal(4); if (GetTokenInformation(t, 29 /* TokenIsAppContainer */, b, 4, out n)) appc = Marshal.ReadInt32(b);
			Marshal.FreeHGlobal(b);
			GetTokenInformation(t, 25 /* TokenIntegrityLevel */, IntPtr.Zero, 0, out n);
			b = Marshal.AllocHGlobal(Math.Max(n, 16));
			if (GetTokenInformation(t, 25, b, n, out n)) { IntPtr sid = Marshal.ReadIntPtr(b); int sub = Marshal.ReadByte(sid, 1); il = Marshal.ReadInt32(sid, 8 + 4 * (sub - 1)); }
			Marshal.FreeHGlobal(b); CloseHandle(t); }
		CloseHandle(p); return new int[] { cnt, (int)(w & 1), appc, il }; }
}
'@
# 窓の座標を画面の画素で扱う (Weston は Per-Monitor v2。DPI を意識しないと、表示倍率が 100% でない画面で GetWindowRect
# が縮めた座標を返し、送る座標とずれる)
[W32R]::SetThreadDpiAwarenessContext([IntPtr]-4) | Out-Null
# この試験の ydkd (-Ydk の隣の ydkd.exe で、名前が -Name のもの) と、その子孫の ydkproc。DIST などのほかの ydkd の
# ydkproc と窓は見ない
function Get-MyYdkd {
	$exe = Join-Path (Split-Path $Ydk) 'ydkd.exe'
	$d = @(Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object {
		$_.ExecutablePath -eq $exe -and (-not $Name -or $_.CommandLine -match "serve --name $([regex]::Escape($Name)) ") })
	if ($d.Count -ne 1) { throw "この試験の ydkd が 1 つに決まらない ($($d.Count) 個。-Name を付ける)" }
	$d[0].ProcessId
}
function Get-MyProcs {
	$all = @(Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'")
	$mine = @{ (Get-MyYdkd) = $true }
	do {
		$more = $false
		foreach ($p in $all) {
			if (-not $mine.ContainsKey($p.ProcessId) -and $mine.ContainsKey($p.ParentProcessId)) { $mine[$p.ProcessId] = $true; $more = $true }
		}
	} while ($more)
	$all | Where-Object { $mine.ContainsKey($_.ProcessId) }
}
function Get-WestonWinPid { [int](@(Get-MyProcs | Where-Object { "$($_.CommandLine)" -like 'weston *' })[0].ProcessId) }
function Find-Windows { [W32R]::Find($script:wwin) }
# 今ある窓に無い、新しい ydk-weston の窓を待つ
function Wait-NewWindow($before, $ms = 15000) {
	for ($t = 0; $t -lt $ms; $t += 250) {
		$new = @(Find-Windows | Where-Object { $before -notcontains $_ })
		if ($new.Count) { return $new[0] }
		Start-Sleep -Milliseconds 250
	}
	[IntPtr]::Zero
}
function Gone($h, $ms = 10000) {
	for ($t = 0; $t -lt $ms; $t += 250) { if (-not [W32R]::IsWindow($h)) { return $true }; Start-Sleep -Milliseconds 250 }
	$false
}
function Post($h, $m, $w, $x, $y) { [W32R]::PostMessageW($h, $m, [IntPtr]$w, [IntPtr](($y -shl 16) -bor ($x -band 0xffff))) | Out-Null }
function Rect($h) { $r = New-Object W32R+RECT; [W32R]::GetWindowRect($h, [ref]$r) | Out-Null; $r }

# 1. 起動
$o = & $Ydk @n --desktop $mode 2>&1 | Out-String
Check ($LASTEXITCODE -eq 0) "ydk --desktop $mode ($($o.Trim()))"
Check ((Sys 'cat /run/ydkg/weston.mode') -eq $mode) "Weston は $mode の形"
if ($GpuRail) {
	Check ((Sys 'cat /run/ydkg/weston.log') -match 'DirectComposition \(GPU\) で出(す|します)') 'Weston が窓を DirectComposition で出す'
	$o = & $Ydk @n --desktop win32-rail 2>&1 | Out-String
	Check ($LASTEXITCODE -ne 0 -and $o -match 'win32-gpu-rail の Weston が動いています') "win32-gpu-rail が動いていれば win32-rail は起動しない ($($o.Trim()))"
}
$wpid = Sys 'pgrep -x weston'
$script:wwin = Get-WestonWinPid
# Weston の倍率 (HiDPI。Weston の座標は論理の画素で、窓は画面の画素)。アプリの座標で決めた位置と大きさは、S で画面の
# 画素に直して送り、比べる。weston.log の最初の「(144 DPI)」(主モニターの行) から (日本語を通さないよう数だけ取る)。
# 窓は主モニターに出る
$dpi = [int]("0" + (Sys 'grep -o "([0-9]* DPI" /run/ydkg/weston.log | head -n 1 | tr -dc 0-9'))
$scale = if ($dpi -ge 96) { $dpi / 96 } else { 1 }
function S($v) { [int][Math]::Round($v * $scale, [MidpointRounding]::AwayFromZero) }
"note Weston の倍率 $scale ($dpi DPI)"
# 同じ名前のアプリが先に動いていると、xdotool と pgrep がそちらを拾う
if ((Usr "pgrep -x $XApp >/dev/null && echo running") -eq 'running') { "FAIL 先に $XApp が動いている (終わらせてから試す)"; exit 1 }

# 2. 窓 (X と Wayland)
$before = Find-Windows
Usr "setsid -f $XApp </dev/null >/dev/null 2>&1" | Out-Null
$hx = Wait-NewWindow $before
Check ($hx -ne [IntPtr]::Zero) "X のアプリ ($XApp) の窓が出る"
if ($GpuRail -and $hx -ne [IntPtr]::Zero) {
	$ex = [W32R]::GetWindowLongW($hx, -20)
	Check (($ex -band 0x200000) -and -not ($ex -band 0x80000)) ("窓は WS_EX_NOREDIRECTIONBITMAP (layered でない。ex 0x{0:x})" -f $ex)
}
# 最小化と復元 (タスクバーのボタンと同じ WM_SYSCOMMAND)。シェルに伝わらないと、Weston が窓を最小化し直すか隠す
if ($hx -ne [IntPtr]::Zero) {
	Start-Sleep -Milliseconds 500
	[W32R]::SendMessageW($hx, 0x0112, [IntPtr]0xF020, [IntPtr]::Zero) | Out-Null   # SC_MINIMIZE
	Start-Sleep -Milliseconds 800
	Check ([W32R]::IsIconic($hx) -and [W32R]::IsWindowVisible($hx)) 'Windows の側で最小化すると、最小化のままタスクバーに残る'
	[W32R]::SendMessageW($hx, 0x0112, [IntPtr]0xF120, [IntPtr]::Zero) | Out-Null   # SC_RESTORE
	Start-Sleep -Milliseconds 800
	Check (-not [W32R]::IsIconic($hx) -and [W32R]::IsWindowVisible($hx)) 'Windows の側で戻すと、シェルも戻す (最小化し直さない)'
	# アプリの側からの最小化 (XWM の WM_CHANGE_STATE。xdotool があれば)
	$o = Usr "command -v xdotool >/dev/null || { echo none; exit; }; DISPLAY=:0 xdotool search --onlyvisible --class $XApp windowminimize 2>&1; echo done"
	if ($o -match 'none') {
		"SKIP アプリの側からの最小化 (ユーザーのディストリに xdotool が無い)"
	} else {
		Start-Sleep -Milliseconds 800
		Check ([W32R]::IsIconic($hx) -and [W32R]::IsWindowVisible($hx)) "アプリの側から最小化すると、隠さずに最小化する ($(($o -split "`n")[0]))"
		[W32R]::SendMessageW($hx, 0x0112, [IntPtr]0xF120, [IntPtr]::Zero) | Out-Null
		Start-Sleep -Milliseconds 800
		Check (-not [W32R]::IsIconic($hx) -and [W32R]::IsWindowVisible($hx)) 'それを Windows の側から戻せる'
	}
}
# X のアプリのアイコン (_NET_WM_ICON)。窓を出す前に付けるもの (tests/probe/xicon.c。ユーザーのディストリに libx11-dev が
# 要る) と、窓が出た後に付けるもの。壊れた値 (大きさだけ大きい) では Weston が落ちない
$o = Usr "gcc -O1 -o /tmp/xicon $lin/tests/probe/xicon.c -lX11 2>&1 && echo built"
if ($o -match 'built') {
	$before = Find-Windows
	Usr 'DISPLAY=:0 setsid -f /tmp/xicon 30 </dev/null >/dev/null 2>&1' | Out-Null
	$hi = Wait-NewWindow $before
	Start-Sleep -Milliseconds 500
	Check ($hi -ne [IntPtr]::Zero -and [W32R]::SendMessageW($hi, 0x007F, [IntPtr]1, [IntPtr]::Zero) -ne [IntPtr]::Zero) '窓を出す前に付けた X のアイコンが Windows の窓に付く'
	Usr 'pkill -x xicon' | Out-Null
} else {
	"SKIP 窓を出す前のアイコン (xicon を作れない: $(($o -split "`n")[0]))"
}
if ($hx -ne [IntPtr]::Zero) {
	$set = 'export DISPLAY=:0; W=$(xdotool search --onlyvisible --class ' + $XApp + ' | head -1); [ -n "$W" ] || exit; xprop -id $W -f _NET_WM_ICON 32c -set _NET_WM_ICON'
	$o = Usr "command -v xdotool >/dev/null || echo none"
	if ($o -match 'none') {
		"SKIP 窓が出た後のアイコン (xdotool が無い)"
	} else {
		Usr "$set '2, 2, 4294901760, 4278255360, 4278190335, 4294967295'" | Out-Null
		Start-Sleep -Milliseconds 800
		Check ([W32R]::SendMessageW($hx, 0x007F, [IntPtr]1, [IntPtr]::Zero) -ne [IntPtr]::Zero) '窓が出た後に付けた X のアイコンが Windows の窓に付く'
		Usr "$set '1000, 1000, 4294967295'" | Out-Null
		Start-Sleep -Milliseconds 800
		Check ((Sys 'pgrep -x weston') -eq $wpid) '大きさの合わない _NET_WM_ICON で Weston が落ちない'
	}
}
# クリップボード (X のアプリと Windows の間。ユーザーのディストリの xclip が要る)。ユーザーのクリップボードの文字は
# 最後に戻す (文字でないもの、画像などは戻せない)
if ((Usr "command -v xclip >/dev/null || echo none") -match 'none') {
	"SKIP クリップボード (ユーザーのディストリに xclip が無い)"
} else {
	$saved = Get-Clipboard -Raw
	try {
		$t = "yadokari-L2W-$(Get-Random)"
		Usr "printf '%s\n2' '$t' | DISPLAY=:0 xclip -selection clipboard -i; sleep 1.5" | Out-Null
		$got = Get-Clipboard -Raw
		Check ($got -eq "$t`r`n2") "X のアプリでコピーした文字が Windows のクリップボードに入る (改行は CRLF)"
		$t = "yadokari-W2L-$(Get-Random)"
		Set-Clipboard -Value "$t`r`n2"
		Start-Sleep -Milliseconds 1000
		$got = Usr 'DISPLAY=:0 timeout 10 xclip -o -selection clipboard | od -An -c | tr -d " \n"'
		Check ($got -eq "$($t)\n2") "Windows でコピーした文字を X のアプリが貼り付けられる (改行は LF。$got)"
	} finally {
		if ($null -ne $saved) { Set-Clipboard -Value $saved } else { Set-Clipboard -Value '' }
	}
}
$before = Find-Windows
Sys 'setsid -f setpriv --reuid=ydkg --regid=ydkg --init-groups env -i HOME=/ XDG_RUNTIME_DIR=/mnt/ydkg/runtime-dir WAYLAND_DISPLAY=wayland-0 /usr/bin/weston-terminal </dev/null >/dev/null 2>&1' | Out-Null
$hw = Wait-NewWindow $before
Check ($hw -ne [IntPtr]::Zero) 'Wayland のアプリ (weston-terminal) の窓が出る'

# 3. ydkproc のトークン
$gui = @(); $other = @()
foreach ($p in Get-MyProcs) {
	$t = [W32R]::Token([int]$p.ProcessId)
	$row = [pscustomobject]@{ Pid = $p.ProcessId; Restricted = $t[0]; Win32kOff = $t[1]; AppC = $t[2]; IL = $t[3]; Cmd = "$($p.CommandLine)" }
	if ($row.Cmd -like 'weston *') { $gui += $row } else { $other += $row }
}
# Weston は制限の SID が無く (IME のため)、win32k を切っていない。AppContainer と Low はそのまま
Check ($gui.Count -eq 1 -and $gui[0].Restricted -eq 0 -and $gui[0].Win32kOff -eq 0 -and $gui[0].AppC -eq 1 -and $gui[0].IL -eq 0x1000) "Weston の ydkproc は制限の SID が無く win32k を切っていないが、AppContainer で Low ($($gui.Count) 個)"
$badac = @($other | Where-Object { $_.AppC -ne 1 -or $_.IL -ne 0x1000 })
Check (-not $badac.Count) "ほかの ydkproc ($($other.Count) 個) は AppContainer で Low"
if (-not $Gpu) {
	$bad = @($other | Where-Object { $_.Restricted -ne 1 -or $_.Win32kOff -ne 1 })
	Check (-not $bad.Count) "ほかの ydkproc ($($other.Count) 個) は制限の SID が NULL SID だけで、win32k を切ってある $(($bad | ForEach-Object { $_.Cmd }) -join '; ')"
}

# 4. マウス: 題の帯をドラッグ (Weston の側で動かす)、閉じるボタン。座標は Weston の XWM の枠 (影 32、題の帯の高さ 約 30。
# どちらも論理の画素なので S で直す)
if ($hx -ne [IntPtr]::Zero) {
	$r0 = Rect $hx
	$tx = S 70; $ty = S 46
	Post $hx 0x0200 0 $tx $ty               # WM_MOUSEMOVE (ボタンの上に来たことにする)
	Start-Sleep -Milliseconds 200
	Post $hx 0x0201 1 $tx $ty               # WM_LBUTTONDOWN
	# X のアプリの枠は Weston の XWM が扱う (Weston → Xwayland → XWM と回ってから移動が始まる) ので待つ
	Start-Sleep -Milliseconds 700
	for ($i = 1; $i -le 10; $i++) {
		Start-Sleep -Milliseconds 60
		$r = Rect $hx
		$sx = $r0.L + $tx + 10 * $i; $sy = $r0.T + $ty + 5 * $i
		Post $hx 0x0200 1 ($sx - $r.L) ($sy - $r.T)   # WM_MOUSEMOVE (窓の今の位置からの座標)
	}
	Start-Sleep -Milliseconds 100
	$r = Rect $hx
	Post $hx 0x0202 0 ($r0.L + $tx + 100 - $r.L) ($r0.T + $ty + 50 - $r.T)  # WM_LBUTTONUP
	Start-Sleep -Milliseconds 500
	$r1 = Rect $hx
	Check (($r1.L - $r0.L) -ge 50 -and ($r1.T - $r0.T) -ge 20) "題の帯のドラッグで窓が動く (($($r0.L),$($r0.T)) → ($($r1.L),$($r1.T)))"
	$w = $r1.R - $r1.L
	$cx = $w - (S 56)
	Post $hx 0x0200 0 $cx $ty
	Post $hx 0x0201 1 $cx $ty
	Post $hx 0x0202 0 $cx $ty
	Check (Gone $hx) '閉じるボタンで窓が消える'
	Check ((Usr "pgrep -x $XApp >/dev/null && echo alive || echo gone") -eq 'gone') "閉じるボタンで $XApp が終わる"
}
# キー: weston-terminal で exit (スキャンコード: e 12、x 2d、i 17、t 14、Enter 1c)
if ($hw -ne [IntPtr]::Zero) {
	[W32R]::PostMessageW($hw, 0x0007, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null   # WM_SETFOCUS
	foreach ($sc in 0x12, 0x2d, 0x17, 0x14, 0x1c) {
		[W32R]::PostMessageW($hw, 0x0100, [IntPtr]::Zero, [IntPtr](1 -bor ($sc -shl 16))) | Out-Null
		[W32R]::PostMessageW($hw, 0x0101, [IntPtr]::Zero, [IntPtr](1 -bor ($sc -shl 16) -bor (3 -shl 30))) | Out-Null
		Start-Sleep -Milliseconds 30
	}
	Check (Gone $hw) 'weston-terminal で exit と打つと窓が消える'
}

# サブサーフェス (Firefox は中身をサブサーフェスに描く): 窓は主のサーフェスの大きさで、窓の中の位置が、そのまま
# サブサーフェスの中の位置になる (tests/probe/wlsub.c。ユーザーのディストリに libwayland-dev と wayland-protocols が要る)
$o = Usr "cd /tmp && X=/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml && wayland-scanner client-header `$X xdg-shell-client-protocol.h && wayland-scanner private-code `$X xdg-shell-protocol.c && gcc -I. -O1 -o /tmp/wlsub $lin/tests/probe/wlsub.c xdg-shell-protocol.c -lwayland-client 2>&1 && echo built"
if ($o -notmatch 'built') {
	"SKIP サブサーフェス (wlsub を作れない: $(($o -split "`n")[0]))"
} else {
	$before = Find-Windows
	Usr 'setsid -f sh -c "/tmp/wlsub 15 > /tmp/wlsub.out 2>&1" </dev/null >/dev/null 2>&1' | Out-Null
	$hs = Wait-NewWindow $before
	Start-Sleep -Milliseconds 500
	$r = Rect $hs
	Post $hs 0x0200 0 (S 110) (S 80)         # 主のサーフェスの (110, 80) = サブサーフェスの (50, 40)
	Start-Sleep -Milliseconds 300
	Post $hs 0x0201 1 (S 110) (S 80)
	Post $hs 0x0202 0 (S 110) (S 80)
	Start-Sleep -Milliseconds 500
	$o = Usr 'cat /tmp/wlsub.out; pkill -x wlsub'
	$btn = ($o -split "`n" | Where-Object { $_ -match '^button' }) -join ' '
	Check ($hs -ne [IntPtr]::Zero -and ($r.R - $r.L) -eq (S 300) -and ($r.B - $r.T) -eq (S 200) -and $btn -match 'button sub 50 40') "サブサーフェスのアプリの窓が主のサーフェスの大きさ (論理の 300x200 に倍率を掛けたもの) で、押した所がサブサーフェスの中の位置になる ($($r.R - $r.L)x$($r.B - $r.T)、$btn)"
	# メニュー (xdg_popup。Firefox の「…」など): 押すと出て、親の窓より上に重なり、メニューの中を押せる。同じ面で出し
	# 直しても出る (wlsub popup)
	$before = Find-Windows
	Usr 'setsid -f sh -c "/tmp/wlsub 30 popup > /tmp/wlsub.out 2>&1" </dev/null >/dev/null 2>&1' | Out-Null
	$hm = Wait-NewWindow $before
	Start-Sleep -Milliseconds 500
	$ok = 0
	for ($k = 1; $k -le 2 -and $hm -ne [IntPtr]::Zero; $k++) {
		$before = Find-Windows
		Post $hm 0x0200 0 (S 100) (S 100)
		Start-Sleep -Milliseconds 200
		Post $hm 0x0201 1 (S 100) (S 100)
		Start-Sleep -Milliseconds 150
		Post $hm 0x0202 0 (S 100) (S 100)
		$hp = Wait-NewWindow $before 4000
		$order = @(Find-Windows)
		if ($hp -ne [IntPtr]::Zero -and [array]::IndexOf($order, $hp) -lt [array]::IndexOf($order, $hm)) { $ok++ }
		if ($hp -ne [IntPtr]::Zero) {
			Start-Sleep -Milliseconds 300
			Post $hp 0x0200 0 (S 10) (S 10)
			Start-Sleep -Milliseconds 200
			Post $hp 0x0201 1 (S 10) (S 10)
			Post $hp 0x0202 0 (S 10) (S 10)
			Start-Sleep -Milliseconds 600
		}
	}
	$o = Usr 'cat /tmp/wlsub.out; pkill -x wlsub'
	$pb = @($o -split "`n" | Where-Object { $_ -match '^button popup 10 10' }).Count
	Check ($ok -eq 2 -and $pb -eq 2) "メニューの窓が親の窓より上に出て、中を押せる。同じ面で出し直しても出る (出た $ok 回、押せた $pb 回)"
}
# (マウスとキーの後に置く: キーボードのフォーカスが X のアプリに戻ると、Xwayland がキー配列を作り直す間、X の出来事が遅れる)
# 日本語入力: GTK 4 の入力欄 (text-input-v3 を有効にする) の窓に、Weston が Windows の IME を付ける (打って確かめるのは
# 人の手で。ユーザーのディストリに gir1.2-gtk-4.0 が要る)
if ((Usr "python3 -c 'import gi; gi.require_version(""Gtk"", ""4.0"")' 2>/dev/null && echo yes") -ne 'yes') {
	"SKIP 日本語入力 (ユーザーのディストリに gir1.2-gtk-4.0 が無い)"
} else {
	$n0 = [int](Sys 'grep -cE "IME を付け(た|ました)" /run/ydkg/weston.log')
	Usr "GDK_BACKEND=wayland timeout 60 python3 $lin/tests/probe/gtkentry.py 4 >/dev/null 2>&1" | Out-Null
	$n1 = [int](Sys 'grep -cE "IME を付け(た|ました)" /run/ydkg/weston.log')
	Check ($n1 -gt $n0 -and (Sys 'pgrep -x weston') -eq $wpid) 'GTK 4 の入力欄の窓に Weston が IME を付ける'
}
# 5. ユーザーのディストリから user32 (gpu = false では読めない)。gpu = true では読めるが、別のウィンドウステーションに
# いるので、WinSta0 もユーザーのデスクトップ (Default) も開けない。nobody になるため root で動かす (ディストリの既定の
# ユーザーが root でないと setpriv が断られる)
$o = (& $Ydk @n -u root sh -c "gcc -O1 -o /tmp/w32h $lin/tests/probe/win32hello.c -lpthread 2>&1 && chmod 755 /tmp/w32h && setpriv --reuid=65534 --regid=65534 --clear-groups /tmp/w32h desk" 2>&1 | Out-String).Trim()
if (-not $Gpu) {
	Check ($o -match 'err 5') "ユーザーのディストリの nobody は user32 を読めない ($(($o -split "`n")[0]))"
} else {
	$ws = ($o -split "`n" | Where-Object { $_ -match 'OpenWindowStation|OpenDesktop' }) -join ' / '
	Check ($o -match 'OpenWindowStation\(WinSta0\): 開けない' -and $o -match 'OpenDesktop\(Default\): 開けない' -and $o -notmatch 'SetThreadDesktop: 通った') "gpu = true の nobody はユーザーの画面に移れない ($ws)"
}

# 6. root から Weston に ptrace (最後に Weston を止める)
$o = Usr "gcc -O1 -static -o /mnt/ydkg/runtime-dir/ptprobe $lin/tests/probe/ptprobe.c 2>&1 && echo built"
if ($o -match 'built') {
	$o = Sys "W=`$(pgrep -x weston); timeout 20 /mnt/ydkg/runtime-dir/ptprobe attach `$W; pgrep -x weston >/dev/null && echo alive"
	Check ($o -match 'attach ok' -and $o -notmatch 'peek ok' -and $o -match 'alive') "root の PTRACE_PEEKDATA は断り、離せば Weston は続く ($(($o -split "`n" | Select-Object -Skip 1 -First 1)))"
	$o = Sys "W=`$(pgrep -x weston); timeout 20 /mnt/ydkg/runtime-dir/ptprobe attach `$W 0x10000 syscall; sleep 1; pgrep -x weston >/dev/null && echo alive || echo gone"
	Check ($o -match 'gone') "トレースして続けると Weston が止まる ($(($o -split "`n" | Select-Object -Last 2 -First 1)))"
	Sys 'rm -f /mnt/ydkg/runtime-dir/ptprobe' | Out-Null
} else {
	"SKIP ptrace の試し (ptprobe を作れない: $o)"
}

# 7. 同じ ydkd の中で起動し直す
$o = & $Ydk @n --desktop $mode 2>&1 | Out-String
$wpid2 = Sys 'pgrep -x weston'
Check ($LASTEXITCODE -eq 0 -and $wpid2 -and $wpid2 -ne $wpid) "Weston が終わった後に起動し直せる (pid $wpid → $wpid2)"
$script:wwin = Get-WestonWinPid
$before = Find-Windows
Usr "setsid -f $XApp </dev/null >/dev/null 2>&1" | Out-Null
$hx = Wait-NewWindow $before
Check ($hx -ne [IntPtr]::Zero) "起動し直した後も $XApp の窓が出る"
if ($hx -ne [IntPtr]::Zero) {
	[W32R]::PostMessageW($hx, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null   # WM_CLOSE
	Check (Gone $hx) 'WM_CLOSE で窓が消える'
}

# 8. gui = rail と同時に動かない (両方の順)。rail は 127.0.0.1:3390 を使うので、ほかの ydkd がそこで待っていると
# rail が先の順は試せない (ydk --desktop rail が待ったままになる)
$rdpBusy = @(Get-NetTCPConnection -LocalAddress 127.0.0.1 -LocalPort 3390 -State Listen -ErrorAction SilentlyContinue |
	Where-Object { $_.OwningProcess -ne (Get-MyYdkd) }).Count -gt 0
$o = & $Ydk @n --desktop rail 2>&1 | Out-String
Check ($LASTEXITCODE -ne 0 -and (Sys 'cat /run/ydkg/weston.mode') -eq $mode) "$mode が動いていれば rail は起動しない ($($o.Trim() -split "`n" | Select-Object -First 1))"
function Stop-Ydkd {
	& $Ydk @n --shutdown | Out-Null
	# --ps は ydkd を起動しない。つなげなくなれば止まった
	for ($t = 0; $t -lt 60000; $t += 500) {
		& $Ydk @n --ps *> $null
		if ($LASTEXITCODE -eq 255) { break }
		Start-Sleep -Milliseconds 500
	}
}
Stop-Ydkd
$o = if ($rdpBusy) { '' } else { & $Ydk @n --desktop rail 2>&1 | Out-String }
if ($rdpBusy) {
	"SKIP rail が先の順 (127.0.0.1:3390 でほかの ydkd が待っている)"
} elseif ($LASTEXITCODE -eq 0) {
	$o = & $Ydk @n --desktop $mode 2>&1 | Out-String
	Check ($LASTEXITCODE -ne 0 -and $o -match 'ほかの形の Weston') "rail が動いていれば $mode は起動しない ($($o.Trim()))"
} else {
	"SKIP rail が先の順 (ydk --desktop rail が動かない: $($o.Trim()))"
}
Stop-Ydkd

if ($fail) { "$fail 件失敗"; exit 1 }
'全部 ok'
