# gui = rail のキーボードの試験 (internal/gui.md の「キーボードの Ctrl が押されたままになる」)。動いている ydkd (-Name) で
# RAIL の Weston と ydkrdp.exe -r を用意し、システムディストリの weston-terminal (Wayland) の窓を前面にして q w e を送り、
# 端末の中で動かす dd が受け取るかを見る。届かなければ左 Ctrl を一度押して離してから打ち直し、Weston が Ctrl を押した
# ままと思い込んでいたのか (打った文字が Ctrl+文字になる) を見分ける。
# キーは Windows の SendInput と同じ形で送るので、窓が前面にあるのを確かめた直後にだけ送る (ほかの窓には入れない)。
# 試す間は Windows のキーボードとマウスに触らない。Weston が渡したキーを見るには、tools/poc/rail/start.sh を PROTO=1 で
# 動かし、/run/ydkg/rail.log の wl_keyboard の key と modifiers を見る (weston-mirror はキーをログに出さない)
#   pwsh tests\rail-keys.ps1 [-Name ff] [-Ydk build\host\ydk.exe]
param([string]$Name, [string]$Ydk = "$PSScriptRoot\..\build\host\ydk.exe")
$ErrorActionPreference = 'Stop'
$Ydk = (Resolve-Path $Ydk).Path
$n = if ($Name) { @('-n', $Name) } else { @() }
function Sys($cmd) { (& $Ydk @n --system sh -c $cmd 2>&1 | Out-String).Trim() }
Add-Type @'
using System; using System.Runtime.InteropServices; using System.Text;
public static class RailKeys {
	public delegate bool EnumProc(IntPtr h, IntPtr l);
	[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
	[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
	[DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll")] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
	[DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
	[DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
	[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
	[DllImport("user32.dll")] public static extern uint MapVirtualKey(uint code, uint type);
	// h を前面にする (Alt を押して離すと、ほかのプロセスの窓を前面にできる。出たばかりの窓は取り合うのでやり直す)
	public static bool Front(IntPtr h) {
		for (int i = 0; i < 5; i++) {
			keybd_event(0x12, 0, 0, UIntPtr.Zero); keybd_event(0x12, 0, 2, UIntPtr.Zero);
			SetForegroundWindow(h);
			System.Threading.Thread.Sleep(300);
			if (GetForegroundWindow() == h) return true;
		}
		return false;
	}
	// 前面が h のときだけ vk を押して離す
	public static bool Tap(IntPtr h, byte vk) {
		if (GetForegroundWindow() != h) return false;
		byte sc = (byte)MapVirtualKey(vk, 0);
		keybd_event(vk, sc, 0, UIntPtr.Zero);
		keybd_event(vk, sc, 2, UIntPtr.Zero);
		return true;
	}
}
'@
function Wait-RailWindow($title, $ms = 20000) {
	for ($t = 0; $t -lt $ms; $t += 250) {
		$script:found = [IntPtr]::Zero
		[RailKeys]::EnumWindows({ param($h, $l)
				$c = New-Object Text.StringBuilder 64; [RailKeys]::GetClassName($h, $c, 64) | Out-Null
				$s = New-Object Text.StringBuilder 256; [RailKeys]::GetWindowText($h, $s, 256) | Out-Null
				if ($c.ToString() -eq 'RAIL_WINDOW' -and [RailKeys]::IsWindowVisible($h) -and $s.ToString() -like "*$title*") {
					$script:found = $h
				}
				$true }, [IntPtr]::Zero) | Out-Null
		if ($script:found -ne [IntPtr]::Zero) { return $script:found }
		Start-Sleep -Milliseconds 250
	}
	[IntPtr]::Zero
}
# 前面を確かめながら vk を順に送る。途中で前面が変わったら $false
function Send-Keys($h, [int[]]$vks) {
	if (-not [RailKeys]::Front($h)) { return $false }
	foreach ($vk in $vks) {
		if (-not [RailKeys]::Tap($h, $vk)) { return $false }
		Start-Sleep -Milliseconds 80
	}
	Start-Sleep 1
	$true
}

$o = & $Ydk @n --desktop rail 2>&1 | Out-String
if ($LASTEXITCODE -eq 3) {
	"SKIP デスクトップの形の Weston が動いている (ydk --shutdown してから試す)"
	exit 0
}
if ($LASTEXITCODE -ne 0) { "FAIL ydk --desktop rail ($($o.Trim()))"; exit 1 }
# 端末の中で、受け取ったバイトをそのままファイルに書く (行の確定を待たない)
Sys 'printf "#!/bin/sh\nstty raw -echo\nexec dd bs=1 of=/run/ydkg/kb-wl.txt 2>/dev/null\n" > /run/ydkg/kbsh; chmod 755 /run/ydkg/kbsh; rm -f /run/ydkg/kb-wl.txt; pkill -x weston-terminal; true' | Out-Null
Sys 'setsid -f setpriv --reuid=ydkg --regid=ydkg --init-groups env -i HOME=/run/ydkg XDG_RUNTIME_DIR=/mnt/ydkg/runtime-dir WAYLAND_DISPLAY=wayland-0 /usr/bin/weston-terminal --shell=/run/ydkg/kbsh </dev/null >/dev/null 2>&1' | Out-Null
$h = Wait-RailWindow 'Wayland Terminal'
if ($h -eq [IntPtr]::Zero) { 'FAIL weston-terminal の窓が出ない'; exit 1 }
Start-Sleep 1
$fail = 0
if (-not (Send-Keys $h @(0x51, 0x57, 0x45))) {
	# Windows は、人がキーボードやマウスを使っている間は、ほかのプロセスが前面を奪うのを止める
	'SKIP 窓を前面にできない (使っている間は Windows が前面の切り替えを止める。キーは送っていない)'
} else {
	$got = Sys 'cat /run/ydkg/kb-wl.txt 2>/dev/null'
	if ($got -eq 'qwe') {
		'ok   q w e が weston-terminal に届く'
	} else {
		"FAIL q w e が届かない ([$got])"
		$fail++
		Sys 'rm -f /run/ydkg/kb-wl.txt; true' | Out-Null
		# 左 Ctrl を押して離してから打ち直す (Ctrl が押されたままなら、ここで直る)
		if ((Send-Keys $h @(0xA2, 0x51)) -and (Sys 'cat /run/ydkg/kb-wl.txt 2>/dev/null') -eq 'q') {
			'     左 Ctrl を押して離すと届いた: Weston が Ctrl を押したままと思い込んでいた'
		}
	}
}
[RailKeys]::PostMessage($h, 0x0112, [IntPtr]0xF060, [IntPtr]::Zero) | Out-Null # SC_CLOSE
if ($fail) { exit 1 }
