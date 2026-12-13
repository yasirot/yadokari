/*
 * 実験: ページファイルを裏付けにした区画を SEC_RESERVE で作り、触ったページだけをコミットする形が成り立つか。
 * ydkd / ydkproc の共有メモリの区画 (src/ydkd/shm.c の new_section) を SEC_COMMIT から替える前に、Windows の動きを測る。
 *
 *   1. コミットの見え方: ビュー A でコミットしたページを、同じプロセスのビュー B と別のプロセスのビューはどう見るか
 *   2. コミットの前の保護: 予約だけのページに VirtualProtect できるか。ほかのビューがコミットした後、こちらの保護は何か。
 *      コミットするときに保護を指定すると、そのビューだけに効くか
 *   3. 読むだけのハンドル (SECTION_MAP_READ) と FILE_MAP_COPY のビューからコミットできるか
 *   4. 二度コミット: コミット済みのページをもう一度コミットしても中身が残るか
 *   5. 予約だけのページに触ったときの例外と、VEH の中でコミットして続けられるか
 *   6. ReadProcessMemory (カーネルからの読み) が予約だけのページでどうなるか
 *   7. プレースホルダーに置いたビュー (MapViewOfFile3 + MEM_REPLACE_PLACEHOLDER) でもコミットできるか
 *   8. システムのコミットの増え方 (SEC_COMMIT と SEC_RESERVE の 256MB)
 *
 *   x86_64-w64-mingw32-gcc -O1 -o secres.exe secres.c -lkernelbase -lpsapi
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define PG 4096
#define SZ (1u << 20)
#define NAME "Local\\ydk-secres-test"

static const char *st_name(DWORD s)
{
	return s == MEM_COMMIT ? "COMMIT" : s == MEM_RESERVE ? "RESERVE" : s == MEM_FREE ? "FREE" : "?";
}

static void q(const char *what, void *p)
{
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery(p, &mi, sizeof mi)) {
		printf("  %-34s VirtualQuery 失敗 %lu\n", what, GetLastError());
		return;
	}
	printf("  %-34s State=%-7s Protect=0x%02lx Type=0x%lx RegionSize=0x%llx\n", what, st_name(mi.State), mi.Protect,
	       mi.Type, (unsigned long long)mi.RegionSize);
}

static uint64_t commit_total(void)
{
	PERFORMANCE_INFORMATION pi = {sizeof pi};
	GetPerformanceInfo(&pi, sizeof pi);
	return (uint64_t)pi.CommitTotal * pi.PageSize;
}

/* --- 5. 予約だけのページへの触り ----------------------------------------------------- */
static volatile LONG veh_hits;
static volatile DWORD veh_code;
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	DWORD code = ep->ExceptionRecord->ExceptionCode;
	if (code != EXCEPTION_ACCESS_VIOLATION && code != STATUS_IN_PAGE_ERROR)
		return EXCEPTION_CONTINUE_SEARCH;
	void *addr = (void *)ep->ExceptionRecord->ExceptionInformation[1];
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQuery(addr, &mi, sizeof mi) || mi.State != MEM_RESERVE || mi.Type != MEM_MAPPED)
		return EXCEPTION_CONTINUE_SEARCH;
	veh_code = code;
	if (!VirtualAlloc((void *)((uintptr_t)addr & ~(uintptr_t)(PG - 1)), PG, MEM_COMMIT, PAGE_READWRITE))
		return EXCEPTION_CONTINUE_SEARCH;
	InterlockedIncrement(&veh_hits);
	return EXCEPTION_CONTINUE_EXECUTION;
}

static int child(void)
{
	HANDLE h = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, NAME);
	if (!h) {
		printf("  子: OpenFileMapping 失敗 %lu\n", GetLastError());
		return 1;
	}
	uint8_t *c = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	q("子のビュー: 親がコミットした page 0", c);
	q("子のビュー: 誰もコミットしない page 2", c + 2 * PG);
	printf("  子: page 0 の中身 %s\n", !memcmp(c, "parent", 6) ? "親の書いたもの" : "違う");
	/* 子がコミットして書く (page 3)。親から見えるか */
	void *r = VirtualAlloc(c + 3 * PG, PG, MEM_COMMIT, PAGE_READWRITE);
	printf("  子: page 3 をコミット %s\n", r ? "成功" : "失敗");
	if (r)
		memcpy(c + 3 * PG, "child", 6);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child"))
		return child();
	setvbuf(stdout, NULL, _IONBF, 0);
	HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE, 0, SZ, NAME);
	if (!h) {
		printf("CreateFileMapping(SEC_RESERVE) 失敗 %lu\n", GetLastError());
		return 1;
	}
	uint8_t *a = MapViewOfFile(h, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, 0, 0, 0);
	uint8_t *b = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0);

	printf("1. コミットの見え方\n");
	q("作った直後のビュー A", a);
	void *r = VirtualAlloc(a, PG, MEM_COMMIT, PAGE_READWRITE);
	printf("  A の page 0 を VirtualAlloc(MEM_COMMIT) %s\n", r ? "成功" : "失敗");
	memcpy(a, "parent", 6);
	q("A の page 0", a);
	q("B の page 0", b);
	printf("  B の page 0 の中身 %s\n", !memcmp(b, "parent", 6) ? "A の書いたもの" : "違う");
	{
		STARTUPINFOA si = {sizeof si};
		PROCESS_INFORMATION pi;
		char cmd[MAX_PATH + 16];
		GetModuleFileNameA(NULL, cmd, MAX_PATH);
		strcat(cmd, " child");
		if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
			WaitForSingleObject(pi.hProcess, INFINITE);
			CloseHandle(pi.hProcess);
			CloseHandle(pi.hThread);
		}
		q("親の A: 子がコミットした page 3", a + 3 * PG);
		printf("  親の A: page 3 の中身 %s\n", !memcmp(a + 3 * PG, "child", 6) ? "子の書いたもの" : "違う");
	}

	printf("2. コミットの前の保護\n");
	DWORD old;
	BOOL ok = VirtualProtect(a + 4 * PG, PG, PAGE_READONLY, &old);
	printf("  予約だけの A page 4 に VirtualProtect(READONLY) %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
	r = VirtualAlloc(b + 4 * PG, PG, MEM_COMMIT, PAGE_READWRITE);
	printf("  B から page 4 をコミット %s\n", r ? "成功" : "失敗");
	q("その後の A page 4", a + 4 * PG);
	q("その後の B page 4", b + 4 * PG);
	r = VirtualAlloc(a + 5 * PG, PG, MEM_COMMIT, PAGE_READONLY);
	printf("  A から page 5 を PAGE_READONLY でコミット %s\n", r ? "成功" : "失敗");
	q("A page 5", a + 5 * PG);
	q("B page 5", b + 5 * PG);
	ok = VirtualProtect(a + 5 * PG, PG, PAGE_EXECUTE_READ, &old);
	printf("  コミット後の A page 5 に VirtualProtect(EXECUTE_READ) %s\n", ok ? "成功" : "失敗");
	q("A page 5", a + 5 * PG);
	q("B page 5", b + 5 * PG);
	/* 範囲に予約とコミットが混ざるときの VirtualProtect */
	ok = VirtualProtect(a + 4 * PG, 4 * PG, PAGE_READONLY, &old);
	printf("  コミット済み page 4-5 と予約 page 6-7 をまとめて VirtualProtect %s (%lu)\n", ok ? "成功" : "失敗",
	       ok ? 0 : GetLastError());
	/* 読み専用で写したビューの上でのコミット */
	uint8_t *ro_view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
	r = VirtualAlloc(ro_view + 8 * PG, PG, MEM_COMMIT, PAGE_READONLY);
	printf("  FILE_MAP_READ のビューから page 8 を READONLY でコミット %s (%lu)\n", r ? "成功" : "失敗",
	       r ? 0 : GetLastError());
	q("B page 8", b + 8 * PG);

	printf("3. 読むだけのハンドルと FILE_MAP_COPY\n");
	HANDLE hro = NULL;
	DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &hro, SECTION_MAP_READ | SECTION_QUERY, FALSE, 0);
	uint8_t *ro = hro ? MapViewOfFile(hro, FILE_MAP_READ, 0, 0, 0) : NULL;
	printf("  読むだけのハンドルのビュー %p\n", ro);
	if (ro) {
		r = VirtualAlloc(ro + 9 * PG, PG, MEM_COMMIT, PAGE_READONLY);
		printf("  そのビューから page 9 をコミット %s (%lu)\n", r ? "成功" : "失敗", r ? 0 : GetLastError());
		q("B page 9", b + 9 * PG);
	}
	uint8_t *cw = MapViewOfFile(h, FILE_MAP_COPY, 0, 0, 0);
	r = cw ? VirtualAlloc(cw + 10 * PG, PG, MEM_COMMIT, PAGE_WRITECOPY) : NULL;
	printf("  FILE_MAP_COPY のビューから page 10 を WRITECOPY でコミット %s (%lu)\n", r ? "成功" : "失敗",
	       r ? 0 : GetLastError());
	if (r) {
		q("COPY page 10", cw + 10 * PG);
		q("B page 10", b + 10 * PG);
		cw[10 * PG] = 'x';
		printf("  COPY に書いた後の B page 10 の 1 バイト目 %d (0 なら私有のコピーになった)\n", b[10 * PG]);
	}

	printf("4. 二度コミット\n");
	r = VirtualAlloc(b, PG, MEM_COMMIT, PAGE_READWRITE);
	printf("  B から page 0 をもう一度コミット %s、中身 %s\n", r ? "成功" : "失敗", !memcmp(a, "parent", 6) ? "残る" : "消えた");

	printf("5. 予約だけのページに触る\n");
	AddVectoredExceptionHandler(1, veh);
	volatile uint8_t *t = a + 16 * PG;
	t[0] = 7;
	printf("  書き: VEH %ld 回 (例外 0x%08lx)、中身 %d\n", veh_hits, veh_code, b[16 * PG]);
	veh_hits = 0;
	volatile uint8_t v = a[17 * PG];
	printf("  読み: VEH %ld 回、値 %d\n", veh_hits, v);

	printf("6. ReadProcessMemory\n");
	uint8_t buf[16];
	SIZE_T got = 0;
	ok = ReadProcessMemory(GetCurrentProcess(), a + 20 * PG, buf, sizeof buf, &got);
	printf("  予約だけの page 20: %s (%lu)、読めた %llu\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError(),
	       (unsigned long long)got);
	ok = WriteProcessMemory(GetCurrentProcess(), a + 21 * PG, "w", 1, &got);
	printf("  予約だけの page 21 に WriteProcessMemory: %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
	q("A page 21", a + 21 * PG);

	printf("7. プレースホルダー\n");
	{
		void *ph = VirtualAlloc2(NULL, NULL, SZ, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		uint8_t *pv = ph ? MapViewOfFile3(h, NULL, ph, 0, SZ, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READWRITE, NULL, 0)
				 : NULL;
		printf("  プレースホルダーに写す %s\n", pv ? "成功" : "失敗");
		if (pv) {
			q("page 0 (コミット済み)", pv);
			q("page 30 (予約だけ)", pv + 30 * PG);
			r = VirtualAlloc(pv + 30 * PG, PG, MEM_COMMIT, PAGE_READWRITE);
			printf("  page 30 をコミット %s\n", r ? "成功" : "失敗");
			q("page 30", pv + 30 * PG);
			UnmapViewOfFile2(GetCurrentProcess(), pv, MEM_PRESERVE_PLACEHOLDER);
			VirtualFree(ph, 0, MEM_RELEASE);
		}
	}

	printf("9. アクセス不可で写したビュー (MapViewOfFile3 の PageProtection)\n");
	{
		uint8_t *nv = MapViewOfFile3(h, NULL, NULL, 0, SZ, 0, PAGE_NOACCESS, NULL, 0);
		printf("  PAGE_NOACCESS で写す %s (%lu)\n", nv ? "成功" : "失敗", nv ? 0 : GetLastError());
		if (!nv) {
			nv = MapViewOfFile3(h, NULL, NULL, 0, SZ, 0, PAGE_READONLY, NULL, 0);
			printf("  代わりに PAGE_READONLY で写す %s\n", nv ? "成功" : "失敗");
		}
		if (nv) {
			q("A がコミット済みの page 0", nv);
			q("予約だけの page 40", nv + 40 * PG);
			r = VirtualAlloc(b + 40 * PG, PG, MEM_COMMIT, PAGE_READWRITE);
			printf("  B から page 40 をコミット %s\n", r ? "成功" : "失敗");
			q("その後の page 40", nv + 40 * PG);
			ok = VirtualProtect(nv + 40 * PG, PG, PAGE_READWRITE, &old);
			printf("  page 40 を VirtualProtect(READWRITE) %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
			q("page 40", nv + 40 * PG);
			ok = VirtualProtect(nv + 40 * PG, PG, PAGE_EXECUTE_READ, &old);
			printf("  page 40 を VirtualProtect(EXECUTE_READ) %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
			r = VirtualAlloc(nv + 41 * PG, PG, MEM_COMMIT, PAGE_READWRITE);
			printf("  このビューから page 41 を READWRITE でコミット %s (%lu)\n", r ? "成功" : "失敗", r ? 0 : GetLastError());
			q("page 41", nv + 41 * PG);
			q("B page 41", b + 41 * PG);
			/* 区画の作りの保護より強い保護 (EXECUTE_READWRITE) を付けられるか */
			ok = VirtualProtect(nv + 41 * PG, PG, PAGE_EXECUTE_READWRITE, &old);
			printf("  page 41 を VirtualProtect(EXECUTE_READWRITE) %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
		}
	}

	printf("10. 読むだけ・実行で写したビューを後から書けるようにできるか\n");
	{
		uint8_t *rv = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0);
		uint8_t *rr = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
		r = VirtualAlloc(b + 50 * PG, PG, MEM_COMMIT, PAGE_READWRITE);
		q("B がコミットした page 50 (RX のビュー)", rv + 50 * PG);
		q("同じ page 50 (R のビュー)", rr + 50 * PG);
		ok = VirtualProtect(rv + 50 * PG, PG, PAGE_EXECUTE_READWRITE, &old);
		printf("  RX のビューを EXECUTE_READWRITE に %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
		ok = VirtualProtect(rv + 50 * PG, PG, PAGE_READWRITE, &old);
		printf("  RX のビューを READWRITE に %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
		ok = VirtualProtect(rr + 50 * PG, PG, PAGE_EXECUTE_READ, &old);
		printf("  R のビューを EXECUTE_READ に %s (%lu)\n", ok ? "成功" : "失敗", ok ? 0 : GetLastError());
		ok = VirtualProtect(rv + 50 * PG, PG, PAGE_READONLY, &old);
		printf("  RX のビューを READONLY に下げる %s、また EXECUTE_READ に上げる %s\n", ok ? "成功" : "失敗",
		       VirtualProtect(rv + 50 * PG, PG, PAGE_EXECUTE_READ, &old) ? "成功" : "失敗");
	}

	printf("8. システムのコミット (256MB)\n");
	{
		uint64_t c0 = commit_total();
		HANDLE hc = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 256u << 20, NULL);
		uint64_t c1 = commit_total();
		HANDLE hr = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE, 0, 256u << 20, NULL);
		uint64_t c2 = commit_total();
		uint8_t *rv = MapViewOfFile(hr, FILE_MAP_ALL_ACCESS, 0, 0, 0);
		VirtualAlloc(rv, 16u << 20, MEM_COMMIT, PAGE_READWRITE);
		uint64_t c3 = commit_total();
		printf("  SEC_COMMIT 256MB: +%lld MB、SEC_RESERVE 256MB: +%lld MB、そのうち 16MB をコミット: +%lld MB\n",
		       (long long)(c1 - c0) >> 20, (long long)(c2 - c1) >> 20, (long long)(c3 - c2) >> 20);
		CloseHandle(hc);
		CloseHandle(hr);
	}
	return 0;
}
