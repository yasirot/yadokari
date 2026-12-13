/* i386 の ifreq / ifconf の ioctl (SIOCGIFCONF、SIOCGIFFLAGS、SIOCGIFINDEX、SIOCGIFADDR、SIOCGIFHWADDR) */
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
int main(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct { struct ifreq r[16]; char guard[16]; } b;
	memset(&b, 0, sizeof b);
	memset(b.guard, 0x5a, sizeof b.guard);
	struct ifconf ic = {.ifc_len = sizeof b.r, .ifc_buf = (char *)b.r};
	int r = ioctl(s, SIOCGIFCONF, &ic);
	printf("SIOCGIFCONF %d n=%d first=%s guard=%d\n", r, ic.ifc_len / (int)sizeof(struct ifreq), b.r[0].ifr_name,
	       b.guard[0] == 0x5a);
	struct { struct ifreq q; char guard[8]; } x;
	memset(&x, 0, sizeof x);
	memset(x.guard, 0x5a, sizeof x.guard);
	strcpy(x.q.ifr_name, "lo");
	int f = ioctl(s, SIOCGIFFLAGS, &x.q);
	int up = (x.q.ifr_flags & IFF_UP) != 0;
	int i = ioctl(s, SIOCGIFINDEX, &x.q);
	int idx = x.q.ifr_ifindex;
	int a = ioctl(s, SIOCGIFADDR, &x.q);
	printf("lo flags %d up=%d index %d=%d addr %d %s guard=%d\n", f, up, i, idx, a,
	       inet_ntoa(((struct sockaddr_in *)&x.q.ifr_addr)->sin_addr), x.guard[0] == 0x5a);
	return 0;
}