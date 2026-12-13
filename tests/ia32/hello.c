/* i386 の静的リンクの glibc: set_thread_area と %gs の TLS、vsyscall、printf (tests/ia32/build.sh) */
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>

static __thread int tv = 5;

static void *th(void *a)
{
	tv = 7;
	printf("thread: tv=%d arg=%p\n", tv, a);
	return NULL;
}

int main(int argc, char **argv)
{
	printf("hello from i386 glibc: argc=%d argv[0]=%s pid=%d tv=%d sizeof(long)=%zu\n", argc, argv[0], getpid(), tv,
	       sizeof(long));
	errno = 0;
	if (write(-1, "", 0) < 0)
		printf("errno=%d (EBADF=9)\n", errno);
	pthread_t t;
	pthread_create(&t, NULL, th, (void *)0x1234);
	pthread_join(t, NULL);
	printf("main: tv=%d\n", tv);
	return 3;
}
