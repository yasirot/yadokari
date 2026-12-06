# ydkproc (Windows の pid) の番地 Addr を含む ELF (Linux のライブラリ) を探す: ページの頭を 4KB ずつ戻って \x7fELF を
# 見つけ、SONAME を読む。Rsp を渡すと、そこから Words 語を読み、直前が call の命令で ELF の中を指す値を「ライブラリ+位置」で
# 出す (戻り番地の候補。古い値も混じる)。位置は llvm-addr2line でビルドの木のライブラリに当てる (build-id を比べてから):
#   pwsh tools\waydroid\elfof.ps1 -ProcessId <winpid> -Addr 0x... -Rsp 0x... -Words 500
# Addr は stackwalk.ps1 の、Windows のモジュールの外の最初のフレーム。rsp も stackwalk.ps1 が出す。読む範囲が読めない
# ページにかかると何も出ないので、Words を減らす
param([int]$ProcessId, [uint64]$Addr, [uint64]$Rsp = 0, [int]$Words = 2048)
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class RM {
	[DllImport("kernel32.dll")] static extern IntPtr OpenProcess(int a, bool i, int id);
	[DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
	[DllImport("kernel32.dll")] static extern bool ReadProcessMemory(IntPtr h, IntPtr a, byte[] b, IntPtr n, out IntPtr r);
	static IntPtr hp;
	public static void Open(int pid) { hp = OpenProcess(0x0010 | 0x0400, false, pid); }
	public static byte[] Read(ulong a, int n) { byte[] b = new byte[n]; IntPtr g; return ReadProcessMemory(hp, (IntPtr)(long)a, b, (IntPtr)n, out g) ? b : null; }
}
'@
[RM]::Open($ProcessId)
$cache = @{}
function Get-Elf([uint64]$a) {
	$pg = $a -band (-bnot [uint64]0xfff)
	for ($i = 0; $i -lt 32768; $i++) {
		$p = $pg - [uint64]$i * 4096
		if ($cache.ContainsKey($p)) { return $cache[$p] }
		$b = [RM]::Read($p, 64)
		if (-not $b) { continue }
		if ($b[0] -eq 0x7f -and $b[1] -eq 0x45 -and $b[2] -eq 0x4c -and $b[3] -eq 0x46) {
			# PT_DYNAMIC から DT_STRTAB と DT_SONAME
			$phoff = [BitConverter]::ToUInt64($b, 32); $phn = [BitConverter]::ToUInt16($b, 56)
			$ph = [RM]::Read($p + $phoff, 56 * $phn)
			$name = '?'
			for ($k = 0; $k -lt $phn -and $ph; $k++) {
				if ([BitConverter]::ToUInt32($ph, $k * 56) -ne 2) { continue }
				$dva = [BitConverter]::ToUInt64($ph, $k * 56 + 16)
				$dyn = [RM]::Read($p + $dva, 16 * 64)
				$str = 0; $so = $null
				for ($j = 0; $j -lt 64 -and $dyn; $j++) {
					$tag = [BitConverter]::ToInt64($dyn, $j * 16); $val = [BitConverter]::ToUInt64($dyn, $j * 16 + 8)
					if ($tag -eq 0) { break }; if ($tag -eq 5) { $str = $val }; if ($tag -eq 14) { $so = $val }
				}
				if ($str -and $null -ne $so) {
					$sb = [RM]::Read($p + $str + $so, 96)
					if (-not $sb) { $sb = [RM]::Read($str + $so, 96) }
					if ($sb) { $name = [Text.Encoding]::ASCII.GetString($sb).Split([char]0)[0] }
				}
			}
			$r = [pscustomobject]@{Base=$p; Name=$name}
			$cache[$p] = $r
			return $r
		}
	}
	return $null
}
$e = Get-Elf $Addr
if ($e) { '0x{0:x} は {1} (base 0x{2:x}) +0x{3:x}' -f $Addr, $e.Name, $e.Base, ($Addr - $e.Base) }
if ($Rsp) {
	$b = [RM]::Read($Rsp, $Words * 8)
	for ($i = 0; $i -lt $b.Length; $i += 8) {
		$v = [BitConverter]::ToUInt64($b, $i)
		if ($v -lt 0x10000 -or $v -gt 0x7ff000000000) { continue }
		$c = [RM]::Read($v - 5, 5)
		if (-not $c) { continue }
		# 戻り番地らしいもの: 直前が call rel32 (e8) か call r/m (ff /2 の 2〜6 バイト)
		$call = $c[0] -eq 0xe8 -or $c[3] -eq 0xff -or $c[2] -eq 0xff -or $c[1] -eq 0xff
		if (-not $call) { continue }
		$e = Get-Elf $v
		if ($e) { '  [rsp+0x{0:x}] {1}+0x{2:x}' -f $i, $e.Name, ($v - $e.Base) }
	}
}
