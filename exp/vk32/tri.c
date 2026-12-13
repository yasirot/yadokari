/*
 * 試し: Vulkan で 64x64 の画像に三角形を 1 つ描き、ホストから読めるバッファにコピーして画素を数える。
 * Windows では Mesa の dzn (vulkan_dzn.dll) を直接読み込み、32 ビットの Linux では yadokari のブリッジ (libvulkan_ydk32.so) を通す。
 * 同じソースで、64 ビットの dzn がそのまま描けるか (DXIL の署名) と、ブリッジが正しく変換するかを比べる。
 *   Windows: tri.exe <vulkan_dzn.dll> [デバイスの番号]
 *   Linux:   tri [デバイスの番号]    (libvulkan_ydk32.so をリンクする)
 * 終了コード 0 なら、三角形の中は色 (1.0, 0.25, 0, 1)、外は黒
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tri_vert.h"
#include "tri_frag.h"

#ifdef _WIN32
#include <windows.h>
static PFN_vkGetInstanceProcAddr load_gipa(int argc, char **argv)
{
	HMODULE m = LoadLibraryA(argc > 1 ? argv[1] : "vulkan_dzn.dll");
	return m ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(m, "vk_icdGetInstanceProcAddr") : NULL;
}
#define DEVARG 2
#else
#include <unistd.h>
#include <sys/wait.h>
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName);
static PFN_vkGetInstanceProcAddr load_gipa(int argc, char **argv)
{
	(void)argc, (void)argv;
	return vkGetInstanceProcAddr;
}
#define DEVARG 1
#endif

#define W 64
#define H 64
#define CK(x)                                                                                                          \
	do {                                                                                                           \
		VkResult r_ = (x);                                                                                     \
		if (r_ != VK_SUCCESS) {                                                                                \
			printf("%s: %d\n", #x, r_);                                                                    \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

static int run(int argc, char **argv);

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
#ifndef _WIN32
	/* TRI_FORK=1: fork した子の中で描く (Android のアプリは zygote を fork した子) */
	if (getenv("TRI_FORK")) {
		pid_t c = fork();
		if (c == 0)
			_exit(run(argc, argv));
		int st = 0;
		waitpid(c, &st, 0);
		printf("子の終わり: %s %d\n", WIFEXITED(st) ? "exit" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
		return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
	}
#endif
	return run(argc, argv);
}

static int run(int argc, char **argv)
{
	PFN_vkGetInstanceProcAddr gipa = load_gipa(argc, argv);
	if (!gipa) {
		printf("vkGetInstanceProcAddr が無い\n");
		return 1;
	}
#define IF(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
	VkInstance inst = VK_NULL_HANDLE;
	IF(vkCreateInstance);
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "tri", 1, "tri", 1, VK_API_VERSION_1_1};
	VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
	CK(vkCreateInstance(&ici, NULL, &inst));
	IF(vkEnumeratePhysicalDevices);
	IF(vkGetPhysicalDeviceProperties);
	IF(vkGetPhysicalDeviceQueueFamilyProperties);
	IF(vkGetPhysicalDeviceMemoryProperties);
	IF(vkCreateDevice);
	IF(vkGetDeviceProcAddr);
	uint32_t n = 0;
	CK(vkEnumeratePhysicalDevices(inst, &n, NULL));
	VkPhysicalDevice pds[8];
	if (n > 8)
		n = 8;
	CK(vkEnumeratePhysicalDevices(inst, &n, pds));
	uint32_t which = argc > DEVARG ? (uint32_t)atoi(argv[DEVARG]) : 0;
	if (which >= n) {
		printf("物理デバイスが %u 個しか無い\n", n);
		return 1;
	}
	VkPhysicalDevice pd = pds[which];
	VkPhysicalDeviceProperties pp;
	vkGetPhysicalDeviceProperties(pd, &pp);
	printf("デバイス: %s\n", pp.deviceName);
	uint32_t nq = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
	VkQueueFamilyProperties qf[8];
	if (nq > 8)
		nq = 8;
	vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
	uint32_t q = 0;
	while (q < nq && !(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT))
		q++;
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, q, 1, &prio};
	VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci};
	VkDevice dev;
	CK(vkCreateDevice(pd, &dci, NULL, &dev));
#define DF(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
	DF(vkGetDeviceQueue);
	DF(vkCreateImage);
	DF(vkGetImageMemoryRequirements);
	DF(vkAllocateMemory);
	DF(vkBindImageMemory);
	DF(vkCreateImageView);
	DF(vkCreateRenderPass);
	DF(vkCreateFramebuffer);
	DF(vkCreateShaderModule);
	DF(vkCreatePipelineLayout);
	DF(vkCreateGraphicsPipelines);
	DF(vkCreateCommandPool);
	DF(vkAllocateCommandBuffers);
	DF(vkBeginCommandBuffer);
	DF(vkCmdBeginRenderPass);
	DF(vkCmdBindPipeline);
	DF(vkCmdDraw);
	DF(vkCmdEndRenderPass);
	DF(vkCmdCopyImageToBuffer);
	DF(vkCmdFillBuffer);
	DF(vkEndCommandBuffer);
	DF(vkQueueSubmit);
	DF(vkQueueWaitIdle);
	DF(vkCreateBuffer);
	DF(vkGetBufferMemoryRequirements);
	DF(vkBindBufferMemory);
	DF(vkMapMemory);
	DF(vkUnmapMemory);
	DF(vkDestroyDevice);
	VkQueue queue;
	vkGetDeviceQueue(dev, q, 0, &queue);
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(pd, &mp);

	VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
				  {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
				  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
				  VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
	VkImage img;
	CK(vkCreateImage(dev, &imci, NULL, &img));
	VkMemoryRequirements mr;
	vkGetImageMemoryRequirements(dev, img, &mr);
	uint32_t mt = 0;
	while (mt < mp.memoryTypeCount && !(mr.memoryTypeBits & (1u << mt)))
		mt++;
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
	VkDeviceMemory imem;
	CK(vkAllocateMemory(dev, &mai, NULL, &imem));
	CK(vkBindImageMemory(dev, img, imem, 0));
	VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D,
				      VK_FORMAT_R8G8B8A8_UNORM, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
	VkImageView iv;
	CK(vkCreateImageView(dev, &ivci, NULL, &iv));

	VkAttachmentDescription ad = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
				      VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
				      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
				      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
	VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkSubpassDescription sd = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar};
	/* レンダーパスの後のコピーが描画を待つように (無いと暗黙の依存は BOTTOM_OF_PIPE までで、コピーを待たせない。
	 * WARP は順に動くので描けたが、Intel Arc は真っ黒だった) */
	VkSubpassDependency dep = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				   VK_ACCESS_TRANSFER_READ_BIT, 0};
	VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &ad, 1, &sd, 1, &dep};
	VkRenderPass rp;
	CK(vkCreateRenderPass(dev, &rpci, NULL, &rp));
	VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &iv, W, H, 1};
	VkFramebuffer fb;
	CK(vkCreateFramebuffer(dev, &fci, NULL, &fb));

	VkShaderModuleCreateInfo vsci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof tri_vert, tri_vert};
	VkShaderModuleCreateInfo fsci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof tri_frag, tri_frag};
	VkShaderModule vsm, fsm;
	CK(vkCreateShaderModule(dev, &vsci, NULL, &vsm));
	CK(vkCreateShaderModule(dev, &fsci, NULL, &fsm));
	VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	VkPipelineLayout pl;
	CK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
	VkPipelineShaderStageCreateInfo st[2] = {
		{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vsm, "main"},
		{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fsm, "main"},
	};
	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
						     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
	VkViewport vp = {0, 0, W, H, 0, 1};
	VkRect2D sc = {{0, 0}, {W, H}};
	VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	rs.polygonMode = VK_POLYGON_MODE_FILL;
	rs.cullMode = VK_CULL_MODE_NONE;
	rs.lineWidth = 1.0f;
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineColorBlendAttachmentState cba = {0};
	cba.colorWriteMask = 0xf;
	VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	cb.attachmentCount = 1;
	cb.pAttachments = &cba;
	VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	gpci.stageCount = 2;
	gpci.pStages = st;
	gpci.pVertexInputState = &vi;
	gpci.pInputAssemblyState = &ia;
	gpci.pViewportState = &vps;
	gpci.pRasterizationState = &rs;
	gpci.pMultisampleState = &ms;
	gpci.pColorBlendState = &cb;
	gpci.layout = pl;
	gpci.renderPass = rp;
	VkPipeline pipe;
	CK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
	VkBuffer buf;
	CK(vkCreateBuffer(dev, &bci, NULL, &buf));
	vkGetBufferMemoryRequirements(dev, buf, &mr);
	mt = 0;
	while (mt < mp.memoryTypeCount &&
	       (!(mr.memoryTypeBits & (1u << mt)) ||
		(mp.memoryTypes[mt].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) !=
			(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)))
		mt++;
	VkMemoryAllocateInfo bai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
	VkDeviceMemory bmem;
	CK(vkAllocateMemory(dev, &bai, NULL, &bmem));
	CK(vkBindBufferMemory(dev, buf, bmem, 0));

	VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, q};
	VkCommandPool pool;
	CK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
	VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
					    VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
	VkCommandBuffer cmd;
	CK(vkAllocateCommandBuffers(dev, &cbai, &cmd));
	VkCommandBufferBeginInfo bbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	CK(vkBeginCommandBuffer(cmd, &bbi));
	VkClearValue clr = {{{0, 0, 0, 1}}};
	VkRenderPassBeginInfo rpbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, H}}, 1, &clr};
	vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	vkCmdDraw(cmd, 3, 1, 0, 0);
	vkCmdEndRenderPass(cmd);
	VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
	vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &bic);
	CK(vkEndCommandBuffer(cmd));
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd};
	CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
	CK(vkQueueWaitIdle(queue));

	void *p;
	CK(vkMapMemory(dev, bmem, 0, W * H * 4, 0, &p));
	const unsigned char *px = p;
	int in = 0, out = 0, other = 0;
	for (int i = 0; i < W * H; i++) {
		const unsigned char *c = px + i * 4;
		if (c[0] == 255 && c[1] >= 63 && c[1] <= 64 && c[2] == 0)
			in++;
		else if (c[0] == 0 && c[1] == 0 && c[2] == 0)
			out++;
		else
			other++;
	}
	const unsigned char *mid = px + (H / 2 * W + W / 2) * 4;
	printf("三角形の中 %d、外 %d、ほか %d。真ん中の画素 %u %u %u %u\n", in, out, other, mid[0], mid[1], mid[2], mid[3]);
	vkUnmapMemory(dev, bmem);
	int ok = in > W * H / 4 && out > W * H / 4 && other < W * H / 20;

	/* TRI_BIG=<MB>: 大きなホストから見えるバッファを GPU で埋め、プログラムから見えるか (ブリッジの取り込みの確かめ) */
	const char *big = getenv("TRI_BIG");
	if (big && atoi(big) > 0) {
		VkDeviceSize bs = (VkDeviceSize)atoi(big) << 20;
		VkBufferCreateInfo bci2 = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, bs, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
		VkBuffer bb;
		CK(vkCreateBuffer(dev, &bci2, NULL, &bb));
		VkMemoryAllocateInfo bai2 = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, bs, mt};
		VkDeviceMemory bm;
		CK(vkAllocateMemory(dev, &bai2, NULL, &bm));
		CK(vkBindBufferMemory(dev, bb, bm, 0));
		unsigned *q32;
		CK(vkMapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, (void **)&q32));
		q32[0] = 1; /* プログラムが先に書いても GPU の値で上書きされる */
		CK(vkBeginCommandBuffer(cmd, &bbi));
		vkCmdFillBuffer(cmd, bb, 0, bs, 0x5a5a1234u);
		CK(vkEndCommandBuffer(cmd));
		CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
		CK(vkQueueWaitIdle(queue));
		size_t good = 0, n = bs / 4;
		for (size_t i = 0; i < n; i++)
			good += q32[i] == 0x5a5a1234u;
		printf("大きなバッファ %s MB (%p): GPU の値 %zu / %zu\n", big, (void *)q32, good, n);
		ok = ok && good == n;
	}
	vkDestroyDevice(dev, NULL);
	return ok ? 0 : 2;
}
