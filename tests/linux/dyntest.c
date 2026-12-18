/*
 * 動的リンクの確認 (Phase 2e)。rootfs には動的リンクで入れる (/usr/bin/dyntest)。
 * ld.so から始まったか、dlopen したライブラリの関数と syscall が動くか、共有ライブラリの中から
 * スレッド・fork・シグナルが使えるかを見る。
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

static int nlibs;
static int count_lib(struct dl_phdr_info *info, size_t size, void *data)
{
	if (info->dlpi_name && *info->dlpi_name)
		nlibs++;
	return 0;
}

static void *thr(void *arg)
{
	return (void *)(long)(getpid() + 1);
}

static volatile sig_atomic_t got;
static void on_usr1(int sig)
{
	got = sig;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	check(getauxval(AT_BASE) != 0, "AT_BASE (ld.so から始まった)");
	check(getauxval(AT_ENTRY) != 0, "AT_ENTRY");
	dl_iterate_phdr(count_lib, NULL);
	check(nlibs >= 2, "dl_iterate_phdr で共有ライブラリが見える (libc と ld.so)");

	void *h = dlopen("libm.so.6", RTLD_NOW);
	check(h != NULL, "dlopen(libm.so.6)");
	if (h) {
		double (*cosp)(double) = (double (*)(double))dlsym(h, "cos");
		double (*sqrtp)(double) = (double (*)(double))dlsym(h, "sqrt");
		check(cosp && cosp(0.0) == 1.0, "dlsym(cos)(0) == 1");
		check(sqrtp && sqrtp(2.25) == 1.5, "dlsym(sqrt)(2.25) == 1.5");
		check(dlclose(h) == 0, "dlclose");
	}
	/* 存在しないライブラリはエラーになる (ld.so が探して見つからない) */
	check(dlopen("libdoesnotexist.so.9", RTLD_NOW) == NULL, "存在しないライブラリの dlopen は失敗");

	pthread_t t;
	void *ret = NULL;
	check(pthread_create(&t, NULL, thr, NULL) == 0 && pthread_join(t, &ret) == 0 &&
		      (long)ret == getpid() + 1,
	      "pthread_create / join (libc.so の中の clone)");

	signal(SIGUSR1, on_usr1);
	kill(getpid(), SIGUSR1);
	check(got == SIGUSR1, "シグナルのハンドラ (libc.so の中の rt_sigreturn)");

	pid_t c = fork();
	if (c == 0) {
		execl("/usr/bin/cat", "cat", "/proc/version", (char *)NULL);
		_exit(127);
	}
	int st = 0;
	waitpid(c, &st, 0);
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork + execve で動的リンクの cat");

	printf("%s\n", fails ? "失敗あり" : "すべて ok");
	return fails != 0;
}
