# Windows のプロセス (ydkproc) のスレッドごとに、dbghelp の StackWalk64 で巻き戻したスタックを出す。PE の unwind 情報の
# ある所 (ntdll、kernel32、d3d12、ydkproc.exe) までで、Linux のコードに入ったら止まる。Linux のスレッドが Windows の関数の
# 中で止まって debuggerd に答えないときに使う。ydkproc の Windows の pid は `ydk -n 名前 --ps` の WINPID。
# Linux のコードの番地は elfof.ps1 でライブラリと位置に直す:
#   pwsh tools\waydroid\stackwalk.ps1 -ProcessId <winpid>
param([int]$ProcessId, [int]$Depth = 24)
Add-Type -TypeDefinition @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class SW {
	[DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr OpenThread(int a, bool i, int id);
	[DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr OpenProcess(int a, bool i, int id);
	[DllImport("kernel32.dll", SetLastError=true)] static extern int SuspendThread(IntPtr h);
	[DllImport("kernel32.dll", SetLastError=true)] static extern int ResumeThread(IntPtr h);
	[DllImport("kernel32.dll", SetLastError=true)] static extern bool GetThreadContext(IntPtr h, IntPtr ctx);
	[DllImport("kernel32.dll", SetLastError=true)] static extern bool CloseHandle(IntPtr h);
	[DllImport("dbghelp.dll", SetLastError=true)] static extern bool SymInitialize(IntPtr h, string p, bool inv);
	[DllImport("dbghelp.dll", SetLastError=true)] static extern bool SymCleanup(IntPtr h);
	[DllImport("dbghelp.dll", SetLastError=true)] static extern IntPtr SymFunctionTableAccess64(IntPtr h, ulong a);
	[DllImport("dbghelp.dll", SetLastError=true)] static extern ulong SymGetModuleBase64(IntPtr h, ulong a);
	[DllImport("dbghelp.dll", SetLastError=true)] static extern bool SymFromAddr(IntPtr h, ulong a, out ulong d, IntPtr sym);
	delegate IntPtr FTA(IntPtr h, ulong a);
	delegate ulong GMB(IntPtr h, ulong a);
	[DllImport("dbghelp.dll", SetLastError=true)] static extern bool StackWalk64(int mt, IntPtr hp, IntPtr ht, IntPtr frame, IntPtr ctx, IntPtr rd, FTA fta, GMB gmb, IntPtr tr);
	static IntPtr hp;
	public static void Open(int pid) { hp = OpenProcess(0x0010 | 0x0400 | 0x1000, false, pid); SymInitialize(hp, null, true); }
	public static void Close() { SymCleanup(hp); CloseHandle(hp); }
	static string Sym(ulong a) {
		IntPtr s = Marshal.AllocHGlobal(88 + 512);
		for (int i = 0; i < 88; i++) Marshal.WriteByte(s, i, 0);
		Marshal.WriteInt32(s, 0, 88); Marshal.WriteInt32(s, 80, 500); // SizeOfStruct, MaxNameLen
		ulong d; string r = null;
		if (SymFromAddr(hp, a, out d, s)) r = Marshal.PtrToStringAnsi(new IntPtr(s.ToInt64() + 84)) + "+0x" + d.ToString("x");
		Marshal.FreeHGlobal(s);
		return r;
	}
	public static string Walk(int tid, int depth, Func<ulong, string> mod) {
		IntPtr h = OpenThread(0x0002 | 0x0008 | 0x0040, false, tid);
		if (h == IntPtr.Zero) return "  (開けません)";
		IntPtr raw = Marshal.AllocHGlobal(1232 + 16);
		IntPtr ctx = new IntPtr((raw.ToInt64() + 15) & ~15L);
		for (int i = 0; i < 1232; i++) Marshal.WriteByte(ctx, i, 0);
		Marshal.WriteInt32(ctx, 0x30, 0x10000B); // CONTEXT_FULL
		IntPtr fr = Marshal.AllocHGlobal(512);
		for (int i = 0; i < 512; i++) Marshal.WriteByte(fr, i, 0);
		var sb = new StringBuilder();
		if (SuspendThread(h) >= 0) {
			if (GetThreadContext(h, ctx)) {
				sb.AppendLine("  rip=0x" + ((ulong)Marshal.ReadInt64(ctx, 0xF8)).ToString("x") + " rsp=0x" + ((ulong)Marshal.ReadInt64(ctx, 0x98)).ToString("x"));
				// STACKFRAME64: AddrPC (+0, ADDRESS64 は Offset u64、Segment u16、Mode u32 = 16 バイト)、AddrReturn +16、AddrFrame +32、AddrStack +48
				Marshal.WriteInt64(fr, 0, Marshal.ReadInt64(ctx, 0xF8)); Marshal.WriteInt32(fr, 12, 3);
				Marshal.WriteInt64(fr, 32, Marshal.ReadInt64(ctx, 0xA0)); Marshal.WriteInt32(fr, 44, 3);
				Marshal.WriteInt64(fr, 48, Marshal.ReadInt64(ctx, 0x98)); Marshal.WriteInt32(fr, 60, 3);
				for (int k = 0; k < depth; k++) {
					if (!StackWalk64(0x8664, hp, h, fr, ctx, IntPtr.Zero, SymFunctionTableAccess64, SymGetModuleBase64, IntPtr.Zero)) break;
					ulong pc = (ulong)Marshal.ReadInt64(fr, 0);
					if (pc == 0) break;
					string m = mod(pc);
					string s = m != null ? Sym(pc) : null;
					sb.AppendLine("  #" + k + " 0x" + pc.ToString("x") + " " + (m ?? "?") + (s != null ? "  " + s : ""));
				}
			}
			ResumeThread(h);
		}
		Marshal.FreeHGlobal(fr); Marshal.FreeHGlobal(raw); CloseHandle(h);
		return sb.ToString();
	}
}
'@
$p = Get-Process -Id $ProcessId
$mods = $p.Modules | ForEach-Object { [pscustomobject]@{Name=$_.ModuleName; Lo=[uint64]$_.BaseAddress.ToInt64(); Hi=[uint64]$_.BaseAddress.ToInt64() + [uint64]$_.ModuleMemorySize} }
$f = [Func[uint64, string]] { param($a) foreach ($m in $mods) { if ($a -ge $m.Lo -and $a -lt $m.Hi) { return ('{0}+0x{1:x}' -f $m.Name, ($a - $m.Lo)) } }; return $null }
[SW]::Open($ProcessId)
foreach ($t in $p.Threads) {
	"== thread $($t.Id) $($t.ThreadState)/$($t.WaitReason)"
	[SW]::Walk($t.Id, $Depth, $f)
}
[SW]::Close()
