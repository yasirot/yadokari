# プロセスの私有のコミット (PRIVATE、MEM_COMMIT) を、割り当て (AllocationBase) の大きさと保護で分けて集計する。
# スレッドのスタック (1MB 前後) やメインのスタック (8MB) がどれだけ commit を使っているかを見る
#   pwsh -File tools\waydroid\privsize.ps1 -ProcessId <winpid> [...]
param([Parameter(Mandatory)][int[]]$ProcessId)
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class VQ5 {
  [StructLayout(LayoutKind.Sequential)]
  public struct MBI { public ulong BaseAddress, AllocationBase; public uint AllocationProtect, __a1; public ulong RegionSize; public uint State, Protect, Type, __a2; }
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint a, bool i, int pid);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern UIntPtr VirtualQueryEx(IntPtr h, UIntPtr a, out MBI m, UIntPtr l);
  [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
  [DllImport("psapi.dll", SetLastError=true)] static extern bool QueryWorkingSetEx(IntPtr h, ulong[] b, uint cb);
  /* [base, base+size) のうち常駐しているページの数 (PSAPI_WORKING_SET_EX_INFORMATION: VirtualAddress と属性の 2 語) */
  public static long Resident(IntPtr h, ulong b, ulong size) {
    long n = 0, pages = (long)(size / 4096);
    for (long i = 0; i < pages; i += 4096) {
      long c = Math.Min(4096, pages - i);
      ulong[] a = new ulong[c * 2];
      for (long j = 0; j < c; j++) a[j * 2] = b + (ulong)((i + j) * 4096);
      if (!QueryWorkingSetEx(h, a, (uint)(a.Length * 8))) continue;
      for (long j = 0; j < c; j++) if ((a[j * 2 + 1] & 1) != 0) n++;
    }
    return n;
  }
}
'@
foreach ($id in $ProcessId) {
	$h = [VQ5]::OpenProcess(0x0410, $false, $id)
	if ($h -eq [IntPtr]::Zero) { "pid ${id}: 開けません"; continue }
	$allocs = @{}
	$a = [uint64]0; $m = New-Object VQ5+MBI
	while ($a -lt [uint64]140737488355327) {
		if ([VQ5]::VirtualQueryEx($h, [UIntPtr]$a, [ref]$m, [UIntPtr]48) -eq [UIntPtr]::Zero) { break }
		if ($m.Type -eq 0x20000) {
			$k = $m.AllocationBase
			if (-not $allocs.ContainsKey($k)) { $allocs[$k] = [pscustomobject]@{ Total = [uint64]0; Commit = [uint64]0; Res = [uint64]0; Guard = $false; Prot = 0 } }
			$o = $allocs[$k]; $o.Total += $m.RegionSize
			if ($m.State -eq 0x1000) { $o.Commit += $m.RegionSize; $o.Prot = $o.Prot -bor ($m.Protect -band 0xff); $o.Res += [uint64][VQ5]::Resident($h, $m.BaseAddress, $m.RegionSize) * 4096 }
			if ($m.Protect -band 0x100) { $o.Guard = $true }
		}
		$a = $m.BaseAddress + $m.RegionSize
	}
	$rows = $allocs.Values | Where-Object { $_.Commit -gt 0 } | ForEach-Object {
		$t = $_.Total
		$b = if ($t -lt 256KB) { 'a <256K' } elseif ($t -eq 256KB) { 'a2 =256K' } elseif ($t -le 1MB + 64KB) { 'b 256K-1M' } elseif ($t -le 2MB + 64KB) { 'c 1M-2M' } elseif ($t -le 9MB) { 'd 2M-9M' } elseif ($t -lt 64MB) { 'e 9M-64M' } else { 'f 64M+' }
		[pscustomobject]@{ Bucket = $b; Kind = $(if ($_.Guard) { 'guard' } elseif ($_.Prot -band 0x44) { 'rw' } else { 'ro' }); Commit = $_.Commit; Res = $_.Res }
	}
	"== pid ${id}: 私有のコミット {0:N1} MB" -f (($rows | Measure-Object Commit -Sum).Sum / 1MB)
	$rows | Group-Object Bucket, Kind | ForEach-Object {
		[pscustomobject]@{ Group = $_.Name; N = $_.Count; MB = [math]::Round((($_.Group | Measure-Object Commit -Sum).Sum) / 1MB, 1); ResMB = [math]::Round((($_.Group | Measure-Object Res -Sum).Sum) / 1MB, 1) }
	} | Sort-Object Group | Format-Table -AutoSize | Out-String
	[void][VQ5]::CloseHandle($h)
}
