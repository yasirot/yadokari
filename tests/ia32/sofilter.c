/* i386 の SO_ATTACH_FILTER: UDP のソケットに「全部捨てる」フィルタを付けると何も受け取らない */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <linux/filter.h>
int main(void)
{
	int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001)};
	bind(b, (void *)&sa, sizeof sa);
	socklen_t l = sizeof sa;
	getsockname(b, (void *)&sa, &l);
	struct sock_filter drop[] = {BPF_STMT(BPF_RET | BPF_K, 0)};
	struct sock_fprog p = {1, drop};
	int r = setsockopt(b, SOL_SOCKET, SO_ATTACH_FILTER, &p, sizeof p);
	sendto(a, "x", 1, 0, (void *)&sa, sizeof sa);
	usleep(100000);
	char c;
	int n = recv(b, &c, 1, MSG_DONTWAIT);
	printf("attach %d, recv %d (errno %d, EAGAIN=11)\n", r, n, n < 0 ? errno : 0);
	return 0;
}