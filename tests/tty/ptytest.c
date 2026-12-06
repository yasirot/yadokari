/*
 * ptytest - 疑似コンソール (ConPTY) の中でコマンドを動かし、スクリプトどおりにキー入力を送って出力を確かめる
 * (Phase 2f の端末とジョブ制御の試験。ターミナルの代わり)
 *
 * 使い方: ptytest.exe スクリプト コマンドライン...
 *
 * スクリプトは1行に1つの命令:
 *   send 文字列           キー入力として送る。\r \n \t \e (ESC) \xHH \\ が使える
 *   expect 文字列 [@ms]   前回 expect で見つけた位置より後の出力に、文字列が現れるまで待つ (既定 10000ms)
 *   sleep ms
 *   exit コード [ms]      コマンドが終わるのを待ち、終了コードを確かめる
 *   resize 桁 行          疑似コンソールの大きさを変える
 *   # ...                 注釈
 * 出力はエスケープシーケンスと CR を除いてから照合する。最後に出力全体 (除いたもの) を表示する。
 * すべて通れば終了コード 0。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *HPCON_;
typedef HRESULT(WINAPI *CreatePC_t)(COORD, HANDLE, HANDLE, DWORD, HPCON_ *);
typedef void(WINAPI *ClosePC_t)(HPCON_);
typedef HRESULT(WINAPI *ResizePC_t)(HPCON_, COORD);
#define ATTR_PSEUDOCONSOLE 0x00020016

static CRITICAL_SECTION lock;
static char *raw, *text;            /* 受け取った出力 / エスケープシーケンスを除いたもの */
static size_t nraw, ntext, cap, ctext;
static int esc_state;               /* 0: 普通、1: ESC の後、2: CSI、3: OSC、4: OSC の中の ESC */

static void add_text(char c)
{
	if (ntext + 1 >= ctext) {
		ctext = ctext ? ctext * 2 : 65536;
		text = realloc(text, ctext);
	}
	text[ntext++] = c;
	text[ntext] = 0;
}

static void feed(const char *p, size_t n)
{
	EnterCriticalSection(&lock);
	if (nraw + n >= cap) {
		cap = (nraw + n) * 2 + 65536;
		raw = realloc(raw, cap);
	}
	memcpy(raw + nraw, p, n);
	nraw += n;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)p[i];
		switch (esc_state) {
		case 0:
			if (c == 0x1b)
				esc_state = 1;
			else if (c != '\r' && c != 7)
				add_text((char)c);
			break;
		case 1:
			esc_state = c == '[' ? 2 : c == ']' ? 3 : 0;
			break;
		case 2:
			if (c >= 0x40 && c <= 0x7e)
				esc_state = 0;
			break;
		case 3:
			if (c == 7)
				esc_state = 0;
			else if (c == 0x1b)
				esc_state = 4;
			break;
		case 4:
			esc_state = c == '\\' ? 0 : 3;
			break;
		}
	}
	LeaveCriticalSection(&lock);
}

static DWORD WINAPI reader(void *arg)
{
	HANDLE h = arg;
	char buf[4096];
	DWORD n;
	while (ReadFile(h, buf, sizeof buf, &n, NULL) && n)
		feed(buf, n);
	return 0;
}

/* スクリプトの文字列のエスケープを解く */
static size_t unescape(const char *s, char *out)
{
	size_t n = 0;
	while (*s) {
		if (*s != '\\') {
			out[n++] = *s++;
			continue;
		}
		s++;
		switch (*s) {
		case 'r': out[n++] = '\r'; s++; break;
		case 'n': out[n++] = '\n'; s++; break;
		case 't': out[n++] = '\t'; s++; break;
		case 'e': out[n++] = 0x1b; s++; break;
		case 's': out[n++] = ' '; s++; break;
		case 'x': {
			char h[3] = {s[1], s[2], 0};
			out[n++] = (char)strtoul(h, NULL, 16);
			s += 3;
			break;
		}
		case 0: break;
		default: out[n++] = *s++; break;
		}
	}
	out[n] = 0;
	return n;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "使い方: ptytest スクリプト コマンドライン...\n");
		return 2;
	}
	SetConsoleOutputCP(CP_UTF8);
	InitializeCriticalSection(&lock);
	FILE *sf = fopen(argv[1], "rb");
	if (!sf) {
		fprintf(stderr, "%s を開けない\n", argv[1]);
		return 2;
	}
	HMODULE k = GetModuleHandleA("kernel32.dll");
	CreatePC_t create_pc = (CreatePC_t)GetProcAddress(k, "CreatePseudoConsole");
	ClosePC_t close_pc = (ClosePC_t)GetProcAddress(k, "ClosePseudoConsole");
	ResizePC_t resize_pc = (ResizePC_t)GetProcAddress(k, "ResizePseudoConsole");
	if (!create_pc) {
		fprintf(stderr, "CreatePseudoConsole が無い\n");
		return 2;
	}
	HANDLE in_r, in_w, out_r, out_w;
	CreatePipe(&in_r, &in_w, NULL, 0);
	CreatePipe(&out_r, &out_w, NULL, 0);
	HPCON_ pc;
	COORD size = {120, 30};
	if (FAILED(create_pc(size, in_r, out_w, 0, &pc))) {
		fprintf(stderr, "CreatePseudoConsole に失敗\n");
		return 2;
	}
	CloseHandle(in_r);
	CloseHandle(out_w);
	HANDLE rt = CreateThread(NULL, 0, reader, out_r, 0, NULL);

	/* コマンドライン (引数を空白でつなぐ。空白を含むものは引用する) */
	char cmd[8192] = "";
	for (int i = 2; i < argc; i++) {
		int q = strchr(argv[i], ' ') != NULL;
		strcat(cmd, q ? "\"" : "");
		strcat(cmd, argv[i]);
		strcat(cmd, q ? "\" " : " ");
	}
	STARTUPINFOEXA si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	/* 親の標準ハンドルがリダイレクトされていても、子は疑似コンソールを使う */
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	SIZE_T asz = 0;
	InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
	si.lpAttributeList = malloc(asz);
	InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &asz);
	UpdateProcThreadAttribute(si.lpAttributeList, 0, ATTR_PSEUDOCONSOLE, pc, sizeof pc, NULL, NULL);
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
			    &si.StartupInfo, &pi)) {
		fprintf(stderr, "%s を起動できない (err %lu)\n", cmd, GetLastError());
		return 2;
	}

	char line[4096], arg[4096];
	size_t pos = 0; /* expect で見つけた位置 (text の中) */
	int fails = 0, lineno = 0;
	while (fgets(line, sizeof line, sf)) {
		lineno++;
		line[strcspn(line, "\r\n")] = 0;
		char *p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p || *p == '#')
			continue;
		char *a = p + strcspn(p, " ");
		if (*a)
			*a++ = 0;
		if (!strcmp(p, "send")) {
			size_t n = unescape(a, arg);
			DWORD w;
			WriteFile(in_w, arg, (DWORD)n, &w, NULL);
		} else if (!strcmp(p, "sleep")) {
			Sleep(atoi(a));
		} else if (!strcmp(p, "resize")) {
			COORD c = {(SHORT)atoi(a), (SHORT)atoi(strchr(a, ' ') ? strchr(a, ' ') + 1 : "30")};
			if (FAILED(resize_pc(pc, c))) {
				printf("FAIL %d: resize\n", lineno);
				fails++;
			}
		} else if (!strcmp(p, "expect")) {
			/* 最後が " @数字" なら待ち時間 */
			int ms = 10000;
			char *sp = strrchr(a, ' ');
			if (sp && sp[1] == '@' && sp[2] && strspn(sp + 2, "0123456789") == strlen(sp + 2)) {
				ms = atoi(sp + 2);
				*sp = 0;
			}
			unescape(a, arg);
			DWORD t0 = GetTickCount();
			int found = 0;
			for (;;) {
				EnterCriticalSection(&lock);
				char *f = text ? strstr(text + pos, arg) : NULL;
				if (f) {
					pos = f - text + strlen(arg);
					found = 1;
				}
				LeaveCriticalSection(&lock);
				if (found || GetTickCount() - t0 > (DWORD)ms)
					break;
				Sleep(20);
			}
			printf("%s %d: expect \"%s\"\n", found ? "ok  " : "FAIL", lineno, a);
			if (!found)
				fails++;
		} else if (!strcmp(p, "exit")) {
			int want = atoi(a), ms = 10000;
			char *sp = strchr(a, ' ');
			if (sp)
				ms = atoi(sp + 1);
			DWORD code = 259;
			if (WaitForSingleObject(pi.hProcess, ms) == WAIT_OBJECT_0)
				GetExitCodeProcess(pi.hProcess, &code);
			int ok = code == (DWORD)want;
			printf("%s %d: exit %d (実際は %lu)\n", ok ? "ok  " : "FAIL", lineno, want, code);
			if (!ok)
				fails++;
		} else {
			printf("FAIL %d: 知らない命令 %s\n", lineno, p);
			fails++;
		}
		fflush(stdout);
	}
	if (WaitForSingleObject(pi.hProcess, 3000) != WAIT_OBJECT_0)
		TerminateProcess(pi.hProcess, 1);
	/* 疑似コンソールを閉じると出力のパイプが閉じ、reader が終わる */
	close_pc(pc);
	WaitForSingleObject(rt, 3000);
	printf("---- 出力 (エスケープシーケンスを除いたもの) ----\n");
	EnterCriticalSection(&lock);
	if (text)
		fwrite(text, 1, ntext, stdout);
	LeaveCriticalSection(&lock);
	printf("\n---- %s (%d 件の失敗)\n", fails ? "失敗" : "すべて ok", fails);
	return fails != 0;
}
