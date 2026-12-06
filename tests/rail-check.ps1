# アプリ単位の窓 (gui = rail、ydk --desktop rail。internal/gui.md) の試験。動いている ydkd (-Name、既定は ydk.conf の既定の
# 名前) で RAIL の Weston と ydkrdp.exe -r を用意し、X のアプリ (-XApp。ユーザーのディストリに要る) と Wayland のアプリ
# (システムディストリの weston-terminal) の窓が Windows の窓 (RAIL_WINDOW) として出ること、Windows から閉じると
# アプリが終わることを見る。窓は画面に出てすぐ閉じる。RDP のポートは ydkd ごとに 1 つなので、別の名前の ydkd では
# 試さない。デスクトップの形 (ydk --desktop weston) が動いていれば試さない
#   pwsh tests\rail-check.ps1 -User user [-Name lkl] [-XApp xclock] [-Ydk build\host\ydk.exe]
param([Parameter(Mandatory)][string]$User, [string]$Name, [string]$XApp = 'xclock',
	[string]$Ydk = "$PSScriptRoot\..\build\host\ydk.exe")
$ErrorActionPreference = 'Stop'
$Ydk = (Resolve-Path $Ydk).Path
$n = if ($Name) { @('-n', $Name) } else { @() }
$fail = 0
function Check($ok, $what) {
	if ($ok) { "ok   $what" } else { "FAIL $what"; $script:fail++ }
}
function Sys($cmd) { (& $Ydk @n --system sh -c $cmd 2>&1 | Out-String).Trim() }
Add-Type @'
using System; using System.Runtime.InteropServices; using System.Text;
public static class RailWin {
	public delegate bool EnumProc(IntPtr h, IntPtr l);
	[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
	[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
	[DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll")] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
}
'@
# タイトルに $title を含む RAIL_WINDOW (見える窓) を待つ
function Wait-RailWindow($title, $ms = 15000) {
	for ($t = 0; $t -lt $ms; $t += 250) {
		$script:found = [IntPtr]::Zero
		[RailWin]::EnumWindows({ param($h, $l)
				$c = New-Object Text.StringBuilder 64; [RailWin]::GetClassName($h, $c, 64) | Out-Null
				$s = New-Object Text.StringBuilder 256; [RailWin]::GetWindowText($h, $s, 256) | Out-Null
				if ($c.ToString() -eq 'RAIL_WINDOW' -and [RailWin]::IsWindowVisible($h) -and $s.ToString() -like "*$title*") {
					$script:found = $h
				}
				$true }, [IntPtr]::Zero) | Out-Null
		if ($script:found -ne [IntPtr]::Zero) { return $script:found }
		Start-Sleep -Milliseconds 250
	}
	[IntPtr]::Zero
}
# Windows から閉じる (タスクバーの「ウィンドウを閉じる」と同じ SC_CLOSE) と、プロセス ($proc) が終わるか
function Close-AndWait($h, $proc) {
	[RailWin]::PostMessage($h, 0x0112, [IntPtr]0xF060, [IntPtr]::Zero) | Out-Null
	for ($t = 0; $t -lt 10000; $t += 250) {
		if ((Sys "pgrep -x $proc >/dev/null && echo alive || echo gone") -eq 'gone') { return $true }
		Start-Sleep -Milliseconds 250
	}
	$false
}

$o = & $Ydk @n --desktop rail 2>&1 | Out-String
if ($LASTEXITCODE -eq 3) {
	"SKIP デスクトップの形の Weston が動いている (ydk --shutdown してから試す)"
	exit 0
}
Check ($LASTEXITCODE -eq 0) "ydk --desktop rail ($($o.Trim()))"
Check ((Sys 'cat /run/ydkg/weston.mode') -eq 'rail') 'Weston は rail の形'
Check ([bool](Get-Process ydkrdp -ErrorAction SilentlyContinue)) 'ydkrdp.exe が動いている'

# X: ユーザーのディストリのアプリ (ydkd が DISPLAY=:0 を付ける)
& $Ydk @n -u $User sh -c "setsid -f $XApp </dev/null >/dev/null 2>&1" 2>&1 | Out-Null
$h = Wait-RailWindow $XApp
Check ($h -ne [IntPtr]::Zero) "X のアプリ ($XApp) の窓が出る"
if ($h -ne [IntPtr]::Zero) { Check (Close-AndWait $h $XApp) "閉じると $XApp が終わる" }

# Wayland: システムディストリの weston-terminal を uid 1000 (ydkg) で
Sys 'setsid -f setpriv --reuid=ydkg --regid=ydkg --init-groups env -i HOME=/run/ydkg XDG_RUNTIME_DIR=/mnt/ydkg/runtime-dir WAYLAND_DISPLAY=wayland-0 /usr/bin/weston-terminal </dev/null >/dev/null 2>&1' | Out-Null
$h = Wait-RailWindow 'Wayland Terminal'
Check ($h -ne [IntPtr]::Zero) 'Wayland のアプリ (weston-terminal) の窓が出る'
if ($h -ne [IntPtr]::Zero) { Check (Close-AndWait $h 'weston-terminal') '閉じると weston-terminal が終わる' }

# 2 つ目の ydkrdp.exe -r は何もせずに終わる (同じポートには 1 つだけ)
$exe = Join-Path (Split-Path $Ydk) 'ydkrdp.exe'
$p = Start-Process $exe -ArgumentList '-r' -PassThru
Check ($p.WaitForExit(5000) -and $p.ExitCode -eq 0) '2 つ目の ydkrdp.exe -r はすぐ終わる'

if ($fail) { "$fail 件失敗"; exit 1 }
'全部 ok'
