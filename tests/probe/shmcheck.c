/*
 * SysV の共有メモリの権限 (src/ydkd/shm.c の sysv_writable、internal/history/security-log.md) の試験の道具。
 *   shmcheck create 0644   区画を作り "root-data" を書いて id を出す
 *   shmcheck read ID       SHM_RDONLY で写して中身を出す
 *   shmcheck write ID      書く写像で写して "nobody-data" を書く (書けなければ write-fail EACCES)
 *   shmcheck dump ID       中身を出す (作った側で、書かれたかを見る)
 *   shmcheck rm ID
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>

int main(int argc, char **argv)
{
	if (argc != 3)
		return 2;
	if (!strcmp(argv[1], "create")) {
		int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | (int)strtol(argv[2], NULL, 8));
		char *p = id < 0 ? (void *)-1 : shmat(id, NULL, 0);
		if (p == (void *)-1) {
			perror("create");
			return 1;
		}
		strcpy(p, "root-data");
		shmdt(p);
		printf("%d\n", id);
		return 0;
	}
	int id = atoi(argv[2]);
	if (!strcmp(argv[1], "read") || !strcmp(argv[1], "dump")) {
		char *p = shmat(id, NULL, SHM_RDONLY);
		if (p == (void *)-1) {
			printf("read-fail %s\n", strerror(errno));
			return 1;
		}
		printf("read %s\n", p);
		return 0;
	}
	if (!strcmp(argv[1], "write")) {
		char *p = shmat(id, NULL, 0);
		if (p == (void *)-1) {
			printf("write-fail %s\n", errno == EACCES ? "EACCES" : strerror(errno));
			return 1;
		}
		strcpy(p, "nobody-data");
		printf("written\n");
		return 0;
	}
	if (!strcmp(argv[1], "rm"))
		return shmctl(id, IPC_RMID, NULL) < 0;
	return 2;
}
