/*
 * 実験: Android の中で、アプリと同じく libvulkan.so (Android のローダー) を通して、インスタンスとデバイスの拡張の一覧と
 * 版を出す (32 ビットの Vulkan のブリッジの HAL がどう見えるか)。NDK で i686 向けにビルドして /data/local/tmp で動かす
 */
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
	uint32_t n = 0;
	vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
	VkExtensionProperties *e = calloc(n, sizeof *e);
	vkEnumerateInstanceExtensionProperties(NULL, &n, e);
	printf("インスタンスの拡張 %u 個:\n", n);
	for (uint32_t i = 0; i < n; i++)
		printf("  %s %u\n", e[i].extensionName, e[i].specVersion);
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "ext", 1, "ext", 1, VK_API_VERSION_1_1};
	VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
	VkInstance inst;
	VkResult r = vkCreateInstance(&ici, NULL, &inst);
	if (r) {
		printf("vkCreateInstance %d\n", r);
		return 1;
	}
	uint32_t np = 1;
	VkPhysicalDevice pd;
	r = vkEnumeratePhysicalDevices(inst, &np, &pd);
	if (r < 0 || !np) {
		printf("vkEnumeratePhysicalDevices %d (%u)\n", r, np);
		return 1;
	}
	VkPhysicalDeviceProperties pp;
	vkGetPhysicalDeviceProperties(pd, &pp);
	printf("デバイス: %s、API %u.%u.%u\n", pp.deviceName, VK_VERSION_MAJOR(pp.apiVersion), VK_VERSION_MINOR(pp.apiVersion),
	       VK_VERSION_PATCH(pp.apiVersion));
	n = 0;
	vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
	e = calloc(n, sizeof *e);
	vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e);
	printf("デバイスの拡張 %u 個:\n", n);
	for (uint32_t i = 0; i < n; i++)
		printf("  %s %u\n", e[i].extensionName, e[i].specVersion);
	return 0;
}
