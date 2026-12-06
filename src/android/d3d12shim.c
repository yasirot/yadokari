/*
 * Android (bionic) の libd3d12.so と libdxcore.so の代わり (yadokari の native_gpu。internal/android.md)。
 *
 * Mesa の d3d12 は D3D12 と DXCore の入口を dlopen("libd3d12.so") / dlopen("libdxcore.so") と dlsym で引く。WSL の
 * 本物は glibc のものなので bionic では読み込めない。yadokari の ydkproc は Windows のプロセスで、native_gpu の
 * ディストリでは /dev/dxg の ioctl (YDK_DXG_IOC_NATIVE) が Windows の d3d12.dll / dxcore.dll の関数の番地を渡す。
 * ここの関数は、それを初めて呼ばれたときに引いて、そのまま呼ぶ。呼び出し規約は Windows のもの (ms_abi)。Mesa も
 * YDK_MSABI でビルドし、関数の型 (WINAPI) と COM のメソッドを ms_abi で呼ぶ。
 *
 * 入口はどれも引数が 4 つまで (ms_abi ではレジスタで渡る) なので、4 つの引数をそのまま渡す。同じものを libd3d12.so と
 * libdxcore.so の 2 つの名前でビルドする (tools/build/mesa-android.sh)
 */
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MS __attribute__((ms_abi))
#define EXPORT __attribute__((visibility("default")))
#define YDK_DXG_IOC_NATIVE 0xc0404771u /* _IOWR('G', 0x71, 64 バイト) */
#define E_FAIL ((int32_t)0x80004005)

typedef int32_t(MS *fwd_fn)(void *, void *, void *, void *);

static void *native(const char *name)
{
	static int fd = -1;
	if (fd < 0)
		fd = open("/dev/dxg", O_RDWR | O_CLOEXEC);
	struct {
		char name[56];
		uint64_t fn;
	} a;
	memset(&a, 0, sizeof a);
	strncpy(a.name, name, sizeof a.name - 1);
	if (fd < 0 || ioctl(fd, YDK_DXG_IOC_NATIVE, &a) < 0)
		return NULL;
	return (void *)(uintptr_t)a.fn;
}

#define FWD(dll, name)                                                                                                 \
	EXPORT MS int32_t name(void *a, void *b, void *c, void *d)                                                     \
	{                                                                                                              \
		static fwd_fn f;                                                                                       \
		if (!f)                                                                                                \
			f = (fwd_fn)native(dll "!" #name);                                                             \
		return f ? f(a, b, c, d) : E_FAIL;                                                                     \
	}

FWD("d3d12.dll", D3D12CreateDevice)
FWD("d3d12.dll", D3D12GetDebugInterface)
FWD("d3d12.dll", D3D12GetInterface)
FWD("d3d12.dll", D3D12EnableExperimentalFeatures)
FWD("d3d12.dll", D3D12SerializeRootSignature)
FWD("d3d12.dll", D3D12SerializeVersionedRootSignature)
FWD("d3d12.dll", D3D12CreateRootSignatureDeserializer)
FWD("d3d12.dll", D3D12CreateVersionedRootSignatureDeserializer)
FWD("dxcore.dll", DXCoreCreateAdapterFactory)
