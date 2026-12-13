/*
 * 実験: Mesa の dzn (vulkan_dzn.dll) に 4GB より下のメモリーを VK_EXT_external_memory_host で取り込ませ、GPU が書いた値が
 * そのメモリーに見えるかを確かめる (32 ビットの Vulkan のブリッジの vkMapMemory をコピーなしにできるか。internal/vk32.md)。
 *   hostptr.exe <vulkan_dzn.dll> [デバイスの番号]
 * 試す形: VirtualAlloc の割り当ての先頭、同じ割り当ての途中 (64KB 先)、ページファイルの区画のビュー (MapViewOfFileEx)
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#define SZ (256u << 10)
#define CK(x)                                                                                                          \
	do {                                                                                                           \
		VkResult r_ = (x);                                                                                     \
		if (r_ != VK_SUCCESS) {                                                                                \
			printf("%s: %d\n", #x, r_);                                                                    \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

static void *low_alloc(int kind, HANDLE *sec)
{
	for (uintptr_t a = 0x20000000; a < 0xf0000000; a += 0x01000000) {
		void *p = NULL;
		if (kind == 2) {
			*sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 2 * SZ, NULL);
			p = MapViewOfFileEx(*sec, FILE_MAP_WRITE, 0, 0, 2 * SZ, (void *)a);
			if (!p)
				CloseHandle(*sec);
		} else {
			p = VirtualAlloc((void *)a, 2 * SZ, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		}
		if (p)
			return kind == 1 ? (char *)p + SZ : p;
	}
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	HMODULE m = LoadLibraryA(argc > 1 ? argv[1] : "vulkan_dzn.dll");
	PFN_vkGetInstanceProcAddr gipa = m ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(m, "vk_icdGetInstanceProcAddr") : NULL;
	if (!gipa)
		return 1;
	VkInstance inst = VK_NULL_HANDLE;
#define IF(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
	IF(vkCreateInstance);
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "hostptr", 1, "hostptr", 1, VK_API_VERSION_1_1};
	VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
	CK(vkCreateInstance(&ici, NULL, &inst));
	IF(vkEnumeratePhysicalDevices);
	IF(vkGetPhysicalDeviceProperties);
	IF(vkGetPhysicalDeviceMemoryProperties);
	IF(vkCreateDevice);
	IF(vkGetDeviceProcAddr);
	uint32_t n = 8;
	VkPhysicalDevice pds[8];
	CK(vkEnumeratePhysicalDevices(inst, &n, pds));
	uint32_t which = argc > 2 ? (uint32_t)atoi(argv[2]) : 0;
	if (which >= n)
		return 1;
	VkPhysicalDevice pd = pds[which];
	VkPhysicalDeviceProperties pp;
	vkGetPhysicalDeviceProperties(pd, &pp);
	printf("デバイス: %s\n", pp.deviceName);
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(pd, &mp);
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
		printf("メモリーの型 %u: 0x%x (ヒープ %u)\n", i, mp.memoryTypes[i].propertyFlags, mp.memoryTypes[i].heapIndex);
	float prio = 1;
	VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
	const char *ext[] = {"VK_EXT_external_memory_host", "VK_KHR_external_memory"};
	VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 2, ext};
	VkDevice dev;
	CK(vkCreateDevice(pd, &dci, NULL, &dev));
#define DF(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
	DF(vkGetMemoryHostPointerPropertiesEXT);
	DF(vkAllocateMemory);
	DF(vkFreeMemory);
	DF(vkCreateBuffer);
	DF(vkBindBufferMemory);
	DF(vkGetDeviceQueue);
	DF(vkCreateCommandPool);
	DF(vkAllocateCommandBuffers);
	DF(vkBeginCommandBuffer);
	DF(vkEndCommandBuffer);
	DF(vkCmdFillBuffer);
	DF(vkQueueSubmit);
	DF(vkQueueWaitIdle);
	DF(vkCreateImage);
	DF(vkGetImageMemoryRequirements);
	for (int lin = 0; lin < 2; lin++) {
		VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
					{256, 256, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
					lin ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL,
					VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0,
					NULL, VK_IMAGE_LAYOUT_UNDEFINED};
		VkImage im;
		CK(vkCreateImage(dev, &ii, NULL, &im));
		VkMemoryRequirements mr;
		vkGetImageMemoryRequirements(dev, im, &mr);
		printf("%s の画像: 使えるメモリーの型 0x%x\n", lin ? "linear" : "optimal", mr.memoryTypeBits);
	}
	VkQueue q;
	vkGetDeviceQueue(dev, 0, 0, &q);
	VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
					VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
	VkCommandPool pool;
	CK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
	static const char *const names[] = {"VirtualAlloc の先頭", "VirtualAlloc の途中", "区画のビュー"};
	int ok = 0;
	for (int kind = 0; kind < 3; kind++) {
		HANDLE sec = NULL;
		unsigned *p = low_alloc(kind, &sec);
		printf("%s: %p: ", names[kind], (void *)p);
		if (!p) {
			printf("確保できない\n");
			continue;
		}
		VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
		VkResult r = vkGetMemoryHostPointerPropertiesEXT(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p, &hp);
		if (r != VK_SUCCESS || !hp.memoryTypeBits) {
			printf("vkGetMemoryHostPointerPropertiesEXT %d、型 0x%x\n", r, hp.memoryTypeBits);
			continue;
		}
		uint32_t mt = 0;
		while (!(hp.memoryTypeBits & (1u << mt)))
			mt++;
		VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL,
							VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p};
		VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, SZ, mt};
		VkDeviceMemory mem;
		r = vkAllocateMemory(dev, &mai, NULL, &mem);
		if (r != VK_SUCCESS) {
			printf("型 0x%x (%u: 0x%x)、vkAllocateMemory %d\n", hp.memoryTypeBits, mt,
			       mp.memoryTypes[mt].propertyFlags, r);
			continue;
		}
		VkExternalMemoryBufferCreateInfo ebi = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL,
							VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
		VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ebi, 0, SZ, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
		VkBuffer b;
		CK(vkCreateBuffer(dev, &bci, NULL, &b));
		CK(vkBindBufferMemory(dev, b, mem, 0));
		VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
						   VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
		VkCommandBuffer cmd;
		CK(vkAllocateCommandBuffers(dev, &cai, &cmd));
		VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		CK(vkBeginCommandBuffer(cmd, &cbi));
		vkCmdFillBuffer(cmd, b, 0, SZ, 0xa5a5a5a5u + kind);
		CK(vkEndCommandBuffer(cmd));
		VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd};
		CK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE));
		CK(vkQueueWaitIdle(q));
		unsigned good = 0;
		for (unsigned i = 0; i < SZ / 4; i++)
			good += p[i] == 0xa5a5a5a5u + kind;
		printf("型 %u (0x%x)、GPU が書いた値 %u / %u\n", mt, mp.memoryTypes[mt].propertyFlags, good, SZ / 4);
		ok += good == SZ / 4;
	}
	return ok == 3 ? 0 : 2;
}
