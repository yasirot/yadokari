/*
 * /dev/dri/renderD128 を virtio-gpu (virgl) に見せる (試し。環境変数 YDK_VIRGL)。
 *
 * Mesa の virgl のドライバ (DRM の winsys) が出す virtio-gpu の ioctl を、virglrenderer の vtest の通信 (unix
 * ソケット) に置き換えて受け側 (virgl_test_server。Mesa の d3d12 で GPU を使う) に送る。QEMU の virtio-gpu の 3D と
 * 同じく、Gallium の命令の列 (EXECBUFFER) は受け側の virglrenderer が OpenGL で実行する。
 *
 * - YDK_VIRGL=<受け側のソケットのパス> を持つプロセスだけ (start.c が読む)。無ければ今まで通り vgem (drm.c)
 * - DRM の fd (の番号) ごとに受け側への接続を 1 つ持つ (Linux の drm_file にあたる。close と dup は追う)。接続は
 *   その fd の最初の ioctl で作る。fork の子は親の接続 (同じソケット) を使わず、作り直す
 * - 資源は vtest の RESOURCE_CREATE2。受け側が作る共有メモリ (memfd) がゲストの側の写し (virtio-gpu の backing) で、
 *   DRM の fd の mmap はその memfd の写像に替える (sys.c の do_mmap_)。転送 (TRANSFER_TO/FROM_HOST) はその中の位置で
 *   頼む。受け側は vtest の命令を順に処理するので、転送と描画の順は送った順になる
 * - fence の fd は無し (版を 0.0 にする)。Mesa は資源の busy を聞いて待つ (WAIT → vtest の BUSY_WAIT。受け側の
 *   待ちは資源ごとでなく全体)
 * - まだ無いもの: PRIME (dmabuf の書き出しと取り込み)、blob の資源、CONTEXT_INIT
 */
#include <string.h>
#include <stdlib.h>
#include <lkl.h>
#include "runtime.h"

#define EINTR_ 4
#define EIO_ 5
#define ENOMEM_ 12
#define EFAULT_ 14
#define EBUSY_ 16
#define ENODEV_ 19
#define EINVAL_ 22
#define EOPNOTSUPP_ 95

/* vtest の命令 (virglrenderer の vtest/vtest_protocol.h)。見出しは [長さ (4 バイト単位)、命令] */
#define VCMD_RESOURCE_UNREF 3
#define VCMD_SUBMIT_CMD 6
#define VCMD_RESOURCE_BUSY_WAIT 7
#define VCMD_CREATE_RENDERER 8
#define VCMD_PING_PROTOCOL_VERSION 10
#define VCMD_PROTOCOL_VERSION 11
#define VCMD_RESOURCE_CREATE2 12
#define VCMD_TRANSFER_GET2 13
#define VCMD_TRANSFER_PUT2 14
#define VCMD_GET_CAPSET 16

/* virtio-gpu の ioctl の番号 (DRM_COMMAND_BASE 0x40 + n。include/uapi/drm/virtgpu_drm.h) */
#define VG_MAP 0x41
#define VG_EXECBUFFER 0x42
#define VG_GETPARAM 0x43
#define VG_RESOURCE_CREATE 0x44
#define VG_RESOURCE_INFO 0x45
#define VG_TRANSFER_FROM_HOST 0x46
#define VG_TRANSFER_TO_HOST 0x47
#define VG_WAIT 0x48
#define VG_GET_CAPS 0x49
#define VG_RESOURCE_CREATE_BLOB 0x4a
#define VG_CONTEXT_INIT 0x4b

static char vg_path[108];

void vgpu_env(const char *v)
{
	size_t n = strlen(v);
	if (n && n < sizeof vg_path)
		memcpy(vg_path, v, n + 1);
}

int vgpu_on(void)
{
	return vg_path[0] != 0;
}

/* GEM のハンドル (1 から) ごとの資源 */
struct vbo {
	u32 res;  /* 受け側の資源の番号 */
	u32 size; /* 写しの大きさ */
	i64 shm;  /* 写しの memfd (LKL の fd)。無ければ -1 */
	int used;
};

struct vfile {
	int refs;  /* この接続を指す fd の数 */
	DWORD pid; /* 接続を作ったプロセス */
	i64 sock;  /* 受け側への unix ソケット (LKL の fd)。切れたら -1 */
	struct vbo *bo;
	u32 nbo;
};

#define VG_MAX_FD 4096
static struct vfile *vf_of[VG_MAX_FD];
static SRWLOCK vg_lock = SRWLOCK_INIT;

/* --- 受け側との読み書き ------------------------------------------------------- */
/* シグナルで中断されたら、届いたシグナルを取っておいて (ioctl から戻ってから配送される) やり直す。
 * 通信の途中でやめると受け側との区切りがずれる */
static int interrupted(i64 r)
{
	if (r != -EINTR_ && !sig_is_restart(r))
		return 0;
	if (lkr_cur)
		sig_actionable();
	return 1;
}

static void vf_dead(struct vfile *f)
{
	if (f->sock >= 0) {
		lkr_log("/dev/dri: virgl の受け側との接続が切れました");
		LK1(__lkl__NR_close, f->sock);
		f->sock = -1;
	}
}

struct liov {
	u64 base, len;
};
struct lmsg {
	u64 name;
	u32 namelen, pad0;
	u64 iov, iovlen, control, controllen;
	int32_t flags, pad1;
};

/* a (na バイト) と b (nb バイト。アプリケーションのメモリでもよい) を続けて送る */
static int vf_send(struct vfile *f, const void *a, u64 na, const void *b, u64 nb)
{
	u64 done = 0, total = na + nb;
	for (int tries = 0; done < total && f->sock >= 0;) {
		struct liov iov[2];
		int n = 0;
		if (done < na)
			iov[n++] = (struct liov){(u64)a + done, na - done};
		if (nb) {
			u64 bo = done > na ? done - na : 0;
			iov[n++] = (struct liov){(u64)b + bo, nb - bo};
		}
		struct lmsg m = {0};
		m.iov = (u64)iov;
		m.iovlen = (u64)n;
		i64 r = LK3(__lkl__NR_sendmsg, f->sock, &m, 0x4000 /* MSG_NOSIGNAL */);
		if (interrupted(r) && ++tries < 10000)
			continue;
		if (r <= 0) {
			vf_dead(f);
			return -EIO_;
		}
		done += (u64)r;
	}
	return f->sock >= 0 ? 0 : -EIO_;
}

static int vf_recv(struct vfile *f, void *p, u64 n)
{
	u64 done = 0;
	for (int tries = 0; done < n && f->sock >= 0;) {
		i64 r = LK3(__lkl__NR_read, f->sock, (u8 *)p + done, n - done);
		if (interrupted(r) && ++tries < 10000)
			continue;
		if (r <= 0) {
			vf_dead(f);
			return -EIO_;
		}
		done += (u64)r;
	}
	return f->sock >= 0 ? 0 : -EIO_;
}

/* 受け側が SCM_RIGHTS で送る fd (1 バイトのデータに付く) */
static i64 vf_recv_fd(struct vfile *f)
{
	for (int tries = 0; f->sock >= 0;) {
		u8 c;
		struct liov iov = {(u64)&c, 1};
		u64 ctl[3] = {0, 0, 0}; /* cmsghdr (len、level、type) と int 1 つ = CMSG_SPACE(4) */
		struct lmsg m = {0};
		m.iov = (u64)&iov;
		m.iovlen = 1;
		m.control = (u64)ctl;
		m.controllen = sizeof ctl;
		i64 r = LK3(__lkl__NR_recvmsg, f->sock, &m, 0x40000000 /* MSG_CMSG_CLOEXEC */);
		if (interrupted(r) && ++tries < 10000)
			continue;
		if (r <= 0) {
			vf_dead(f);
			return -EIO_;
		}
		const u32 *h = (const u32 *)ctl;
		if (m.controllen < 20 || h[2] != 1 /* SOL_SOCKET */ || h[3] != 1 /* SCM_RIGHTS */)
			return -EIO_;
		return (i64)(int32_t)h[4];
	}
	return -EIO_;
}

/* 返事の見出しを読んで命令を確かめる。返り値は中身の長さ (4 バイト単位) か負のエラー */
static i64 vf_reply(struct vfile *f, u32 cmd)
{
	u32 h[2];
	if (vf_recv(f, h, sizeof h) < 0)
		return -EIO_;
	if (h[1] != cmd) {
		lkr_log("/dev/dri: virgl の受け側の返事が違います (命令 %u に %u)", cmd, h[1]);
		vf_dead(f);
		return -EIO_;
	}
	return h[0];
}

/* --- 接続 ---------------------------------------------------------------------- */
static struct vfile *vf_connect(void)
{
	i64 s = LK3(__lkl__NR_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */ | 02000000 /* SOCK_CLOEXEC */, 0);
	if (s < 0)
		return NULL;
	struct {
		u16 family;
		char path[108];
	} un = {1, {0}};
	size_t pl = strlen(vg_path);
	memcpy(un.path, vg_path, pl + 1);
	i64 r;
	do
		r = LK3(__lkl__NR_connect, s, &un, 2 + pl + 1);
	while (interrupted(r));
	if (r < 0) {
		lkr_log("/dev/dri: virgl の受け側 %s につなげません (%lld)", vg_path, (long long)r);
		LK1(__lkl__NR_close, s);
		return NULL;
	}
	/* アプリケーションの fd の番号の邪魔にならないように、上の方へ移す */
	u64 rl[2] = {0, 0};
	if (LK4(__lkl__NR_prlimit64, 0, 7 /* RLIMIT_NOFILE */, 0, rl) == 0 && rl[0] >= 256 && rl[0] < (1u << 20)) {
		i64 h = LK3(__lkl__NR_fcntl, s, 1030 /* F_DUPFD_CLOEXEC */, rl[0] - 128);
		if (h >= 0) {
			LK1(__lkl__NR_close, s);
			s = h;
		}
	}
	struct vfile *f = calloc(1, sizeof *f);
	if (!f) {
		LK1(__lkl__NR_close, s);
		return NULL;
	}
	f->pid = GetCurrentProcessId();
	f->sock = s;

	/* 最初は VCMD_CREATE_RENDERER (長さはバイト。名前は受け側のログに出る) */
	const char *nm = lkr_exe ? lkr_exe : "ydk";
	const char *sl = strrchr(nm, '/');
	if (sl)
		nm = sl + 1;
	u32 h1[2] = {(u32)strlen(nm) + 1, VCMD_CREATE_RENDERER};
	/* 版の取り決め (Mesa の virgl_vtest_negotiate_version と同じ手順): PING と、古い受け側のための空の BUSY_WAIT */
	u32 ping[6] = {0, VCMD_PING_PROTOCOL_VERSION, 2, VCMD_RESOURCE_BUSY_WAIT, 0, 0};
	u32 h[2], v[3] = {1, VCMD_PROTOCOL_VERSION, 3}, ver = 0, dummy;
	if (vf_send(f, h1, sizeof h1, nm, h1[0]) < 0 || vf_send(f, ping, sizeof ping, NULL, 0) < 0 ||
	    vf_recv(f, h, sizeof h) < 0)
		goto fail;
	if (h[1] != VCMD_PING_PROTOCOL_VERSION) {
		lkr_log("/dev/dri: virgl の受け側が古すぎます (版の取り決めが無い)");
		goto fail;
	}
	if (vf_reply(f, VCMD_RESOURCE_BUSY_WAIT) < 0 || vf_recv(f, &dummy, 4) < 0 || vf_send(f, v, sizeof v, NULL, 0) < 0 ||
	    vf_reply(f, VCMD_PROTOCOL_VERSION) < 0 || vf_recv(f, &ver, 4) < 0)
		goto fail;
	if (ver < 3) {
		lkr_log("/dev/dri: virgl の受け側の版が %u です (3 が要ります)", ver);
		goto fail;
	}
	lkr_log("/dev/dri: virgl の受け側 %s につなぎました (版 %u)", vg_path, ver);
	return f;
fail:
	vf_dead(f);
	free(f);
	return NULL;
}

/* fd が指す接続を 1 つ減らし、無くなったら閉じる (受け側は接続が切れると、その文脈と資源を捨てる) */
static void vf_unref(struct vfile *f)
{
	if (!f || --f->refs > 0)
		return;
	if (f->pid == GetCurrentProcessId()) {
		for (u32 i = 0; i < f->nbo; i++)
			if (f->bo[i].used && f->bo[i].shm >= 0)
				LK1(__lkl__NR_close, f->bo[i].shm);
		if (f->sock >= 0)
			LK1(__lkl__NR_close, f->sock);
	}
	/* fork の子では閉じない (fd は CLOEXEC なので execve で閉じる。子がもう閉じて番号が使い回されていることがある) */
	free(f->bo);
	free(f);
}

/* fd の接続 (vg_lock の下で)。無ければ作る。fork の子に残った親の接続は捨てる */
static struct vfile *vf_get(i64 fd)
{
	if (fd < 0 || fd >= VG_MAX_FD)
		return NULL;
	struct vfile *f = vf_of[fd];
	if (f && f->pid != GetCurrentProcessId()) {
		vf_unref(f);
		vf_of[fd] = f = NULL;
	}
	if (!f) {
		f = vf_connect();
		if (!f)
			return NULL;
		f->refs = 1;
		vf_of[fd] = f;
	}
	return f;
}

int vgpu_is_fd(i64 fd)
{
	return fd >= 0 && fd < VG_MAX_FD && __atomic_load_n(&vf_of[fd], __ATOMIC_RELAXED) != NULL;
}

/* close、dup、dup2、dup3、fcntl(F_DUPFD) (x86-64 の番号。dxg.c の dxg_fd_op と同じ) */
void vgpu_fd_op(u64 nr, const i64 *a, i64 r)
{
	if (!vgpu_on() || r < 0)
		return;
	i64 to = -1;
	switch (nr) {
	case 3:
		to = a[0];
		break;
	case 32:
	case 33:
	case 292:
		to = r != a[0] ? r : -1;
		break;
	case 72:
		to = (a[1] == 0 || a[1] == 1030) ? r : -1;
		break;
	}
	if (to < 0 || to >= VG_MAX_FD)
		return;
	/* DRM の fd に関わらない close と dup はロックを取らない (ほかのスレッドが WAIT で受け側を待っていることがある) */
	if (!vgpu_is_fd(to) && (nr == 3 || !vgpu_is_fd(a[0])))
		return;
	AcquireSRWLockExclusive(&vg_lock);
	vf_unref(vf_of[to]); /* close か、dup2 で上書きされた fd */
	vf_of[to] = NULL;
	if (nr != 3 && a[0] >= 0 && a[0] < VG_MAX_FD && vf_of[a[0]]) {
		vf_of[to] = vf_of[a[0]];
		vf_of[to]->refs++;
	}
	ReleaseSRWLockExclusive(&vg_lock);
}

/* --- 資源 ---------------------------------------------------------------------- */
static struct vbo *bo_get(struct vfile *f, u32 h)
{
	return h && h <= f->nbo && f->bo[h - 1].used ? &f->bo[h - 1] : NULL;
}

static u32 bo_new(struct vfile *f)
{
	for (u32 i = 0; i < f->nbo; i++)
		if (!f->bo[i].used)
			return i + 1;
	u32 n = f->nbo ? f->nbo * 2 : 64;
	struct vbo *nb = realloc(f->bo, n * sizeof *nb);
	if (!nb)
		return 0;
	memset(nb + f->nbo, 0, (n - f->nbo) * sizeof *nb);
	f->bo = nb;
	u32 h = f->nbo + 1;
	f->nbo = n;
	return h;
}

static void bo_close(struct vfile *f, struct vbo *b)
{
	u32 c[3] = {1, VCMD_RESOURCE_UNREF, b->res};
	vf_send(f, c, sizeof c, NULL, 0);
	if (b->shm >= 0)
		LK1(__lkl__NR_close, b->shm);
	memset(b, 0, sizeof *b);
}

/* mmap(DRM の fd, MAP の位置) を資源の写しの memfd に替える (sys.c の do_mmap_)。替えたら 1 で *nfd、DRM の fd で
 * なければ 0、資源が無ければ負のエラー */
int vgpu_mmap_fd(i64 fd, i64 off, i64 *nfd)
{
	if (!vgpu_is_fd(fd))
		return 0;
	int ret = -EINVAL_;
	AcquireSRWLockShared(&vg_lock);
	struct vfile *f = vf_of[fd];
	if (f && f->pid == GetCurrentProcessId()) {
		struct vbo *b = ((u64)off & 0xffffffffull) ? NULL : bo_get(f, (u32)((u64)off >> 32));
		if (b && b->shm >= 0) {
			*nfd = b->shm;
			ret = 1;
		}
	} else if (!f) {
		ret = 0;
	}
	ReleaseSRWLockShared(&vg_lock);
	return ret;
}

/* --- ioctl ---------------------------------------------------------------------- */
static i64 getparam(i64 arg)
{
	u64 p[2];
	if (uc_copy(p, (const void *)arg, sizeof p) < 0)
		return -EFAULT_;
	u32 v;
	switch (p[0]) {
	case 1: /* VIRTGPU_PARAM_3D_FEATURES */
	case 2: /* CAPSET_QUERY_FIX (capset 2 を聞いてよい) */
		v = 1;
		break;
	case 3: /* RESOURCE_BLOB */
	case 4: /* HOST_VISIBLE */
	case 5: /* CROSS_DEVICE */
	case 6: /* CONTEXT_INIT */
		v = 0;
		break;
	case 7: /* SUPPORTED_CAPSET_IDs: VIRGL と VIRGL2 */
		v = (1u << 1) | (1u << 2);
		break;
	default:
		return -EINVAL_;
	}
	/* Linux の virtio-gpu も int の大きさだけ書く */
	return uc_copy((void *)p[1], &v, sizeof v) < 0 ? -EFAULT_ : 0;
}

static i64 get_caps(struct vfile *f, i64 arg)
{
	struct {
		u32 id, ver;
		u64 addr;
		u32 size, pad;
	} a;
	if (uc_copy(&a, (const void *)arg, sizeof a) < 0)
		return -EFAULT_;
	u32 c[4] = {2, VCMD_GET_CAPSET, a.id, a.ver}, valid = 0;
	if (vf_send(f, c, sizeof c, NULL, 0) < 0)
		return -EIO_;
	i64 n = vf_reply(f, VCMD_GET_CAPSET);
	if (n < 1 || vf_recv(f, &valid, 4) < 0)
		return -EIO_;
	u64 bytes = (u64)(n - 1) * 4;
	u8 *buf = bytes ? malloc(bytes) : NULL;
	if (bytes && !buf) {
		vf_dead(f);
		return -ENOMEM_;
	}
	if (bytes && vf_recv(f, buf, bytes) < 0) {
		free(buf);
		return -EIO_;
	}
	i64 r = 0;
	if (!valid)
		r = -EINVAL_; /* 無い capset (Mesa は capset 6 (native context) を聞いてから virgl にする) */
	else if (a.size && uc_copy((void *)a.addr, buf, a.size < bytes ? a.size : bytes) < 0)
		r = -EFAULT_;
	free(buf);
	return r;
}

static i64 resource_create(struct vfile *f, i64 arg)
{
	u32 a[14]; /* target、format、bind、width、height、depth、array_size、last_level、nr_samples、flags、
		     bo_handle、res_handle、size、stride */
	if (uc_copy(a, (const void *)arg, sizeof a) < 0)
		return -EFAULT_;
	u32 h = bo_new(f);
	if (!h)
		return -ENOMEM_;
	u32 c[13] = {11, VCMD_RESOURCE_CREATE2, 0, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[12]};
	u32 res = 0;
	if (vf_send(f, c, sizeof c, NULL, 0) < 0 || vf_reply(f, VCMD_RESOURCE_CREATE2) != 1 || vf_recv(f, &res, 4) < 0)
		return -EIO_;
	i64 shm = -1;
	if (a[12]) {
		shm = vf_recv_fd(f);
		if (shm < 0) {
			u32 u[3] = {1, VCMD_RESOURCE_UNREF, res};
			vf_send(f, u, sizeof u, NULL, 0);
			return -EIO_;
		}
	}
	f->bo[h - 1] = (struct vbo){res, a[12], shm, 1};
	a[10] = h;
	a[11] = res;
	if (uc_copy((void *)arg, a, sizeof a) < 0) {
		bo_close(f, &f->bo[h - 1]);
		return -EFAULT_;
	}
	return 0;
}

static i64 transfer(struct vfile *f, i64 arg, u32 cmd)
{
	u32 a[11]; /* bo_handle、box (x、y、z、w、h、d)、level、offset、stride、layer_stride */
	if (uc_copy(a, (const void *)arg, sizeof a) < 0)
		return -EFAULT_;
	struct vbo *b = bo_get(f, a[0]);
	if (!b)
		return -2; /* ENOENT (Linux の virtio-gpu と同じ) */
	/* 写しの無い資源 (多重サンプル) は受け側が転送を断り、接続を切ってしまう */
	if (!b->size || a[8] >= b->size)
		return -EINVAL_;
	/* TRANSFER_GET2 / PUT2: 資源、level、x、y、z、w、h、d、データの大きさ (版 2 から使わない)、写しの中の位置 */
	u32 c[12] = {10, cmd, b->res, a[7], a[1], a[2], a[3], a[4], a[5], a[6], 0, a[8]};
	return vf_send(f, c, sizeof c, NULL, 0) < 0 ? -EIO_ : 0;
}

static i64 wait_bo(struct vfile *f, i64 arg)
{
	u32 a[2]; /* handle、flags (VIRTGPU_WAIT_NOWAIT 1) */
	if (uc_copy(a, (const void *)arg, sizeof a) < 0)
		return -EFAULT_;
	struct vbo *b = bo_get(f, a[0]);
	if (!b)
		return -2;
	u32 c[4] = {2, VCMD_RESOURCE_BUSY_WAIT, b->res, (a[1] & 1) ? 0 : 1 /* VCMD_BUSY_WAIT_FLAG_WAIT */}, busy = 0;
	if (vf_send(f, c, sizeof c, NULL, 0) < 0 || vf_reply(f, VCMD_RESOURCE_BUSY_WAIT) != 1 || vf_recv(f, &busy, 4) < 0)
		return -EIO_;
	return busy ? -EBUSY_ : 0;
}

static i64 execbuffer(struct vfile *f, i64 arg, u32 iosize)
{
	struct {
		u32 flags, size;
		u64 command, bo_handles;
		u32 num_bo_handles;
		int32_t fence_fd;
	} a = {0};
	if (iosize < sizeof a)
		return -EINVAL_;
	if (uc_copy(&a, (const void *)arg, sizeof a) < 0)
		return -EFAULT_;
	/* fence の fd とリングは無い (版 0.0 なので Mesa は使わない) */
	if (a.flags || !a.size || (a.size & 3))
		return -EINVAL_;
	/* 資源は作ったときに文脈に付いている (vtest) ので、bo_handles は見ない */
	u32 h[2] = {a.size / 4, VCMD_SUBMIT_CMD};
	return vf_send(f, h, sizeof h, (const void *)a.command, a.size) < 0 ? -EIO_ : 0;
}

/* drm.c から: virtio-gpu の ioctl と GEM_CLOSE。扱ったら 1 で *ret */
int vgpu_ioctl(i64 fd, u64 cmd, i64 arg, i64 *ret)
{
	u32 nr = (u32)(cmd & 0xff), iosize = (u32)((cmd >> 16) & 0x3fff);
	if (nr == VG_GETPARAM) {
		*ret = getparam(arg);
		return 1;
	}
	if (nr != 0x09 /* GEM_CLOSE */ && (nr < VG_MAP || nr > VG_CONTEXT_INIT))
		return 0;
	if (nr == VG_RESOURCE_CREATE_BLOB || nr == VG_CONTEXT_INIT) {
		*ret = -EINVAL_; /* GETPARAM で無いと答えている */
		return 1;
	}
	AcquireSRWLockExclusive(&vg_lock);
	struct vfile *f = vf_get(fd);
	i64 r;
	if (!f) {
		r = -ENODEV_;
		goto out;
	}
	if (f->sock < 0) {
		r = -EIO_;
		goto out;
	}
	switch (nr) {
	case 0x09: { /* GEM_CLOSE */
		u32 a[2];
		struct vbo *b;
		if (uc_copy(a, (const void *)arg, sizeof a) < 0)
			r = -EFAULT_;
		else if (!(b = bo_get(f, a[0])))
			r = -EINVAL_;
		else {
			bo_close(f, b);
			r = 0;
		}
		break;
	}
	case VG_MAP: {
		u64 a[2]; /* offset、handle */
		if (uc_copy(a, (const void *)arg, sizeof a) < 0) {
			r = -EFAULT_;
			break;
		}
		struct vbo *b = bo_get(f, (u32)a[1]);
		if (!b) {
			r = -2;
			break;
		}
		if (b->shm < 0) {
			r = -EINVAL_;
			break;
		}
		/* mmap の位置: ハンドルを上の 32 ビットに (vgpu_mmap_fd が引く) */
		a[0] = (u64)(u32)a[1] << 32;
		r = uc_copy((void *)arg, a, 8) < 0 ? -EFAULT_ : 0;
		break;
	}
	case VG_EXECBUFFER:
		r = execbuffer(f, arg, iosize);
		break;
	case VG_RESOURCE_CREATE:
		r = resource_create(f, arg);
		break;
	case VG_RESOURCE_INFO: {
		u32 a[4]; /* bo_handle、res_handle、size、blob_mem */
		struct vbo *b;
		if (uc_copy(a, (const void *)arg, sizeof a) < 0) {
			r = -EFAULT_;
			break;
		}
		if (!(b = bo_get(f, a[0]))) {
			r = -2;
			break;
		}
		a[1] = b->res;
		a[2] = b->size;
		a[3] = 0;
		r = uc_copy((void *)arg, a, sizeof a) < 0 ? -EFAULT_ : 0;
		break;
	}
	case VG_TRANSFER_FROM_HOST:
		r = transfer(f, arg, VCMD_TRANSFER_GET2);
		break;
	case VG_TRANSFER_TO_HOST:
		r = transfer(f, arg, VCMD_TRANSFER_PUT2);
		break;
	case VG_WAIT:
		r = wait_bo(f, arg);
		break;
	case VG_GET_CAPS:
		r = get_caps(f, arg);
		break;
	default:
		r = -EINVAL_;
		break;
	}
out:
	ReleaseSRWLockExclusive(&vg_lock);
	*ret = r;
	return 1;
}
