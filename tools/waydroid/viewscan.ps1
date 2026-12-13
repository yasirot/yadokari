# 調べる用: プロセスの MEM_MAPPED のビューごとに、予約だけの量とコミット済みの量を出す (スロットの範囲は除く)
param([Parameter(Mandatory)][int]$ProcessId, [int]$Top = 8)
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class VQ3 {
  [StructLayout(LayoutKind.Sequential)] public struct MBI { public ulong BaseAddress, AllocationBase; public uint AllocationProtect, a1; public ulong RegionSize; public uint State, Protect, Type, a2; }
  [DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(uint a, bool i, int pid);
  [DllImport("kernel32.dll")] public static extern UIntPtr VirtualQueryEx(IntPtr h, UIntPtr a, out MBI m, UIntPtr l);
}
'@
$h = [VQ3]::OpenProcess(0x400, $false, $ProcessId)
$a = [uint64]0; $res = @{}; $com = @{}
while ($a -lt 0x7fffffff0000) {
	$m = New-Object VQ3+MBI
	if ([VQ3]::VirtualQueryEx($h, [UIntPtr]$a, [ref]$m, [UIntPtr]48) -eq [UIntPtr]::Zero) { break }
	if ($m.RegionSize -eq 0) { break }
	if ($m.Type -eq 0x40000 -and $m.BaseAddress -lt 0x600000000000) {
		$k = $m.AllocationBase
		if ($m.State -eq 0x2000) { $res[$k] += $m.RegionSize } elseif ($m.State -eq 0x1000) { $com[$k] += $m.RegionSize }
	}
	$a = $m.BaseAddress + $m.RegionSize
}
"予約だけのページを持つビュー: $($res.Count) 個、予約だけ {0:N1} MB" -f (($res.Values | Measure-Object -Sum).Sum / 1MB)
$res.Keys | Sort-Object { $res[$_] } -Descending | Select-Object -First $Top | ForEach-Object {
	"  0x{0:x}: 予約だけ {1:N1} MB、コミット済み {2:N1} MB" -f $_, ($res[$_] / 1MB), ($com[$_] / 1MB)
}
