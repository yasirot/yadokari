/*
 * RtlCloneUserProcess (fork) が子のコミットに何を数えるかと、placeholder の扱いを確かめる (sys.c の seg_view、
 * ph.c の ph_reserve_split)。各場面で 128MB を用意して fork し、子の PrivateUsage を見る (システムのコミットの
 * 増えはほかのプロセスで揺れるので目安)。
 *   x86_64-w64-mingw32-gcc -O1 -D_WIN32_WINNT=0x0A00 -o clonecommit.exe clonecommit.c -lpsapi
 * 2026-12-01、Windows 11 26300 の結果:
 * - 私有のメモリは保護にかかわらず子に数える: PAGE_READONLY も PAGE_EXECUTE_READ も子が 128.8MB (予約だけは 0.5MB)
 * - 区画のビューは、読むだけ / 実行なら子に数えない (0.8MB)。PAGE_EXECUTE_WRITECOPY にすると、親も子もビュー全体を
 *   数える (128MB)。16 ページ書いてから PAGE_EXECUTE_READ に戻すと、書いたページの分だけになる (子 0.9MB)
 * - placeholder の中に MapViewOfFile3 で置いたビューも同じで、fork の子にそのまま写る。子でも placeholder を分けたり
 *   ビューに置き換えたりでき、placeholder から置き換えた私有の予約は子でも途中を placeholder に戻せる
 * - placeholder に置くビューは、ファイルの位置も番地も 4KB 境界でよい (位置 0x1000 を 64KB 境界でない番地に置けた)
 * - ふつうの VirtualAlloc の予約は placeholder に戻せない (ERROR_INVALID_ADDRESS)。placeholder から置き換えた予約は、
 *   ふつうの予約と同じにコミット、確保を解く、大きさ 0 の解放ができ、途中だけを placeholder に戻せる (前と後ろは
 *   別の割り当てになる)
 */
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef LONG NTSTATUS;
typedef struct {
	HANDLE UniqueProcess;
	HANDLE UniqueThread;
} CLIENT_ID_;
typedef struct {
	ULONG Length;
	HANDLE Process;
	HANDLE Thread;
	CLIENT_ID_ ClientId;
	BYTE ImageInformation[0x40];
} RTL_USER_PROCESS_INFORMATION_;
typedef NTSTATUS(NTAPI *RtlCloneUserProcess_t)(ULONG, PVOID, PVOID, HANDLE, RTL_USER_PROCESS_INFORMATION_ *);
#define CLONE_INHERIT_HANDLES 0x2
#define STATUS_PROCESS_CLONED 0x129

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static VirtualAlloc2_t VA2;
static MapViewOfFile3_t MV3;
static UnmapViewOfFile2_t UV2;
static RtlCloneUserProcess_t pClone;

#define SZ (128ull << 20)

struct shared {
	volatile LONG ready;
	volatile LONG nchk;
	struct {
		u_int64 addr;
		DWORD state, type, prot;
		u_int64 base, size;
		int byte;
	} chk[16];
};
static struct shared *sh;
static HANDLE go_ev;
static u_int64 chk_addr[16];
static int nchk_addr;
static void (*child_op)(void);
static unsigned char *g_ph, *g_rp, *g_pv;
static HANDLE g_ro;
static volatile LONG *g_res;

/* 子で: 受け継いだ placeholder (g_ph) にビューを置けるか、受け継いだ置き換えた予約 (g_rp) の一部を placeholder に戻せるか */
static void child_ph_ops(void)
{
	LONG *res = (LONG *)((char *)sh + 2048);
	res[0] = VirtualFree(g_ph, 0x10000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ? 1 : -(LONG)GetLastError();
	void *v = MV3(g_ro, GetCurrentProcess(), g_ph, 0, 0x10000, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0);
	res[1] = v ? 1 : -(LONG)GetLastError();
	res[2] = v ? *(volatile unsigned char *)v : -1;
	res[3] = VirtualFree(g_rp + 0x10000, 0x10000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ? 1 : -(LONG)GetLastError();
	void *w = MV3(g_ro, GetCurrentProcess(), g_rp + 0x10000, 0x2000, 0x10000, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0);
	res[4] = w ? 1 : -(LONG)GetLastError();
	res[5] = w ? *(volatile unsigned char *)w : -1;
	void *c = VirtualAlloc(g_rp + 0x30000, 0x1000, MEM_COMMIT, PAGE_READWRITE);
	res[6] = c ? 1 : -(LONG)GetLastError();
	/* 親が置き換えた予約の途中に置いたビュー (g_pv) を、子で placeholder に戻して私有の予約にする */
	res[7] = UV2(GetCurrentProcess(), g_pv, MEM_PRESERVE_PLACEHOLDER) ? 1 : -(LONG)GetLastError();
	void *d = VA2(GetCurrentProcess(), g_pv, 0x7000, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
	res[8] = d ? 1 : -(LONG)GetLastError();
	void *e = VirtualAlloc(g_pv, 0x7000, MEM_COMMIT, PAGE_READWRITE);
	res[9] = e ? 1 : -(LONG)GetLastError();
}

static u_int64 commit_total(void)
{
	PERFORMANCE_INFORMATION pi = {sizeof pi};
	GetPerformanceInfo(&pi, sizeof pi);
	return (u_int64)pi.CommitTotal * pi.PageSize;
}

static u_int64 priv_usage(HANDLE h)
{
	PROCESS_MEMORY_COUNTERS_EX pm = {sizeof pm};
	GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
	return pm.PrivateUsage;
}

#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif
#define MB(x) ((double)(long long)(x) / (1 << 20))

/* 子: 調べる番地の状態を書いて、親の合図を待って終わる */
static void child(void)
{
	sh->nchk = nchk_addr;
	for (int i = 0; i < nchk_addr; i++) {
		MEMORY_BASIC_INFORMATION mi = {0};
		VirtualQuery((void *)chk_addr[i], &mi, sizeof mi);
		sh->chk[i].addr = chk_addr[i];
		sh->chk[i].state = mi.State;
		sh->chk[i].type = mi.Type;
		sh->chk[i].prot = mi.Protect;
		sh->chk[i].base = (u_int64)mi.AllocationBase;
		sh->chk[i].size = mi.RegionSize;
		sh->chk[i].byte = -1;
		if (mi.State == MEM_COMMIT && mi.Protect != PAGE_NOACCESS && !(mi.Protect & PAGE_GUARD))
			sh->chk[i].byte = *(volatile unsigned char *)chk_addr[i];
	}
	if (child_op)
		child_op();
	sh->ready = 1;
	WaitForSingleObject(go_ev, 10000);
	TerminateProcess(GetCurrentProcess(), 0);
}

/* fork して子のコミットを測る */
static void do_fork(const char *name)
{
	memset(sh, 0, sizeof *sh);
	ResetEvent(go_ev);
	u_int64 c0 = commit_total();
	RTL_USER_PROCESS_INFORMATION_ pi = {sizeof pi};
	NTSTATUS st = pClone(CLONE_INHERIT_HANDLES, NULL, NULL, NULL, &pi);
	if (st == STATUS_PROCESS_CLONED)
		child();
	if (st) {
		printf("%-40s clone 失敗 0x%lx\n", name, (unsigned long)st);
		return;
	}
	for (int i = 0; i < 1000 && !sh->ready; i++)
		Sleep(5);
	u_int64 c1 = commit_total();
	u_int64 pu = priv_usage(pi.Process);
	printf("%-40s 子の PrivateUsage %8.1f MB、システムのコミット +%8.1f MB\n", name, MB(pu), MB(c1 - c0));
	for (int i = 0; i < sh->nchk; i++)
		printf("    子の 0x%llx: state %lx type %lx prot %lx base 0x%llx size 0x%llx byte %d\n",
		       (unsigned long long)sh->chk[i].addr, sh->chk[i].state, sh->chk[i].type, sh->chk[i].prot,
		       (unsigned long long)sh->chk[i].base, (unsigned long long)sh->chk[i].size, sh->chk[i].byte);
	SetEvent(go_ev);
	WaitForSingleObject(pi.Process, 10000);
	CloseHandle(pi.Process);
	CloseHandle(pi.Thread);
	nchk_addr = 0;
}

static void note(const char *what, u_int64 c0, u_int64 p0)
{
	printf("  %-50s 親の PrivateUsage %+8.1f MB、システム %+8.1f MB\n", what,
	       MB((long long)(priv_usage(GetCurrentProcess()) - p0)), MB((long long)(commit_total() - c0)));
}

/* 中身を入れた区画と、読むだけのハンドル */
static HANDLE mk_section(u_int64 size, HANDLE *ro)
{
	HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL);
	unsigned char *p = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0);
	for (u_int64 i = 0; i < size; i += 4096)
		p[i] = (unsigned char)(1 + (i >> 12));
	UnmapViewOfFile(p);
	DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), ro, SECTION_MAP_READ | SECTION_MAP_EXECUTE | SECTION_QUERY,
			TRUE, 0);
	SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
	return h;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	VA2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	MV3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	UV2 = (UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	pClone = (RtlCloneUserProcess_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE shm = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, 4096, NULL);
	sh = MapViewOfFile(shm, FILE_MAP_ALL_ACCESS, 0, 0, 4096);
	go_ev = CreateEventA(&sa, TRUE, FALSE, NULL);
	DWORD old;

	do_fork("S0 何もなし");

	/* S1: 私有の読むだけ */
	{
		u_int64 c0 = commit_total(), p0 = priv_usage(GetCurrentProcess());
		unsigned char *p = VirtualAlloc(NULL, SZ, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		for (u_int64 i = 0; i < SZ; i += 4096)
			p[i] = 7;
		VirtualProtect(p, SZ, PAGE_READONLY, &old);
		note("S1 私有 128MB を確保して読むだけに", c0, p0);
		chk_addr[nchk_addr++] = (u_int64)p;
		do_fork("S1 私有 128MB PAGE_READONLY");
		VirtualProtect(p, SZ, PAGE_EXECUTE_READ, &old);
		chk_addr[nchk_addr++] = (u_int64)p;
		do_fork("S1b 私有 128MB PAGE_EXECUTE_READ");
		VirtualFree(p, 0, MEM_RELEASE);
	}
	/* S2: 私有の予約だけ */
	{
		void *p = VirtualAlloc(NULL, SZ, MEM_RESERVE, PAGE_NOACCESS);
		chk_addr[nchk_addr++] = (u_int64)p;
		do_fork("S2 私有 128MB 予約だけ");
		VirtualFree(p, 0, MEM_RELEASE);
	}
	HANDLE ro, sec = mk_section(SZ, &ro);
	/* S3: 区画のビュー (読むだけ) */
	{
		u_int64 c0 = commit_total(), p0 = priv_usage(GetCurrentProcess());
		unsigned char *v = MapViewOfFileEx(ro, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, SZ, NULL);
		note("S3 ビューを読むだけで写す", c0, p0);
		VirtualProtect(v, SZ, PAGE_EXECUTE_READ, &old);
		note("S3 ビューを PAGE_EXECUTE_READ に", c0, p0);
		chk_addr[nchk_addr++] = (u_int64)v;
		do_fork("S3 ビュー 128MB PAGE_EXECUTE_READ");
		/* 書き込み時コピーにして 16 ページ書く */
		BOOL ok = VirtualProtect(v, SZ, PAGE_EXECUTE_WRITECOPY, &old);
		note(ok ? "S4 全体を PAGE_EXECUTE_WRITECOPY に" : "S4 WRITECOPY に失敗", c0, p0);
		for (int i = 0; i < 16; i++)
			v[(u_int64)i * (1 << 20)] = 0xcc;
		note("S4 16 ページ書いた", c0, p0);
		chk_addr[nchk_addr++] = (u_int64)v;
		chk_addr[nchk_addr++] = (u_int64)v + 4096;
		do_fork("S4 ビュー WRITECOPY のまま (16 ページ私有)");
		VirtualProtect(v, SZ, PAGE_EXECUTE_READ, &old);
		note("S5 PAGE_EXECUTE_READ に戻した", c0, p0);
		chk_addr[nchk_addr++] = (u_int64)v;
		chk_addr[nchk_addr++] = (u_int64)v + 4096;
		do_fork("S5 ビュー RX に戻した (16 ページ私有)");
		UnmapViewOfFile(v);
		note("S5 外した", c0, p0);
	}
	/* S6: placeholder の中のビュー */
	{
		u_int64 c0 = commit_total(), p0 = priv_usage(GetCurrentProcess());
		unsigned char *r = VA2(GetCurrentProcess(), NULL, SZ * 2, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		printf("S6 placeholder 0x%p\n", (void *)r);
		/* [0, SZ) と [SZ, 2SZ) に分ける */
		if (!VirtualFree(r, SZ, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
			printf("  分けられない %lu\n", GetLastError());
		unsigned char *v = MV3(ro, GetCurrentProcess(), r, 0, SZ, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READ, NULL, 0);
		printf("  MapViewOfFile3 = %p (err %lu)\n", (void *)v, v ? 0 : GetLastError());
		note("S6 placeholder にビュー", c0, p0);
		chk_addr[nchk_addr++] = (u_int64)r;
		chk_addr[nchk_addr++] = (u_int64)r + SZ;
		do_fork("S6 placeholder の中のビュー RX + placeholder");
		/* 書き込み時コピーで 16 ページ書いて戻す */
		if (!VirtualProtect(v, SZ, PAGE_EXECUTE_WRITECOPY, &old))
			printf("  WRITECOPY に失敗 %lu\n", GetLastError());
		for (int i = 0; i < 16; i++)
			v[(u_int64)i * (1 << 20)] = 0xcc;
		VirtualProtect(v, SZ, PAGE_EXECUTE_READ, &old);
		note("S6b 16 ページ書いて RX に戻した", c0, p0);
		chk_addr[nchk_addr++] = (u_int64)r;
		chk_addr[nchk_addr++] = (u_int64)r + 4096;
		do_fork("S6b placeholder の中のビュー (16 ページ私有)");
		/* 後ろの placeholder を私有の確保に置き換えて 1MB コミット */
		unsigned char *q = VA2(GetCurrentProcess(), r + SZ, SZ, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		printf("  置き換え = %p (err %lu)\n", (void *)q, q ? 0 : GetLastError());
		VirtualAlloc(q, 1 << 20, MEM_COMMIT, PAGE_READWRITE);
		q[0] = 9;
		chk_addr[nchk_addr++] = (u_int64)r;
		chk_addr[nchk_addr++] = (u_int64)q;
		chk_addr[nchk_addr++] = (u_int64)q + (1 << 20);
		do_fork("S6c ビュー + 置き換えた私有の確保");
		/* 片付け */
		VirtualFree(q, SZ, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		UV2(GetCurrentProcess(), v, MEM_PRESERVE_PLACEHOLDER);
		VirtualFree(r, SZ * 2, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
		VirtualFree(r, 0, MEM_RELEASE);
		note("S6 片付けた", c0, p0);
	}
	/* S7: 4KB 単位のファイルの位置と番地 */
	{
		unsigned char *r = VA2(GetCurrentProcess(), NULL, 1 << 20, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		VirtualFree(r, 0x3000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);   /* [0, 3000) */
		VirtualFree(r + 0x3000, 0x5000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER); /* [3000, 8000) */
		unsigned char *v = MV3(ro, GetCurrentProcess(), r + 0x3000, 0x1000, 0x5000, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0);
		printf("S7 位置 0x1000 を 0x%p+0x3000 に: %p (err %lu)", (void *)r, (void *)v, v ? 0 : GetLastError());
		if (v)
			printf(" 中身 %d (期待 2)", v[0]);
		printf("\n");
		if (v)
			UV2(GetCurrentProcess(), v, MEM_PRESERVE_PLACEHOLDER);
		VirtualFree(r, 1 << 20, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
		VirtualFree(r, 0, MEM_RELEASE);
	}
	/* S9: 子で placeholder を使えるか */
	{
		g_ro = ro;
		g_ph = VA2(GetCurrentProcess(), NULL, 1 << 20, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		unsigned char *r = VA2(GetCurrentProcess(), NULL, 1 << 20, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		g_rp = VA2(GetCurrentProcess(), r, 1 << 20, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		/* 置き換えた予約の途中 (+0x83000) にビュー (位置 0x5000) を置く */
		unsigned char *r2 = VA2(GetCurrentProcess(), NULL, 1 << 20, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		VA2(GetCurrentProcess(), r2, 1 << 20, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		VirtualFree(r2 + 0x83000, 0x7000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		g_pv = MV3(ro, GetCurrentProcess(), r2 + 0x83000, 0x5000, 0x7000, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READ, NULL, 0);
		printf("S9 置き換えた予約の途中のビュー %p\n", (void *)g_pv);
		child_op = child_ph_ops;
		chk_addr[nchk_addr++] = (u_int64)g_ph;
		chk_addr[nchk_addr++] = (u_int64)g_rp;
		do_fork("S9 子で placeholder を使う");
		LONG *res = (LONG *)((char *)sh + 2048);
		printf("    子: placeholder を分ける %ld、ビュー %ld (中身 %ld)、置き換えた予約の一部を戻す %ld、ビュー %ld (中身 %ld)、"
		       "残りをコミット %ld\n", res[0], res[1], res[2], res[3], res[4], res[5], res[6]);
		printf("    子: 受け継いだビューを placeholder に戻す %ld、私有の予約に %ld、コミット %ld\n", res[7], res[8], res[9]);
		child_op = NULL;
		/* 親で同じこと (比べる) */
		BOOL a = VirtualFree(g_rp + 0x10000, 0x10000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		MEMORY_BASIC_INFORMATION m1, m2, m3;
		VirtualQuery(g_rp, &m1, sizeof m1);
		VirtualQuery(g_rp + 0x10000, &m2, sizeof m2);
		VirtualQuery(g_rp + 0x20000, &m3, sizeof m3);
		printf("    親: 一部を戻す %d。前 base %p size 0x%llx / 中 base %p state %lx / 後 base %p size 0x%llx\n", a,
		       m1.AllocationBase, (unsigned long long)m1.RegionSize, m2.AllocationBase, m2.State, m3.AllocationBase,
		       (unsigned long long)m3.RegionSize);
		/* 後ろの確保を大きさ 0 で解放するとどうなるか */
		BOOL b = VirtualFree(g_rp + 0x20000, 0, MEM_RELEASE);
		VirtualQuery(g_rp + 0x20000, &m3, sizeof m3);
		VirtualQuery(g_rp, &m1, sizeof m1);
		printf("    親: 後ろを解放 %d → state %lx、前は state %lx\n", b, m3.State, m1.State);
	}
	/* S8: ふつうの予約と置き換えた確保を placeholder に戻せるか */
	{
		void *a = VirtualAlloc(NULL, 1 << 20, MEM_RESERVE, PAGE_NOACCESS);
		BOOL ok = VirtualFree(a, 1 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		printf("S8a ふつうの予約を placeholder に: %d (err %lu)\n", ok, ok ? 0 : GetLastError());
		VirtualFree(a, 0, MEM_RELEASE);
		unsigned char *r = VA2(GetCurrentProcess(), NULL, 1 << 20, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		unsigned char *q = VA2(GetCurrentProcess(), r, 1 << 20, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		/* ふつうの予約として使う: 一部をコミット、確保を解く */
		BOOL c = VirtualAlloc(q + 0x10000, 0x2000, MEM_COMMIT, PAGE_READWRITE) != NULL;
		q[0x10000] = 1;
		BOOL d = VirtualFree(q + 0x10000, 0x2000, MEM_DECOMMIT);
		printf("S8b 置き換えた予約 %p: コミット %d、確保を解く %d\n", (void *)q, c, d);
		/* 一部だけ placeholder に戻す */
		ok = VirtualFree(q + 0x3000, 0x5000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		printf("S8c 置き換えた予約の一部を placeholder に: %d (err %lu)\n", ok, ok ? 0 : GetLastError());
		ok = VirtualFree(q, 1 << 20, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		printf("S8d 置き換えた予約の全部を placeholder に: %d (err %lu)\n", ok, ok ? 0 : GetLastError());
		if (ok) {
			MEMORY_BASIC_INFORMATION mi;
			VirtualQuery(r, &mi, sizeof mi);
			printf("    state %lx type %lx size 0x%llx\n", mi.State, mi.Type, (unsigned long long)mi.RegionSize);
			VirtualFree(r, 0x3000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
			unsigned char *v = MV3(ro, GetCurrentProcess(), r, 0, 0x3000, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0);
			printf("    戻した placeholder の先頭にビュー: %p\n", (void *)v);
			if (v)
				UV2(GetCurrentProcess(), v, MEM_PRESERVE_PLACEHOLDER);
			VirtualFree(r, 1 << 20, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
		}
		/* 置き換えた確保を、大きさ 0 の MEM_RELEASE で解放できるか */
		unsigned char *r2 = VA2(GetCurrentProcess(), NULL, 1 << 20, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		unsigned char *q2 = VA2(GetCurrentProcess(), r2, 1 << 20, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		ok = VirtualFree(q2, 0, MEM_RELEASE);
		MEMORY_BASIC_INFORMATION mi;
		VirtualQuery(r2, &mi, sizeof mi);
		printf("S8e 置き換えた確保を大きさ 0 で解放: %d (err %lu)、後の state %lx\n", ok, ok ? 0 : GetLastError(), mi.State);
		VirtualFree(r, 0, MEM_RELEASE);
	}
	return 0;
}
