/* dumpable とプロセスの /proc の持ち主 (patches/lkl/0026)。tests/linux/dumpable.sh から使う
 *   dumpable show           : 自分の dumpable と /proc/self/uid_map、/proc/self/status の持ち主
 *   dumpable drop UID       : exec せずに uid を下げてから show (Linux は dumpable 0、持ち主は root)
 *   dumpable victim UID     : exec せずに uid を下げ、pid を出して 20 秒待つ
 *   dumpable tracer PID     : PTRACE_ATTACH を試す
 *   dumpable child          : 子に sleep を exec させ、親が PTRACE_ATTACH を試す (Yama の ptrace_scope 1 でも通る形)
 *   dumpable nsopen [PROG]  : 子が dumpable 0 になって待ち (PROG があれば PROG sleep を exec する)、親が /proc/子/ns/mnt を開く
 *                             (runc の mount source thread の形。ユーザー名前空間の中で動かす)
 *   dumpable sleep          : 3 秒待つ
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int owner(const char *p)
{
	struct stat st;
	return stat(p, &st) ? -1 : (int)st.st_uid;
}

static void show(void)
{
	printf("euid=%d dumpable=%d uid_map_owner=%d status_owner=%d\n", (int)geteuid(), prctl(PR_GET_DUMPABLE),
	       owner("/proc/self/uid_map"), owner("/proc/self/status"));
}

static int drop(uid_t u)
{
	if (setresgid(u, u, u) || setresuid(u, u, u)) {
		perror("setresuid");
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "show")) {
		show();
		return 0;
	}
	if (argc == 3 && !strcmp(argv[1], "drop")) {
		if (drop(atoi(argv[2])))
			return 1;
		show();
		return 0;
	}
	if (argc == 3 && !strcmp(argv[1], "victim")) {
		if (drop(atoi(argv[2])))
			return 1;
		printf("%d\n", getpid());
		fflush(stdout);
		sleep(20);
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "child")) {
		pid_t c = fork();
		if (c == 0) {
			execl("/bin/sleep", "sleep", "5", (char *)0);
			_exit(127);
		}
		usleep(300000);
		if (ptrace(PTRACE_ATTACH, c, 0, 0) < 0) {
			printf("attach: %s\n", strerror(errno));
		} else {
			waitpid(c, 0, 0);
			ptrace(PTRACE_DETACH, c, 0, 0);
			printf("attach: ok\n");
		}
		kill(c, SIGKILL);
		waitpid(c, 0, 0);
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "sleep")) {
		sleep(3);
		return 0;
	}
	if ((argc == 2 || argc == 3) && !strcmp(argv[1], "nsopen")) {
		pid_t c = fork();
		if (c == 0) {
			if (argc == 3) {
				execl(argv[2], argv[2], "sleep", (char *)0);
				_exit(127);
			}
			prctl(PR_SET_DUMPABLE, 0);
			sleep(3);
			_exit(0);
		}
		usleep(300000);
		char path[64];
		snprintf(path, sizeof path, "/proc/%d/ns/mnt", (int)c);
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		printf("nsopen: %s\n", fd < 0 ? strerror(errno) : "ok");
		kill(c, SIGKILL);
		waitpid(c, 0, 0);
		return 0;
	}
	if (argc == 3 && !strcmp(argv[1], "tracer")) {
		pid_t p = atoi(argv[2]);
		if (ptrace(PTRACE_ATTACH, p, 0, 0) < 0) {
			printf("attach: %s\n", strerror(errno));
			return 0;
		}
		waitpid(p, 0, 0);
		ptrace(PTRACE_DETACH, p, 0, 0);
		printf("attach: ok\n");
		return 0;
	}
	return 2;
}
