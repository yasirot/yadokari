/*
 * 32 ビットの Vulkan の ICD (Linux の i386 の .so)。中身は yadokari の ydkproc の中の 64 ビットの Vulkan のドライバー
 * (Windows の DLL) で、コマンドを呼ぶたびに引数の並び (cdecl のスタック) の番地を yadokari だけの syscall で渡す
 * (internal/vk32.md、src/runtime/vk32.c)。libc は glibc でも bionic でもよいように、使うのは getauxval と mmap と
 * strcmp だけ (-nostdlib でリンクし、読み込まれたプロセスの libc から引く)
 *
 *   gcc -m32 -O2 -fPIC -shared -nostdlib -ffreestanding -fvisibility=hidden -I<vulkan のヘッダ> -I<gen.py の出力> \
 *       -o libvulkan_ydk32.so icd.c
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define VK32_NR 0x7ff0             /* yadokari だけの i386 の syscall の番号 (src/runtime/ia32.c) */
#define VK32_INIT 0xffffffffu      /* 初め: ディスパッチできるハンドル用の領域と、表の印 (VK32_ABI。gen.py) を渡す */
#define VK32_POOL (1u << 20)        /* その大きさ。1 つ 16 バイト (先頭 4 バイトはローダーのもの、+8 に 64 ビットの値) */

#define EXPORT __attribute__((visibility("default")))
#define HIDDEN __attribute__((visibility("hidden")))

extern unsigned long getauxval(unsigned long);
extern void *mmap(void *, unsigned int, int, int, int, long);
extern int strcmp(const char *, const char *);

static void *sysinfo; /* AT_SYSINFO (__kernel_vsyscall)。yadokari では速い経路 */
static int state;     /* 0: まだ、1: 初め中、2: 済み、3: 使えない */

static long vk32_sys(long a, long b, long c)
{
	long r;
	void *f = sysinfo;
	if (f)
		__asm__ volatile("call *%%esi" : "=a"(r) : "a"(VK32_NR), "b"(a), "c"(b), "d"(c), "S"(f) : "memory");
	else
		__asm__ volatile("int $0x80" : "=a"(r) : "a"(VK32_NR), "b"(a), "c"(b), "d"(c) : "memory");
	return r;
}

static unsigned vk32_abi(void); /* 表の印 (下の vk32_stubs.c の VK32_ABI) */

static int vk32_init(void)
{
	int s = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
	if (s >= 2)
		return s == 2;
	int z = 0;
	if (__atomic_compare_exchange_n(&state, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		sysinfo = (void *)getauxval(32 /* AT_SYSINFO */);
		void *pool = mmap(0, VK32_POOL, 3 /* PROT_READ | PROT_WRITE */, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, -1, 0);
		long r = pool == (void *)-1 ? -12 : vk32_sys(VK32_INIT, (long)pool, vk32_abi());
		__atomic_store_n(&state, r == 0 ? 2 : 3, __ATOMIC_RELEASE);
	}
	while ((s = __atomic_load_n(&state, __ATOMIC_ACQUIRE)) < 2)
		__asm__ volatile("pause");
	return s == 2;
}

HIDDEN unsigned long long vk32_enter(unsigned id, const void *args)
{
	unsigned long long ret = 0;
	if (!vk32_init() || vk32_sys(id, (long)args, (long)&ret) < 0)
		return (unsigned)VK_ERROR_INITIALIZATION_FAILED;
	return ret;
}

/* eax = コマンドの番号、4(%esp) から引数。戻り値は edx:eax (64 ビットの値も 32 ビットの値も) */
__asm__(".text\n"
	".globl vk32_enter_asm\n"
	".hidden vk32_enter_asm\n"
	"vk32_enter_asm:\n"
	"  lea 4(%esp), %edx\n"
	"  sub $4, %esp\n"     /* 呼ぶところで 16 バイトにそろえる */
	"  push %edx\n"
	"  push %eax\n"
	"  call vk32_enter\n"
	"  add $12, %esp\n"
	"  ret\n");

#include "vk32_stubs.c"

static unsigned vk32_abi(void)
{
	return VK32_ABI;
}

PFN_vkVoidFunction VKAPI_CALL vk32_gipa(VkInstance instance, const char *name)
{
	(void)instance;
	if (!name || !vk32_init())
		return 0;
	return vk32_lookup(name);
}

PFN_vkVoidFunction VKAPI_CALL vk32_gdpa(VkDevice device, const char *name)
{
	(void)device;
	if (!name || !vk32_init())
		return 0;
	return vk32_lookup(name);
}

EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name)
{
	return vk32_gipa(instance, name);
}

EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name)
{
	return vk32_gipa(instance, name);
}

EXPORT VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version)
{
	if (*version > 5)
		*version = 5;
	return VK_SUCCESS;
}

#ifdef __ANDROID__
/*
 * Android の Vulkan の HAL (/vendor/lib/hw/vulkan.<名前>.so。hardware/libhardware の hwvulkan.h)。ローダー (libvulkan.so) は
 * hw_get_module("vulkan") で HMI を引き、open で hwvulkan_device_t を受け取る。ディスパッチできるハンドルの先頭は
 * HWVULKAN_DISPATCH_MAGIC (0x01CDC0DE。ICD_LOADER_MAGIC と同じ値) で、64 ビットの側 (vk32.c) が入れる
 */
struct hw_module_t;
struct hw_device_t;
struct hw_module_methods_t {
	int (*open)(const struct hw_module_t *module, const char *id, struct hw_device_t **device);
};
struct hw_module_t {
	uint32_t tag;
	uint16_t module_api_version, hal_api_version;
	const char *id, *name, *author;
	struct hw_module_methods_t *methods;
	void *dso;
	uint32_t reserved[32 - 7];
};
struct hw_device_t {
	uint32_t tag, version;
	struct hw_module_t *module;
	uint32_t reserved[12];
	int (*close)(struct hw_device_t *device);
};
typedef struct {
	struct hw_device_t common;
	PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
	PFN_vkCreateInstance CreateInstance;
	PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
} hwvulkan_device_t;

#define TAG(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static int hal_close(struct hw_device_t *d)
{
	(void)d;
	return 0;
}

EXPORT struct hw_module_t HMI;
static hwvulkan_device_t hal_device;

static int hal_open(const struct hw_module_t *module, const char *id, struct hw_device_t **device)
{
	(void)id;
	if (!vk32_init())
		return -19; /* ENODEV: yadokari でない、か 64 ビットの側のドライバーを読めない */
	hal_device.common.tag = TAG('H', 'W', 'D', 'T');
	hal_device.common.version = (1u << 16) | VK_HEADER_VERSION; /* HWVULKAN_DEVICE_API_VERSION_0_1 */
	hal_device.common.module = (struct hw_module_t *)module;
	hal_device.common.close = hal_close;
	hal_device.EnumerateInstanceExtensionProperties =
		(PFN_vkEnumerateInstanceExtensionProperties)vk32_lookup("vkEnumerateInstanceExtensionProperties");
	hal_device.CreateInstance = (PFN_vkCreateInstance)vk32_lookup("vkCreateInstance");
	hal_device.GetInstanceProcAddr = vk32_gipa;
	*device = &hal_device.common;
	return 0;
}

static struct hw_module_methods_t hal_methods = {hal_open};
EXPORT struct hw_module_t HMI = {
	.tag = TAG('H', 'W', 'M', 'T'),
	.module_api_version = 1, /* HWVULKAN_MODULE_API_VERSION_0_1 */
	.hal_api_version = 0x0100,
	.id = "vulkan",
	.name = "yadokari 32-bit Vulkan bridge",
	.author = "yadokari",
	.methods = &hal_methods,
};
#endif

/* ローダーを通さずにリンクする試し用 */
EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	return vk32_gipa(instance, name);
}
