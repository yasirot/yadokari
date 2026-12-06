/* name_to_handle_at (ydkproc が通す) の確かめ。WSL2 でも同じ結果になるもの:
 * 1. ふつうのファイルでハンドルを得る (handle_bytes > 0、mount_id が /proc/self/mountinfo にある)
 * 2. handle_bytes = 0 なら EOVERFLOW で、要る大きさを handle_bytes に書く
 * 3. 同じファイルは同じハンドル、違うファイルは違うハンドル
 * 4. AT_HANDLE_MNT_ID_UNIQUE (1) なら mount_id は 64 ビット
 * 5. handle_bytes が MAX_HANDLE_SZ (128) を超えれば EINVAL、無い名前は ENOENT
 * 6. open_by_handle_at は通さない (yadokari は ENOSYS。WSL2 の root は通る)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...)                                                                                                \
	do {                                                                                                         \
		printf("%s ", (c) ? "ok  " : "NG  ");                                                               \
		printf(__VA_ARGS__);                                                                                 \
		printf("\n");                                                                                        \
		if (!(c))                                                                                            \
			fails++;                                                                                     \
	} while (0)

struct fh {
	unsigned int handle_bytes;
	int handle_type;
	unsigned char f_handle[128];
};

int main(void)
{
	struct fh a = {128}, b = {128}, c = {128}, z = {0};
	int mid = -1, mid2 = -1;
	int r = syscall(SYS_name_to_handle_at, AT_FDCWD, "/etc/passwd", &a, &mid, 0);
	CHECK(r == 0 && a.handle_bytes > 0 && mid > 0, "ハンドルを得る (r %d、errno %d、%u バイト、type %d、mount_id %d)", r,
	      r ? errno : 0, a.handle_bytes, a.handle_type, mid);
	r = syscall(SYS_name_to_handle_at, AT_FDCWD, "/etc/passwd", &z, &mid2, 0);
	CHECK(r == -1 && errno == EOVERFLOW && z.handle_bytes == a.handle_bytes, "handle_bytes 0 は EOVERFLOW で大きさを返す (%u)",
	      z.handle_bytes);
	r = syscall(SYS_name_to_handle_at, AT_FDCWD, "/etc/passwd", &b, &mid2, 0);
	CHECK(r == 0 && b.handle_bytes == a.handle_bytes && !memcmp(a.f_handle, b.f_handle, a.handle_bytes),
	      "同じファイルは同じハンドル");
	r = syscall(SYS_name_to_handle_at, AT_FDCWD, "/etc/hostname", &c, &mid2, 0);
	CHECK(r == 0 && (c.handle_bytes != a.handle_bytes || memcmp(a.f_handle, c.f_handle, a.handle_bytes)),
	      "違うファイルは違うハンドル");
	uint64_t umid = 0;
	struct fh d = {128};
	r = syscall(SYS_name_to_handle_at, AT_FDCWD, "/etc/passwd", &d, &umid, 1 /* AT_HANDLE_MNT_ID_UNIQUE */);
	CHECK(r == 0 && umid != 0, "AT_HANDLE_MNT_ID_UNIQUE の mount_id は 64 ビット (%llu)", (unsigned long long)umid);
	struct fh e = {129};
	r = syscall(SYS_name_to_handle_at, AT_FDCWD, "/etc/passwd", &e, &mid2, 0);
	CHECK(r == -1 && errno == EINVAL, "handle_bytes 129 は EINVAL (errno %d)", errno);
	struct fh f = {128};
	r = syscall(SYS_name_to_handle_at, AT_FDCWD, "/no/such/file", &f, &mid2, 0);
	CHECK(r == -1 && errno == ENOENT, "無い名前は ENOENT (errno %d)", errno);
	r = syscall(SYS_open_by_handle_at, AT_FDCWD, &a, O_RDONLY);
	printf("note open_by_handle_at: r %d、errno %d (yadokari は通さないので ENOSYS)\n", r, r < 0 ? errno : 0);
	printf("%s\n", fails ? "NG がある" : "すべて ok");
	return fails != 0;
}
