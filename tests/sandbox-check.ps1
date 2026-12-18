# 閉じ込め (src/ydkd/sandbox.c、docs/security.md) の回帰の試験。ydk.conf にある名前の、閉じ込めて動かすディストリを使う
# (gcc、dash、python3 があるもの。ubuntu など)。ほかの ydkd のプロセスには触れない
#   pwsh tests\sandbox-check.ps1 -Name ubuntu [-Gpu]
# 1. ydkproc のどのスレッドも、なりすましのトークンを持っていない (起動の間のトークンを捨てた)
# 2. ydkproc (exec でできたものと fork の子) が持つハンドルに、ほかのプロセスのもの (ydkd の SYNCHRONIZE だけを除く)、
#    PROCESS_DUP_HANDLE、ほかのスレッドのものが無い
# 3. ミティゲーション (拡張ポイント、フォント、DLL の読み込み。GPU なしの段階は win32k も) が exec でできたものと fork の子に付いている
# 4. ふだんの使い方 (fork、exec、パイプ、python のスレッド、TCP の listen、pulseaudio。-Gpu なら nvidia-smi と、fork の子の /dev/dxg。GPU なしなら
#    /dev/dxg が ENODEV)
# -Bin: ydk.exe と ydkd.exe のフォルダ (既定は build\host)。別のビルドで試すときは、そのビルドのディストリを書いた
#   ydk.conf を環境変数 YDK_CONFIG で指す (security-check.ps1 と同じ)
param([Parameter(Mandatory)] [string]$Name, [switch]$Gpu, [string]$Bin)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = if ($Bin) { (Resolve-Path $Bin).Path } else { Join-Path $root 'build\host' }
$ydk = Join-Path $bin 'ydk.exe'
$fail = 0
function Check($ok, $what) {
	if ($ok) { "ok   $what" } else { "FAIL $what"; $script:fail++ }
}

Add-Type @'
using System; using System.Collections.Generic; using System.Runtime.InteropServices; using System.Diagnostics;
public static class SbCheck {
 [StructLayout(LayoutKind.Sequential)] struct E { public IntPtr Obj; public IntPtr Pid; public IntPtr Handle; public uint Access; public ushort Bt; public ushort Type; public uint Attr; public uint Res; }
 [DllImport("ntdll.dll")] static extern int NtQuerySystemInformation(int c, IntPtr b, int l, out int r);
 [DllImport("ntdll.dll")] static extern int NtQueryObject(IntPtr h, int c, IntPtr b, int l, out int r);
 [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint a, bool i, int pid);
 [DllImport("kernel32.dll")] static extern IntPtr OpenThread(uint a, bool i, uint tid);
 [DllImport("kernel32.dll")] static extern bool DuplicateHandle(IntPtr sp, IntPtr sh, IntPtr tp, out IntPtr th, uint a, bool i, uint o);
 [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
 [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
 [DllImport("kernel32.dll")] static extern int GetProcessId(IntPtr h);
 [DllImport("kernel32.dll")] static extern int GetProcessIdOfThread(IntPtr h);
 [DllImport("kernel32.dll")] static extern bool GetProcessMitigationPolicy(IntPtr p, int policy, out uint v, IntPtr len);
 [DllImport("kernel32.dll")] static extern uint GetFileType(IntPtr h);
 [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] static extern uint GetFinalPathNameByHandleW(IntPtr h, System.Text.StringBuilder b, uint n, uint f);
 [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenThreadToken(IntPtr t, uint a, bool self, out IntPtr tok);
 static string TypeName(IntPtr h) {
  IntPtr b = Marshal.AllocHGlobal(4096); int r;
  try { if (NtQueryObject(h, 2, b, 4096, out r) != 0) return "?"; return Marshal.PtrToStringUni(Marshal.ReadIntPtr(b, 8), Marshal.ReadInt16(b) / 2); }
  finally { Marshal.FreeHGlobal(b); } }
 // なりすましのトークンを持つスレッドの数
 public static int Impersonating(int pid) {
  int n = 0;
  foreach (ProcessThread t in Process.GetProcessById(pid).Threads) {
   IntPtr th = OpenThread(0x0800 | 0x0040, false, (uint)t.Id); if (th == IntPtr.Zero) { n++; continue; }
   IntPtr tok; if (OpenThreadToken(th, 8, true, out tok)) { CloseHandle(tok); n++; } else if (Marshal.GetLastWin32Error() != 1008) n++;
   CloseHandle(th); }
  return n; }
 // 問題のあるハンドル (ほかのプロセスのもの。ydkd の SYNCHRONIZE だけは除く) を並べる
 public static List<string> BadHandles(int pid, int ydkd) {
  var o = new List<string>(); int len = 1 << 22, r; IntPtr buf;
  for (;;) { buf = Marshal.AllocHGlobal(len); if (NtQuerySystemInformation(64, buf, len, out r) == 0) break; Marshal.FreeHGlobal(buf); len *= 2; }
  long n = Marshal.ReadIntPtr(buf).ToInt64(); int sz = Marshal.SizeOf(typeof(E));
  IntPtr p = OpenProcess(0x0040, false, pid);
  for (long i = 0; i < n; i++) {
   E e = (E)Marshal.PtrToStructure(buf + 16 + (int)(i * sz), typeof(E));
   if ((long)e.Pid != pid) continue;
   IntPtr d; if (!DuplicateHandle(p, e.Handle, GetCurrentProcess(), out d, 0, false, 2)) continue;
   string t = TypeName(d);
   if (t == "Process") { int other = GetProcessId(d);
    if (other != pid && !(e.Access == 0x00100000)) o.Add(String.Format("Process pid {0} access {1:x8}", other, e.Access)); }
   else if (t == "Thread") { int op = GetProcessIdOfThread(d); if (op != pid) o.Add(String.Format("Thread of pid {0} access {1:x8}", op, e.Access)); }
   else if (t == "File" && GetFileType(d) == 1) { var sb = new System.Text.StringBuilder(600);
    if (GetFinalPathNameByHandleW(d, sb, 600, 0) > 0 && sb.ToString().EndsWith(".log", StringComparison.OrdinalIgnoreCase)) o.Add("File " + sb); }
   CloseHandle(d); }
  CloseHandle(p); Marshal.FreeHGlobal(buf); return o; }
 public static uint Policy(int pid, int policy) {
  IntPtr p = OpenProcess(0x1000, false, pid); uint v = 0xffffffff;
  if (p != IntPtr.Zero) { GetProcessMitigationPolicy(p, policy, out v, (IntPtr)4); CloseHandle(p); }
  return v; } }
'@

& $ydk -n $Name true
$mark = "sbcheck-$PID-$(Get-Random)"
& $ydk -n $Name sh -c "dash -c '(sleep 40; true) & echo' $mark" | Out-Null
Start-Sleep 2
$ydkd = (Get-CimInstance Win32_Process -Filter "Name='ydkd.exe'" | Where-Object CommandLine -match "--name $Name( |$)").ProcessId
$procs = Get-CimInstance Win32_Process -Filter "Name='ydkproc.exe'"
# ydkd が起動したものと、予備のひな形 (server.c の tmpl_*) の複製。複製の親はひな形
$parents = @($ydkd) + @($procs | Where-Object { $_.ParentProcessId -eq $ydkd -and $_.CommandLine -match ' template ' } | ForEach-Object ProcessId)
$exec = ($procs | Where-Object { $_.ParentProcessId -in $parents -and $_.CommandLine -match 'pulseaudio' } | Select-Object -First 1).ProcessId
$fork = ($procs | Where-Object { $_.CommandLine -match [regex]::Escape($mark) } | Select-Object -First 1).ProcessId
if (-not $ydkd -or -not $exec -or -not $fork) { throw "ydkd ($ydkd)、pulseaudio ($exec)、fork の子 ($fork) が見つからない" }
$kids = @($procs | Where-Object { $_.ParentProcessId -in $parents } | ForEach-Object { [int]$_.ProcessId }) + @([int]$fork)

# 1
$imp = ($kids | ForEach-Object { [SbCheck]::Impersonating($_) } | Measure-Object -Sum).Sum
Check ($imp -eq 0) "なりすましのトークンを持つスレッドが無い ($($kids.Count) プロセス、残っているもの $imp)"
# 2
foreach ($p in @($exec, $fork)) {
	$bad = [SbCheck]::BadHandles($p, $ydkd)
	Check ($bad.Count -eq 0) "pid $p のハンドルにほかのプロセスとスレッドのもの、ログのファイルが無い $($bad -join '; ')"
}
# 3 (GetProcessMitigationPolicy: 4 win32k、6 拡張ポイント、9 フォント、10 DLL の読み込み)
foreach ($p in @($exec, $fork)) {
	$ext = [SbCheck]::Policy($p, 6); $font = [SbCheck]::Policy($p, 9); $img = [SbCheck]::Policy($p, 10); $w32k = [SbCheck]::Policy($p, 4)
	$ok = ($ext -band 1) -and ($font -band 1) -and (($img -band 3) -eq 3) -and ($Gpu -or ($w32k -band 1))
	Check $ok ("pid {0} のミティゲーション (拡張ポイント {1:x}、フォント {2:x}、DLL {3:x}、win32k {4:x})" -f $p, $ext, $font, $img, $w32k)
}
# 4
$out = & $ydk -n $Name sh -c 'echo x | cat | tr x y; sh -c "echo deep"; python3 -c "import threading,socket;ts=[threading.Thread(target=lambda:None) for _ in range(4)];[t.start() for t in ts];[t.join() for t in ts];s=socket.socket();s.bind((\"127.0.0.1\",0));s.listen();print(\"tcp\")"' 2>&1 | Out-String
Check ($out -match 'y' -and $out -match 'deep' -and $out -match 'tcp') "fork、exec、パイプ、python のスレッド、TCP の listen"
$pa = & $ydk -n $Name --system sh -c 'PULSE_SERVER=unix:/mnt/ydkg/PulseServer pactl list short sinks 2>/dev/null' | Out-String
Check ($pa -match 'ydk') 'pulseaudio'
if ($Gpu) {
	$smi = & $ydk -n $Name sh -c 'nvidia-smi -L 2>&1 | head -1' | Out-String
	Check ($smi -match 'GPU 0') "nvidia-smi ($($smi.Trim()))"
	# fork した子と孫が exec せずに /dev/dxg を使う (tests/linux/dxgtest.c。gcc が要る)
	$src = '/mnt/' + $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/') + '/tests/linux/dxgtest.c'
	$fk = & $ydk -n $Name sh -c "gcc -O2 -pthread -o /tmp/dxgtest $src && /tmp/dxgtest fork && /tmp/dxgtest fork2" 2>&1 | Out-String
	Check ($LASTEXITCODE -eq 0 -and $fk -notmatch '(?m)^FAIL') 'fork の子と孫、そのスレッドで /dev/dxg'
} else {
	$dxg = & $ydk -n $Name python3 -c 'import os
try:
    os.open("/dev/dxg", os.O_RDWR); print("opened")
except OSError as e:
    print("errno", e.errno)' | Out-String
	Check ($dxg -match 'errno 19') "GPU なしの段階で /dev/dxg は ENODEV ($($dxg.Trim()))"
}
# 5. 引き継いだ標準エラーに直接 8MB を書いても、ydkd のログは上限で止まり、エスケープは落ちる
$log = (Get-CimInstance Win32_Process -Filter "ProcessId=$ydkd").CommandLine -replace '.*--log "([^"]+)".*', '$1'
if (Test-Path $log) {
	$before = (Get-Item $log).Length
	$rootLin = '/mnt/' + $root.Substring(0, 1).ToLower() + ($root.Substring(2) -replace '\\', '/')
	& $ydk -n $Name sh -c "gcc -O1 -o /tmp/winprobe $rootLin/tests/probe/winprobe.c && setpriv --reuid=65534 --regid=65534 --clear-groups /tmp/winprobe flood 8000000" | Out-Null
	Start-Sleep 2
	$grown = (Get-Item $log).Length - $before
	$tail = (Get-Content $log -Tail 400) -join "`n"
	Check ($grown -lt 4MB -and $tail -match '残りは捨て' -and $tail -notmatch "`e" -and $tail -notmatch '(?m)^ydkd: FORGED') ("ydkd のログは 8MB の書き込みで {0:N0} バイト増え、捨てたことを書き、エスケープは落ち、ydkd の行に見せかけられない" -f $grown)
} else { "skip ログのファイル ($log) が無い" }
if ($fail) { "$fail 件が失敗"; exit 1 }
'すべて通った'
