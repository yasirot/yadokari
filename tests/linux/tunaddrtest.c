/*
 * カーネル自身の番地 (TUN の番地) への TCP と UDP: bind、listen、accept、connect、sendto が、カーネルの中で届くか。
 * yadokari では AF_INET のソケットは Windows への中継 (hostsock) で、カーネルだけにある番地はカーネルの TCP/IP の
 * ソケットに替える (patches/lkl/0006)。TUN の向こうのゲートウェイを通る経路 (VPN の形) の先へのパケットが TUN に出るかも。
 * root でないか TUN が無ければ SKIP。本物の Linux でも同じ結果になる。
 *   gcc -O2 -o tunaddrtest tests/linux/tunaddrtest.c
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <net/route.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define ADDR "10.123.45.1"

static int fails;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

static void timeout(int s)
{
	struct timeval tv = {3, 0};
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

/* 番地 a の port を返す (bind した後のもの) */
static int port_of(int s, struct sockaddr_in *a)
{
	socklen_t l = sizeof *a;
	return getsockname(s, (struct sockaddr *)a, &l) == 0 ? ntohs(a->sin_port) : -1;
}

int main(void)
{
	int tfd = open("/dev/net/tun", O_RDWR);
	struct ifreq ifr = {0};
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	strcpy(ifr.ifr_name, "ydktest0");
	if (tfd < 0 || ioctl(tfd, TUNSETIFF, &ifr) < 0) {
		printf("SKIP TUN を作れない (root と /dev/net/tun が要る)\n");
		return 0;
	}
	int c = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
	sin->sin_family = AF_INET;
	inet_pton(AF_INET, ADDR, &sin->sin_addr);
	int ok = ioctl(c, SIOCSIFADDR, &ifr) == 0;
	inet_pton(AF_INET, "255.255.255.0", &sin->sin_addr);
	ok = ok && ioctl(c, SIOCSIFNETMASK, &ifr) == 0;
	ok = ok && ioctl(c, SIOCGIFFLAGS, &ifr) == 0;
	ifr.ifr_flags |= IFF_UP;
	ok = ok && ioctl(c, SIOCSIFFLAGS, &ifr) == 0;
	close(c);
	check(ok, "TUN に " ADDR " を付けて上げる");
	if (!ok)
		return 1;

	struct sockaddr_in a = {.sin_family = AF_INET};
	inet_pton(AF_INET, ADDR, &a.sin_addr);

	/* TCP: TUN の番地で待ち受け、新しいソケットから connect して、やり取りする */
	int l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in la = a;
	ok = bind(l, (struct sockaddr *)&la, sizeof la) == 0 && listen(l, 1) == 0 && port_of(l, &la) > 0;
	int s = socket(AF_INET, SOCK_STREAM, 0);
	timeout(s);
	ok = ok && connect(s, (struct sockaddr *)&la, sizeof la) == 0;
	int t = ok ? accept(l, NULL, NULL) : -1;
	char b[8] = {0};
	ok = t >= 0 && write(s, "ping", 4) == 4 && read(t, b, sizeof b) == 4 && !memcmp(b, "ping", 4);
	ok = ok && write(t, "pong", 4) == 4 && read(s, b, sizeof b) == 4 && !memcmp(b, "pong", 4);
	check(ok, "TCP: TUN の番地に bind、listen、connect、accept、やり取り");
	close(s);
	if (t >= 0)
		close(t);
	close(l);

	/* UDP: TUN の番地に bind したソケットへ、新しいソケットから connect + send と、別の新しいソケットから sendto */
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in ua = a;
	timeout(u);
	ok = bind(u, (struct sockaddr *)&ua, sizeof ua) == 0 && port_of(u, &ua) > 0;
	check(ok, "UDP: TUN の番地に bind");
	int v = socket(AF_INET, SOCK_DGRAM, 0);
	int got = ok && connect(v, (struct sockaddr *)&ua, sizeof ua) == 0 && send(v, "c1", 2, 0) == 2 &&
		  recv(u, b, sizeof b, 0) == 2 && !memcmp(b, "c1", 2);
	check(got, "UDP: TUN の番地に connect して send、受け取れる");
	int w = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in from;
	socklen_t fl = sizeof from;
	got = ok && sendto(w, "s1", 2, 0, (struct sockaddr *)&ua, sizeof ua) == 2 &&
	      recvfrom(u, b, sizeof b, 0, (struct sockaddr *)&from, &fl) == 2 && !memcmp(b, "s1", 2);
	/* 返事は送り元に届く (送り元もカーネルのソケットになっている) */
	timeout(w);
	got = got && sendto(u, "r1", 2, 0, (struct sockaddr *)&from, fl) == 2 && recv(w, b, sizeof b, 0) == 2 &&
	      !memcmp(b, "r1", 2);
	check(got, "UDP: 新しいソケットから TUN の番地へ sendto、受け取って返事が戻る");
	close(u);
	close(v);
	close(w);

	/* VPN の形: TUN の向こうのゲートウェイ (10.123.45.2) を通る経路の先 (203.0.113.0/24) へ、新しいソケットから送った
	 * パケットが TUN から読める。経路の無い先 (198.51.100.1) へのものは TUN に来ない (Windows へ出る) */
	struct rtentry rt = {0};
	struct sockaddr_in *rd = (struct sockaddr_in *)&rt.rt_dst, *rg = (struct sockaddr_in *)&rt.rt_gateway,
			   *rm = (struct sockaddr_in *)&rt.rt_genmask;
	rd->sin_family = rg->sin_family = rm->sin_family = AF_INET;
	inet_pton(AF_INET, "203.0.113.0", &rd->sin_addr);
	inet_pton(AF_INET, "10.123.45.2", &rg->sin_addr);
	inet_pton(AF_INET, "255.255.255.0", &rm->sin_addr);
	rt.rt_flags = RTF_UP | RTF_GATEWAY;
	c = socket(AF_INET, SOCK_DGRAM, 0);
	ok = ioctl(c, SIOCADDRT, &rt) == 0;
	close(c);
	check(ok, "経路 203.0.113.0/24 via 10.123.45.2 を足す");
	fcntl(tfd, F_SETFL, O_NONBLOCK);
	while (read(tfd, b, sizeof b) > 0) /* 前のものを捨てる */
		;
	int g = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in ga = {.sin_family = AF_INET, .sin_port = htons(9999)};
	inet_pton(AF_INET, "198.51.100.1", &ga.sin_addr);
	sendto(g, "h", 1, 0, (struct sockaddr *)&ga, sizeof ga);
	close(g);
	g = socket(AF_INET, SOCK_DGRAM, 0);
	inet_pton(AF_INET, "203.0.113.7", &ga.sin_addr);
	ok = ok && sendto(g, "vpn", 3, 0, (struct sockaddr *)&ga, sizeof ga) == 3;
	int seen = 0, other = 0;
	unsigned char pkt[2048];
	for (int i = 0; i < 100 && !seen; i++) {
		struct pollfd pf = {tfd, POLLIN, 0};
		if (poll(&pf, 1, 20) <= 0)
			continue;
		ssize_t n;
		while ((n = read(tfd, pkt, sizeof pkt)) > 0)
			if (n >= 20 && (pkt[0] >> 4) == 4) {
				if (!memcmp(pkt + 16, "\xcb\x00\x71\x07", 4))
					seen = 1;
				else if (!memcmp(pkt + 16, "\xc6\x33\x64\x01", 4))
					other = 1;
			}
	}
	check(ok && seen, "UDP: ゲートウェイを通る経路の先への sendto が TUN に出る");
	check(!other, "UDP: 経路の無い先への sendto は TUN に出ない");
	close(g);
	int k = socket(AF_INET, SOCK_STREAM, 0);
	fcntl(k, F_SETFL, O_NONBLOCK);
	ga.sin_port = htons(80);
	connect(k, (struct sockaddr *)&ga, sizeof ga);
	seen = 0;
	for (int i = 0; i < 100 && !seen; i++) {
		struct pollfd pf = {tfd, POLLIN, 0};
		if (poll(&pf, 1, 20) <= 0)
			continue;
		ssize_t n;
		while ((n = read(tfd, pkt, sizeof pkt)) > 0)
			if (n >= 40 && (pkt[0] >> 4) == 4 && pkt[9] == 6 && !memcmp(pkt + 16, "\xcb\x00\x71\x07", 4) &&
			    (pkt[(pkt[0] & 15) * 4 + 13] & 0x02))
				seen = 1; /* SYN */
	}
	check(seen, "TCP: ゲートウェイを通る経路の先への connect の SYN が TUN に出る");
	close(k);
	close(tfd);

	printf("%s (%d 件の失敗)\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
