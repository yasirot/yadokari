/*
 * i386 の ELF を x86 の互換モード (cs=0x23) で動かす (internal/ia32.md)。
 *
 * - 出入り: 64 ビットから互換モードへは lretq (lkr_ia32_enter、lkr_ia32_resume)。Windows は VEH から続けるときと
 *   SetThreadContext の後に cs を 0x33 にして戻すので、互換モードの文脈に戻すときは Rip を lkr_ia32_resume にし、
 *   r11 に戻り先を入れる (ia32_fix_resume)。r8〜r15 は互換モードのコードから見えない
 * - システムコール: int $0x80 は #GP (アクセス違反、info[1] = -1) で VEH に来る (ia32_trap)。i386 の番号と引数を
 *   x86-64 の形にして sys_call に渡す。番号の表は sys32tab.h (tools/gen-sys32.py)
 * - 引数: 32 ビットの値をゼロ拡張する。ただし 0xfffff000 以上 (-4096〜-1) は符号拡張する (-1 の fd や pid、
 *   AT_FDCWD)。Linux の ia32 の入口もゼロ拡張してから宣言の型にする。i386 の最上位のページを指すポインタは無い
 * - メモリ: i386 のプログラムの写像は 4GB より下 (ia32_find_free)
 */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include <lkl.h>
#include "runtime.h"
#include "sys32tab.h"

int lkr_ia32;

__asm__(".text\n"
	/* VEH から互換モードへ戻る: r11 の番地へ cs=0x23 で */
	".globl lkr_ia32_resume\n"
	"lkr_ia32_resume:\n"
	"  pushq $0x23\n"
	"  push %r11\n"
	"  lretq\n"
	/* void lkr_ia32_enter(u64 entry (rcx), u64 sp (rdx)): プログラムの入口へ。i386 の _start は edx を atexit の関数と
	 * 見る (0 なら無し) */
	".globl lkr_ia32_enter\n"
	"lkr_ia32_enter:\n"
	"  mov %edx, %esp\n"
	"  xor %eax, %eax\n"
	"  xor %ebx, %ebx\n"
	"  xor %edx, %edx\n"
	"  xor %esi, %esi\n"
	"  xor %edi, %edi\n"
	"  xor %ebp, %ebp\n"
	"  pushq $0x23\n"
	"  push %rcx\n"
	"  xor %ecx, %ecx\n"
	"  lretq\n");
void lkr_ia32_resume(void);

int ia32_capable(void)
{
	return (u64)(uintptr_t)NtCurrentTeb() < 0x100000000ull;
}

u64 ia32_find_free(u64 size, u64 below)
{
	size = (size + 0xffff) & ~0xffffull;
	u64 best = 0, a = 0x10000;
	MEMORY_BASIC_INFORMATION mi;
	while (a < below && VirtualQuery((void *)a, &mi, sizeof mi)) {
		u64 s = (u64)mi.BaseAddress, e = s + mi.RegionSize;
		if (e > below)
			e = below;
		if (mi.State == MEM_FREE) {
			u64 lo = (s + 0xffff) & ~0xffffull;
			if (e >= lo + size)
				best = (e - size) & ~0xffffull;
		}
		a = (u64)mi.BaseAddress + mi.RegionSize;
	}
	return best;
}

void ia32_fix_resume(CONTEXT *c)
{
	if (c->SegCs != 0x23)
		return;
	c->R11 = (u32)c->Rip;
	c->Rip = (u64)(uintptr_t)lkr_ia32_resume;
	c->SegCs = 0x33;
}

struct ts64 {
	i64 sec, nsec;
};

/* --- vsyscall --------------------------------------------------------------- */
/*
 * AT_SYSINFO のページ (4GB より下):
 *   +0  __kernel_vsyscall: lcall *fptr (64 ビットの入口へ); ret
 *   +8  遅い道: int $0x80; ret (速い経路が断った syscall。VEH の経路でやり直す)
 *   +12 シグナルの配送: int3 (速い経路で処理した後、配るシグナルがあるとき。VEH が完全な文脈で配る)
 *   +16 fptr: 64 ビットの入口の番地 (4 バイト) とセレクタ 0x33
 *   +32 64 ビットの入口: movabs $lkr_ia32_fast_entry,%r11; jmp *%r11
 * lcall は互換モードのスタックに戻り先 (eip、cs) を積む。lkr_ia32_fast_entry は処理用のスタックに移り、レジスタと
 * xsave を積んで ia32_fast_syscall を呼び、lretl で戻る
 */
static u64 sysinfo_page;
u32 lkr_ia32_slow_addr, lkr_ia32_sig_addr;

void lkr_ia32_fast_entry(void);
__asm__(".text\n"
	".globl lkr_ia32_fast_entry\n"
	"lkr_ia32_fast_entry:\n"
	"  mov %esp, %esp\n"                 /* 上位を 0 に */
	"  mov %rsp, %r11\n"                 /* r11 = 互換モードのスタック ([rsp] = 戻り先、cs) */
	"  mov lkr_kstack_teb(%rip), %r10d\n"
	"  mov %gs:(%r10), %r10\n"           /* 処理用のスタックの上端 (互換モードでも 64 ビットでも %gs は TEB) */
	"  mov %r10, %rsp\n"
	"  push %r11\n"                      /* [9] 互換モードのスタック */
	"  pushfq\n"                         /* [8] */
	"  push $0\n"                        /* [7] 印 (0: 戻る、1: 遅い道、2: シグナルを配る) */
	"  push %rbp\n"                      /* [6] ebp */
	"  push %rdi\n"                      /* [5] edi */
	"  push %rsi\n"                      /* [4] esi */
	"  push %rdx\n"                      /* [3] edx */
	"  push %rcx\n"                      /* [2] ecx */
	"  push %rbx\n"                      /* [1] ebx */
	"  push %rax\n"                      /* [0] eax (番号。戻り値を入れる) */
	"  mov %rsp, %rbx\n"
	"  sub lkr_xsave_size(%rip), %rsp\n"
	"  and $-64, %rsp\n"
	"  movq $0, 512(%rsp)\n"
	"  movq $0, 520(%rsp)\n"
	"  movq $0, 528(%rsp)\n"
	"  movq $0, 536(%rsp)\n"
	"  movq $0, 544(%rsp)\n"
	"  movq $0, 552(%rsp)\n"
	"  movq $0, 560(%rsp)\n"
	"  movq $0, 568(%rsp)\n"
	"  mov lkr_xsave_mask(%rip), %eax\n"
	"  xor %edx, %edx\n"
	"  xsave64 (%rsp)\n"
	"  sub $32, %rsp\n"
	"  mov %rbx, %rcx\n"
	"  call ia32_fast_syscall\n"
	"  add $32, %rsp\n"
	"  mov lkr_xsave_mask(%rip), %eax\n"
	"  xor %edx, %edx\n"
	"  xrstor64 (%rsp)\n"
	"  mov %rbx, %rsp\n"
	"  pop %rax\n"
	"  pop %rbx\n"
	"  pop %rcx\n"
	"  pop %rdx\n"
	"  pop %rsi\n"
	"  pop %rdi\n"
	"  pop %rbp\n"
	"  cmpq $1, (%rsp)\n"
	"  je 1f\n"
	"  ja 2f\n"
	"  add $8, %rsp\n"
	"  popfq\n"
	"  pop %rsp\n"
	"  lretl\n"
	/* 遅い道: 戻り先を int $0x80 に替える (eax は番号のまま) */
	"1:add $8, %rsp\n"
	"  popfq\n"
	"  pop %rsp\n"
	"  push %rax\n"
	"  mov lkr_ia32_slow_addr(%rip), %eax\n"
	"  mov %eax, 8(%rsp)\n"
	"  pop %rax\n"
	"  lretl\n"
	/* シグナルを配る: 戻り先を int3 に替える (eax は戻り値) */
	"2:add $8, %rsp\n"
	"  popfq\n"
	"  pop %rsp\n"
	"  push %rax\n"
	"  mov lkr_ia32_sig_addr(%rip), %eax\n"
	"  mov %eax, 8(%rsp)\n"
	"  pop %rax\n"
	"  lretl\n");

/*
 * 32 ビットの vDSO (AT_SYSINFO_EHDR)。glibc の i386 は vDSO が無いと AT_SYSINFO を使わず、いつも int $0x80 (VEH の
 * 遅い道) で syscall をする。1 ページの ELF32 に、上の __kernel_vsyscall などと時刻の関数を入れる。時刻の関数は
 * lcall で 64 ビットの lkr_ia32_vdso_entry に入り、ia32_vdso が vdso.c の関数を呼ぶ (i386 の ABI では xmm は呼んだ側が
 * 守るので xsave は要らない。ebx、esi、edi、ebp は Windows の x64 の ABI でも呼ばれた側が守る)。
 * 0x800 から: +0 __kernel_vsyscall、+8 遅い道、+12 シグナルの配送の int3、+16 fptr、+24 fptr2 (時刻の関数の
 * 64 ビットの入口)、+32 64 ビットの入口 (速い経路)、+48 64 ビットの入口 (時刻)、+64 から 32 バイトずつ時刻の関数、
 * +0x100 __kernel_sigreturn、+0x110 __kernel_rt_sigreturn
 */
void lkr_ia32_vdso_entry(void);
__asm__(".text\n"
	".globl lkr_ia32_vdso_entry\n"
	"lkr_ia32_vdso_entry:\n"
	"  mov %esp, %esp\n"
	"  push %rbp\n"
	"  mov %rsp, %rbp\n"
	"  and $-16, %rsp\n"
	"  sub $32, %rsp\n"
	"  mov %edx, %r8d\n" /* a1 */
	"  mov %ecx, %edx\n" /* a0 */
	"  mov %eax, %ecx\n" /* 番号 */
	"  call ia32_vdso\n"
	"  mov %rbp, %rsp\n"
	"  pop %rbp\n"
	"  lretl\n");

static i64 sx(u32 v);
int put_ts32(u32 p, const struct ts64 *s);

i64 ia32_vdso(u32 which, u32 a0, u32 a1)
{
	i64 r;
	struct ts64 ts;
	switch (which) {
	case 0: /* clock_gettime64 */
		r = vdso_clock_gettime(sx(a0), a1);
		break;
	case 1: /* clock_gettime (timespec が 32 ビット) */
		r = vdso_clock_gettime(sx(a0), (i64)(uintptr_t)&ts);
		if (r == 0 && put_ts32(a1, &ts) < 0)
			r = -14;
		break;
	case 2: /* gettimeofday (timeval が 32 ビット) */
		r = vdso_gettimeofday(a0 ? (i64)(uintptr_t)&ts : 0, a1);
		if (r == 0 && a0 && put_ts32(a0, &ts) < 0)
			r = -14;
		break;
	case 3: { /* time (time_t が 32 ビット) */
		r = vdso_time(0);
		u32 w = (u32)r;
		if (r >= 0 && a0 && uc_copy((void *)(uintptr_t)a0, &w, 4) < 0)
			r = -14;
		break;
	}
	case 4: /* clock_getres_time64 */
		r = vdso_clock_getres(sx(a0), a1);
		break;
	case 5: /* clock_getres */
		r = vdso_clock_getres(sx(a0), a1 ? (i64)(uintptr_t)&ts : 0);
		if (r == 0 && a1 && put_ts32(a1, &ts) < 0)
			r = -14;
		break;
	default:
		r = -38;
	}
	u64 fs = trap_get_fsbase();
	if (fs)
		__asm__ volatile("wrfsbase %0" : : "r"(fs) : "memory");
	return r;
}

#define VD_CODE 0x800

static void vdso32_build(u8 *p, int fast)
{
	static const struct {
		const char *name;
		u32 off;
	} syms[] = {
		{"__kernel_vsyscall", VD_CODE},
		{"__kernel_sigreturn", VD_CODE + 0x100},
		{"__kernel_rt_sigreturn", VD_CODE + 0x110},
		{"__vdso_clock_gettime64", VD_CODE + 64 + 0 * 32},
		{"__vdso_clock_gettime", VD_CODE + 64 + 1 * 32},
		{"__vdso_gettimeofday", VD_CODE + 64 + 2 * 32},
		{"__vdso_time", VD_CODE + 64 + 3 * 32},
		{"__vdso_clock_getres_time64", VD_CODE + 64 + 4 * 32},
		{"__vdso_clock_getres", VD_CODE + 64 + 5 * 32},
	};
	enum { NS = sizeof syms / sizeof syms[0] + 1 };
	u32 base = (u32)(uintptr_t)p;
	/* 表の配置: ヘッダ (52)、プログラムヘッダ 2 つ (64)、動的セクション、ハッシュ、版の番号、版の定義、記号表、文字列 */
	u32 off_ph = 52, off_dyn = off_ph + 64, ndyn = 11;
	u32 off_hash = off_dyn + ndyn * 8;
	u32 off_versym = off_hash + (2 + 1 + NS) * 4;
	u32 off_verdef = (off_versym + NS * 2 + 3) & ~3u;
	u32 off_sym = (off_verdef + 2 * (20 + 8) + 15) & ~15u;
	u32 off_str = off_sym + NS * 16;
	char *str = (char *)p + off_str;
	u32 slen = 1;
	str[0] = 0;
	u32 soname = slen;
	strcpy(str + slen, "linux-gate.so.1");
	slen += 16;
	u32 vername = slen;
	strcpy(str + slen, "LINUX_2.6");
	slen += 10;
	u16 *versym = (u16 *)(p + off_versym);
	versym[0] = 0;
	for (int i = 1; i < NS; i++)
		versym[i] = 2;
	/* 版の定義 (Elf32_Verdef は 20 バイト、Verdaux は 8 バイト): 1 番が基底 (soname)、2 番が LINUX_2.6 */
	struct vdef {
		u16 version, flags, ndx, cnt;
		u32 hash, aux, next;
	};
	struct vaux {
		u32 name, next;
	};
	u32 hsh[2];
	for (int k = 0; k < 2; k++) {
		const char *s = k ? "LINUX_2.6" : "linux-gate.so.1";
		u32 hh = 0, g;
		for (; *s; s++) {
			hh = (hh << 4) + (u8)*s;
			g = hh & 0xf0000000;
			if (g)
				hh ^= g >> 24;
			hh &= ~g;
		}
		hsh[k] = hh;
	}
	u32 vds = sizeof(struct vdef), vas = sizeof(struct vaux);
	struct vdef d1 = {1, 1 /* VER_FLG_BASE */, 1, 1, hsh[0], vds, vds + vas}, d2 = {1, 0, 2, 1, hsh[1], vds, 0};
	struct vaux x1 = {soname, 0}, x2 = {vername, 0};
	u8 *vd = p + off_verdef;
	memcpy(vd, &d1, vds);
	memcpy(vd + vds, &x1, vas);
	memcpy(vd + vds + vas, &d2, vds);
	memcpy(vd + 2 * vds + vas, &x2, vas);
	u32 x;	/* 記号表 (Elf32_Sym: name、value、size、info、other、shndx) */
	u8 *sy = p + off_sym;
	memset(sy, 0, 16);
	for (int i = 1; i < NS; i++) {
		u32 nm = slen, val = syms[i - 1].off, sz = 16;
		strcpy(str + slen, syms[i - 1].name);
		slen += (u32)strlen(syms[i - 1].name) + 1;
		u8 *e = sy + 16 * i;
		memcpy(e, &nm, 4), memcpy(e + 4, &val, 4), memcpy(e + 8, &sz, 4);
		e[12] = 1 << 4 | 2; /* STB_GLOBAL、STT_FUNC */
		e[13] = 0;
		u16 shn = 1;
		memcpy(e + 14, &shn, 2);
	}
	u32 *h = (u32 *)(p + off_hash);
	h[0] = 1, h[1] = NS, h[2] = NS - 1;
	h[3] = 0;
	for (int i = 1; i < NS; i++)
		h[3 + i] = i - 1;
	int32_t *dy = (int32_t *)(p + off_dyn);
	int32_t dv[] = {4, (int32_t)off_hash, 5, (int32_t)off_str, 6, (int32_t)off_sym, 10, (int32_t)slen, 11, 16,
			14, (int32_t)soname, 0x6ffffff0, (int32_t)off_versym, 0x6ffffffc, (int32_t)off_verdef, 0x6ffffffd, 2,
			0, 0, 0, 0};
	memcpy(dy, dv, sizeof dv);
	/* ヘッダ */
	memcpy(p, "\177ELF\1\1\1", 7);
	u16 w16;
	w16 = 3, memcpy(p + 16, &w16, 2); /* ET_DYN */
	w16 = 3, memcpy(p + 18, &w16, 2); /* EM_386 */
	x = 1, memcpy(p + 20, &x, 4);
	x = VD_CODE, memcpy(p + 24, &x, 4); /* e_entry */
	x = off_ph, memcpy(p + 28, &x, 4);
	w16 = 52, memcpy(p + 40, &w16, 2);
	w16 = 32, memcpy(p + 42, &w16, 2);
	w16 = 2, memcpy(p + 44, &w16, 2);
	u32 ph[16] = {1, 0, 0, 0, 4096, 4096, 5, 4096,                                  /* PT_LOAD R|X */
		      2, off_dyn, off_dyn, off_dyn, ndyn * 8, ndyn * 8, 4, 4};          /* PT_DYNAMIC */
	memcpy(p + off_ph, ph, sizeof ph);
	/* コード */
	u8 *c = p + VD_CODE;
	if (fast) {
		c[0] = 0xff, c[1] = 0x1d; /* lcall *fptr */
		x = base + VD_CODE + 16, memcpy(c + 2, &x, 4);
		c[6] = 0xc3;
	} else {
		c[0] = 0xcd, c[1] = 0x80, c[2] = 0xc3;
	}
	c[8] = 0xcd, c[9] = 0x80, c[10] = 0xc3; /* 遅い道 */
	c[12] = 0xcc;                           /* シグナルの配送 */
	x = base + VD_CODE + 32, memcpy(c + 16, &x, 4), c[20] = 0x33, c[21] = 0;
	x = base + VD_CODE + 48, memcpy(c + 24, &x, 4), c[28] = 0x33, c[29] = 0;
	u64 fe = (u64)(uintptr_t)lkr_ia32_fast_entry, ve = (u64)(uintptr_t)lkr_ia32_vdso_entry;
	c[32] = 0x49, c[33] = 0xbb, memcpy(c + 34, &fe, 8), c[42] = 0x41, c[43] = 0xff, c[44] = 0xe3;
	c[48] = 0x49, c[49] = 0xbb, memcpy(c + 50, &ve, 8), c[58] = 0x41, c[59] = 0xff, c[60] = 0xe3;
	for (u32 k = 0; k < 6; k++) {
		u8 *q = c + 64 + 32 * k;
		static const u8 hd[8] = {0x8b, 0x4c, 0x24, 0x04, 0x8b, 0x54, 0x24, 0x08}; /* mov 4(%esp),%ecx; mov 8(%esp),%edx */
		memcpy(q, hd, 8);
		q[8] = 0xb8, memcpy(q + 9, &k, 4);  /* mov $k,%eax */
		q[13] = 0xff, q[14] = 0x1d;         /* lcall *fptr2 */
		x = base + VD_CODE + 24, memcpy(q + 15, &x, 4);
		q[19] = 0xc3;
	}
	static const u8 sr[8] = {0x58, 0xb8, 119, 0, 0, 0, 0xcd, 0x80};
	memcpy(c + 0x100, sr, 8);
	static const u8 rsr[7] = {0xb8, 173, 0, 0, 0, 0xcd, 0x80};
	memcpy(c + 0x110, rsr, 7);
}

u64 ia32_vdso_base(void)
{
	if (sysinfo_page)
		return sysinfo_page - VD_CODE;
	fast_xsave_init();
	u64 at = ia32_find_free(0x10000, IA32_MMAP_TOP);
	u8 *p = at ? VirtualAlloc((void *)at, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
	if (!p)
		return 0;
	int fast = kstack_tls_init() && !lkr_nofast;
	vdso32_build(p, fast);
	u32 base = (u32)(uintptr_t)p;
	lkr_ia32_slow_addr = base + VD_CODE + 8;
	lkr_ia32_sig_addr = base + VD_CODE + 12;
	DWORD old;
	VirtualProtect(p, 4096, PAGE_EXECUTE_READ, &old);
	FlushInstructionCache(GetCurrentProcess(), p, 4096);
	sysinfo_page = (u64)p + VD_CODE;
	return (u64)p;
}

u64 ia32_sysinfo(void)
{
	return ia32_vdso_base() ? sysinfo_page : 0;
}
u32 ia32_sigtrap_ret(u32 ip)
{
	if (!lkr_ia32_sig_addr || (ip != lkr_ia32_sig_addr && ip != lkr_ia32_sig_addr + 1))
		return 0;
	/* 遅い道の int $0x80 の次 (ret)。syscall をやり直すときは sig_deliver が 2 バイト戻して int $0x80 にする */
	return lkr_ia32_slow_addr + 2;
}
/* --- システムコール ------------------------------------------------------------ */
static i64 sx(u32 v)
{
	return v >= 0xfffff000u ? (i64)(int32_t)v : (i64)v;
}

static i64 call64(u64 nr, i64 a0, i64 a1, i64 a2, i64 a3, i64 a4, i64 a5)
{
	i64 a[6] = {a0, a1, a2, a3, a4, a5};
	return sys_call(nr, a);
}

/* mmap: 番地の指定が無ければ 4GB より下の空いた所を指定して置く。4GB より上になったら外して ENOMEM */
static i64 mmap32(u32 addr, u32 len, u32 prot, u32 flags, u32 fd, u64 off)
{
	i64 hint = addr;
	if (!(flags & 0x10 /* MAP_FIXED */) && (!addr || (u64)addr + len > IA32_TOP)) {
		u64 f = ia32_find_free((u64)len ? len : 1, IA32_MMAP_TOP);
		if (!f)
			return -12;
		hint = (i64)f;
	}
	for (int tries = 0; tries < 4; tries++) {
		i64 r = call64(9, hint, len, prot, flags, sx(fd), (i64)off);
		if (r < 0 || (u64)r + len <= IA32_TOP)
			return r;
		/* ほかのスレッドが先に取ったなどで 4GB より上に置かれた: 外して探し直す */
		call64(11, r, len, 0, 0, 0, 0);
		if (flags & 0x10)
			return -12;
		u64 f = ia32_find_free(len, IA32_MMAP_TOP);
		if (!f)
			return -12;
		hint = (i64)f;
	}
	return -12;
}

/* i386 の struct stat64 (glibc の __old_kernel_stat でなく、カーネルの struct stat64) */
struct stat64_32 {
	u64 st_dev;
	u32 __pad0;
	u32 __st_ino;
	u32 st_mode;
	u32 st_nlink;
	u32 st_uid;
	u32 st_gid;
	u64 st_rdev;
	u32 __pad3;
	i64 st_size __attribute__((packed));
	u32 st_blksize;
	u64 st_blocks __attribute__((packed));
	u32 st_atime_, st_atime_nsec;
	u32 st_mtime_, st_mtime_nsec;
	u32 st_ctime_, st_ctime_nsec;
	u64 st_ino __attribute__((packed));
} __attribute__((packed));

/* x86-64 の struct stat */
struct stat_64 {
	u64 st_dev, st_ino, st_nlink;
	u32 st_mode, st_uid, st_gid, __pad0;
	u64 st_rdev;
	i64 st_size, st_blksize, st_blocks;
	u64 st_atime_, st_atime_nsec, st_mtime_, st_mtime_nsec, st_ctime_, st_ctime_nsec;
	i64 __unused[3];
};

static i64 put_stat64(u32 dst, const struct stat_64 *s)
{
	struct stat64_32 o;
	memset(&o, 0, sizeof o);
	o.st_dev = s->st_dev;
	o.__st_ino = (u32)s->st_ino;
	o.st_mode = s->st_mode;
	o.st_nlink = (u32)s->st_nlink;
	o.st_uid = s->st_uid;
	o.st_gid = s->st_gid;
	o.st_rdev = s->st_rdev;
	o.st_size = s->st_size;
	o.st_blksize = (u32)s->st_blksize;
	o.st_blocks = (u64)s->st_blocks;
	o.st_atime_ = (u32)s->st_atime_, o.st_atime_nsec = (u32)s->st_atime_nsec;
	o.st_mtime_ = (u32)s->st_mtime_, o.st_mtime_nsec = (u32)s->st_mtime_nsec;
	o.st_ctime_ = (u32)s->st_ctime_, o.st_ctime_nsec = (u32)s->st_ctime_nsec;
	o.st_ino = s->st_ino;
	return uc_copy((void *)(uintptr_t)dst, &o, sizeof o) < 0 ? -14 : 0;
}

/* stat 系: x86-64 の newfstatat (262) で取って i386 の形にする */
static i64 stat64_at(i64 dirfd, i64 path, u32 buf, i64 flags)
{
	struct stat_64 s;
	i64 r = call64(262, dirfd, path, (i64)(uintptr_t)&s, flags, 0, 0);
	return r < 0 ? r : put_stat64(buf, &s);
}

/* iovec の配列 (i386 は 8 バイトずつ) を x86-64 の形に */
struct iov64 {
	u64 base, len;
};

static i64 iov_call(u64 nr, u32 fd, u32 iov, u32 cnt, i64 a3, i64 a4, i64 a5)
{
	if (cnt > 1024)
		return -22;
	u32 v[2 * 1024];
	struct iov64 w[1024];
	if (cnt && uc_copy(v, (void *)(uintptr_t)iov, (u64)cnt * 8) < 0)
		return -14;
	for (u32 i = 0; i < cnt; i++)
		w[i].base = v[2 * i], w[i].len = v[2 * i + 1];
	return call64(nr, sx(fd), (i64)(uintptr_t)w, cnt, a3, a4, a5);
}

/* execve: argv と envp の配列 (u32 のポインタ) を広げる */
static i64 *widen_vec(u32 p)
{
	if (!p)
		return NULL;
	size_t n = 0, cap = 64;
	i64 *v = malloc(cap * sizeof *v);
	for (;;) {
		u32 e;
		if (!v || uc_copy(&e, (void *)(uintptr_t)(p + 4 * n), 4) < 0) {
			free(v);
			return (i64 *)-1;
		}
		if (n + 1 >= cap) {
			i64 *nv = realloc(v, (cap *= 2) * sizeof *v);
			if (!nv) {
				free(v);
				return (i64 *)-1;
			}
			v = nv;
		}
		v[n++] = e;
		if (!e)
			return v;
	}
}

static i64 do_execve32(i64 dirfd, u32 path, u32 argv, u32 envp, i64 flags)
{
	i64 *av = widen_vec(argv), *ev = widen_vec(envp);
	i64 r;
	if (av == (i64 *)-1 || ev == (i64 *)-1)
		r = -14;
	else if (dirfd == -100 && !flags)
		r = call64(59, path, (i64)(uintptr_t)av, (i64)(uintptr_t)ev, 0, 0, 0);
	else
		r = call64(322, dirfd, path, (i64)(uintptr_t)av, (i64)(uintptr_t)ev, flags, 0);
	if (av != (i64 *)-1)
		free(av);
	if (ev != (i64 *)-1)
		free(ev);
	return r;
}

/* set_thread_area: struct user_desc の entry_number が -1 なら空いた枠 (12〜14) を選ぶ */
static i64 set_thread_area32(u32 up)
{
	u32 d[4];
	if (uc_copy(d, (void *)(uintptr_t)up, sizeof d) < 0)
		return -14;
	struct lthread *t = lkr_cur;
	int idx;
	if (d[0] == 0xffffffffu) {
		for (idx = 0; idx < 3 && t->ia32_tls_set[idx]; idx++)
			;
		if (idx == 3)
			return -3; /* ESRCH */
		d[0] = 12 + idx;
		if (uc_copy((void *)(uintptr_t)up, d, 4) < 0)
			return -14;
	} else if (d[0] >= 12 && d[0] <= 14) {
		idx = d[0] - 12;
	} else {
		return -22;
	}
	/* flags のビット 5 (seg_not_present) と 6 (useable) を見ずに、ベースだけを覚える。消す (base 0、limit 0、
	 * read_exec_only と seg_not_present) ときも覚えた印は残す */
	t->ia32_tls[idx] = d[1];
	t->ia32_tls_set[idx] = 1;
	if (lkr_verbose)
		lkr_log("i386: set_thread_area 枠 %u ベース 0x%x", d[0], d[1]);
	return 0;
}

/* --- 構造体の形を直すもの (Linux の compat_sys_* と同じ) ------------------------------------ */

static int get_ts32(u32 p, struct ts64 *o)
{
	int32_t v[2];
	if (uc_copy(v, (void *)(uintptr_t)p, 8) < 0)
		return -14;
	o->sec = v[0], o->nsec = v[1];
	return 0;
}

int put_ts32(u32 p, const struct ts64 *s)
{
	int32_t v[2] = {(int32_t)s->sec, (int32_t)s->nsec};
	return uc_copy((void *)(uintptr_t)p, v, 8) < 0 ? -14 : 0;
}

/* timespec32 の入力を 64 の形にした写しへのポインタ (無ければ 0)。不正なら -14 */
static i64 ts_in(u32 p, struct ts64 *buf)
{
	if (!p)
		return 0;
	return get_ts32(p, buf) < 0 ? -14 : (i64)(uintptr_t)buf;
}

static i64 futex32(const u32 *r)
{
	int cmd = r[1] & 127;
	/* FUTEX_WAIT 0、LOCK_PI 6、WAIT_BITSET 9、WAIT_REQUEUE_PI 11、LOCK_PI2 13 は 4 番目が timespec。ほかは数 */
	i64 a3 = r[3];
	struct ts64 ts;
	if (cmd == 0 || cmd == 6 || cmd == 9 || cmd == 11 || cmd == 13) {
		a3 = ts_in(r[3], &ts);
		if (a3 < 0)
			return a3;
	}
	return call64(202, r[0], r[1], r[2], a3, r[4], r[5]);
}

/* rlimit: 32 ビットの RLIM_INFINITY は 0xffffffff */
static i64 getrlimit32(u32 res, u32 p)
{
	u64 r64[2];
	i64 v = call64(302, 0, res, 0, (i64)(uintptr_t)r64, 0, 0);
	if (v < 0)
		return v;
	u32 o[2];
	for (int i = 0; i < 2; i++)
		o[i] = r64[i] > 0xffffffffull ? 0xffffffffu : (u32)r64[i];
	return uc_copy((void *)(uintptr_t)p, o, 8) < 0 ? -14 : 0;
}

static i64 setrlimit32(u32 res, u32 p)
{
	u32 o[2];
	if (uc_copy(o, (void *)(uintptr_t)p, 8) < 0)
		return -14;
	u64 r64[2];
	for (int i = 0; i < 2; i++)
		r64[i] = o[i] == 0xffffffffu ? ~0ull : o[i];
	return call64(302, 0, res, (i64)(uintptr_t)r64, 0, 0, 0);
}

struct rusage64 {
	struct ts64 ut, st; /* timeval (秒、マイクロ秒) */
	i64 rest[14];
};

static i64 put_rusage32(u32 p, const struct rusage64 *u)
{
	int32_t o[18];
	o[0] = (int32_t)u->ut.sec, o[1] = (int32_t)u->ut.nsec, o[2] = (int32_t)u->st.sec, o[3] = (int32_t)u->st.nsec;
	for (int i = 0; i < 14; i++)
		o[4 + i] = (int32_t)u->rest[i];
	return uc_copy((void *)(uintptr_t)p, o, sizeof o) < 0 ? -14 : 0;
}

static i64 sysinfo32(u32 p)
{
	struct {
		i64 uptime;
		u64 loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
		u16 procs, pad;
		u32 pad2;
		u64 totalhigh, freehigh;
		u32 mem_unit;
		u8 f[4];
	} s;
	memset(&s, 0, sizeof s);
	i64 v = call64(99, (i64)(uintptr_t)&s, 0, 0, 0, 0, 0);
	if (v < 0)
		return v;
	/* 32 ビットに収まるまで mem_unit を大きくする (Linux の compat_sys_sysinfo と同じ) */
	int sh = 0;
	u64 big = s.totalram | s.totalswap | s.totalhigh;
	while ((big >> sh) > 0xffffffffull)
		sh++;
	u32 o[16];
	memset(o, 0, sizeof o);
	o[0] = (u32)s.uptime;
	for (int i = 0; i < 3; i++)
		o[1 + i] = (u32)s.loads[i];
	o[4] = (u32)(s.totalram >> sh), o[5] = (u32)(s.freeram >> sh), o[6] = (u32)(s.sharedram >> sh);
	o[7] = (u32)(s.bufferram >> sh), o[8] = (u32)(s.totalswap >> sh), o[9] = (u32)(s.freeswap >> sh);
	o[10] = s.procs;
	o[11] = (u32)(s.totalhigh >> sh), o[12] = (u32)(s.freehigh >> sh), o[13] = s.mem_unit << sh;
	return uc_copy((void *)(uintptr_t)p, o, 14 * 4 + 8) < 0 ? -14 : 0;
}

/* statfs64 (i386 は 84 バイト。packed、4 バイト境界) */
static i64 statfs64_32(u64 nr, i64 a0, u32 sz, u32 p)
{
	if (sz != 84)
		return -22;
	struct {
		i64 type, bsize;
		u64 blocks, bfree, bavail, files, ffree;
		int32_t fsid[2];
		i64 namelen, frsize, flags, spare[4];
	} s;
	i64 v = call64(nr, a0, (i64)(uintptr_t)&s, 0, 0, 0, 0);
	if (v < 0)
		return v;
	u32 o[21];
	o[0] = (u32)s.type, o[1] = (u32)s.bsize;
	memcpy(&o[2], &s.blocks, 40);
	o[12] = (u32)s.fsid[0], o[13] = (u32)s.fsid[1];
	o[14] = (u32)s.namelen, o[15] = (u32)s.frsize, o[16] = (u32)s.flags;
	o[17] = o[18] = o[19] = o[20] = 0;
	return uc_copy((void *)(uintptr_t)p, o, 84) < 0 ? -14 : 0;
}

/* fcntl のロック。i386 の struct flock64 は packed で 24 バイト、struct flock は 16 バイト (off_t が 32 ビット) */
static i64 fcntl_lock32(i64 fd, u32 cmd64, u32 p, int is64)
{
	struct {
		int16_t type, whence;
		int32_t pad;
		i64 start, len;
		int32_t pid, pad2;
	} l;
	memset(&l, 0, sizeof l);
	u8 b[24];
	if (uc_copy(b, (void *)(uintptr_t)p, is64 ? 24 : 16) < 0)
		return -14;
	memcpy(&l.type, b, 2);
	memcpy(&l.whence, b + 2, 2);
	if (is64) {
		memcpy(&l.start, b + 4, 8);
		memcpy(&l.len, b + 12, 8);
		memcpy(&l.pid, b + 20, 4);
	} else {
		int32_t s, n;
		memcpy(&s, b + 4, 4);
		memcpy(&n, b + 8, 4);
		memcpy(&l.pid, b + 12, 4);
		l.start = s, l.len = n;
	}
	i64 v = call64(72, fd, cmd64, (i64)(uintptr_t)&l, 0, 0, 0);
	if (v < 0 || (cmd64 != 5 && cmd64 != 36))
		return v;
	memcpy(b, &l.type, 2);
	memcpy(b + 2, &l.whence, 2);
	if (is64) {
		memcpy(b + 4, &l.start, 8);
		memcpy(b + 12, &l.len, 8);
		memcpy(b + 20, &l.pid, 4);
	} else {
		if (l.start > 0x7fffffff || l.len > 0x7fffffff)
			return -75; /* EOVERFLOW */
		int32_t s = (int32_t)l.start, n = (int32_t)l.len;
		memcpy(b + 4, &s, 4);
		memcpy(b + 8, &n, 4);
		memcpy(b + 12, &l.pid, 4);
	}
	return uc_copy((void *)(uintptr_t)p, b, is64 ? 24 : 16) < 0 ? -14 : v;
}

/* sendmsg / recvmsg: msghdr、iovec、cmsg (i386 の cmsghdr は 12 バイトで 4 バイト境界、x86-64 は 16 バイトで 8 バイト境界) */
struct msghdr64 {
	u64 name;
	u32 namelen, pad;
	u64 iov, iovlen, control, controllen;
	int32_t flags, pad2;
};

#define CM32_ALIGN(x) (((x) + 3u) & ~3u)
#define CM64_ALIGN(x) (((x) + 7ull) & ~7ull)

static i64 msg_call(int send, i64 fd, u32 mp, i64 flags)
{
	u32 m[7];
	if (uc_copy(m, (void *)(uintptr_t)mp, sizeof m) < 0)
		return -14;
	if (m[3] > 1024)
		return -90; /* EMSGSIZE */
	u32 v[2 * 1024];
	struct iov64 w[1024];
	if (m[3] && uc_copy(v, (void *)(uintptr_t)m[2], (u64)m[3] * 8) < 0)
		return -14;
	for (u32 i = 0; i < m[3]; i++)
		w[i].base = v[2 * i], w[i].len = v[2 * i + 1];
	struct msghdr64 h;
	memset(&h, 0, sizeof h);
	h.name = m[0], h.namelen = m[1], h.iov = (u64)(uintptr_t)w, h.iovlen = m[3], h.flags = (int32_t)m[6];
	/* cmsg は 2 倍まで広がりうる */
	u32 clen = m[5] > 65536 ? 65536 : m[5];
	u8 *c32 = clen ? malloc(clen) : NULL, *c64 = clen ? malloc(2 * (size_t)clen + 64) : NULL;
	i64 r;
	if (clen && (!c32 || !c64)) {
		r = -12;
		goto out;
	}
	if (send && clen) {
		if (uc_copy(c32, (void *)(uintptr_t)m[4], clen) < 0) {
			r = -14;
			goto out;
		}
		u32 i = 0;
		u64 o = 0;
		while (i + 12 <= clen) {
			u32 len;
			int32_t lv, ty;
			memcpy(&len, c32 + i, 4);
			memcpy(&lv, c32 + i + 4, 4);
			memcpy(&ty, c32 + i + 8, 4);
			if (len < 12 || i + len > clen)
				break;
			u64 len64 = 16 + (len - 12);
			memcpy(c64 + o, &len64, 8);
			memcpy(c64 + o + 8, &lv, 4);
			memcpy(c64 + o + 12, &ty, 4);
			memcpy(c64 + o + 16, c32 + i + 12, len - 12);
			o += CM64_ALIGN(len64);
			i += CM32_ALIGN(len);
		}
		h.control = (u64)(uintptr_t)c64, h.controllen = o;
	} else if (clen) {
		h.control = (u64)(uintptr_t)c64, h.controllen = 2 * (u64)clen + 64;
	}
	r = call64(send ? 46 : 47, fd, (i64)(uintptr_t)&h, flags, 0, 0, 0);
	if (!send && r >= 0) {
		/* 受け取った cmsg を 32 ビットの形に。入りきらなければ MSG_CTRUNC */
		u32 o = 0;
		u64 i = 0;
		while (clen && i + 16 <= h.controllen) {
			u64 len64;
			int32_t lv, ty;
			memcpy(&len64, c64 + i, 8);
			memcpy(&lv, c64 + i + 8, 4);
			memcpy(&ty, c64 + i + 12, 4);
			if (len64 < 16 || i + len64 > h.controllen)
				break;
			u32 len = (u32)(12 + (len64 - 16));
			if (o + len > clen) {
				h.flags |= 8; /* MSG_CTRUNC */
				break;
			}
			memcpy(c32 + o, &len, 4);
			memcpy(c32 + o + 4, &lv, 4);
			memcpy(c32 + o + 8, &ty, 4);
			memcpy(c32 + o + 12, c64 + i + 16, len - 12);
			o += CM32_ALIGN(len);
			i += CM64_ALIGN(len64);
		}
		if (o > clen)
			o = clen;
		if (o && uc_copy((void *)(uintptr_t)m[4], c32, o) < 0) {
			r = -14;
			goto out;
		}
		m[1] = h.namelen, m[5] = o, m[6] = (u32)h.flags;
		if (uc_copy((void *)(uintptr_t)mp, m, sizeof m) < 0)
			r = -14;
	}
out:
	free(c32);
	free(c64);
	return r;
}

/* select (fd_set はリトルエンディアンでどちらも同じバイト列)。timeval は 32 ビット */
static i64 select32(const u32 *r)
{
	struct ts64 tv;
	i64 tp = 0;
	if (r[4]) {
		if (get_ts32(r[4], &tv) < 0)
			return -14;
		tp = (i64)(uintptr_t)&tv;
	}
	i64 v = call64(23, sx(r[0]), r[1], r[2], r[3], tp, 0);
	if (r[4] && v >= 0 && put_ts32(r[4], &tv) < 0)
		return -14;
	return v;
}

/* i386 の siginfo を x86-64 の形に (sig_siginfo_to32 の逆) */
static void siginfo_from32(const u8 *s, u8 *o)
{
	memset(o, 0, 128);
	memcpy(o, s, 12);
	int32_t signo, code;
	memcpy(&signo, s, 4);
	memcpy(&code, s + 8, 4);
	if (code > 0 && (signo == 11 || signo == 7 || signo == 4 || signo == 8 || signo == 5)) {
		u64 addr = *(const u32 *)(s + 12);
		memcpy(o + 16, &addr, 8);
	} else if (code > 0 && signo == 17) {
		memcpy(o + 16, s + 12, 12);
		i64 ut = *(const int32_t *)(s + 24), st = *(const int32_t *)(s + 28);
		memcpy(o + 32, &ut, 8);
		memcpy(o + 40, &st, 8);
	} else {
		memcpy(o + 16, s + 12, 8);   /* pid uid (tid overrun) */
		u64 v = *(const u32 *)(s + 20); /* sigval */
		memcpy(o + 24, &v, 8);
	}
}

static i64 sys32(u32 nr, const u32 *r);

/* itimerspec (timespec が 2 つ) */
static int get_its32(u32 p, struct ts64 *o)
{
	return get_ts32(p, &o[0]) < 0 || get_ts32(p + 8, &o[1]) < 0 ? -14 : 0;
}

static int put_its32(u32 p, const struct ts64 *s)
{
	return put_ts32(p, &s[0]) < 0 || put_ts32(p + 8, &s[1]) < 0 ? -14 : 0;
}

/* sigevent (i386 は sigval が 4 バイトで、共用体は 12 から。x86-64 は sigval が 8 バイトで 16 から) */
static int get_sigevent32(u32 p, u8 *o)
{
	u8 s[64];
	if (uc_copy(s, (void *)(uintptr_t)p, sizeof s) < 0)
		return -14;
	memset(o, 0, 64);
	u64 val = *(u32 *)s;
	memcpy(o, &val, 8);
	memcpy(o + 8, s + 4, 8);   /* signo、notify */
	memcpy(o + 16, s + 12, 4); /* tid (SIGEV_THREAD_ID) か関数の番地 */
	u64 attr = *(u32 *)(s + 16);
	memcpy(o + 24, &attr, 8);
	return 0;
}

/* mq_attr (long が 4 つ) */
static int get_mqattr32(u32 p, i64 *o)
{
	int32_t v[4];
	if (uc_copy(v, (void *)(uintptr_t)p, sizeof v) < 0)
		return -14;
	memset(o, 0, 8 * 8);
	for (int i = 0; i < 4; i++)
		o[i] = v[i];
	return 0;
}

static int put_mqattr32(u32 p, const i64 *a)
{
	int32_t v[8] = {(int32_t)a[0], (int32_t)a[1], (int32_t)a[2], (int32_t)a[3]};
	return uc_copy((void *)(uintptr_t)p, v, 32) < 0 ? -14 : 0;
}

/* sendmmsg / recvmmsg: mmsghdr (msghdr の 28 バイトと msg_len) の配列を 1 つずつ処理する */
static i64 mmsg32(int send, i64 fd, u32 vec, u32 vlen, u32 flags, u32 tsp, int ts64)
{
	if (tsp) {
		struct ts64 ts;
		if (ts64) {
			if (uc_copy(&ts, (void *)(uintptr_t)tsp, sizeof ts) < 0)
				return -14;
		} else if (get_ts32(tsp, &ts) < 0) {
			return -14;
		}
		if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000)
			return -22;
	}
	if (vlen > 1024)
		vlen = 1024;
	u32 n = 0;
	i64 r = 0;
	for (; n < vlen; n++) {
		u32 f = flags & ~0x10000u; /* MSG_WAITFORONE */
		if (!send && n && (flags & 0x10000))
			f |= 0x40; /* MSG_DONTWAIT */
		r = msg_call(send, fd, vec + n * 32, f);
		if (r < 0)
			break;
		u32 l = (u32)r;
		if (uc_copy((void *)(uintptr_t)(vec + n * 32 + 28), &l, 4) < 0) {
			r = -14;
			break;
		}
	}
	return n ? (i64)n : r;
}

/* shmat: 番地の指定が無ければ、大きさを IPC_STAT で知って 4GB より下の空いた所を指定する */
static i64 shmat32(i64 id, u32 addr, i64 flg)
{
	i64 at = addr;
	if (!addr) {
		struct {
			u8 perm[48];
			u64 segsz;
			u8 rest[64];
		} ds;
		i64 v = call64(31, id, 2 /* IPC_STAT */, (i64)(uintptr_t)&ds, 0, 0, 0);
		if (v < 0)
			return v;
		u64 f = ia32_find_free(ds.segsz ? ds.segsz : 4096, IA32_MMAP_TOP);
		if (!f)
			return -12;
		at = (i64)f;
	}
	i64 r = call64(30, id, at, flg, 0, 0, 0);
	if (r >= 0 && (u64)r >= IA32_TOP) {
		call64(67, r, 0, 0, 0, 0, 0);
		return -12;
	}
	return r;
}

/* shmctl / semctl / msgctl の IPC_STAT と IPC_SET (i386 の *64_ds)。ほかの命令はそのまま */
static i64 shmctl32(i64 id, u32 cmd, u32 buf)
{
	u32 c = cmd & ~0x100u; /* IPC_64 */
	if (c != 2 && c != 1 && c != 13 /* SHM_STAT */ && c != 15 /* SHM_STAT_ANY */)
		return call64(31, id, c, buf, 0, 0, 0);
	struct {
		int32_t key;
		u32 uid, gid, cuid, cgid;
		u16 mode, pad1, seq, pad2;
		u64 u1, u2;
		u64 segsz;
		i64 atime, dtime, ctime;
		int32_t cpid, lpid;
		u64 nattch, u4, u5;
	} d;
	u32 o[24];
	memset(&d, 0, sizeof d);
	if (c == 1) { /* IPC_SET: perm の uid / gid / mode だけ */
		if (uc_copy(o, (void *)(uintptr_t)buf, 48) < 0)
			return -14;
		d.uid = o[1], d.gid = o[2], d.mode = (u16)o[5];
		return call64(31, id, c, (i64)(uintptr_t)&d, 0, 0, 0);
	}
	i64 v = call64(31, id, c, (i64)(uintptr_t)&d, 0, 0, 0);
	if (v < 0)
		return v;
	memset(o, 0, sizeof o);
	o[0] = (u32)d.key, o[1] = d.uid, o[2] = d.gid, o[3] = d.cuid, o[4] = d.cgid;
	o[5] = d.mode, o[6] = d.seq;
	o[9] = (u32)d.segsz;
	o[10] = (u32)d.atime, o[11] = (u32)(d.atime >> 32), o[12] = (u32)d.dtime, o[13] = (u32)(d.dtime >> 32);
	o[14] = (u32)d.ctime, o[15] = (u32)(d.ctime >> 32);
	o[16] = (u32)d.cpid, o[17] = (u32)d.lpid, o[18] = (u32)d.nattch;
	return uc_copy((void *)(uintptr_t)buf, o, 21 * 4) < 0 ? -14 : v;
}

/*
 * ipc64_perm: i386 は 36 バイト (key、uid、gid、cuid、cgid、mode と pad、seq と pad、long が 2 つ)、x86-64 は 48 バイト。
 * semid64_ds / msqid64_ds の残りは long と time_t (i386 は 4 バイトと、上位を分けた 4 バイト)
 */
struct perm64 {
	int32_t key;
	u32 uid, gid, cuid, cgid;
	u16 mode, pad1, seq, pad2;
	u64 u1, u2;
};

static void put_perm32(u32 *o, const struct perm64 *p)
{
	o[0] = (u32)p->key, o[1] = p->uid, o[2] = p->gid, o[3] = p->cuid, o[4] = p->cgid;
	o[5] = p->mode, o[6] = p->seq, o[7] = o[8] = 0;
}

static i64 semctl32(i64 id, i64 num, u32 cmd, u32 arg)
{
	u32 c = cmd & ~0x100u;
	/* x86-64 の semid64_ds は時刻の後ろに未使用の 8 バイトがある (arch/x86 の sembuf.h) */
	struct {
		struct perm64 perm;
		i64 otime;
		u64 u1;
		i64 ctime;
		u64 u2, nsems, u3, u4;
	} d;
	memset(&d, 0, sizeof d);
	if (c == 1) { /* IPC_SET: uid / gid / mode */
		u32 o[9];
		if (uc_copy(o, (void *)(uintptr_t)arg, sizeof o) < 0)
			return -14;
		d.perm.uid = o[1], d.perm.gid = o[2], d.perm.mode = (u16)o[5];
		return call64(66, id, num, c, (i64)(uintptr_t)&d, 0, 0);
	}
	if (c != 2 && c != 18 && c != 20) /* IPC_STAT、SEM_STAT、SEM_STAT_ANY のほかは形が同じ (配列や数) */
		return call64(66, id, num, c, arg, 0, 0);
	i64 v = call64(66, id, num, c, (i64)(uintptr_t)&d, 0, 0);
	if (v < 0)
		return v;

	u32 o[16];
	memset(o, 0, sizeof o);
	put_perm32(o, &d.perm);
	o[9] = (u32)d.otime, o[10] = (u32)(d.otime >> 32), o[11] = (u32)d.ctime, o[12] = (u32)(d.ctime >> 32);
	o[13] = (u32)d.nsems;
	return uc_copy((void *)(uintptr_t)arg, o, sizeof o) < 0 ? -14 : v;
}

static i64 msgctl32(i64 id, u32 cmd, u32 buf)
{
	u32 c = cmd & ~0x100u;
	struct {
		struct perm64 perm;
		i64 stime, rtime, ctime;
		u64 cbytes, qnum, qbytes;
		int32_t lspid, lrpid;
		u64 u4, u5;
	} d;
	memset(&d, 0, sizeof d);
	if (c == 1) { /* IPC_SET: uid / gid / mode / qbytes */
		u32 o[22];
		if (uc_copy(o, (void *)(uintptr_t)buf, sizeof o) < 0)
			return -14;
		d.perm.uid = o[1], d.perm.gid = o[2], d.perm.mode = (u16)o[5], d.qbytes = o[17];
		return call64(71, id, c, (i64)(uintptr_t)&d, 0, 0, 0);
	}
	if (c != 2 && c != 11 && c != 13) /* IPC_STAT、MSG_STAT、MSG_STAT_ANY */
		return call64(71, id, c, buf, 0, 0, 0);
	i64 v = call64(71, id, c, (i64)(uintptr_t)&d, 0, 0, 0);
	if (v < 0)
		return v;
	u32 o[22];
	memset(o, 0, sizeof o);
	put_perm32(o, &d.perm);
	o[9] = (u32)d.stime, o[10] = (u32)(d.stime >> 32), o[11] = (u32)d.rtime, o[12] = (u32)(d.rtime >> 32);
	o[13] = (u32)d.ctime, o[14] = (u32)(d.ctime >> 32);
	o[15] = (u32)d.cbytes, o[16] = (u32)d.qnum, o[17] = (u32)d.qbytes;
	o[18] = (u32)d.lspid, o[19] = (u32)d.lrpid;
	return uc_copy((void *)(uintptr_t)buf, o, sizeof o) < 0 ? -14 : v;
}

/* msgsnd / msgrcv: struct msgbuf の mtype は long (i386 は 4 バイト) */
static i64 msgsnd32(i64 id, u32 mp, u32 sz, i64 flg)
{
	if (sz > 65536)
		return -22;
	u8 *b = malloc(8 + (size_t)sz);
	if (!b)
		return -12;
	int32_t ty;
	i64 v = -14;
	if (uc_copy(&ty, (void *)(uintptr_t)mp, 4) >= 0 && uc_copy(b + 8, (void *)(uintptr_t)(mp + 4), sz) >= 0) {
		i64 t64 = ty;
		memcpy(b, &t64, 8);
		v = call64(69, id, (i64)(uintptr_t)b, sz, flg, 0, 0);
	}
	free(b);
	return v;
}

static i64 msgrcv32(i64 id, u32 mp, u32 sz, i64 typ, i64 flg)
{
	if (sz > 65536)
		sz = 65536;
	u8 *b = malloc(8 + (size_t)sz);
	if (!b)
		return -12;
	i64 v = call64(70, id, (i64)(uintptr_t)b, sz, typ, flg, 0);
	if (v >= 0) {
		int32_t ty = (int32_t) * (i64 *)b;
		if (uc_copy((void *)(uintptr_t)mp, &ty, 4) < 0 || uc_copy((void *)(uintptr_t)(mp + 4), b + 8, (u64)v) < 0)
			v = -14;
	}
	free(b);
	return v;
}

/* ipc (call, first, second, third, ptr, fifth): SysV の IPC をまとめた入口 (glibc の i386 が使う) */
static i64 ipc32(const u32 *r)
{
	u32 call = r[0] & 0xffff, ver = r[0] >> 16;
	i64 first = sx(r[1]), second = sx(r[2]), third = sx(r[3]);
	switch (call) {
	case 1: /* SEMOP */
		return call64(220, first, r[4], second, 0, 0, 0);
	case 4: { /* SEMTIMEDOP */
		struct ts64 ts;
		i64 tp = ts_in(r[5], &ts);
		return tp < 0 ? tp : call64(220, first, r[4], second, tp, 0, 0);
	}
	case 2: /* SEMGET */
		return call64(64, first, second, third, 0, 0, 0);
	case 3: { /* SEMCTL (semid, semnum, cmd, union semun *) */
		u32 arg = 0;
		if (r[4] && uc_copy(&arg, (void *)(uintptr_t)r[4], 4) < 0)
			return -14;
		return semctl32(first, second, (u32)third, arg);
	}
	case 11: /* MSGSND */
		return msgsnd32(first, r[4], r[2], third);
	case 12: /* MSGRCV */
		if (ver == 0) {
			u32 k[2];
			if (uc_copy(k, (void *)(uintptr_t)r[4], 8) < 0)
				return -14;
			return msgrcv32(first, k[0], r[2], (int32_t)k[1], third);
		}
		return msgrcv32(first, r[4], r[2], sx(r[5]), third);
	case 13: /* MSGGET */
		return call64(68, first, second, 0, 0, 0, 0);
	case 14: /* MSGCTL */
		return msgctl32(first, (u32)second, r[4]);
	case 21: { /* SHMAT: 付けた番地は *third に */
		i64 v = shmat32(first, r[4], second);
		if (v < 0)
			return v;
		u32 at = (u32)v;
		return uc_copy((void *)(uintptr_t)r[3], &at, 4) < 0 ? -14 : 0;
	}
	case 22: /* SHMDT */
		return call64(67, r[4], 0, 0, 0, 0, 0);
	case 23: /* SHMGET */
		return call64(29, first, r[2], third, 0, 0, 0);
	case 24: /* SHMCTL */
		return shmctl32(first, r[2], r[4]);
	}
	return -38;
}

/* clone3: struct clone_args は u64 ばかりで形は同じ。CLONE_SETTLS の tls は user_desc */
static i64 clone3_32(u32 ap, u32 size)
{
	u64 ca[11];
	if (size < 64 || size > sizeof ca)
		size = size < 64 ? size : sizeof ca;
	if (size < 64)
		return -22;
	memset(ca, 0, sizeof ca);
	if (uc_copy(ca, (void *)(uintptr_t)ap, size) < 0)
		return -14;
	lkr_cur->ia32_settls_idx = -1;
	if (ca[0] & 0x80000 /* CLONE_SETTLS */) {
		u32 d[4];
		if (uc_copy(d, (void *)(uintptr_t)(u32)ca[7], sizeof d) < 0)
			return -14;
		int idx = (int)d[0] - 12;
		if (d[0] == 0xffffffffu || idx < 0 || idx > 2)
			idx = lkr_cur->ia32_gs_idx;
		lkr_cur->ia32_settls_idx = idx;
		ca[7] = d[1];
	}
	return call64(435, (i64)(uintptr_t)ca, size, 0, 0, 0, 0);
}

/*
 * ioctl: 形の違うものだけ直す (ほかはそのまま。端末、FIONREAD、binder (64 ビットの形) などは同じ)。
 * struct ifreq は i386 で 32 バイト、x86-64 で 40 バイト (共用体に long とポインタがある)。そのまま渡すとカーネルが
 * 40 バイトを書き戻してプログラムのメモリを壊す
 */
static i64 drm_ioctl32(i64 fd, u32 cmd, u32 arg);

static i64 ioctl32(i64 fd, u32 cmd, u32 arg)
{
	if (cmd == 0x8906 || cmd == 0x8907) { /* SIOCGSTAMP (timeval)、SIOCGSTAMPNS (timespec) */
		struct ts64 ts;
		i64 v = call64(16, fd, cmd, (i64)(uintptr_t)&ts, 0, 0, 0);
		if (v == 0 && put_ts32(arg, &ts) < 0)
			return -14;
		return v;
	}
	if (cmd == 0x8912) { /* SIOCGIFCONF: struct ifconf {int len; ifreq *buf}、ifreq の配列 */
		u32 ic[2];
		if (uc_copy(ic, (void *)(uintptr_t)arg, 8) < 0)
			return -14;
		u32 n = (int32_t)ic[0] > 0 ? ic[0] / 32 : 0;
		if (n > 1024)
			n = 1024;
		u8 *b = n ? calloc(n, 40) : NULL;
		struct {
			int32_t len, pad;
			u64 buf;
		} c64 = {(int32_t)(n * 40), 0, ic[1] ? (u64)(uintptr_t)b : 0};
		i64 v = call64(16, fd, cmd, (i64)(uintptr_t)&c64, 0, 0, 0);
		if (v == 0) {
			u32 got = (u32)c64.len / 40;
			for (u32 i = 0; i < got && ic[1] && b; i++)
				if (uc_copy((void *)(uintptr_t)(ic[1] + i * 32), b + i * 40, 32) < 0) {
					v = -14;
					break;
				}
			ic[0] = got * 32;
			if (v == 0 && uc_copy((void *)(uintptr_t)arg, ic, 4) < 0)
				v = -14;
		}
		free(b);
		return v;
	}
	if (cmd >= 0x8910 && cmd <= 0x89ff) { /* struct ifreq の ioctl */
		u8 r32[32], r64[40];
		if (uc_copy(r32, (void *)(uintptr_t)arg, 32) < 0)
			return -14;
		memset(r64, 0, sizeof r64);
		memcpy(r64, r32, 32);
		int ptr = cmd == 0x8946 /* SIOCETHTOOL */ || cmd == 0x894a /* SIOCWANDEV */ || cmd >= 0x89f0 /* SIOCDEVPRIVATE */ ||
			  (cmd >= 0x8990 && cmd <= 0x8999); /* SIOCBOND* */
		int map = cmd == 0x8970 || cmd == 0x8971; /* SIOCGIFMAP / SIOCSIFMAP: struct ifmap */
		if (ptr) { /* ifr_data (16 から) は 4 バイトのポインタ */
			u64 pv = *(u32 *)(r32 + 16);
			memcpy(r64 + 16, &pv, 8);
		} else if (map) { /* ifmap: mem_start、mem_end (long)、base_addr (u16)、irq、dma、port */
			u64 ms = *(u32 *)(r32 + 16), me = *(u32 *)(r32 + 20);
			memset(r64 + 16, 0, 24);
			memcpy(r64 + 16, &ms, 8), memcpy(r64 + 24, &me, 8), memcpy(r64 + 32, r32 + 24, 5);
		}
		i64 v = call64(16, fd, cmd, (i64)(uintptr_t)r64, 0, 0, 0);
		if (v < 0)
			return v;
		if (map) {
			u32 ms = (u32) * (u64 *)(r64 + 16), me = (u32) * (u64 *)(r64 + 24);
			memcpy(r32 + 16, &ms, 4), memcpy(r32 + 20, &me, 4), memcpy(r32 + 24, r64 + 32, 5);
		} else if (!ptr) {
			memcpy(r32, r64, 32);
		}
		return uc_copy((void *)(uintptr_t)arg, r32, 32) < 0 ? -14 : v;
	}
	if (((cmd >> 8) & 0xff) == 0x64) { /* DRM ('d') */
		i64 v = drm_ioctl32(fd, cmd, arg);
		if (v != -515 /* ENOIOCTLCMD: 並びが同じ */)
			return v;
	}
	return call64(16, fd, cmd, arg, 0, 0, 0);
}

/*
 * DRM の ioctl のうち、i386 と x86-64 で構造体の並びが違うもの (Linux の drivers/gpu/drm/drm_ioc32.c と同じ。
 * 古い DRI1 の ioctl は除く)。番号に大きさが入っているので、32 ビットの番号で見分ける。並びが同じものは -515
 */
static i64 drm_ioctl32(i64 fd, u32 cmd, u32 arg)
{
	switch (cmd) {
	case 0xc0246400: { /* DRM_IOCTL_VERSION: int major, minor, patch; (size_t, char *) x 3 */
		u32 a[9];
		if (uc_copy(a, (void *)(uintptr_t)arg, sizeof a) < 0)
			return -14;
		u64 b[8] = {0};
		memcpy(b, a, 12);
		for (int i = 0; i < 3; i++) {
			b[2 + 2 * i] = a[3 + 2 * i];
			b[3 + 2 * i] = a[4 + 2 * i];
		}
		i64 v = call64(16, fd, 0xc0406400, (i64)(uintptr_t)b, 0, 0, 0);
		if (v < 0)
			return v;
		memcpy(a, b, 12);
		for (int i = 0; i < 3; i++)
			a[3 + 2 * i] = (u32)b[2 + 2 * i];
		return uc_copy((void *)(uintptr_t)arg, a, sizeof a) < 0 ? -14 : v;
	}
	case 0xc0086401:   /* DRM_IOCTL_GET_UNIQUE: size_t unique_len; char *unique */
	case 0x40086410: { /* DRM_IOCTL_SET_UNIQUE */
		u32 a[2];
		if (uc_copy(a, (void *)(uintptr_t)arg, sizeof a) < 0)
			return -14;
		u64 b[2] = {a[0], a[1]};
		i64 v = call64(16, fd, cmd == 0xc0086401 ? 0xc0106401 : 0x40106410, (i64)(uintptr_t)b, 0, 0, 0);
		if (v < 0 || cmd != 0xc0086401)
			return v;
		a[0] = (u32)b[0];
		return uc_copy((void *)(uintptr_t)arg, a, 4) < 0 ? -14 : v;
	}
	case 0xc010643a: { /* DRM_IOCTL_WAIT_VBLANK: type, sequence, long (signal か tval_sec、tval_usec) */
		u32 a[4];
		if (uc_copy(a, (void *)(uintptr_t)arg, sizeof a) < 0)
			return -14;
		u8 b[24] = {0};
		i64 l2 = (int32_t)a[2], l3 = (int32_t)a[3];
		memcpy(b, a, 8);
		memcpy(b + 8, &l2, 8);
		memcpy(b + 16, &l3, 8);
		i64 v = call64(16, fd, 0xc018643a, (i64)(uintptr_t)b, 0, 0, 0);
		memcpy(a, b, 8);
		a[2] = (u32) * (i64 *)(b + 8);
		a[3] = (u32) * (i64 *)(b + 16);
		return uc_copy((void *)(uintptr_t)arg, a, sizeof a) < 0 ? -14 : v;
	}
	case 0xc06464b8: { /* DRM_IOCTL_MODE_ADDFB2: u32 x 17 の後の u64 modifier[4] は i386 では 4 バイトのアライメント */
		u8 a[100], b[104] = {0};
		if (uc_copy(a, (void *)(uintptr_t)arg, sizeof a) < 0)
			return -14;
		memcpy(b, a, 68);
		memcpy(b + 72, a + 68, 32);
		i64 v = call64(16, fd, 0xc06864b8, (i64)(uintptr_t)b, 0, 0, 0);
		if (v < 0)
			return v;
		memcpy(a, b, 68);
		memcpy(a + 68, b + 72, 32);
		return uc_copy((void *)(uintptr_t)arg, a, sizeof a) < 0 ? -14 : v;
	}
	}
	return -515;
}

/* process_vm_readv / writev: 自分と相手の iovec の配列をどちらも広げる */
static i64 pvm32(u64 nr, i64 pid, u32 liov, u32 lcnt, u32 riov, u32 rcnt, u32 flags)
{
	if (lcnt > 1024 || rcnt > 1024)
		return -22;
	static __thread struct iov64 lw[1024], rw[1024];
	u32 v[2 * 1024];
	if (lcnt && uc_copy(v, (void *)(uintptr_t)liov, (u64)lcnt * 8) < 0)
		return -14;
	for (u32 i = 0; i < lcnt; i++)
		lw[i].base = v[2 * i], lw[i].len = v[2 * i + 1];
	if (rcnt && uc_copy(v, (void *)(uintptr_t)riov, (u64)rcnt * 8) < 0)
		return -14;
	for (u32 i = 0; i < rcnt; i++)
		rw[i].base = v[2 * i], rw[i].len = v[2 * i + 1];
	return call64(nr, pid, (i64)(uintptr_t)lw, lcnt, (i64)(uintptr_t)rw, rcnt, flags);
}

/* mremap: 動かせるなら 4GB より下の空いた所へ (MREMAP_FIXED で) */
static i64 mremap32(u32 old, u32 oldlen, u32 newlen, u32 flags, u32 nw)
{
	if ((flags & 1) && !(flags & 2)) { /* MREMAP_MAYMOVE で、行き先の指定が無い */
		i64 r = call64(25, old, oldlen, newlen, flags & ~1u, 0, 0); /* まずその場で */
		if (r >= 0)
			return r;
		u64 f = ia32_find_free(newlen, IA32_MMAP_TOP);
		if (!f)
			return -12;
		return call64(25, old, oldlen, newlen, flags | 2, (i64)f, 0);
	}
	i64 r = call64(25, old, oldlen, newlen, flags, nw, 0);
	return r >= 0 && (u64)r + newlen > IA32_TOP ? -12 : r;
}

/* statfs / fstatfs (i386 の struct statfs は 4 バイトの値。入らなければ EOVERFLOW) */
static i64 statfs32(u64 nr, i64 a0, u32 p)
{
	struct {
		i64 type, bsize;
		u64 blocks, bfree, bavail, files, ffree;
		int32_t fsid[2];
		i64 namelen, frsize, flags, spare[4];
	} s;
	i64 v = call64(nr, a0, (i64)(uintptr_t)&s, 0, 0, 0, 0);
	if (v < 0)
		return v;
	if ((s.blocks | s.bfree | s.bavail) >> 32 || ((s.files | s.ffree) >> 32 && s.files != ~0ull))
		return -75;
	u32 o[16] = {(u32)s.type, (u32)s.bsize, (u32)s.blocks, (u32)s.bfree, (u32)s.bavail, (u32)s.files, (u32)s.ffree,
		     (u32)s.fsid[0], (u32)s.fsid[1], (u32)s.namelen, (u32)s.frsize, (u32)s.flags};
	return uc_copy((void *)(uintptr_t)p, o, 64) < 0 ? -14 : 0;
}

/* 古い stat / lstat / fstat (106〜108。uid と gid は 2 バイト、大きさと ino は 4 バイト) */
static i64 oldstat32(i64 dirfd, i64 path, u32 buf, i64 flags)
{
	struct stat_64 s;
	i64 r = call64(262, dirfd, path, (i64)(uintptr_t)&s, flags, 0, 0);
	if (r < 0)
		return r;
	if (s.st_ino >> 32 || (u64)s.st_size >> 31 || s.st_nlink >> 16)
		return -75;
	u8 o[64];
	memset(o, 0, sizeof o);
	u32 dev = (u32)s.st_dev, ino = (u32)s.st_ino, rdev = (u32)s.st_rdev, size = (u32)s.st_size;
	u16 mode = (u16)s.st_mode, nlink = (u16)s.st_nlink;
	u16 uid = s.st_uid > 0xffff ? 65534 : (u16)s.st_uid, gid = s.st_gid > 0xffff ? 65534 : (u16)s.st_gid;
	u32 t[9] = {(u32)s.st_blksize, (u32)s.st_blocks, (u32)s.st_atime_, (u32)s.st_atime_nsec, (u32)s.st_mtime_,
		    (u32)s.st_mtime_nsec, (u32)s.st_ctime_, (u32)s.st_ctime_nsec, 0};
	memcpy(o, &dev, 4), memcpy(o + 4, &ino, 4), memcpy(o + 8, &mode, 2), memcpy(o + 10, &nlink, 2);
	memcpy(o + 12, &uid, 2), memcpy(o + 14, &gid, 2), memcpy(o + 16, &rdev, 4), memcpy(o + 20, &size, 4);
	memcpy(o + 24, t, 32);
	return uc_copy((void *)(uintptr_t)buf, o, 64) < 0 ? -14 : 0;
}

/* socketcall (call, args): 引数の配列を読み、i386 の個別の syscall に振り替える */
static i64 socketcall32(u32 call, u32 ap)
{
	static const u8 nargs[21] = {0, 3, 3, 3, 2, 3, 3, 3, 4, 4, 4, 6, 6, 2, 5, 5, 3, 3, 4, 5, 4};
	static const u16 nr32[21] = {0, 359, 361, 362, 363, 364, 367, 368, 360, 369, 371, 369, 371, 373, 366, 365, 370, 372, 364, 337, 345};
	if (call < 1 || call > 20)
		return -22;
	u32 v[6] = {0};
	if (uc_copy(v, (void *)(uintptr_t)ap, nargs[call] * 4u) < 0)
		return -14;
	if (call == 5) /* accept → accept4 (flags 0) */
		v[3] = 0;
	else if (call == 9 || call == 10) /* send / recv → sendto / recvfrom (番地なし) */
		v[4] = v[5] = 0;
	return sys32(nr32[call], v);
}

static void log_enosys(u32 nr)
{
	static u8 seen[SYS32_MAX];
	if (nr < SYS32_MAX && seen[nr])
		return;
	if (nr < SYS32_MAX)
		seen[nr] = 1;
	lkr_log("i386: 扱っていない syscall %u (%s) に ENOSYS を返します", nr,
		nr < SYS32_MAX && sys32_name[nr] ? sys32_name[nr] : "?");
}

static i64 sys32(u32 nr, const u32 *r)
{
	i64 a[6];
	for (int i = 0; i < 6; i++)
		a[i] = sx(r[i]);
	switch (nr) {
	case 13: { /* time (time_t は 32 ビット) */
		i64 v = call64(201, 0, 0, 0, 0, 0, 0);
		u32 w = (u32)v;
		if (v >= 0 && r[0] && uc_copy((void *)(uintptr_t)r[0], &w, 4) < 0)
			return -14;
		return v;
	}
	case 19: /* lseek (off_t は符号付きの 32 ビット) */
		return call64(8, a[0], (i64)(int32_t)r[1], r[2], 0, 0, 0);
	case 140: { /* _llseek (fd, 上位, 下位, loff_t *result, whence) */
		i64 v = call64(8, a[0], (i64)(((u64)r[1] << 32) | r[2]), r[4], 0, 0, 0);
		if (v < 0)
			return v;
		return uc_copy((void *)(uintptr_t)r[3], &v, 8) < 0 ? -14 : 0;
	}
	case 90: { /* old_mmap (struct mmap_arg_struct *) */
		u32 m[6];
		if (uc_copy(m, (void *)(uintptr_t)r[0], sizeof m) < 0)
			return -14;
		if (m[5] & 0xfff)
			return -22;
		return mmap32(m[0], m[1], m[2], m[3], m[4], m[5]);
	}
	case 192: /* mmap2 (位置はページ単位) */
		return mmap32(r[0], r[1], r[2], r[3], r[4], (u64)r[5] << 12);
	case 122: { /* uname: machine を i686 に (Linux の PER_LINUX32 と同じ) */
		i64 v = call64(63, r[0], 0, 0, 0, 0, 0);
		if (v == 0) {
			static const char m[65] = "i686";
			if (uc_copy((void *)(uintptr_t)(r[0] + 4 * 65), m, sizeof m) < 0)
				return -14;
		}
		return v;
	}
	case 195: /* stat64 */
		return stat64_at(-100, r[0], r[1], 0);
	case 196: /* lstat64 */
		return stat64_at(-100, r[0], r[1], 0x100 /* AT_SYMLINK_NOFOLLOW */);
	case 197: /* fstat64 */
		return stat64_at(a[0], (i64)(uintptr_t) "", r[1], 0x1000 /* AT_EMPTY_PATH */);
	case 300: /* fstatat64 */
		return stat64_at(a[0], r[1], r[2], a[3]);
	case 145: /* readv */
		return iov_call(19, r[0], r[1], r[2], 0, 0, 0);
	case 146: /* writev */
		return iov_call(20, r[0], r[1], r[2], 0, 0, 0);
	case 333: /* preadv (fd, iov, cnt, 下位, 上位) */
		return iov_call(295, r[0], r[1], r[2], (i64)(((u64)r[4] << 32) | r[3]), 0, 0);
	case 334: /* pwritev */
		return iov_call(296, r[0], r[1], r[2], (i64)(((u64)r[4] << 32) | r[3]), 0, 0);
	case 180: /* pread64 (fd, buf, count, 下位, 上位) */
		return call64(17, a[0], r[1], r[2], (i64)(((u64)r[4] << 32) | r[3]), 0, 0);
	case 181: /* pwrite64 */
		return call64(18, a[0], r[1], r[2], (i64)(((u64)r[4] << 32) | r[3]), 0, 0);
	case 5: /* open */
		return call64(2, r[0], a[1], r[2], 0, 0, 0);
	case 295: /* openat */
		return call64(257, a[0], r[1], a[2], r[3], 0, 0);
	case 11: /* execve */
		return do_execve32(-100, r[0], r[1], r[2], 0);
	case 358: /* execveat */
		return do_execve32(a[0], r[1], r[2], r[3], a[4]);
	case 54: /* ioctl */
		return ioctl32(a[0], r[1], r[2]);
	case 221: /* fcntl64: F_GETLK64 12、F_SETLK64 13、F_SETLKW64 14 は struct flock64、OFD (36〜38) も */
		if (r[1] >= 12 && r[1] <= 14)
			return fcntl_lock32(a[0], r[1] - 7, r[2], 1);
		if (r[1] >= 36 && r[1] <= 38)
			return fcntl_lock32(a[0], r[1], r[2], 1);
		return call64(72, a[0], r[1], a[2], 0, 0, 0);
	case 55: /* fcntl: F_GETLK / F_SETLK / F_SETLKW は 32 ビットの off_t の struct flock */
		if (r[1] >= 5 && r[1] <= 7)
			return fcntl_lock32(a[0], r[1], r[2], 0);
		if (r[1] >= 36 && r[1] <= 38)
			return fcntl_lock32(a[0], r[1], r[2], 1);
		return call64(72, a[0], r[1], a[2], 0, 0, 0);
	case 243: /* set_thread_area */
		return set_thread_area32(r[0]);
	case 240: /* futex (timespec が 32 ビット) */
		return futex32(r);
	case 191: /* ugetrlimit */
	case 76:  /* getrlimit */
		return getrlimit32(r[0], r[1]);
	case 75: /* setrlimit */
		return setrlimit32(r[0], r[1]);
	case 78: { /* gettimeofday */
		struct ts64 tv;
		i64 v = call64(96, r[0] ? (i64)(uintptr_t)&tv : 0, r[1], 0, 0, 0, 0);
		if (v == 0 && r[0] && put_ts32(r[0], &tv) < 0)
			return -14;
		return v;
	}
	case 265: /* clock_gettime */
	case 266: { /* clock_getres */
		struct ts64 ts;
		i64 v = call64(nr == 265 ? 228 : 229, a[0], r[1] ? (i64)(uintptr_t)&ts : 0, 0, 0, 0, 0);
		if (v == 0 && r[1] && put_ts32(r[1], &ts) < 0)
			return -14;
		return v;
	}
	case 162: { /* nanosleep */
		struct ts64 in, rem;
		if (get_ts32(r[0], &in) < 0)
			return -14;
		i64 v = call64(35, (i64)(uintptr_t)&in, r[1] ? (i64)(uintptr_t)&rem : 0, 0, 0, 0, 0);
		if (v == -4 && r[1])
			put_ts32(r[1], &rem);
		return v;
	}
	case 267: { /* clock_nanosleep */
		struct ts64 in, rem;
		if (get_ts32(r[2], &in) < 0)
			return -14;
		i64 v = call64(230, a[0], r[1], (i64)(uintptr_t)&in, r[3] ? (i64)(uintptr_t)&rem : 0, 0, 0);
		if (v == -4 && r[3])
			put_ts32(r[3], &rem);
		return v;
	}
	case 114: { /* wait4 */
		struct rusage64 u;
		i64 v = call64(61, a[0], r[1], r[2], r[3] ? (i64)(uintptr_t)&u : 0, 0, 0);
		if (v > 0 && r[3] && put_rusage32(r[3], &u) < 0)
			return -14;
		return v;
	}
	case 7: /* waitpid */
		return call64(61, a[0], r[1], r[2], 0, 0, 0);
	case 77: { /* getrusage */
		struct rusage64 u;
		i64 v = call64(98, a[0], (i64)(uintptr_t)&u, 0, 0, 0, 0);
		return v < 0 ? v : put_rusage32(r[1], &u);
	}
	case 284: { /* waitid: siginfo の utime / stime (clock_t) の位置が違う。rusage も */
		u8 si[128];
		struct rusage64 u;
		memset(si, 0, sizeof si);
		i64 v = call64(247, a[0], a[1], r[2] ? (i64)(uintptr_t)si : 0, a[3], r[4] ? (i64)(uintptr_t)&u : 0, 0);
		if (v < 0)
			return v;
		if (r[2]) {
			u8 o[128];
			sig_siginfo_to32(si, o); /* signo errno code、pid uid status (12 から)、utime stime (24 から) */
			if (uc_copy((void *)(uintptr_t)r[2], o, sizeof o) < 0)
				return -14;
		}
		if (r[4] && put_rusage32(r[4], &u) < 0)
			return -14;
		return v;
	}
	case 116: /* sysinfo */
		return sysinfo32(r[0]);
	case 43: { /* times (clock_t は 32 ビット) */
		i64 tm[4];
		i64 v = call64(100, r[0] ? (i64)(uintptr_t)tm : 0, 0, 0, 0, 0, 0);
		if (r[0] && v >= 0) {
			int32_t o[4] = {(int32_t)tm[0], (int32_t)tm[1], (int32_t)tm[2], (int32_t)tm[3]};
			if (uc_copy((void *)(uintptr_t)r[0], o, sizeof o) < 0)
				return -14;
		}
		return (i64)(int32_t)v;
	}
	case 268: /* statfs64 (path, sz, buf) */
		return statfs64_32(137, r[0], r[1], r[2]);
	case 269: /* fstatfs64 */
		return statfs64_32(138, a[0], r[1], r[2]);
	case 142: /* _newselect */
		return select32(r);
	case 308:   /* pselect6 (n, in, out, ex, timespec32 *, {sigset *, 大きさ} *) */
	case 413: { /* pselect6_time64 (timespec は 64 ビット) */
		struct ts64 ts;
		i64 tp = 0;
		if (r[4]) {
			if (nr == 308) {
				if (get_ts32(r[4], &ts) < 0)
					return -14;
				tp = (i64)(uintptr_t)&ts;
			} else {
				tp = r[4];
			}
		}
		u64 sg[2], *sp = NULL;
		if (r[5]) {
			u32 v[2];
			if (uc_copy(v, (void *)(uintptr_t)r[5], 8) < 0)
				return -14;
			sg[0] = v[0], sg[1] = v[1];
			sp = sg;
		}
		i64 v = call64(270, sx(r[0]), r[1], r[2], r[3], tp, (i64)(uintptr_t)sp);
		if (nr == 308 && r[4] && put_ts32(r[4], &ts) < 0)
			return -14;
		return v;
	}
	case 309: { /* ppoll (fds, nfds, timespec32 *, sigmask *, sigsetsize) */
		struct ts64 ts;
		i64 tp = 0;
		if (r[2]) {
			if (get_ts32(r[2], &ts) < 0)
				return -14;
			tp = (i64)(uintptr_t)&ts;
		}
		i64 v = call64(271, r[0], r[1], tp, r[3], r[4], 0);
		if (r[2] && put_ts32(r[2], &ts) < 0)
			return -14;
		return v;
	}
	case 414: /* ppoll_time64: sigset の形は同じ */
		return call64(271, r[0], r[1], r[2], r[3], r[4], 0);
	case 371: /* recvfrom: 形は同じ */
		return call64(45, a[0], r[1], r[2], a[3], r[4], r[5]);
	case 365:   /* getsockopt (fd, level, opt, val, len *) */
	case 366: { /* setsockopt (fd, level, opt, val, len) */
		/* SOL_SOCKET の SO_RCVTIMEO / SO_SNDTIMEO (20、21。i386 の _OLD) は 32 ビットの timeval */
		if (r[1] == 1 && (r[2] == 20 || r[2] == 21)) {
			struct ts64 tv;
			if (nr == 366) {
				if (r[4] < 8 || get_ts32(r[3], &tv) < 0)
					return -14;
				return call64(54, a[0], r[1], r[2], (i64)(uintptr_t)&tv, sizeof tv, 0);
			}
			u32 len64 = sizeof tv;
			i64 v = call64(55, a[0], r[1], r[2], (i64)(uintptr_t)&tv, (i64)(uintptr_t)&len64, 0);
			if (v < 0)
				return v;
			u32 l = 8;
			if (put_ts32(r[3], &tv) < 0 || uc_copy((void *)(uintptr_t)r[4], &l, 4) < 0)
				return -14;
			return 0;
		}
		/* SOL_SOCKET の SO_ATTACH_FILTER (26) と SO_ATTACH_REUSEPORT_CBPF (51) は struct sock_fprog (i386 は 8 バイト) */
		if (nr == 366 && r[1] == 1 && (r[2] == 26 || r[2] == 51)) {
			u32 s[2];
			if (r[4] < 8 || uc_copy(s, (void *)(uintptr_t)r[3], 8) < 0)
				return -14;
			struct {
				u16 len, pad[3];
				u64 filter;
			} f64 = {(u16)s[0], {0}, s[1]};
			return call64(54, a[0], r[1], r[2], (i64)(uintptr_t)&f64, sizeof f64, 0);
		}
		return call64(nr == 365 ? 55 : 54, a[0], r[1], r[2], r[3], r[4], 0);
	}
	case 370: /* sendmsg */
		return msg_call(1, a[0], r[1], a[2]);
	case 372: /* recvmsg */
		return msg_call(0, a[0], r[1], a[2]);
	case 311: /* set_robust_list (head, len)。i386 の struct robust_list_head は 12 バイト (futex.c がたどる) */
		if (r[1] != 12)
			return -22;
		lkr_cur->robust_head = r[0];
		return 0;
	case 312: { /* get_robust_list (pid, head *, len *): 自分のものだけ */
		if (r[0] && (i64)r[0] != lkr_cur->tid)
			return -1; /* EPERM */
		u32 hp = (u32)lkr_cur->robust_head, l = 12;
		if (uc_copy((void *)(uintptr_t)r[1], &hp, 4) < 0 || uc_copy((void *)(uintptr_t)r[2], &l, 4) < 0)
			return -14;
		return 0;
	}
	case 241: /* sched_setaffinity: cpumask はリトルエンディアンでバイト列が同じ */
		return call64(203, a[0], r[1], r[2], 0, 0, 0);
	case 242: /* sched_getaffinity */
		return call64(204, a[0], r[1], r[2], 0, 0, 0);
	case 104: /* setitimer (which, new, old): itimerval は timeval が 2 つ */
	case 105: { /* getitimer (which, cur) */
		struct ts64 nw[2], old[2];
		if (nr == 104 && r[1]) {
			if (get_ts32(r[1], &nw[0]) < 0 || get_ts32(r[1] + 8, &nw[1]) < 0)
				return -14;
		}
		u32 out = nr == 104 ? r[2] : r[1];
		i64 v = nr == 104 ? call64(38, a[0], r[1] ? (i64)(uintptr_t)nw : 0, out ? (i64)(uintptr_t)old : 0, 0, 0, 0)
				  : call64(36, a[0], (i64)(uintptr_t)old, 0, 0, 0, 0);
		if (v == 0 && out && (put_ts32(out, &old[0]) < 0 || put_ts32(out + 8, &old[1]) < 0))
			return -14;
		return v;
	}
	/* 64 ビットの値を 2 つのレジスタ (下位、上位) で渡すもの (Linux の sys_ia32_*) */
#define LOHI(lo, hi) ((i64)(((u64)(hi) << 32) | (u32)(lo)))
	case 193: /* truncate64 (path, 下位, 上位) */
		return call64(76, r[0], LOHI(r[1], r[2]), 0, 0, 0, 0);
	case 194: /* ftruncate64 */
		return call64(77, a[0], LOHI(r[1], r[2]), 0, 0, 0, 0);
	case 324: /* fallocate (fd, mode, off 下位, 上位, len 下位, 上位) */
		return call64(285, a[0], r[1], LOHI(r[2], r[3]), LOHI(r[4], r[5]), 0, 0);
	case 250: /* fadvise64 (fd, off 下位, 上位, len (32 ビット), advice) */
		return call64(221, a[0], LOHI(r[1], r[2]), r[3], r[4], 0, 0);
	case 272: /* fadvise64_64 (fd, off 下位, 上位, len 下位, 上位, advice) */
		return call64(221, a[0], LOHI(r[1], r[2]), LOHI(r[3], r[4]), r[5], 0, 0);
	case 225: /* readahead (fd, off 下位, 上位, count) */
		return call64(187, a[0], LOHI(r[1], r[2]), r[3], 0, 0, 0);
	case 314: /* sync_file_range (fd, off 下位, 上位, n 下位, 上位, flags) */
		return call64(277, a[0], LOHI(r[1], r[2]), LOHI(r[3], r[4]), r[5], 0, 0);
	case 91: { /* munmap */
		/*
		 * bionic の _exit_with_stack_teardown は自分のスタックを munmap してから exit する。int $0x80 の例外の記録 (この
		 * syscall の CONTEXT) はそのスタックの上にあるので、いま外すと戻れない。覚えておき、続く exit で外す (VEH の処理は
		 * 処理用のスタックで動く)
		 */
		u64 cp = (u64)(uintptr_t)lkr_cur->ctx;
		if (cp >= r[0] && cp < (u64)r[0] + r[1]) {
			lkr_cur->ia32_unmap_at = r[0];
			lkr_cur->ia32_unmap_len = r[1];
			return 0;
		}
		return call64(11, r[0], r[1], 0, 0, 0, 0);
	}
	case 1: /* exit */
		if (lkr_cur->ia32_unmap_len) {
			call64(11, (i64)lkr_cur->ia32_unmap_at, (i64)lkr_cur->ia32_unmap_len, 0, 0, 0, 0);
			lkr_cur->ia32_unmap_len = 0;
		}
		return call64(60, a[0], 0, 0, 0, 0, 0);
	/* シグナル: compat の入口があったので表から外れていたもの (sigset はどちらも 8 バイト) */
	case 176: /* rt_sigpending */
		return call64(127, r[0], r[1], 0, 0, 0, 0);
	case 179: /* rt_sigsuspend */
		return call64(130, r[0], r[1], 0, 0, 0, 0);
	case 321: /* signalfd */
		return call64(282, a[0], r[1], r[2], 0, 0, 0);
	case 327: /* signalfd4 */
		return call64(289, a[0], r[1], r[2], r[3], 0, 0);
	case 126: { /* sigprocmask (how, old_sigset_t *, old_sigset_t *): 32 ビットのマスク */
		u64 set = 0, old = 0;
		if (r[1]) {
			u32 m;
			if (uc_copy(&m, (void *)(uintptr_t)r[1], 4) < 0)
				return -14;
			set = m;
			/* 上位 32 ビットは今のまま (SIG_SETMASK でも) */
			if (r[0] == 2) {
				u64 cur = 0;
				call64(14, 0, 0, (i64)(uintptr_t)&cur, 8, 0, 0);
				set |= cur & ~0xffffffffull;
			}
		}
		i64 v = call64(14, r[0], r[1] ? (i64)(uintptr_t)&set : 0, (i64)(uintptr_t)&old, 8, 0, 0);
		if (v == 0 && r[2]) {
			u32 o = (u32)old;
			if (uc_copy((void *)(uintptr_t)r[2], &o, 4) < 0)
				return -14;
		}
		return v;
	}
	case 73: { /* sigpending (old_sigset_t *) */
		u64 s = 0;
		i64 v = call64(127, (i64)(uintptr_t)&s, 8, 0, 0, 0, 0);
		u32 o = (u32)s;
		if (v == 0 && uc_copy((void *)(uintptr_t)r[0], &o, 4) < 0)
			return -14;
		return v;
	}
	case 72: { /* sigsuspend (0, 0, old_sigset_t mask) */
		u64 cur = 0, m;
		call64(14, 0, 0, (i64)(uintptr_t)&cur, 8, 0, 0);
		m = (cur & ~0xffffffffull) | r[2];
		return call64(130, (i64)(uintptr_t)&m, 8, 0, 0, 0, 0);
	}
	/* 時刻の構造体が 32 ビットのもの */
	case 325:   /* timerfd_settime (fd, flags, new, old) */
	case 260: { /* timer_settime (id, flags, new, old) */
		struct ts64 nw[2], old[2];
		if (get_its32(r[2], nw) < 0)
			return -14;
		i64 v = call64(nr == 325 ? 286 : 223, a[0], r[1], (i64)(uintptr_t)nw, r[3] ? (i64)(uintptr_t)old : 0, 0, 0);
		if (v == 0 && r[3] && put_its32(r[3], old) < 0)
			return -14;
		return v;
	}
	case 326:   /* timerfd_gettime */
	case 261: { /* timer_gettime */
		struct ts64 cur[2];
		i64 v = call64(nr == 326 ? 287 : 224, a[0], (i64)(uintptr_t)cur, 0, 0, 0, 0);
		if (v == 0 && put_its32(r[1], cur) < 0)
			return -14;
		return v;
	}
	case 259: { /* timer_create (clk, sigevent *, timer_t *) */
		u8 se[64];
		if (r[1] && get_sigevent32(r[1], se) < 0)
			return -14;
		int32_t id = 0;
		i64 v = call64(222, a[0], r[1] ? (i64)(uintptr_t)se : 0, (i64)(uintptr_t)&id, 0, 0, 0);
		if (v == 0 && uc_copy((void *)(uintptr_t)r[2], &id, 4) < 0)
			return -14;
		return v;
	}
	case 277: { /* mq_open (name, flags, mode, mq_attr *) */
		i64 at[8];
		if (r[3] && get_mqattr32(r[3], at) < 0)
			return -14;
		return call64(240, r[0], a[1], r[2], r[3] ? (i64)(uintptr_t)at : 0, 0, 0);
	}
	case 282: { /* mq_getsetattr (mqd, new, old) */
		i64 nw[8], old[8];
		if (r[1] && get_mqattr32(r[1], nw) < 0)
			return -14;
		i64 v = call64(245, a[0], r[1] ? (i64)(uintptr_t)nw : 0, r[2] ? (i64)(uintptr_t)old : 0, 0, 0, 0);
		if (v == 0 && r[2] && put_mqattr32(r[2], old) < 0)
			return -14;
		return v;
	}
	case 281: { /* mq_notify (mqd, sigevent *) */
		u8 se[64];
		if (r[1] && get_sigevent32(r[1], se) < 0)
			return -14;
		return call64(244, a[0], r[1] ? (i64)(uintptr_t)se : 0, 0, 0, 0, 0);
	}
	case 279:   /* mq_timedsend (mqd, msg, len, prio, timespec32 *) */
	case 280: { /* mq_timedreceive (mqd, msg, len, prio *, timespec32 *) */
		struct ts64 ts;
		i64 tp = ts_in(r[4], &ts);
		if (tp < 0)
			return tp;
		return call64(nr == 279 ? 242 : 243, a[0], r[1], r[2], r[3], tp, 0);
	}
	case 345: /* sendmmsg (fd, vec, vlen, flags) */
		return mmsg32(1, a[0], r[1], r[2], r[3], 0, 0);
	case 337: /* recvmmsg (fd, vec, vlen, flags, timespec32 *) */
	case 417: /* recvmmsg_time64 */
		return mmsg32(0, a[0], r[1], r[2], r[3], r[4], nr == 417);
	case 397: /* shmat */
		return shmat32(a[0], r[1], a[2]);
	case 117: /* ipc */
		return ipc32(r);
	case 394: /* semctl (直接の入口。union semun は値で) */
		return semctl32(a[0], a[1], r[2], r[3]);
	case 402: /* msgctl */
		return msgctl32(a[0], r[1], r[2]);
	case 400: /* msgsnd */
		return msgsnd32(a[0], r[1], r[2], a[3]);
	case 401: /* msgrcv */
		return msgrcv32(a[0], r[1], r[2], sx(r[3]), a[4]);
	case 396: /* shmctl */
		return shmctl32(a[0], r[1], r[2]);
	case 320: { /* utimensat (dirfd, path, timespec32[2], flags) */
		struct ts64 ts[2];
		if (r[2] && (get_ts32(r[2], &ts[0]) < 0 || get_ts32(r[2] + 8, &ts[1]) < 0))
			return -14;
		return call64(280, a[0], r[1], r[2] ? (i64)(uintptr_t)ts : 0, a[3], 0, 0);
	}
	case 271:   /* utimes (path, timeval32[2]) */
	case 299: { /* futimesat (dirfd, path, timeval32[2]) */
		u32 tp = nr == 271 ? r[1] : r[2];
		struct ts64 tv[2];
		if (tp && (get_ts32(tp, &tv[0]) < 0 || get_ts32(tp + 8, &tv[1]) < 0))
			return -14;
		if (nr == 271)
			return call64(235, r[0], tp ? (i64)(uintptr_t)tv : 0, 0, 0, 0, 0);
		return call64(261, a[0], r[1], tp ? (i64)(uintptr_t)tv : 0, 0, 0, 0);
	}
	case 30: { /* utime (path, {time32 actime, modtime}) */
		i64 ub[2];
		if (r[1]) {
			int32_t v[2];
			if (uc_copy(v, (void *)(uintptr_t)r[1], 8) < 0)
				return -14;
			ub[0] = v[0], ub[1] = v[1];
		}
		return call64(132, r[0], r[1] ? (i64)(uintptr_t)ub : 0, 0, 0, 0, 0);
	}
	case 378: /* preadv2 (fd, iov, cnt, 下位, 上位, flags) */
		return iov_call(327, r[0], r[1], r[2], (i64)(((u64)r[4] << 32) | r[3]), sx(r[5]), 0);
	case 379: /* pwritev2 */
		return iov_call(328, r[0], r[1], r[2], (i64)(((u64)r[4] << 32) | r[3]), sx(r[5]), 0);
	case 141: { /* getdents (古い linux_dirent: ino と off が 4 バイト、d_type は名前の後ろ) */
		u32 cnt = r[2] > 65536 ? 65536 : r[2];
		u8 *b64 = malloc(cnt), *b32 = malloc(cnt);
		i64 v = -12;
		if (b64 && b32) {
			/* 64 の形は 1 件が 32 の形より 4 バイト大きいので、cnt の分を読めば必ず収まる */
			v = call64(217, a[0], (i64)(uintptr_t)b64, cnt, 0, 0, 0);
			u32 o = 0;
			for (i64 i = 0; v > 0 && i < v;) {
				u64 ino;
				i64 off;
				u16 rl;
				memcpy(&ino, b64 + i, 8), memcpy(&off, b64 + i + 8, 8), memcpy(&rl, b64 + i + 16, 2);
				u8 ty = b64[i + 18];
				const char *nm = (const char *)b64 + i + 19;
				size_t nl = strnlen(nm, rl - 19);
				u16 r32 = (u16)((10 + nl + 2 + 3) & ~3u);
				if (ino > 0xffffffffull) {
					v = -75; /* EOVERFLOW */
					break;
				}
				u32 i32 = (u32)ino, o32 = (u32)off;
				memcpy(b32 + o, &i32, 4), memcpy(b32 + o + 4, &o32, 4), memcpy(b32 + o + 8, &r32, 2);
				memcpy(b32 + o + 10, nm, nl);
				memset(b32 + o + 10 + nl, 0, r32 - 10 - nl);
				b32[o + r32 - 1] = ty;
				o += r32;
				i += rl;
			}
			if (v > 0) {
				v = o;
				if (uc_copy((void *)(uintptr_t)r[1], b32, o) < 0)
					v = -14;
			}
		}
		free(b64);
		free(b32);
		return v;
	}
	/* このカーネルは compat の入口を持たず、中で in_compat_syscall を見て iovec の形を直すもの */
	case 316: /* vmsplice (fd, iov, nr, flags) */
		return iov_call(278, r[0], r[1], r[2], r[3], 0, 0);
	case 347: /* process_vm_readv */
		return pvm32(310, a[0], r[1], r[2], r[3], r[4], r[5]);
	case 348: /* process_vm_writev */
		return pvm32(311, a[0], r[1], r[2], r[3], r[4], r[5]);
	case 163: /* mremap */
		return mremap32(r[0], r[1], r[2], r[3], r[4]);
	case 92: /* truncate (path, off_t は符号付きの 32 ビット) */
		return call64(76, r[0], (i64)(int32_t)r[1], 0, 0, 0, 0);
	case 93: /* ftruncate */
		return call64(77, a[0], (i64)(int32_t)r[1], 0, 0, 0, 0);
	case 187: { /* sendfile (out, in, off_t *、count): 位置は 32 ビット */
		i64 off = 0;
		if (r[2]) {
			int32_t o;
			if (uc_copy(&o, (void *)(uintptr_t)r[2], 4) < 0)
				return -14;
			off = o;
		}
		i64 v = call64(40, a[0], a[1], r[2] ? (i64)(uintptr_t)&off : 0, r[3], 0, 0);
		if (r[2] && v >= 0) {
			int32_t o = (int32_t)off;
			if (uc_copy((void *)(uintptr_t)r[2], &o, 4) < 0)
				return -14;
		}
		return v;
	}
	case 99: /* statfs */
		return statfs32(137, r[0], r[1]);
	case 100: /* fstatfs */
		return statfs32(138, a[0], r[1]);
	case 82: { /* select (古い形: struct sel_arg_struct *) */
		u32 sa[6];
		if (uc_copy(sa, (void *)(uintptr_t)r[0], 20) < 0)
			return -14;
		return select32(sa);
	}
	case 106: /* stat */
		return oldstat32(-100, r[0], r[1], 0);
	case 107: /* lstat */
		return oldstat32(-100, r[0], r[1], 0x100);
	case 108: /* fstat */
		return oldstat32(a[0], (i64)(uintptr_t) "", r[1], 0x1000);
	case 339: /* fanotify_mark (fd, flags, mask の下位、上位, dirfd, path) */
		return call64(301, a[0], r[1], LOHI(r[2], r[3]), a[4], r[5], 0);
	case 288: /* keyctl: 主な命令は形が同じ */
		return call64(250, a[0], a[1], a[2], a[3], a[4], 0);
	case 342: /* open_by_handle_at */
		return call64(304, a[0], r[1], a[2], 0, 0, 0);
	case 441: /* epoll_pwait2 (timespec は 64 ビット) */
		return call64(441, a[0], r[1], a[2], r[3], r[4], r[5]);
	case 384: /* arch_prctl: i386 の ARCH_* は扱わない */
		return -22;
	case 172:   /* prctl: PR_SET_SECCOMP (22) の SECCOMP_MODE_FILTER (2) は struct sock_fprog */
	case 354: { /* seccomp: SECCOMP_SET_MODE_FILTER (1) も */
		int filt = nr == 172 ? (r[0] == 22 && r[1] == 2) : r[0] == 1;
		u32 fp = nr == 172 ? r[2] : r[2];
		if (!filt || !fp)
			return call64(nr == 172 ? 157 : 317, a[0], a[1], a[2], a[3], a[4], 0);
		/* i386 の sock_fprog は {u16 len; u32 filter} (8 バイト)、x86-64 は {u16 len; u64 filter} (16 バイト) */
		u32 s[2];
		if (uc_copy(s, (void *)(uintptr_t)fp, 8) < 0)
			return -14;
		struct {
			u16 len, pad[3];
			u64 filter;
		} f64 = {(u16)s[0], {0}, s[1]};
		if (nr == 172)
			return call64(157, 22, 2, (i64)(uintptr_t)&f64, 0, 0, 0);
		return call64(317, 1, r[1], (i64)(uintptr_t)&f64, 0, 0, 0);
	}
	case 136: /* personality */
		return call64(135, r[0], 0, 0, 0, 0, 0);
	case 102: /* socketcall */
		return socketcall32(r[0], r[1]);
	case 178: /* rt_sigqueueinfo (pid, sig, info) */
	case 335: { /* rt_tgsigqueueinfo (tgid, tid, sig, info) */
		u8 s[128], o[128];
		u32 ip = nr == 178 ? r[2] : r[3];
		if (uc_copy(s, (void *)(uintptr_t)ip, sizeof s) < 0)
			return -14;
		siginfo_from32(s, o);
		if (nr == 178)
			return call64(129, a[0], a[1], (i64)(uintptr_t)o, 0, 0, 0);
		return call64(297, a[0], a[1], a[2], (i64)(uintptr_t)o, 0, 0);
	}
	case 435: /* clone3 */
		return clone3_32(r[0], r[1]);
	case 120: { /* clone (flags, newsp, ptid, tls, ctid)。x86-64 は (flags, newsp, ptid, ctid, tls) */
		u64 tls = 0;
		lkr_cur->ia32_settls_idx = -1;
		if (r[0] & 0x80000 /* CLONE_SETTLS */) {
			u32 d[4];
			if (uc_copy(d, (void *)(uintptr_t)r[3], sizeof d) < 0)
				return -14;
			/* glibc は mov %gs,%eax で読んだセレクタ >> 3 を枠にする。%gs は本当には入れていない (Windows の 0x2b が
			 * 見える) ので、範囲の外なら今の %gs の枠とみなす */
			int idx = (int)d[0] - 12;
			if (d[0] == 0xffffffffu || idx < 0 || idx > 2)
				idx = lkr_cur->ia32_gs_idx;
			lkr_cur->ia32_settls_idx = idx;
			tls = d[1];
		}
		return call64(56, r[0], r[1], r[2], r[4], (i64)tls, 0);
	}
	case 2: /* fork */
		return call64(57, 0, 0, 0, 0, 0, 0);
	case 190: /* vfork */
		return call64(58, 0, 0, 0, 0, 0, 0);
	case 174: { /* rt_sigaction: struct sigaction (handler、flags、restorer が 4 バイト、mask が 8 バイト) */
		u64 nw[4], old[4];
		if (r[1]) {
			u32 s[5];
			if (uc_copy(s, (void *)(uintptr_t)r[1], sizeof s) < 0)
				return -14;
			nw[0] = s[0], nw[1] = s[1], nw[2] = s[2];
			memcpy(&nw[3], &s[3], 8);
		}
		i64 v = call64(13, a[0], r[1] ? (i64)(uintptr_t)nw : 0, r[2] ? (i64)(uintptr_t)old : 0, r[3], 0, 0);
		if (v == 0 && r[2]) {
			u32 s[5] = {(u32)old[0], (u32)old[1], (u32)old[2]};
			memcpy(&s[3], &old[3], 8);
			if (uc_copy((void *)(uintptr_t)r[2], s, sizeof s) < 0)
				return -14;
		}
		return v;
	}
	case 175: /* rt_sigprocmask: sigset はどちらも 8 バイト */
		return call64(14, a[0], r[1], r[2], r[3], 0, 0);
	case 186: { /* sigaltstack: stack_t (sp、flags、size が 4 バイトずつ) */
		struct {
			u64 sp;
			int32_t flags, pad;
			u64 size;
		} nw, old;
		if (r[0]) {
			u32 s[3];
			if (uc_copy(s, (void *)(uintptr_t)r[0], sizeof s) < 0)
				return -14;
			nw.sp = s[0], nw.flags = (int32_t)s[1], nw.size = s[2];
		}
		i64 v = call64(131, r[0] ? (i64)(uintptr_t)&nw : 0, r[1] ? (i64)(uintptr_t)&old : 0, 0, 0, 0, 0);
		if (v == 0 && r[1]) {
			u32 s[3] = {(u32)old.sp, (u32)old.flags, (u32)old.size};
			if (uc_copy((void *)(uintptr_t)r[1], s, sizeof s) < 0)
				return -14;
		}
		return v;
	}
	case 177: { /* rt_sigtimedwait (set、info、timeout、sigsetsize) */
		u8 si[128];
		struct ts64 ts;
		i64 tp = ts_in(r[2], &ts);
		if (tp < 0)
			return tp;
		i64 v = call64(128, r[0], r[1] ? (i64)(uintptr_t)si : 0, tp, r[3], 0, 0);
		if (v > 0 && r[1]) {
			u8 o[128];
			sig_siginfo_to32(si, o);
			if (uc_copy((void *)(uintptr_t)r[1], o, sizeof o) < 0)
				return -14;
		}
		return v;
	}
	case 421: { /* rt_sigtimedwait_time64 */
		u8 si[128];
		i64 v = call64(128, r[0], r[1] ? (i64)(uintptr_t)si : 0, r[2], r[3], 0, 0);
		if (v > 0 && r[1]) {
			u8 o[128];
			sig_siginfo_to32(si, o);
			if (uc_copy((void *)(uintptr_t)r[1], o, sizeof o) < 0)
				return -14;
		}
		return v;
	}
	}
	if (nr < SYS32_MAX && sys32_x64[nr])
		return sys_call(sys32_x64[nr] - 1u, a);
	log_enosys(nr);
	return -38;
}

/*
 * syscall を 1 つ。seccomp のフィルタは i386 の番号と arch (AUDIT_ARCH_I386) で、ここで 1 回だけ確かめる (Linux が
 * 32 ビットのプロセスに見せる形。中で呼ぶ x86-64 の syscall は sys.c が確かめない)。引数はゼロ拡張
 */
/* 32 ビットの Vulkan のブリッジ (vk32.c) が vkMapMemory のコピーを置く、4GB より下の無名の写像 */
u32 ia32_mmap_anon(u32 len)
{
	/* MAP_POPULATE: 遅延コミット (予約だけ) にしない。ドライバーに取り込ませるメモリーは、コミットしてないと
	 * vkGetMemoryHostPointerPropertiesEXT が断る (OpenExistingHeapFromAddress1) */
	i64 r = mmap32(0, len, 3 /* PROT_READ | PROT_WRITE */, 0x8022 /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE */, (u32)-1, 0);
	return r < 0 ? 0 : (u32)r;
}

void ia32_munmap_anon(u32 addr, u32 len)
{
	call64(11, addr, len, 0, 0, 0, 0);
}

/* yadokari だけの syscall: 32 ビットの Vulkan のブリッジ (tools/vk32/icd.c、vk32.c)。Linux の番号と重ならない所 */
#define VK32_NR 0x7ff0

static i64 sys32_entry(u32 nr, const u32 *r)
{
	/* seccomp のフィルタ (Android のアプリのもの) は知らない番号を落とすので、その前に。ydkproc の中の seccomp は守りではない */
	if (nr == VK32_NR)
		return vk32_syscall(r[0], r[1], r[2]);
	if (__builtin_expect(__atomic_load_n(&lkr_cur->sc_mode, __ATOMIC_RELAXED) != 0, 0)) {
		i64 a[6] = {r[0], r[1], r[2], r[3], r[4], r[5]}, sr;
		if (sc_check(nr, a, &sr))
			return sr;
	}
	return sys32(nr, r);
}

/*
 * 速い経路 (lkr_ia32_fast_entry) から: regs は eax ebx ecx edx esi edi ebp、印、eflags、互換モードのスタック。CONTEXT が
 * 要るもの (clone、fork、execve、sigreturn) と、いま配るシグナルがあるときは遅い道 (int $0x80) でやり直させる。
 * 中断されたもの (ERESTART*) も、まだ何もしていないので遅い道でやり直す (シグナルを配り、やり直しを決める)
 */
void ia32_fast_syscall(u64 *regs)
{
	u32 nr = (u32)regs[0];
	switch (nr) {
	case 2: case 11: case 119: case 120: case 173: case 190: case 358: case 435:
		regs[7] = 1;
		return;
	}
	if (sig_actionable()) {
		regs[7] = 1;
		return;
	}
	u32 r[6] = {(u32)regs[1], (u32)regs[2], (u32)regs[3], (u32)regs[4], (u32)regs[5], (u32)regs[6]};
	struct lthread *t = lkr_cur;
	t->sys_rsp = (u32)regs[9];
	mem_stack_check(t, t->sys_rsp);
	t->sys_ip = (u32)sysinfo_page + 6;
	t->ctx = NULL;
	if (lkr_verbose >= 2)
		lkr_log("i386: syscall %u (%s) (0x%x, 0x%x, 0x%x, 0x%x, 0x%x, 0x%x) (ファストパス)", nr,
			nr < SYS32_MAX && sys32_name[nr] ? sys32_name[nr] : "?", r[0], r[1], r[2], r[3], r[4], r[5]);
	t->fast_nr = nr;
	i64 v = sys32_entry(nr, r);
	if (lkr_verbose >= 2)
		lkr_log("  = %lld", (long long)v);
	u64 fs = trap_get_fsbase();
	if (fs)
		__asm__ volatile("wrfsbase %0" : : "r"(fs) : "memory");
	regs[0] = (u32)v;
	/* 中断されたもの (ERESTART*) と、配るシグナルがあるときは、int3 で VEH に入って syscall から戻るところとして
	 * 配る (やり直すなら遅い道の int $0x80 から。sigsuspend などをここでやり直すと、もう一度待ってしまう) */
	regs[7] = sig_is_restart(v) || sig_actionable() ? 2 : 0;
}

int ia32_trap(CONTEXT *c, EXCEPTION_RECORD *er)
{
	if (c->SegCs != 0x23 || er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
		return 0;
	u8 op[2];
	if (uc_copy(op, (void *)(uintptr_t)(u32)c->Rip, 2) < 0 || op[0] != 0xcd || op[1] != 0x80)
		return 0;
	u32 r[6] = {(u32)c->Rbx, (u32)c->Rcx, (u32)c->Rdx, (u32)c->Rsi, (u32)c->Rdi, (u32)c->Rbp};
	u32 nr = (u32)c->Rax;
	struct lthread *t = lkr_cur;
	t->sys_rsp = (u32)c->Rsp;
	mem_stack_check(t, t->sys_rsp);
	t->sys_ip = (u32)c->Rip + 2;
	if (lkr_verbose >= 2)
		lkr_log("i386: syscall %u (%s) (0x%x, 0x%x, 0x%x, 0x%x, 0x%x, 0x%x)", nr,
			nr < SYS32_MAX && sys32_name[nr] ? sys32_name[nr] : "?", r[0], r[1], r[2], r[3], r[4], r[5]);
	if (nr == 173 || nr == 119) {
		/* rt_sigreturn / sigreturn: フレームに積んだ状態に戻す (eip も eax もフレームの値) */
		if (nr == 173)
			sig_sigreturn32(c);
		else
			sig_sigreturn32_old(c);
		return 1;
	}
	/*
	 * 子が親と同じスタックで動く vfork (vfork、スタックの指定の無い CLONE_VM | CLONE_VFORK): 親の例外の記録 (この CONTEXT)
	 * と Windows の例外の配送のフレームは Linux のスタックの esp より下にあり、子がそこを使って上書きする。文脈を処理用の
	 * スタックに写しておき、子が終わった後は VEH から戻らずに、写しから直接続ける
	 */
	int shared_vfork = nr == 190 || (nr == 120 && (r[0] & 0x4100) == 0x4100 && !r[1]);
	if (shared_vfork) {
		CONTEXT save = *c;
		/* XSTATE の続きは CONTEXT の外にあるので写さない (x87 / SSE は FltSave にある) */
		save.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_SEGMENTS | CONTEXT_FLOATING_POINT;
		t->ctx = &save;
		i64 v = sys32_entry(nr, r);
		t->ctx = NULL;
		save.Rax = (u32)v;
		save.Rip = (u32)save.Rip + 2;
		sig_deliver(&save, 1, nr);
		if (save.SegCs == 0x23)
			ia32_fix_resume(&save);
		t->veh_depth = 0; /* VEH の入れ子を抜ける (trap.c の veh_counted が数えている) */
		RtlRestoreContext(&save, NULL);
	}
	t->ctx = c; /* clone が子の文脈を作るのに使う */
	i64 v = sys32_entry(nr, r);
	t->ctx = NULL;
	if (lkr_verbose >= 2)
		lkr_log("  = %lld", (long long)v);
	/* 中断された syscall のやり直し (sig_deliver) は rax を見るので、64 ビットに広げた値を入れておく。互換モードに
	 * 戻れば上位は見えない */
	c->Rax = (u64)v;
	c->Rip = (u32)c->Rip + 2;
	sig_deliver(c, 1, nr);
	return 1;
}
