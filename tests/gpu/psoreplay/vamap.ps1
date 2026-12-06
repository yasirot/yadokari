# 別のプロセスのアドレス空間の、空いていない範囲 (割り当てごと) を「先頭 大きさ」の行で出す
param([int]$ProcessId, [string]$Out)
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class VQ {
	[StructLayout(LayoutKind.Sequential)] public struct MBI { public ulong Base; public ulong AllocBase; public uint AllocProt; public uint pad1; public ulong Size; public uint State; public uint Protect; public uint Type; public uint pad2; }
	[DllImport("kernel32.dll")] static extern IntPtr OpenProcess(int a, bool i, int id);
	[DllImport("kernel32.dll")] static extern IntPtr VirtualQueryEx(IntPtr h, IntPtr a, out MBI m, IntPtr n);
	public static string Dump(int pid) {
		IntPtr h = OpenProcess(0x0400, false, pid);
		var sb = new System.Text.StringBuilder();
		ulong a = 0x10000, curb = 0, cure = 0;
		MBI m;
		while (a < 0x7fff00000000UL && VirtualQueryEx(h, (IntPtr)(long)a, out m, (IntPtr)Marshal.SizeOf(typeof(MBI))) != IntPtr.Zero) {
			ulong e = m.Base + m.Size;
			if (m.State != 0x10000) { /* MEM_FREE でない: 割り当てごとにまとめる */
				if (m.AllocBase == curb && curb != 0) cure = e;
				else { if (curb != 0) sb.AppendLine(curb.ToString("x") + " " + (cure - curb).ToString("x")); curb = m.AllocBase; cure = e; }
			}
			if (e <= a) break;
			a = e;
		}
		if (curb != 0) sb.AppendLine(curb.ToString("x") + " " + (cure - curb).ToString("x"));
		return sb.ToString();
	}
}
'@
[IO.File]::WriteAllText($Out, [VQ]::Dump($ProcessId))
$n = (Get-Content $Out).Count
"$n 個の割り当て"
