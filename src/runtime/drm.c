/*
 * /dev/dri/renderD128 (LKL のパッチ 0036 の char device 226:128) の ioctl を ydkproc で答える。
 *
 * バッファの実体は Mesa の d3d12 が /dev/dxg で作る共有の D3D12 テクスチャで、dmabuf の fd はその共有ハンドルの
 * fd (dxg.c。fork や SCM_RIGHTS でほかのプロセスに渡せる)。DRM のデバイスは、libdrm、Mesa の GBM と EGL、
 * Hyprland の Aquamarine が名前と機能を確かめる入口としてだけ要るので、ここでは確かめる ioctl だけを答える。
 * 名前は vgem (Mesa の pipe-loader がハードウェアのドライバとして扱わず、kms_swrast の道で GALLIUM_DRIVER の
 * d3d12 を作る)。sysfs と /dev のノードはカーネル (0036) と ydkd (boot.c) が作る。
 */
#include <string.h>
#include <lkl.h>
#include "runtime.h"

#define DRM_IOCTL_TYPE 0x64 /* 'd' */
#define EBADF 9
#define EFAULT 14
#define EACCES 13
#define EINVAL 22
#define EOPNOTSUPP 95

/* struct drm_version (x86-64) */
struct drm_version_u {
	int major, minor, patchlevel, pad;
	u64 name_len, name, date_len, date, desc_len, desc;
};

static int is_drm(i64 fd)
{
	struct lkl_stat st;
	if (LK4(__lkl__NR_newfstatat, fd, "", &st, LKL_AT_EMPTY_PATH) < 0)
		return 0;
	return (st.st_mode & 0170000) == 0020000 && ((st.st_rdev >> 8) & 0xfff) == 226;
}

int drm_is_ioctl(i64 fd, u64 cmd)
{
	if (((cmd >> 8) & 0xff) != DRM_IOCTL_TYPE)
		return 0;
	/* virtio-gpu (virtgpu.c) の接続のある fd は DRM の fd (close と dup を追っている)。ioctl ごとに fstat しない */
	return vgpu_is_fd(fd) || is_drm(fd);
}

/* drm_copy_field と同じ: 入る分だけ写し、長さは文字列の長さにする */
static int put_field(u64 *len, u64 uptr, const char *s)
{
	u64 n = strlen(s);
	if (uptr && *len && uc_copy((void *)uptr, s, n < *len ? n : *len) < 0)
		return -1;
	*len = n;
	return 0;
}

static u8 logged[256 / 8];

i64 drm_ioctl(i64 fd, u64 cmd, i64 arg)
{
	u32 nr = (u32)(cmd & 0xff);
	/* YDK_VIRGL のプロセスは virtio-gpu (virgl) に見せる (virtgpu.c) */
	int virgl = vgpu_on();
	i64 vr;
	if (virgl && vgpu_ioctl(fd, cmd, arg, &vr))
		return vr;
	switch (nr) {
	case 0x00: { /* DRM_IOCTL_VERSION */
		struct drm_version_u v;
		if (uc_copy(&v, (const void *)arg, sizeof v) < 0)
			return -EFAULT;
		/* virtio_gpu は版 0.0 (Mesa の virgl は 0.1 から fence の fd を使う。ここには無い) */
		v.major = virgl ? 0 : 1, v.minor = 0, v.patchlevel = 0;
		if (put_field(&v.name_len, v.name, virgl ? "virtio_gpu" : "vgem") < 0 ||
		    put_field(&v.date_len, v.date, virgl ? "0" : "20120112") < 0 ||
		    put_field(&v.desc_len, v.desc, virgl ? "virtio GPU and 3D (vtest)" : "Virtual GEM provider") < 0)
			return -EFAULT;
		return uc_copy((void *)arg, &v, sizeof v) < 0 ? -EFAULT : 0;
	}
	case 0x0c: { /* DRM_IOCTL_GET_CAP */
		u64 c[2];
		if (uc_copy(c, (const void *)arg, sizeof c) < 0)
			return -EFAULT;
		if (c[0] != 5 /* DRM_CAP_PRIME */)
			return -EINVAL;
		c[1] = virgl ? 0 : 1 | 2; /* DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT (virgl ではまだ無い) */
		return uc_copy((void *)arg, c, sizeof c) < 0 ? -EFAULT : 0;
	}
	case 0x0d: /* DRM_IOCTL_SET_CLIENT_CAP: 原子的なモード設定などは KMS が無いので無い */
		return -EOPNOTSUPP;
	case 0x11: /* DRM_IOCTL_AUTH_MAGIC: render node は master にならない (drmIsMaster が偽) */
		return -EACCES;
	case 0x09: /* DRM_IOCTL_GEM_CLOSE: GEM のハンドルは本物ではないので、閉じるものも無い */
		return 0;
	case 0x2e: { /* DRM_IOCTL_PRIME_FD_TO_HANDLE: Hyprland は dmabuf を受け取ると、開けるかをこれで確かめる */
		if (virgl)
			return -EOPNOTSUPP; /* virgl の資源の取り込みはまだ無い */
		struct {
			u32 handle, flags;
			int fd;
		} ph;
		if (uc_copy(&ph, (const void *)arg, sizeof ph) < 0)
			return -EFAULT;
		if (ph.fd < 0)
			return -EBADF;
		/* 中身は共有テクスチャの fd で、使う側 (Mesa の d3d12) が fd から開く。ハンドルは名目だけ (fd ごとに別) */
		ph.handle = (u32)ph.fd + 1;
		return uc_copy((void *)arg, &ph, sizeof ph) < 0 ? -EFAULT : 0;
	}
	default:
		if (!(logged[nr >> 3] & (1 << (nr & 7)))) {
			logged[nr >> 3] |= (u8)(1 << (nr & 7));
			lkr_log("/dev/dri: 答えない ioctl 0x%llx", (unsigned long long)cmd);
		}
		return -EINVAL;
	}
}
