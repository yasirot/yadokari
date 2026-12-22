# 入れ子のコンポジタ (sway) と Windows のクリップボードの中継 (ydk-nest、src/weston-win32/clip.c。internal/gui.md) の試験。
# 動いている ydkd (-Name、既定は ydk.conf の既定の名前。gui = win32-gpu-rail か win32-rail) で、ydk-start-session で sway の
# ウィンドウを出し、次を見る。ユーザーのディストリに sway、wl-clipboard が要る
# - sway の中でコピーした文字が Windows のクリップボードに入る (改行は CRLF)
# - Windows でコピーした文字を sway の中で貼り付けられる。貼り付けるまで Weston は中身を読まない
# - フォーカスの無い間に Windows でコピーした文字は sway の中から読めず、フォーカスが戻ると読める
# - 大きい文字 (1MB)、続けて 2 回のコピー、選択を持ったまま sway が終わる、のどれでも Weston が落ちない
# sway のウィンドウはほかのウィンドウの後ろに回す (試験の間は触らない)。フォーカスは窓のメッセージで付け外しする。クリップボードの文字は最後に戻す (文字でないものがあれば試さない)
#   pwsh tests\nestclip-check.ps1 -User user [-Name lkl] [-Ydk build\host\ydk.exe]
param([Parameter(Mandatory)][string]$User, [string]$Name, [string]$Ydk = "$PSScriptRoot\..\build\host\ydk.exe")
$ErrorActionPreference = 'Stop'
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
public static class W32N {
	delegate bool EnumProc(IntPtr h, IntPtr l);
	[DllImport("user32.dll")] static extern bool EnumWindows(EnumProc f, IntPtr l);
	[DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
	[DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
	[DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
	[DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int hh, uint f);
	[DllImport("user32.dll")] static extern int CountClipboardFormats();
	[DllImport("user32.dll")] static extern bool IsClipboardFormatAvailable(uint f);
	public static List<IntPtr> Find() { var r = new List<IntPtr>(); EnumWindows((h, l) => { var c = new StringBuilder(64); GetClassNameW(h, c, 64);
		if (c.ToString() == "ydk-weston" && IsWindowVisible(h)) r.Add(h); return true; }, IntPtr.Zero); return r; }
	// 空か、文字がある (CF_UNICODETEXT)。画像 (CF_DIB) とファイル (CF_HDROP) があれば戻せない
	public static bool TextOnly() { return CountClipboardFormats() == 0 || (IsClipboardFormatAvailable(13) && !IsClipboardFormatAvailable(8) && !IsClipboardFormatAvailable(15)); }
}
'@
if (-not [W32N]::TextOnly()) { 'SKIP Windows のクリップボードに文字でないもの (画像やファイル) があり、戻せないので試さない'; exit 2 }
if ((Usr 'command -v sway >/dev/null && command -v wl-copy >/dev/null && echo yes') -ne 'yes') { 'SKIP ユーザーのディストリに sway か wl-clipboard が無い'; exit 2 }

$saved = Get-Clipboard -Raw
$log = [IO.Path]::GetTempFileName()
$sess = $null
try {
	$before = [W32N]::Find()
	$a = @($n) + @('-u', $User, 'sh', '-c', '"echo exec true > /tmp/nestclip.conf; exec ydk-start-session --exec sway -c /tmp/nestclip.conf"')
	$sess = Start-Process $Ydk $a -WindowStyle Hidden -PassThru -RedirectStandardError $log -RedirectStandardOutput "$log.out"
	$sock = ''; $h = [IntPtr]::Zero
	for ($t = 0; $t -lt 40000 -and (-not $sock -or $h -eq [IntPtr]::Zero); $t += 500) {
		Start-Sleep -Milliseconds 500
		$l = Get-Content $log -Raw
		if ($l -match 'の (wayland-\d+) に') { $sock = $Matches[1] }
		$new = @([W32N]::Find() | Where-Object { $before -notcontains $_ })
		if ($new.Count) { $h = $new[0] }
	}
	Check ($sock -and $h -ne [IntPtr]::Zero) "sway のウィンドウが出る ($sock)"
	Check ((Get-Content $log -Raw) -match 'クリップボードをつなぎました') 'ydk-nest がクリップボードをつなぐ'
	[W32N]::SetWindowPos($h, [IntPtr]1, 0, 0, 0, 0, 0x13) | Out-Null   # HWND_BOTTOM、NOSIZE | NOMOVE | NOACTIVATE
	$wpid = Sys 'pgrep -x weston'
	function Focus($on) {
		[W32N]::PostMessageW($h, $(if ($on) { 0x0007 } else { 0x0008 }), [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null
		Start-Sleep -Milliseconds 700
	}
	function Nest($cmd) { Usr "export WAYLAND_DISPLAY=$sock; $cmd" }
	function Copy-Nest($s) { Nest "printf '%s' '$s' | wl-copy >/dev/null 2>&1" | Out-Null }
	function Reads { [int](Sys 'grep -c "Windows のクリップボードを貼り付けます" /run/ydkg/weston.log') }

	# 試験の間にユーザーがほかのウィンドウを使うと、フォーカスが本当に外れたり、クリップボードが書き換わったりする。手順ごとに
	# 3 回までやり直し、やり直したことを出す
	function Try3($step) {
		for ($k = 1; ; $k++) {
			Focus $true
			$r = & $step
			if ($r -or $k -eq 3) { return [bool]$r }
			Write-Host "note やり直し ($k 回目が通らなかった)"
		}
	}

	Check (Try3 {
		$script:t = "nest-L2W-$(Get-Random)-あ"
		Nest "printf '%s\n2' '$script:t' | wl-copy >/dev/null 2>&1; sleep 1" | Out-Null
		(Get-Clipboard -Raw) -ceq "$script:t`r`n2" -and (Nest 'timeout 10 wl-paste -n') -ceq "$script:t`n2".Replace("`n", [Environment]::NewLine)
	}) 'sway の中でコピーした文字が Windows のクリップボードに入り (改行は CRLF)、sway の中どうしの貼り付けは変わらない'

	Check (Try3 {
		$script:t = "nest-W2L-$(Get-Random)-漢字"
		$r0 = Reads
		Set-Clipboard -Value "$script:t`r`n2"
		Start-Sleep -Milliseconds 1500
		$types = Nest 'timeout 10 wl-paste --list-types'
		$lazy = (Reads) -eq $r0
		$got = Nest 'timeout 10 wl-paste -n | od -An -tx1 | tr -d " \n"'
		$want = -join ([Text.Encoding]::UTF8.GetBytes("$script:t`n2") | ForEach-Object { $_.ToString('x2') })
		$types -match 'application/x-yadokari-nest-clipboard' -and $lazy -and $got -eq $want -and (Reads) -gt $r0 -and
			(Get-Clipboard -Raw) -ceq "$script:t`r`n2"
	}) 'Windows でコピーした文字を sway の中で貼り付けられる (改行は LF)。貼り付けるまで Weston は中身を読まず、Windows のものは書き換わらない'

	Check (Try3 {
		Focus $false
		$script:t = "nest-unfocused-$(Get-Random)"
		Set-Clipboard -Value $script:t
		Start-Sleep -Milliseconds 1500
		$off = Nest 'timeout 10 wl-paste -n'
		Focus $true
		$off -notmatch $script:t -and (Nest 'timeout 10 wl-paste -n') -ceq $script:t
	}) 'フォーカスの無い間に Windows でコピーした文字は読めず、フォーカスが戻ると読める'

	Check (Try3 {
		Nest 'head -c 1000000 /dev/zero | tr "\0" a | wl-copy >/dev/null 2>&1; sleep 2' | Out-Null
		(Get-Clipboard -Raw) -ceq ('a' * 1000000)
	}) '1MB を sway から Windows へ'
	Check (Try3 {
		Set-Clipboard -Value ('b' * 1000000)
		Start-Sleep -Milliseconds 1500
		(Nest 'timeout 20 wl-paste -n | tr -cd b | wc -c') -eq '1000000'
	}) '1MB を Windows から sway へ'
	# 読む側が途中でやめる (書く側のパイプが切れる)
	Nest 'timeout 10 wl-paste -n | head -c 10' | Out-Null
	Check ((Sys 'pgrep -x weston') -eq $wpid) '貼り付ける側が途中でやめても Weston が落ちない'

	Check (Try3 {
		for ($i = 0; $i -lt 5; $i++) { Nest "printf a$i | wl-copy >/dev/null 2>&1; printf b$i | wl-copy >/dev/null 2>&1" | Out-Null }
		Start-Sleep -Milliseconds 1500
		(Get-Clipboard -Raw) -ceq 'b4'
	}) '続けてコピーすると、最後のものが Windows に入る'
	Check ((Sys 'pgrep -x weston') -eq $wpid) '続けてコピーしても Weston が落ちない'

	if ($sess.HasExited) { "FAIL 途中で sway が終わった (ウィンドウを閉じた?)"; $fail++ }
	Copy-Nest 'nest-last'
	Start-Sleep -Milliseconds 1000
	Usr 'pkill -x sway' | Out-Null
	$done = $sess.WaitForExit(15000)
	Start-Sleep -Milliseconds 1000
	Check ($done -and (Sys 'pgrep -x weston') -eq $wpid) '選択を持ったまま sway が終わると ydk-nest も終わり、Weston は落ちない'
	Check ((Get-Clipboard -Raw) -ceq 'nest-last') 'その後も Windows のクリップボードに文字が残る'
} finally {
	if ($sess -and -not $sess.HasExited) { Usr 'pkill -x sway' | Out-Null; if (-not $sess.WaitForExit(5000)) { $sess.Kill() } }
	if ($null -ne $saved) { Set-Clipboard -Value $saved } else { Set-Clipboard -Value '' }
	if ($fail) { '--- ydk-nest と sway のログ'; Get-Content $log -Tail 30 }
	Remove-Item $log, "$log.out" -ErrorAction SilentlyContinue
}
if ($fail) { "$fail 件失敗"; exit 1 }
'全部 ok'
