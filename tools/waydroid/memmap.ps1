# ydkproc (など) のアドレス空間を VirtualQueryEx でたどり、コミットに数えられる領域を種類ごとに集計する
#   pwsh -File tools\waydroid\memmap.ps1 -ProcessId <winpid> [-Top 25]
# winpid は ydk -n waydroid --ps の WINPID。PRIVATE は fork (RtlCloneUserProcess) の子ごとに commit に数えられ、
# MAPPED / IMAGE の読むだけ / 実行のビューは数えられない (internal/android.md の「残り」の zygote の子の項)
param([Parameter(Mandatory)][int]$ProcessId, [int]$Top = 25)
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class VQ {
  [StructLayout(LayoutKind.Sequential)]
  public struct MBI { public ulong BaseAddress, AllocationBase; public uint AllocationProtect, __a1; public ulong RegionSize; public uint State, Protect, Type, __a2; }
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint a, bool i, int pid);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern UIntPtr VirtualQueryEx(IntPtr h, UIntPtr a, out MBI m, UIntPtr l);
  [DllImport("psapi.dll", CharSet=CharSet.Unicode)] public static extern uint GetMappedFileNameW(IntPtr h, UIntPtr a, StringBuilder s, uint n);
  [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
}
'@
$h = [VQ]::OpenProcess(0x0410, $false, $ProcessId)
if ($h -eq [IntPtr]::Zero) { throw "OpenProcess failed $([Runtime.InteropServices.Marshal]::GetLastWin32Error())" }
$regs = [System.Collections.Generic.List[object]]::new()
$a = [UInt64]0
$m = New-Object VQ+MBI
$sz = [UIntPtr][uint64][Runtime.InteropServices.Marshal]::SizeOf([type][VQ+MBI])
while ($a -lt 0x7FFFFFFFFFFF) {
  if ([VQ]::VirtualQueryEx($h, [UIntPtr]$a, [ref]$m, $sz) -eq [UIntPtr]::Zero) { break }
  if ($m.State -eq 0x1000) {
    $regs.Add([pscustomobject]@{ Base = $m.BaseAddress; Alloc = $m.AllocationBase; Size = $m.RegionSize; Prot = $m.Protect; Type = $m.Type })
  }
  $a = $m.BaseAddress + $m.RegionSize
}
# 種類: PRIVATE (コミットに数える)、MAPPED/IMAGE は書き込みできる写し (WRITECOPY 0x08/0x80) と書き換えた後の READWRITE を別に
function Get-Kind($r) {
  $t = switch ($r.Type) { 0x20000 { 'PRIVATE' } 0x40000 { 'MAPPED' } 0x1000000 { 'IMAGE' } default { 'T' + $r.Type } }
  $p = $r.Prot -band 0xff
  $w = if ($p -band 0x88) { 'WCOPY' } elseif ($p -band 0x44) { 'RW' } elseif ($p -eq 1) { 'NOACC' } else { 'RO' }
  "$t/$w"
}
"== 種類ごとのコミット済みの量 (MB)"
$regs | Group-Object { Get-Kind $_ } | ForEach-Object { [pscustomobject]@{ Kind = $_.Name; MB = [math]::Round((($_.Group | Measure-Object Size -Sum).Sum) / 1MB, 1); Regions = $_.Count } } | Sort-Object MB -Descending | Format-Table -AutoSize | Out-String
"== PRIVATE の割り当て (AllocationBase ごと) の大きいもの"
$sb = [Text.StringBuilder]::new(512)
$regs | Where-Object { $_.Type -eq 0x20000 } | Group-Object Alloc | ForEach-Object {
  [pscustomobject]@{ Alloc = '0x{0:x}' -f [uint64]$_.Name; MB = [math]::Round((($_.Group | Measure-Object Size -Sum).Sum) / 1MB, 1); Regions = $_.Count; Prot = (($_.Group | ForEach-Object { '{0:x}' -f $_.Prot }) | Sort-Object -Unique) -join ',' }
} | Sort-Object MB -Descending | Select-Object -First $Top | Format-Table -AutoSize | Out-String
"== MAPPED/IMAGE の書き込みできる写し (ファイルごと)"
$regs | Where-Object { $_.Type -ne 0x20000 -and (($_.Prot -band 0xcc) -ne 0) } | ForEach-Object {
  $null = $sb.Clear(); $n = [VQ]::GetMappedFileNameW($h, [UIntPtr]$_.Base, $sb, 512)
  [pscustomobject]@{ File = if ($n) { Split-Path -Leaf $sb.ToString() } else { '?' }; Size = $_.Size }
} | Group-Object File | ForEach-Object { [pscustomobject]@{ File = $_.Name; MB = [math]::Round((($_.Group | Measure-Object Size -Sum).Sum) / 1MB, 1) } } | Sort-Object MB -Descending | Select-Object -First $Top | Format-Table -AutoSize | Out-String
[void][VQ]::CloseHandle($h)
