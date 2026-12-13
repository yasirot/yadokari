# win32-rail のモニターごとの倍率 (internal/gui.md の「HiDPI」) を、仮のモニターで確かめる。モニターが 1 つの PC でも
# 試せるように、画面を左右の半分に分けた仮のモニター (左が 150% の主モニター、右が 100%。-Reverse で倍率を逆に) を
# YDK_W32_TEST_MONITORS で Weston に渡す。窓が画面に出る
# - Weston がモニターを 2 つ並べる (weston.log)
# - X のアプリ ($XApp) を右のモニターの論理の座標に出させると、窓は右のモニターの倍率で出る (左のモニターに出した窓との
#   大きさの比が倍率の比になる)
# - foot (ユーザーのディストリに要る。無ければ飛ばす) の題の帯をドラッグして境目を越えると、窓の大きさが倍率どおりに
#   変わり、foot が描き直した絵を伸び縮みさせずに出す。戻すと元の大きさに戻る。境目を越えるたびに窓のモニターは 1 度だけ
#   替わる (行き来しない)
# ydkd は仮のモニターを起動したときに引き継ぐので、この試験の ydkd が動いていれば止めてから流す。最後に ydkd を止める
#   pwsh tests\win32rail-monitors.ps1 -User user [-Name lkl] [-Ydk build\host\ydk.exe] [-GpuRail] [-Reverse]
param([Parameter(Mandatory)][string]$User, [string]$Name, [string]$XApp = 'xclock',
	[string]$Ydk = "$PSScriptRoot\..\build\host\ydk.exe", [switch]$GpuRail, [switch]$Reverse)
$ErrorActionPreference = 'Stop'
$mode = if ($GpuRail) { 'win32-gpu-rail' } else { 'win32-rail' }
$Ydk = (Resolve-Path $Ydk).Path
$n = if ($Name) { @('-n', $Name) } else { @() }
$fail = 0
function Check($ok, $what) {
	if ($ok) { "ok   $what" } else { "FAIL $what"; $script:fail++ }
}
function Sys($cmd) { (& $Ydk @n --system sh -c $cmd 2>&1 | Out-String).Trim() }
function Usr($cmd) { (& $Ydk @n -u $User sh -c $cmd 2>&1 | Out-String).Trim() }
Add-Type @'
using System; using System.Collections.Generic; using System.Runtime.InteropServices; using System.Text;
public static class W32M {
	public delegate bool EnumProc(IntPtr h, IntPtr l);
	[DllImport("user32.dll")] static extern bool EnumWindows(EnumProc f, IntPtr l);
	[DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
	[DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
	[DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
	[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
	[DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr c);
	[DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
	public struct RECT { public int L, T, R, B; }
	// 見える ydk-weston の窓のうち、持ち主が pid で題が title のもの
	public static List<IntPtr> Find(int pid, string title) { var r = new List<IntPtr>(); EnumWindows((h, l) => { var c = new StringBuilder(64); GetClassNameW(h, c, 64);
		int p; GetWindowThreadProcessId(h, out p); var t = new StringBuilder(256); GetWindowTextW(h, t, 256);
		if (c.ToString() == "ydk-weston" && IsWindowVisible(h) && p == pid && t.ToString() == title) r.Add(h); return true; }, IntPtr.Zero); return r; }
}
'@
[W32M]::SetThreadDpiAwarenessContext([IntPtr]-4) | Out-Null
function Rect($h) { $r = New-Object W32M+RECT; [W32M]::GetWindowRect($h, [ref]$r) | Out-Null; $r }
function Post($h, $m, $w, $x, $y) { [W32M]::PostMessageW($h, $m, [IntPtr]$w, [IntPtr](($y -shl 16) -bor ($x -band 0xffff))) | Out-Null }
function Get-WestonWinPid {
	$exe = Join-Path (Split-Path $Ydk) 'ydkd.exe'
	$d = @(Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object {
		$_.ExecutablePath -eq $exe -and (-not $Name -or $_.CommandLine -match "serve --name $([regex]::Escape($Name)) ") })
	if ($d.Count -ne 1) { throw "この試験の ydkd が 1 つに決まらない ($($d.Count) 個。-Name を付ける)" }
	$all = @(Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'")
	$mine = @{ $d[0].ProcessId = $true }
	do {
		$more = $false
		foreach ($p in $all) { if (-not $mine.ContainsKey($p.ProcessId) -and $mine.ContainsKey($p.ParentProcessId)) { $mine[$p.ProcessId] = $true; $more = $true } }
	} while ($more)
	[int](@($all | Where-Object { $mine.ContainsKey($_.ProcessId) -and "$($_.CommandLine)" -like 'weston *' })[0].ProcessId)
}
# 題が $title の、まだ無かった窓を待つ
function Wait-Window($title, $before = @(), $ms = 30000) {
	for ($t = 0; $t -lt $ms; $t += 300) {
		$new = @([W32M]::Find($script:wwin, $title) | Where-Object { $before -notcontains $_ })
		if ($new.Count) { return $new[0] }
		Start-Sleep -Milliseconds 300
	}
	[IntPtr]::Zero
}
# 窓の中の ($tx, $ty) (画面の画素) を押して、横に $steps x $dx 動かして離す。窓の今の位置からの座標で送る。アプリが move を
# 頼み、シェルが動かし始めるまで、少し動かして待つ
function Drag($h, $tx, $ty, $steps, $dx) {
	Post $h 0x0200 0 $tx $ty; Start-Sleep -Milliseconds 300
	Post $h 0x0201 1 $tx $ty; Start-Sleep -Milliseconds 300
	Post $h 0x0200 1 ($tx + [Math]::Sign($dx) * 3) $ty; Start-Sleep -Milliseconds 1500
	$r0 = Rect $h
	for ($i = 1; $i -le $steps; $i++) {
		Start-Sleep -Milliseconds 80
		$r = Rect $h
		Post $h 0x0200 1 ($r0.L + $tx + $dx * $i - $r.L) ($r0.T + $ty - $r.T)
	}
	Start-Sleep -Milliseconds 300
	$r = Rect $h
	Post $h 0x0202 0 ($r0.L + $tx + $dx * $steps - $r.L) ($r0.T + $ty - $r.T)
	Start-Sleep -Milliseconds 1000
}
function Stop-Ydkd {
	& $Ydk @n --shutdown | Out-Null
	for ($t = 0; $t -lt 60000; $t += 500) {
		& $Ydk @n --ps *> $null
		if ($LASTEXITCODE -eq 255) { break }
		Start-Sleep -Milliseconds 500
	}
}

& $Ydk @n --ps *> $null
if ($LASTEXITCODE -ne 255) { "FAIL この試験の ydkd が動いている (仮のモニターは ydkd を起動したときに引き継ぐので、ydk --shutdown してから流す)"; exit 1 }
$vw = [W32M]::GetSystemMetrics(78); $vh = [W32M]::GetSystemMetrics(79)
$half = [int][Math]::Floor($vw / 2)
$d1, $d2 = if ($Reverse) { 96, 144 } else { 144, 96 }
$s1 = $d1 / 96; $s2 = $d2 / 96
$env:YDK_W32_TEST_MONITORS = "0,0,$half,$vh,$d1;$half,0,$($vw - $half),$vh,$d2"
"note 仮のモニター $env:YDK_W32_TEST_MONITORS"
try {
	$o = & $Ydk @n --desktop $mode 2>&1 | Out-String
	Check ($LASTEXITCODE -eq 0) "ydk --desktop $mode ($($o.Trim()))"
	Check ((Sys 'grep -c "モニター 2 個 (試験用の仮のモニター" /run/ydkg/weston.log') -eq '1') 'Weston が仮のモニターを 2 つ並べる'
	# 右のモニターの論理の画素の左上 (weston.log の「モニター 2: … 論理の画素 (x,y) wxh」)
	$l2 = Sys 'grep "モニター 2:" /run/ydkg/weston.log | grep -o "([-0-9]*,[-0-9]*) [0-9]*x[0-9]*" | sed -n 2p'
	if ($l2 -notmatch '^\((-?\d+),(-?\d+)\) (\d+)x(\d+)$') { "FAIL 右のモニターの論理の画素の四角を読めない ($l2)"; exit 1 }
	$lx2 = [int]$Matches[1]; $ly2 = [int]$Matches[2]
	"note 右のモニターの論理の画素 $l2"
	$script:wwin = Get-WestonWinPid
	if ((Usr "pgrep -x $XApp >/dev/null && echo running") -eq 'running') { "FAIL 先に $XApp が動いている"; exit 1 }

	# X のアプリ: 左 (主モニター。シェルが置く) と右 (論理の座標で置かせる) に 1 つずつ
	Usr "setsid -f sh -c 'timeout 60 $XApp' </dev/null >/dev/null 2>&1" | Out-Null
	$xa = Wait-Window $XApp
	Usr "setsid -f sh -c 'timeout 60 $XApp -geometry +$($lx2 + 300)+$($ly2 + 200)' </dev/null >/dev/null 2>&1" | Out-Null
	$xb = Wait-Window $XApp @($xa)
	Start-Sleep -Milliseconds 800
	if ($xa -eq [IntPtr]::Zero -or $xb -eq [IntPtr]::Zero) {
		Check $false "$XApp の窓が 2 つ出る"
	} else {
		$ra = Rect $xa; $rb = Rect $xb
		$wa = $ra.R - $ra.L; $wb = $rb.R - $rb.L
		Check ($ra.L -lt $half -and $rb.L -ge $half) "$XApp の窓が左と右のモニターに出る (左 ($($ra.L),$($ra.T))、右 ($($rb.L),$($rb.T)))"
		Check ([Math]::Abs($wa / $s1 - $wb / $s2) -le 2) "右の $XApp の窓は右のモニターの倍率で出る (幅 左 $wa、右 $wb。倍率 $s1 と $s2)"
	}
	Usr "pkill -x $XApp" | Out-Null

	if ((Usr 'command -v foot >/dev/null || echo none') -match 'none') {
		"SKIP foot のドラッグ (ユーザーのディストリに foot が無い)"
	} else {
		Usr "setsid -f sh -c 'timeout 120 foot' </dev/null >/dev/null 2>&1" | Out-Null
		$hf = Wait-Window 'foot'
		Start-Sleep -Milliseconds 1500
		$id = Sys "sed -n `"s/^.*ウィンドウ \([0-9]*\) (トップレベル.*を作りました: .*'foot'.*/\1/p`" /run/ydkg/weston.log | tail -n 1"
		if ($hf -eq [IntPtr]::Zero -or $id -notmatch '^\d+$') {
			Check $false "foot の窓が出る (weston.log の窓の番号 $id)"
		} else {
			$r0 = Rect $hf
			$w0 = $r0.R - $r0.L
			Check ($r0.L -lt $half) "foot の窓が左のモニターに出る (($($r0.L),$($r0.T)) ${w0}x$($r0.B - $r0.T))"
			# 題の帯 (foot の CSD は、枠 5 と題の帯 26 の論理の画素) の左寄りを押す。カーソルが境目を 300 画素ほど越えるまで
			$tx = [int](100 * $s1); $ty = [int](18 * $s1)
			$dist = $half - ($r0.L + $tx) + 300
			$steps = [int][Math]::Ceiling($dist / 50)
			Drag $hf $tx $ty $steps 50
			$r1 = Rect $hf
			$w1 = $r1.R - $r1.L
			$sw1 = [int](Sys "grep -c 'ウィンドウ $id をモニター .* (動かしている' /run/ydkg/weston.log")
			Check ($r1.L + $tx * $s2 / $s1 -ge $half -and [Math]::Abs($w0 / $s1 - $w1 / $s2) -le 2) "foot を右のモニターへドラッグすると右のモニターの倍率になる (($($r1.L),$($r1.T)) ${w1}x$($r1.B - $r1.T))"
			Check ($sw1 -eq 1) "境目を越えたとき、窓のモニターは 1 度だけ替わる ($sw1 回)"
			$last = Sys "grep 'ウィンドウ $id の絵' /run/ydkg/weston.log | tail -n 1 | grep -c 'そのまま'"
			Check ($last -eq '1') 'foot は右のモニターの倍率で描き直し、窓は伸び縮みさせずに出す'
			$tx2 = [int](100 * $s2); $ty2 = [int](18 * $s2)
			$dist = ($r1.L + $tx2) - $half + 300
			Drag $hf $tx2 $ty2 ([int][Math]::Ceiling($dist / 50)) (-50)
			$r2 = Rect $hf
			$w2 = $r2.R - $r2.L
			$sw2 = [int](Sys "grep -c 'ウィンドウ $id をモニター .* (動かしている' /run/ydkg/weston.log")
			Check ($r2.L + $tx2 * $s1 / $s2 -lt $half -and [Math]::Abs($w2 - $w0) -le 2) "左へ戻すと元の大きさに戻る (($($r2.L),$($r2.T)) ${w2}x$($r2.B - $r2.T))"
			Check ($sw2 -eq 2) "戻すときも窓のモニターは 1 度だけ替わる (合わせて $sw2 回)"
		}
		Usr 'pkill -x foot' | Out-Null
	}
} finally {
	Stop-Ydkd
	Remove-Item Env:YDK_W32_TEST_MONITORS -ErrorAction SilentlyContinue
}
if ($fail) { "$fail 件失敗"; exit 1 }
'全部 ok'
