/* 実験: Windows の上で Mesa の dzn (vulkan_dzn.dll) を直接読み込み、物理デバイスを数える (32 ビットのブリッジの 64 ビットの側の確かめ) */
#include <windows.h>
#include <stdio.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

int main(int argc, char **argv)
{
	HMODULE m = LoadLibraryA(argc > 1 ? argv[1] : "vulkan_dzn.dll");
	if (!m) { printf("LoadLibrary 失敗 %lu\n", GetLastError()); return 1; }
	PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(m, "vk_icdGetInstanceProcAddr");
	if (!gipa) { printf("vk_icdGetInstanceProcAddr が無い\n"); return 1; }
	PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "t", 1, "t", 1, VK_API_VERSION_1_1};
	VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
	VkInstance inst;
	VkResult r = ci(&ici, NULL, &inst);
	printf("vkCreateInstance %d\n", r);
	if (r) return 1;
	PFN_vkEnumeratePhysicalDevices epd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
	PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
	uint32_t n = 0;
	epd(inst, &n, NULL);
	VkPhysicalDevice pd[8];
	if (n > 8) n = 8;
	epd(inst, &n, pd);
	for (uint32_t i = 0; i < n; i++) {
		VkPhysicalDeviceProperties p;
		gpp(pd[i], &p);
		printf("  %u: %s (type %d, api %u.%u)\n", i, p.deviceName, p.deviceType, VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion));
	}
	return 0;
}