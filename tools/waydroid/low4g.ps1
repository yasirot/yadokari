# i386 のプロセス (ydkproc32) の 4GB より下を VirtualQueryEx でたどり、空き・予約・コミットを種類ごとに集計する。
# 32 ビットのプロセスで mmap が ENOMEM になるとき、4GB の中を何が使っているかを見る (internal/ia32.md)
#   pwsh -File tools\waydroid\low4g.ps1 -ProcessId <winpid> [-Top 15]
param([Parameter(Mandatory)][int]$ProcessId, [int]$Top = 15)
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class VQ4 {
  [StructLayout(LayoutKind.Sequential)]
  public struct MBI { public ulong BaseAddress, AllocationBase; public uint AllocationProtect, __a1; public ulong RegionSize; public uint State, Protect, Type, __a2; }
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint a, bool i, int pid);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern UIntPtr VirtualQueryEx(IntPtr h, UIntPtr a, out MBI m, UIntPtr l);
  [DllImport("psapi.dll", CharSet=CharSet.Unicode)] public static extern uint GetMappedFileNameW(IntPtr h, UIntPtr a, StringBuilder s, uint n);
}
'@
$h = [VQ4]::OpenProcess(0x0410, $false, $ProcessId)
if ($h -eq [IntPtr]::Zero) { throw "OpenProcess に失敗しました" }
$a = [uint64]0x10000; $limit = [uint64]4294967296
$sum = @{}; $allocs = @{}; $maxfree = [uint64]0
$m = New-Object VQ4+MBI
while ($a -lt $limit) {
	if ([VQ4]::VirtualQueryEx($h, [UIntPtr]$a, [ref]$m, [UIntPtr]48) -eq [UIntPtr]::Zero) { break }
	$size = [Math]::Min($m.RegionSize, $limit - $m.BaseAddress)
	$st = switch ($m.State) { 0x10000 { 'FREE' } 0x2000 { 'RESERVE' } 0x1000 { 'COMMIT' } }
	$ty = switch ($m.Type) { 0x20000 { 'PRIVATE' } 0x40000 { 'MAPPED' } 0x1000000 { 'IMAGE' } default { '' } }
	$k = "$st $ty".Trim()
	$sum[$k] = [uint64]$sum[$k] + $size
	if ($st -eq 'FREE' -and $size -gt $maxfree) { $maxfree = $size }
	if ($st -ne 'FREE') {
		$ab = $m.AllocationBase
		if (-not $allocs.ContainsKey($ab)) {
			$sb = New-Object System.Text.StringBuilder 300
			[void][VQ4]::GetMappedFileNameW($h, [UIntPtr]$ab, $sb, 300)
			$allocs[$ab] = [pscustomobject]@{ Base = ('{0:x}' -f $ab); MB = 0.0; Kind = $ty; Name = ($sb.ToString() -replace '.*\\', '') }
		}
		$allocs[$ab].MB += $size / 1MB
	}
	$a = $m.BaseAddress + $m.RegionSize
}
$sum.GetEnumerator() | Sort-Object Name | ForEach-Object { '{0,-16} {1,8:N0} MB' -f $_.Name, ($_.Value / 1MB) }
'最大の空き {0:N0} MB' -f ($maxfree / 1MB)
"大きい割り当て:"
$allocs.Values | Sort-Object MB -Descending | Select-Object -First $Top | Format-Table -AutoSize | Out-String -Width 200
