# interop の疑似コンソールを本物の端末で試す。conhost.exe の窓 (カーソルの位置の問い合わせに答える VT の端末) で ydk.exe の
# bash を開き、このスクリプトがその窓のコンソールにつないで (AttachConsole)、キーを打ち (WriteConsoleInput)、画面を読み
# (ReadConsoleOutputCharacter)、窓の大きさを変える。専用の ydk.conf (interop = true) を %TEMP% の下に作り、終わったら
# ydkd を止めて消す。画面に conhost の窓が出る。
#   pwsh tests\lx\interop-console.ps1 [-Image build\ubuntu-test.img] [-Bin build\host] [-Split]
# 確かめること: 前の画面が残る、Ctrl-C で止まる、窓の大きさの変化が届く、終わった後のプロンプト、終了コード、右端での
# 折り返し、interop の edit.exe (右端までを折り返しに任せて描く) が画面の下まで描けること
param([string]$Image = "$PSScriptRoot\..\..\build\ubuntu-test.img", [string]$Bin, [switch]$Split)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$Image = (Resolve-Path $Image).Path
$ydk = Join-Path $bin 'ydk.exe'
$Name = "interopcon$PID"
$work = Join-Path ([IO.Path]::GetTempPath()) "interop-console-$PID"
New-Item -ItemType Directory -Force $work | Out-Null

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class Con {
	[DllImport("kernel32.dll", SetLastError = true)] public static extern bool FreeConsole();
	[DllImport("kernel32.dll", SetLastError = true)] public static extern bool AttachConsole(uint pid);
	[DllImport("kernel32.dll", SetLastError = true)] public static extern bool SetConsoleCtrlHandler(IntPtr h, bool add);
	[DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
	static extern IntPtr CreateFileW(string n, uint a, uint s, IntPtr sa, uint c, uint f, IntPtr t);
	[DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr h);
	[StructLayout(LayoutKind.Explicit, Size = 20)]
	struct KeyRec {
		[FieldOffset(0)] public ushort Type;
		[FieldOffset(4)] public int Down;
		[FieldOffset(8)] public ushort Repeat;
		[FieldOffset(10)] public ushort Vk;
		[FieldOffset(12)] public ushort Scan;
		[FieldOffset(14)] public char Ch;
		[FieldOffset(16)] public uint Ctrl;
	}
	[DllImport("kernel32.dll", SetLastError = true)] static extern bool WriteConsoleInputW(IntPtr h, KeyRec[] r, uint n, out uint w);
	[StructLayout(LayoutKind.Sequential)]
	public struct Csbi { public short W, H, CX, CY; public ushort Attr; public short L, T, R, B, MW, MH; }
	[DllImport("kernel32.dll", SetLastError = true)] static extern bool GetConsoleScreenBufferInfo(IntPtr h, out Csbi i);
	[DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
	static extern bool ReadConsoleOutputCharacterW(IntPtr h, [Out] char[] b, uint n, int xy, out uint r);
	[StructLayout(LayoutKind.Sequential)] public struct Rect { public short L, T, R, B; }
	[DllImport("kernel32.dll", SetLastError = true)] static extern bool SetConsoleWindowInfo(IntPtr h, bool abs, ref Rect r);
	[DllImport("kernel32.dll", SetLastError = true)] static extern bool SetConsoleScreenBufferSize(IntPtr h, int xy);
	static IntPtr Open(string n) { return CreateFileW(n, 0xC0000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero); }
	public static bool Attach(uint pid) {
		FreeConsole();
		if (!AttachConsole(pid)) return false;
		SetConsoleCtrlHandler(IntPtr.Zero, true); // Ctrl-C を自分で受けない
		return true;
	}
	public static void Keys(string s) {
		IntPtr h = Open("CONIN$");
		foreach (char c in s) {
			ushort vk = c == '\r' ? (ushort)13 : (ushort)0;
			KeyRec[] r = new KeyRec[2];
			r[0].Type = 1; r[0].Down = 1; r[0].Repeat = 1; r[0].Vk = vk; r[0].Ch = c;
			r[1] = r[0]; r[1].Down = 0;
			uint w; WriteConsoleInputW(h, r, 2, out w);
		}
		CloseHandle(h);
	}
	public static void Key(ushort vk, char ch, uint ctrl) {
		IntPtr h = Open("CONIN$");
		KeyRec[] r = new KeyRec[2];
		r[0].Type = 1; r[0].Down = 1; r[0].Repeat = 1; r[0].Vk = vk; r[0].Ch = ch; r[0].Ctrl = ctrl;
		r[1] = r[0]; r[1].Down = 0;
		uint w; WriteConsoleInputW(h, r, 2, out w);
		CloseHandle(h);
	}
	public static void CtrlC() {
		IntPtr h = Open("CONIN$");
		KeyRec[] r = new KeyRec[2];
		r[0].Type = 1; r[0].Down = 1; r[0].Repeat = 1; r[0].Vk = 0x43; r[0].Scan = 0x2e; r[0].Ch = (char)3; r[0].Ctrl = 0x8; // LEFT_CTRL_PRESSED
		r[1] = r[0]; r[1].Down = 0;
		uint w; WriteConsoleInputW(h, r, 2, out w);
		CloseHandle(h);
	}
	// 窓に見えている行 (右の空白は落とす)
	public static string[] Screen() {
		IntPtr h = Open("CONOUT$");
		Csbi i; GetConsoleScreenBufferInfo(h, out i);
		int w = i.R - i.L + 1, n = i.B - i.T + 1;
		string[] lines = new string[n];
		for (int y = 0; y < n; y++) {
			char[] b = new char[w]; // 終わりに NUL を書かないので、読めた数だけ使う
			uint r; ReadConsoleOutputCharacterW(h, b, (uint)w, ((i.T + y) << 16) | (int)(ushort)i.L, out r);
			lines[y] = new string(b, 0, (int)Math.Min(r, (uint)w)).TrimEnd(' ', '\0');
		}
		CloseHandle(h);
		return lines;
	}
	public static string Resize(short cols, short rows) {
		IntPtr h = Open("CONOUT$");
		Csbi i; GetConsoleScreenBufferInfo(h, out i);
		Rect small = new Rect { L = 0, T = i.T, R = (short)(Math.Min(cols, i.R - i.L + 1) - 1), B = (short)(i.T + Math.Min(rows, i.B - i.T + 1) - 1) };
		bool a = SetConsoleWindowInfo(h, true, ref small);
		bool b = SetConsoleScreenBufferSize(h, (i.H << 16) | (ushort)cols);
		Rect want = new Rect { L = 0, T = i.T, R = (short)(cols - 1), B = (short)(i.T + rows - 1) };
		bool c = SetConsoleWindowInfo(h, true, ref want);
		CloseHandle(h);
		return a + " " + b + " " + c + " " + Marshal.GetLastWin32Error();
	}
}
'@

$fail = 0
function Check($ok, $what) { if ($ok) { "ok   $what" } else { "NG   $what"; $script:fail++ } }
function Text { ([Con]::Screen() -join "`n") }
# 画面に re が出るまで待つ
function Wait-Screen($re, $sec = 20) {
	$end = (Get-Date).AddSeconds($sec)
	while ((Get-Date) -lt $end) {
		if ((Text) -match $re) { return $true }
		Start-Sleep -Milliseconds 200
	}
	return $false
}
function Line($s) { [Con]::Keys($s + "`r") }

$old = $env:YDK_CONFIG
$con = $null
try {
	[IO.File]::WriteAllText("$work\ydk.conf", "[$Name]`nimage = $Image`nlog = $work\ydkd.log`nnet = false`ngui = none`ninterop = true`n$(if ($Split) { "split = true`n" })",
		[Text.UTF8Encoding]::new($false))
	$env:YDK_CONFIG = "$work\ydk.conf"
	# 先に ydkd を起こしておく (窓の中で起動を待たない)
	& $ydk -n $Name true 2>&1 | Out-Null
	$con = Start-Process conhost.exe -ArgumentList "`"$ydk`" -n $Name -u root bash --norc --noprofile" -PassThru
	$y = $null
	for ($i = 0; $i -lt 50 -and -not $y; $i++) {
		Start-Sleep -Milliseconds 200
		$y = Get-CimInstance Win32_Process -Filter "Name='ydk.exe' AND ParentProcessId=$($con.Id)"
	}
	if (-not $y -or -not [Con]::Attach($y.ProcessId)) { throw "ydk.exe の窓につなげません" }
	[Con]::Resize(100, 30) | Out-Null
	Line "PS1='PROMPT> '; S=/mnt/c/Windows/System32; clear"
	Check (Wait-Screen '(?m)^PROMPT>$') "bash のプロンプト"

	# 1. 前の画面が残る (カーソルの位置を引き継ぐ)。出力とプロンプト
	Line 'for i in 1 2 3; do echo KEEP$i; done'
	Wait-Screen 'KEEP3' | Out-Null
	Line '$S/cmd.exe /c "echo HELLO-FROM-CMD & exit 7"; echo rc=$?'
	$ok = Wait-Screen 'rc=7'
	$t = Text
	Check ($ok -and $t -match 'KEEP1' -and $t -match 'KEEP2' -and $t -match '(?m)^HELLO-FROM-CMD') "前の画面が残り、出力と終了コード (7) が届く"
	Line 'echo AFTER-$((1+1))'
	Check ((Wait-Screen '(?m)^AFTER-2$') -and (Wait-Screen '(?m)^PROMPT>$' 5)) "終わった後のプロンプトと入力がふつう"

	# 2. Ctrl-C (疑似コンソールに Ctrl-C の文字を入れ、コンソールが PING に Ctrl-C を送る)
	Line 'clear; $S/PING.EXE -t 127.0.0.1; echo ping-rc=$?'
	$started = Wait-Screen '127\.0\.0\.1.*(TTL|ms)'
	Start-Sleep 2
	[Con]::CtrlC()
	$stopped = Wait-Screen 'ping-rc=\d+' 10
	Check ($started -and $stopped) "Ctrl-C で PING -t が止まる ($(([regex]'ping-rc=\d+').Match((Text)).Value))"
	Check (Wait-Screen '(?m)^PROMPT>$' 5) "Ctrl-C の後のプロンプト"

	# 3. 窓の大きさの変化 (ydk.exe → Linux の SIGWINCH → 中継 → ResizePseudoConsole)
	Line 'clear; $S/WindowsPowerShell/v1.0/powershell.exe -NoProfile -Command ''for ($i = 0; $i -lt 16; $i++) { $h = $Host.UI.RawUI.WindowSize; Write-Host ("SZ$i=" + $h.Width + "x" + $h.Height); Start-Sleep -Milliseconds 500 }'''
	$first = Wait-Screen 'SZ2=' 30
	$before = ([regex]'SZ\d+=(\d+x\d+)').Matches((Text)) | Select-Object -Last 1
	"     大きさを変える: $([Con]::Resize(80, 24))"
	$done = Wait-Screen 'SZ15=' 30
	$after = ([regex]'SZ\d+=(\d+x\d+)').Matches((Text)) | Select-Object -Last 1
	Check ($first -and $done -and $before.Groups[1].Value -eq '100x30' -and $after.Groups[1].Value -eq '80x24') "窓の大きさの変化が届く ($($before.Groups[1].Value) → $($after.Groups[1].Value))"

	Wait-Screen '(?m)^PROMPT>$' | Out-Null
	# 4. 右端での折り返し (Linux の端末の既定の DECAWM)。幅いっぱいに書いて改行しなければ、次の文字は次の行の頭に出る
	# (前は ydk.exe が ENABLE_WRAP_AT_EOL_OUTPUT を付けず、右端に重ねて書いた。interop の edit.exe の 2 行目からが消えた)
	Line 'clear; printf "%0$(stty size | cut -d" " -f2)d" 0; echo WRAPPED'
	Check ((Wait-Screen '(?m)^WRAPPED$' 10) -and (Text) -match '(?m)^0{80}$') "右端で折り返す"
	Wait-Screen '(?m)^PROMPT>$' | Out-Null
	# 5. interop の edit.exe (右端までを折り返しに任せて描く): 画面の下の状態の行まで描ける。Ctrl-Q で閉じる
	if (Test-Path "$env:windir\System32\edit.exe") {
		Line 'clear; /mnt/c/Windows/System32/edit.exe'
		Check (Wait-Screen '\[UTF-8\]' 20) "interop の edit.exe が状態の行まで描ける"
		[Con]::Key(0x51, [char]0x11, 0x8) # Ctrl-Q (LEFT_CTRL_PRESSED)
		Check (Wait-Screen '(?m)^PROMPT>$' 10) "edit.exe を閉じた後のプロンプト"
	}
	Line 'exit'
	# 窓 (conhost) はこのスクリプトがつないでいる間は閉じないので、ydk.exe が終わるのを見る
	$yp = Get-Process -Id $y.ProcessId -ErrorAction SilentlyContinue
	Check (-not $yp -or $yp.WaitForExit(10000)) "exit で ydk.exe が終わる"
} finally {
	if ($fail) { '--- 画面'; try { Text } catch {} }
	[Con]::FreeConsole() | Out-Null
	if ($con -and -not $con.HasExited) { Stop-Process -Id $con.Id -Force -ErrorAction SilentlyContinue }
	# FreeConsole の後は標準入力が無効なハンドルなので、Start-Process で
	Start-Process $ydk -ArgumentList "-n $Name --shutdown" -WindowStyle Hidden -Wait
	$env:YDK_CONFIG = $old
	for ($i = 0; $i -lt 100; $i++) {
		if (-not (Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object CommandLine -match "--name $Name( |$)")) { break }
		Start-Sleep -Milliseconds 200
	}
	Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
if ($fail) { "失敗あり ($fail)"; exit 1 } else { 'interop (本物の端末): 全部 ok' }
