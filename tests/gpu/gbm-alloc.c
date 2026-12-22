/*
 * GBM の試し: render node でデバイスを作り、バッファを作って dmabuf の fd を取る。ディストリの libgbm がどのバックエンドを
 * 読んだか (gbm_device_get_backend_name) も出す。native_gpu のディストリに差し込んだ yadokari の Mesa
 * (internal/ideas/mesa-native.md) を、環境変数なしで確かめる。fd の大きさ (lseek) は stride × 高さ以上でないといけない
 * (KWin 6 は足りないとアプリを切る)。幅 × 4 が 256 の倍数でない大きさでも見る:
 *   cc -O2 -o gbm-alloc gbm-alloc.c -lgbm && env -i ./gbm-alloc
 */
#include <fcntl.h>
#include <gbm.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	int fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	struct gbm_device *dev = gbm_create_device(fd);
	if (!dev) {
		fprintf(stderr, "gbm_create_device: 失敗\n");
		return 1;
	}
	printf("backend: %s\n", gbm_device_get_backend_name(dev));
	static const uint32_t dims[][2] = {{256, 128}, {1000, 700}, {2557, 1417}, {32, 32}};
	int bad = 0;
	for (unsigned i = 0; i < sizeof dims / sizeof dims[0]; i++) {
		struct gbm_bo *bo = gbm_bo_create(dev, dims[i][0], dims[i][1], GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING);
		if (!bo) {
			fprintf(stderr, "gbm_bo_create: 失敗\n");
			return 1;
		}
		int bfd = gbm_bo_get_fd(bo);
		off_t size = bfd >= 0 ? lseek(bfd, 0, SEEK_END) : -1;
		long long need = (long long)gbm_bo_get_stride(bo) * gbm_bo_get_height(bo);
		/* lseek の使えない fd (-1) は、受け取る側が大きさを見ない */
		int ok = bfd >= 0 && (size == -1 || size >= need);
		printf("%s bo: %ux%u stride %u, dmabuf fd %d (大きさ %lld、stride × 高さ %lld)\n", ok ? "ok  " : "FAIL",
		       gbm_bo_get_width(bo), gbm_bo_get_height(bo), gbm_bo_get_stride(bo), bfd, (long long)size, need);
		bad += !ok;
		if (bfd >= 0)
			close(bfd);
		gbm_bo_destroy(bo);
	}
	gbm_device_destroy(dev);
	close(fd);
	return bad != 0;
}
