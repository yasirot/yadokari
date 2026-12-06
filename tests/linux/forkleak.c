/* fork と終了を n 回くり返す (カーネルの資源が漏れないかを /proc/slabinfo の前後で見る。patches/lkl/0026 の mm_struct など)
 *   forkleak [n]
 */
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 10000, bad = 0;
	for (int i = 0; i < n; i++) {
		pid_t p = fork();
		if (p == 0)
			_exit(7);
		int st;
		if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 7)
			bad++;
	}
	printf("fork %d 回、おかしいもの %d\n", n, bad);
	return bad != 0;
}
