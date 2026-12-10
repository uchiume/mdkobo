#include "framework.h"
#include "mdkvulkan.h"
#include "mdkscene.h"
#include <vulkan/vulkan_win32.h>
#include <glm/gtc/type_ptr.hpp>
#include <algorithm>
#include <vector>

// CMDKVulkan が持つ Vulkan のオブジェクト (mdkvulkan.h に Vulkan の型を出さないため、ここで定義する)
struct MDKVulkanState
{
	HWND m_hWnd = NULL;
	TCHAR m_szFile[_MAX_PATH] = {};
	int m_nMode = 1;

	VkInstance m_instance = VK_NULL_HANDLE;
	VkSurfaceKHR m_surface = VK_NULL_HANDLE;
	VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
	VkDevice m_device = VK_NULL_HANDLE;
	uint32_t m_nQueueFamily = 0;
	VkQueue m_queue = VK_NULL_HANDLE;
	VkSurfaceFormatKHR m_surfaceFormat = {};
	VkFormat m_depthFormat = VK_FORMAT_D32_SFLOAT;
	VkRenderPass m_renderPass = VK_NULL_HANDLE;			// early : クリアして描く
	VkRenderPass m_renderPassLate = VK_NULL_HANDLE;		// late : early に続けて描いて表示する
	bool m_bMultiDrawIndirect = false;
	uint32_t m_nMaxDrawIndirectCount = 1;
	bool m_bSamplerMinMax = false;
	bool m_bTextureCompressionBC = false;				// DDS (DXT1, DXT3, DXT5) のテクスチャを圧縮したまま使える
	VkCommandPool m_commandPool = VK_NULL_HANDLE;
	VkCommandBuffer m_commandBuffer = VK_NULL_HANDLE;
	VkSemaphore m_imageAvailable = VK_NULL_HANDLE;
	VkFence m_inFlight = VK_NULL_HANDLE;

	VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
	VkExtent2D m_extent = {};
	std::vector<VkImage> m_swapchainImages;
	std::vector<VkImageView> m_swapchainImageViews;
	std::vector<VkFramebuffer> m_framebuffers;
	std::vector<VkSemaphore> m_renderFinished;			// スワップチェーンのイメージごと
	VkImage m_depthImage = VK_NULL_HANDLE;
	VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
	VkImageView m_depthImageView = VK_NULL_HANDLE;

	bool m_bVSync = true;
	VkPresentModeKHR m_presentMode = VK_PRESENT_MODE_FIFO_KHR;

	CMDKScene* m_pScene = NULL;
	MDKCullStats m_stats = {};							// 前のフレームのカリングの結果
};

CMDKVulkan* CMDKVulkan::GetInstance()
{
	static CMDKVulkan instance;
	return &instance;
}

CMDKVulkan::CMDKVulkan()
	: m_p(new MDKVulkanState())
{
}

CMDKVulkan::~CMDKVulkan()
{
	TermVulkan();
	delete m_p;
	m_p = NULL;
}

bool CMDKVulkan::Init(HWND hWnd, const TCHAR* pszFile, int nMode)
{
	if (m_p->m_instance != VK_NULL_HANDLE)
	{
		return false;	// 初期化済み
	}
	m_p->m_hWnd = hWnd;
	m_p->m_nMode = nMode;
	m_p->m_szFile[0] = _T('\0');
	if (pszFile != NULL && _tcsncpy_s(m_p->m_szFile, _countof(m_p->m_szFile), pszFile, _TRUNCATE) != 0)
	{
		return false;
	}

	if (!InitVulkan())
	{
		TermVulkan();
		return false;
	}
	return true;
}

void CMDKVulkan::Term()
{
	TermVulkan();
}

bool CMDKVulkan::InitVulkan()
{
	// Instance
	const char* instanceExtensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
	VkApplicationInfo appInfo = {};
	appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	appInfo.pApplicationName = "MDKOBO";
	appInfo.apiVersion = VK_API_VERSION_1_1;	// VK_EXT_sampler_filter_minmax が使う vkGetPhysicalDeviceProperties2 は 1.1 から標準
	VkInstanceCreateInfo instanceInfo = {};
	instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	instanceInfo.pApplicationInfo = &appInfo;
	instanceInfo.enabledExtensionCount = 2;
	instanceInfo.ppEnabledExtensionNames = instanceExtensions;
	if (vkCreateInstance(&instanceInfo, NULL, &m_p->m_instance) != VK_SUCCESS)
	{
		return false;
	}

	// Surface
	VkWin32SurfaceCreateInfoKHR surfaceInfo = {};
	surfaceInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
	surfaceInfo.hinstance = (HINSTANCE)::GetWindowLongPtr(m_p->m_hWnd, GWLP_HINSTANCE);
	surfaceInfo.hwnd = m_p->m_hWnd;
	if (vkCreateWin32SurfaceKHR(m_p->m_instance, &surfaceInfo, NULL, &m_p->m_surface) != VK_SUCCESS)
	{
		return false;
	}

	// 描画と表示ができるキューを持つ GPU を選ぶ (ディスクリート GPU を優先)
	uint32_t nDeviceCount = 0;
	vkEnumeratePhysicalDevices(m_p->m_instance, &nDeviceCount, NULL);
	std::vector<VkPhysicalDevice> devices(nDeviceCount);
	vkEnumeratePhysicalDevices(m_p->m_instance, &nDeviceCount, devices.data());
	for (VkPhysicalDevice device : devices)
	{
		uint32_t nFamilyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(device, &nFamilyCount, NULL);
		std::vector<VkQueueFamilyProperties> families(nFamilyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(device, &nFamilyCount, families.data());
		for (uint32_t i = 0; i < nFamilyCount; i++)
		{
			VkBool32 bPresent = VK_FALSE;
			vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_p->m_surface, &bPresent);
			if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && bPresent)
			{
				VkPhysicalDeviceProperties properties;
				vkGetPhysicalDeviceProperties(device, &properties);
				if (m_p->m_physicalDevice == VK_NULL_HANDLE || properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
				{
					m_p->m_physicalDevice = device;
					m_p->m_nQueueFamily = i;
				}
				break;
			}
		}
	}
	if (m_p->m_physicalDevice == VK_NULL_HANDLE)
	{
		return false;
	}

	// Logical device
	float fPriority = 1.0f;
	VkDeviceQueueCreateInfo queueInfo = {};
	queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	queueInfo.queueFamilyIndex = m_p->m_nQueueFamily;
	queueInfo.queueCount = 1;
	queueInfo.pQueuePriorities = &fPriority;
	// GPU 主導の描画 : インスタンスの物体番号の開始位置を firstInstance で渡すので drawIndirectFirstInstance は必須。
	// multiDrawIndirect があれば 1 回の vkCmdDrawIndexedIndirect でまとめて描く
	VkPhysicalDeviceFeatures supported = {};
	vkGetPhysicalDeviceFeatures(m_p->m_physicalDevice, &supported);
	if (!supported.drawIndirectFirstInstance)
	{
		::MessageBox(m_p->m_hWnd, L"This GPU does not support drawIndirectFirstInstance.", L"MDKOBO", MB_OK | MB_ICONERROR);
		return false;
	}
	VkPhysicalDeviceFeatures enabledFeatures = {};
	enabledFeatures.drawIndirectFirstInstance = VK_TRUE;
	enabledFeatures.multiDrawIndirect = supported.multiDrawIndirect;
	// DDS のテクスチャ (BC1 - BC3) は使えるときだけ有効にする。使えなければ DDS のテクスチャは白になる
	enabledFeatures.textureCompressionBC = supported.textureCompressionBC;
	m_p->m_bTextureCompressionBC = supported.textureCompressionBC == VK_TRUE;
	m_p->m_bMultiDrawIndirect = supported.multiDrawIndirect == VK_TRUE;
	VkPhysicalDeviceProperties deviceProperties;
	vkGetPhysicalDeviceProperties(m_p->m_physicalDevice, &deviceProperties);
	m_p->m_nMaxDrawIndirectCount = m_p->m_bMultiDrawIndirect ? deviceProperties.limits.maxDrawIndirectCount : 1;

	// オクルージョンカリングの深度ピラミッドには MAX リダクションのサンプラー (VK_EXT_sampler_filter_minmax) が要る。
	// 深度バッファ (D32) とピラミッド (R32) の両方で使えるときだけ有効にする
	uint32_t nExtCount = 0;
	vkEnumerateDeviceExtensionProperties(m_p->m_physicalDevice, NULL, &nExtCount, NULL);
	std::vector<VkExtensionProperties> extensions(nExtCount);
	vkEnumerateDeviceExtensionProperties(m_p->m_physicalDevice, NULL, &nExtCount, extensions.data());
	bool bMinMaxExtension = false;
	for (const VkExtensionProperties& extension : extensions)
	{
		if (strcmp(extension.extensionName, VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME) == 0)
		{
			bMinMaxExtension = true;
		}
	}
	VkFormatProperties depthProps, pyramidProps;
	vkGetPhysicalDeviceFormatProperties(m_p->m_physicalDevice, m_p->m_depthFormat, &depthProps);
	vkGetPhysicalDeviceFormatProperties(m_p->m_physicalDevice, VK_FORMAT_R32_SFLOAT, &pyramidProps);
	m_p->m_bSamplerMinMax = bMinMaxExtension
		&& (depthProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT_EXT)
		&& (pyramidProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT_EXT)
		&& (pyramidProps.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);

	std::vector<const char*> deviceExtensions = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
	if (m_p->m_bSamplerMinMax)
	{
		deviceExtensions.push_back(VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME);
	}
	VkDeviceCreateInfo deviceInfo = {};
	deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	deviceInfo.queueCreateInfoCount = 1;
	deviceInfo.pQueueCreateInfos = &queueInfo;
	deviceInfo.enabledExtensionCount = (uint32_t)deviceExtensions.size();
	deviceInfo.ppEnabledExtensionNames = deviceExtensions.data();
	deviceInfo.pEnabledFeatures = &enabledFeatures;
	if (vkCreateDevice(m_p->m_physicalDevice, &deviceInfo, NULL, &m_p->m_device) != VK_SUCCESS)
	{
		return false;
	}
	vkGetDeviceQueue(m_p->m_device, m_p->m_nQueueFamily, 0, &m_p->m_queue);

	// 表示用の形式 (OpenGL のデフォルトと同じく sRGB 変換しない UNORM を優先)
	uint32_t nFormatCount = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_p->m_physicalDevice, m_p->m_surface, &nFormatCount, NULL);
	std::vector<VkSurfaceFormatKHR> formats(nFormatCount);
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_p->m_physicalDevice, m_p->m_surface, &nFormatCount, formats.data());
	if (nFormatCount == 0)
	{
		return false;
	}
	m_p->m_surfaceFormat = formats[0];
	for (const VkSurfaceFormatKHR& format : formats)
	{
		if (format.format == VK_FORMAT_B8G8R8A8_UNORM && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
		{
			m_p->m_surfaceFormat = format;
			break;
		}
	}

	// Render pass : 1 フレームを 2 つのレンダーパスで描く (2 パスのオクルージョンカリング)
	//   early : 色と深度をクリアして、前のフレームで見えていた物体を描く。深度は深度ピラミッドの作成で読む
	//   late  : early の色と深度に続けて、新しく見えるようになった物体を描いて表示する
	// 2 つは添付の形式が同じなので互換性があり、同じフレームバッファとパイプラインを使える
	VkAttachmentDescription attachments[2] = {};
	attachments[0].format = m_p->m_surfaceFormat.format;
	attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachments[1].format = m_p->m_depthFormat;
	attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
	attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;	// 深度ピラミッドの作成で読む
	VkAttachmentReference colorRef = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkAttachmentReference depthRef = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
	VkSubpassDescription subpass = {};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &colorRef;
	subpass.pDepthStencilAttachment = &depthRef;

	// 互換性のため、early と late は同じ依存関係にする (レンダーパスの互換性には依存関係の一致も必要)
	//   前 : 前の描画 (色・深度の書き込み) と深度ピラミッドの作成 (深度の読み込み) が終わってから描く
	//   後 : 深度の書き込みが終わってから深度ピラミッドを作る
	VkSubpassDependency dependencies[2] = {};
	dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	dependencies[0].dstSubpass = 0;
	dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
		| VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	dependencies[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
		| VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependencies[1].srcSubpass = 0;
	dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
	// 色の書き込みも含める (終わりのレイアウト変更 (late では表示用への変更) を、書き込みの後にするため)
	dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	dependencies[1].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	VkRenderPassCreateInfo renderPassInfo = {};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	renderPassInfo.attachmentCount = 2;
	renderPassInfo.pAttachments = attachments;
	renderPassInfo.subpassCount = 1;
	renderPassInfo.pSubpasses = &subpass;
	renderPassInfo.dependencyCount = 2;
	renderPassInfo.pDependencies = dependencies;
	if (vkCreateRenderPass(m_p->m_device, &renderPassInfo, NULL, &m_p->m_renderPass) != VK_SUCCESS)
	{
		return false;
	}

	// late : early の結果を読み込んで続けて描き、表示用のレイアウトにする
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachments[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	if (vkCreateRenderPass(m_p->m_device, &renderPassInfo, NULL, &m_p->m_renderPassLate) != VK_SUCCESS)
	{
		return false;
	}

	// Command buffer
	VkCommandPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	poolInfo.queueFamilyIndex = m_p->m_nQueueFamily;
	if (vkCreateCommandPool(m_p->m_device, &poolInfo, NULL, &m_p->m_commandPool) != VK_SUCCESS)
	{
		return false;
	}
	VkCommandBufferAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	allocInfo.commandPool = m_p->m_commandPool;
	allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	allocInfo.commandBufferCount = 1;
	if (vkAllocateCommandBuffers(m_p->m_device, &allocInfo, &m_p->m_commandBuffer) != VK_SUCCESS)
	{
		return false;
	}

	// Synchronization
	VkSemaphoreCreateInfo semaphoreInfo = {};
	semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	VkFenceCreateInfo fenceInfo = {};
	fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	if (vkCreateSemaphore(m_p->m_device, &semaphoreInfo, NULL, &m_p->m_imageAvailable) != VK_SUCCESS
		|| vkCreateFence(m_p->m_device, &fenceInfo, NULL, &m_p->m_inFlight) != VK_SUCCESS)
	{
		return false;
	}

	if (!CreateSwapchain())
	{
		return false;
	}
	MDKVulkanContext context = { m_p->m_physicalDevice, m_p->m_device, m_p->m_queue, m_p->m_commandPool, m_p->m_renderPass,
		m_p->m_bMultiDrawIndirect, m_p->m_nMaxDrawIndirectCount, m_p->m_bSamplerMinMax, m_p->m_bTextureCompressionBC };
	m_p->m_pScene = new CMDKScene();
	m_p->m_pScene->SetglTFFile(m_p->m_szFile);
	if (!m_p->m_pScene->Init(context, (int)m_p->m_extent.width, (int)m_p->m_extent.height)
		|| !m_p->m_pScene->SetDepthTarget(m_p->m_depthImage, m_p->m_depthImageView, m_p->m_extent))
	{
		return false;
	}

	// 立方体はモードに関係なく読み込み、モード 0 では表示だけ OFF にする
	m_p->m_pScene->SetModelVisible(MDK_MODEL_RESOURCE, m_p->m_nMode != 0);
	return true;
}

void CMDKVulkan::TermVulkan()
{
	if (m_p->m_device != VK_NULL_HANDLE)
	{
		vkDeviceWaitIdle(m_p->m_device);

		if (m_p->m_pScene != NULL)
		{
			m_p->m_pScene->Term();
			delete m_p->m_pScene;
			m_p->m_pScene = NULL;
		}

		DestroySwapchain();
		vkDestroyFence(m_p->m_device, m_p->m_inFlight, NULL);
		vkDestroySemaphore(m_p->m_device, m_p->m_imageAvailable, NULL);
		vkDestroyCommandPool(m_p->m_device, m_p->m_commandPool, NULL);
		vkDestroyRenderPass(m_p->m_device, m_p->m_renderPass, NULL);
		vkDestroyRenderPass(m_p->m_device, m_p->m_renderPassLate, NULL);
		m_p->m_renderPassLate = VK_NULL_HANDLE;
		vkDestroyDevice(m_p->m_device, NULL);
		m_p->m_inFlight = VK_NULL_HANDLE;
		m_p->m_imageAvailable = VK_NULL_HANDLE;
		m_p->m_commandBuffer = VK_NULL_HANDLE;
		m_p->m_commandPool = VK_NULL_HANDLE;
		m_p->m_renderPass = VK_NULL_HANDLE;
		m_p->m_device = VK_NULL_HANDLE;
	}

	if (m_p->m_instance != VK_NULL_HANDLE)
	{
		vkDestroySurfaceKHR(m_p->m_instance, m_p->m_surface, NULL);
		vkDestroyInstance(m_p->m_instance, NULL);
		m_p->m_surface = VK_NULL_HANDLE;
		m_p->m_instance = VK_NULL_HANDLE;
		m_p->m_physicalDevice = VK_NULL_HANDLE;
	}
}

bool CMDKVulkan::CreateSwapchain()
{
	VkSurfaceCapabilitiesKHR caps;
	vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_p->m_physicalDevice, m_p->m_surface, &caps);
	VkExtent2D extent = caps.currentExtent;
	if (extent.width == 0xFFFFFFFF)
	{
		RECT rcClient;
		::GetClientRect(m_p->m_hWnd, &rcClient);
		extent.width = (std::max)(caps.minImageExtent.width, (std::min)(caps.maxImageExtent.width, (uint32_t)(rcClient.right - rcClient.left)));
		extent.height = (std::max)(caps.minImageExtent.height, (std::min)(caps.maxImageExtent.height, (uint32_t)(rcClient.bottom - rcClient.top)));
	}
	if (extent.width == 0 || extent.height == 0)
	{
		return false;	// 最小化中は作れない
	}

	uint32_t nImageCount = caps.minImageCount + 1;
	if (caps.maxImageCount > 0 && nImageCount > caps.maxImageCount)
	{
		nImageCount = caps.maxImageCount;
	}
	VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	if (!(caps.supportedCompositeAlpha & compositeAlpha))
	{
		compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	}

	VkSwapchainCreateInfoKHR swapchainInfo = {};
	swapchainInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	swapchainInfo.surface = m_p->m_surface;
	swapchainInfo.minImageCount = nImageCount;
	swapchainInfo.imageFormat = m_p->m_surfaceFormat.format;
	swapchainInfo.imageColorSpace = m_p->m_surfaceFormat.colorSpace;
	swapchainInfo.imageExtent = extent;
	swapchainInfo.imageArrayLayers = 1;
	swapchainInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	swapchainInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	swapchainInfo.preTransform = caps.currentTransform;
	swapchainInfo.compositeAlpha = compositeAlpha;
	m_p->m_presentMode = (VkPresentModeKHR)ChoosePresentMode();
	swapchainInfo.presentMode = m_p->m_presentMode;
	swapchainInfo.clipped = VK_TRUE;
	if (vkCreateSwapchainKHR(m_p->m_device, &swapchainInfo, NULL, &m_p->m_swapchain) != VK_SUCCESS)
	{
		m_p->m_swapchain = VK_NULL_HANDLE;
		return false;
	}
	m_p->m_extent = extent;

	uint32_t nCount = 0;
	vkGetSwapchainImagesKHR(m_p->m_device, m_p->m_swapchain, &nCount, NULL);
	m_p->m_swapchainImages.resize(nCount);
	vkGetSwapchainImagesKHR(m_p->m_device, m_p->m_swapchain, &nCount, m_p->m_swapchainImages.data());

	// Depth buffer
	VkImageCreateInfo imageInfo = {};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = m_p->m_depthFormat;
	imageInfo.extent = { extent.width, extent.height, 1 };
	imageInfo.mipLevels = 1;
	imageInfo.arrayLayers = 1;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;	// 深度ピラミッドの作成で読む
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(m_p->m_device, &imageInfo, NULL, &m_p->m_depthImage) != VK_SUCCESS)
	{
		return false;
	}
	VkMemoryRequirements memReq;
	vkGetImageMemoryRequirements(m_p->m_device, m_p->m_depthImage, &memReq);
	VkMemoryAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (vkAllocateMemory(m_p->m_device, &allocInfo, NULL, &m_p->m_depthMemory) != VK_SUCCESS)
	{
		return false;
	}
	vkBindImageMemory(m_p->m_device, m_p->m_depthImage, m_p->m_depthMemory, 0);

	VkImageViewCreateInfo viewInfo = {};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.image = m_p->m_depthImage;
	viewInfo.format = m_p->m_depthFormat;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
	if (vkCreateImageView(m_p->m_device, &viewInfo, NULL, &m_p->m_depthImageView) != VK_SUCCESS)
	{
		return false;
	}

	// スワップチェーンのイメージごとにビュー、フレームバッファ、描画完了のセマフォを作る
	VkSemaphoreCreateInfo semaphoreInfo = {};
	semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	m_p->m_swapchainImageViews.resize(nCount, VK_NULL_HANDLE);
	m_p->m_framebuffers.resize(nCount, VK_NULL_HANDLE);
	m_p->m_renderFinished.resize(nCount, VK_NULL_HANDLE);
	for (uint32_t i = 0; i < nCount; i++)
	{
		viewInfo.image = m_p->m_swapchainImages[i];
		viewInfo.format = m_p->m_surfaceFormat.format;
		viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		if (vkCreateImageView(m_p->m_device, &viewInfo, NULL, &m_p->m_swapchainImageViews[i]) != VK_SUCCESS)
		{
			return false;
		}

		VkImageView views[2] = { m_p->m_swapchainImageViews[i], m_p->m_depthImageView };
		VkFramebufferCreateInfo framebufferInfo = {};
		framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		framebufferInfo.renderPass = m_p->m_renderPass;
		framebufferInfo.attachmentCount = 2;
		framebufferInfo.pAttachments = views;
		framebufferInfo.width = extent.width;
		framebufferInfo.height = extent.height;
		framebufferInfo.layers = 1;
		if (vkCreateFramebuffer(m_p->m_device, &framebufferInfo, NULL, &m_p->m_framebuffers[i]) != VK_SUCCESS)
		{
			return false;
		}

		if (vkCreateSemaphore(m_p->m_device, &semaphoreInfo, NULL, &m_p->m_renderFinished[i]) != VK_SUCCESS)
		{
			return false;
		}
	}

	// 深度バッファが変わったので、シーンの深度ピラミッドを作り直す (最初は InitVulkan で設定する)
	if (m_p->m_pScene != NULL && !m_p->m_pScene->SetDepthTarget(m_p->m_depthImage, m_p->m_depthImageView, m_p->m_extent))
	{
		return false;
	}

	return true;
}

void CMDKVulkan::DestroySwapchain()
{
	if (m_p->m_pScene != NULL)
	{
		m_p->m_pScene->ReleaseDepthTarget();
	}
	for (VkSemaphore semaphore : m_p->m_renderFinished)
	{
		vkDestroySemaphore(m_p->m_device, semaphore, NULL);
	}
	for (VkFramebuffer framebuffer : m_p->m_framebuffers)
	{
		vkDestroyFramebuffer(m_p->m_device, framebuffer, NULL);
	}
	for (VkImageView view : m_p->m_swapchainImageViews)
	{
		vkDestroyImageView(m_p->m_device, view, NULL);
	}
	m_p->m_renderFinished.clear();
	m_p->m_framebuffers.clear();
	m_p->m_swapchainImageViews.clear();
	m_p->m_swapchainImages.clear();

	vkDestroyImageView(m_p->m_device, m_p->m_depthImageView, NULL);
	vkDestroyImage(m_p->m_device, m_p->m_depthImage, NULL);
	vkFreeMemory(m_p->m_device, m_p->m_depthMemory, NULL);
	// 仕様では NULL でもよいが、NULL を渡すと落ちるレイヤー (Bandicam など) があるので呼ばない
	if (m_p->m_swapchain != VK_NULL_HANDLE)
	{
		vkDestroySwapchainKHR(m_p->m_device, m_p->m_swapchain, NULL);
	}
	m_p->m_depthImageView = VK_NULL_HANDLE;
	m_p->m_depthImage = VK_NULL_HANDLE;
	m_p->m_depthMemory = VK_NULL_HANDLE;
	m_p->m_swapchain = VK_NULL_HANDLE;
}

void CMDKVulkan::RecreateSwapchain()
{
	vkDeviceWaitIdle(m_p->m_device);
	DestroySwapchain();
	if (!CreateSwapchain())
	{
		DestroySwapchain();	// 次の Draw でもう一度作る
		return;
	}
}

uint32_t CMDKVulkan::FindMemoryType(uint32_t nTypeBits, uint32_t properties)
{
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_p->m_physicalDevice, &memProperties);
	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if ((nTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
		{
			return i;
		}
	}
	return 0;
}

MDKDrawResult CMDKVulkan::Draw(const float* pView, const float* pProjection)
{
	if (m_p->m_device == VK_NULL_HANDLE)
	{
		return MDK_DRAW_NOT_PRESENTED;
	}
	if (m_p->m_swapchain == VK_NULL_HANDLE)
	{
		RecreateSwapchain();
		if (m_p->m_swapchain == VK_NULL_HANDLE)
		{
			return MDK_DRAW_MINIMIZED;	// 最小化中
		}
	}

	// 前のフレームの描画が終わるのを待つ
	vkWaitForFences(m_p->m_device, 1, &m_p->m_inFlight, VK_TRUE, UINT64_MAX);

	uint32_t nImageIndex = 0;
	VkResult result = vkAcquireNextImageKHR(m_p->m_device, m_p->m_swapchain, UINT64_MAX, m_p->m_imageAvailable, VK_NULL_HANDLE, &nImageIndex);
	if (result == VK_ERROR_OUT_OF_DATE_KHR)
	{
		RecreateSwapchain();
		return MDK_DRAW_NOT_PRESENTED;
	}
	if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
	{
		return MDK_DRAW_NOT_PRESENTED;
	}
	vkResetFences(m_p->m_device, 1, &m_p->m_inFlight);

	// 前のフレームのカリングの結果 (タイトルバーに表示する)
	m_p->m_pScene->GetCullStats(&m_p->m_stats);

	// 前のフレームの描画は終わっているので、ユニフォームバッファを書き換えてよい
	m_p->m_pScene->SetViewProjection(glm::make_mat4(pView), glm::make_mat4(pProjection));

	vkResetCommandBuffer(m_p->m_commandBuffer, 0);
	VkCommandBufferBeginInfo beginInfo = {};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	vkBeginCommandBuffer(m_p->m_commandBuffer, &beginInfo);

	// 2 パスのオクルージョンカリング
	//   1. early のカリング : 前のフレームで見えていた物体を選ぶ
	//   2. early のレンダーパス : 選んだ物体を描く (深度が埋まる)
	//   3. 深度ピラミッドを作る
	//   4. late のカリング : 全物体を深度ピラミッドで判定し、まだ描いていない見える物体を選ぶ
	//   5. late のレンダーパス : 選んだ物体を描いて表示する
	m_p->m_pScene->BeginFrame(m_p->m_commandBuffer);
	m_p->m_pScene->Cull(m_p->m_commandBuffer, MDK_PASS_EARLY);

	// Clear the screen
	VkClearValue clearValues[2] = {};
	clearValues[0].color = { { 0.0f, 0.0f, 0.4f, 0.0f } };
	clearValues[1].depthStencil = { 1.0f, 0 };
	VkRenderPassBeginInfo renderPassBegin = {};
	renderPassBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	renderPassBegin.renderPass = m_p->m_renderPass;
	renderPassBegin.framebuffer = m_p->m_framebuffers[nImageIndex];
	renderPassBegin.renderArea.extent = m_p->m_extent;
	renderPassBegin.clearValueCount = 2;
	renderPassBegin.pClearValues = clearValues;
	vkCmdBeginRenderPass(m_p->m_commandBuffer, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
	m_p->m_pScene->Draw(m_p->m_commandBuffer, m_p->m_extent, MDK_PASS_EARLY);
	vkCmdEndRenderPass(m_p->m_commandBuffer);

	m_p->m_pScene->BuildDepthPyramid(m_p->m_commandBuffer);
	m_p->m_pScene->Cull(m_p->m_commandBuffer, MDK_PASS_LATE);

	renderPassBegin.renderPass = m_p->m_renderPassLate;
	renderPassBegin.clearValueCount = 0;
	renderPassBegin.pClearValues = NULL;
	vkCmdBeginRenderPass(m_p->m_commandBuffer, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
	m_p->m_pScene->Draw(m_p->m_commandBuffer, m_p->m_extent, MDK_PASS_LATE);
	vkCmdEndRenderPass(m_p->m_commandBuffer);

	vkEndCommandBuffer(m_p->m_commandBuffer);

	VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSubmitInfo submitInfo = {};
	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submitInfo.waitSemaphoreCount = 1;
	submitInfo.pWaitSemaphores = &m_p->m_imageAvailable;
	submitInfo.pWaitDstStageMask = &waitStage;
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &m_p->m_commandBuffer;
	submitInfo.signalSemaphoreCount = 1;
	submitInfo.pSignalSemaphores = &m_p->m_renderFinished[nImageIndex];
	vkQueueSubmit(m_p->m_queue, 1, &submitInfo, m_p->m_inFlight);

	VkPresentInfoKHR presentInfo = {};
	presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	presentInfo.waitSemaphoreCount = 1;
	presentInfo.pWaitSemaphores = &m_p->m_renderFinished[nImageIndex];
	presentInfo.swapchainCount = 1;
	presentInfo.pSwapchains = &m_p->m_swapchain;
	presentInfo.pImageIndices = &nImageIndex;
	result = vkQueuePresentKHR(m_p->m_queue, &presentInfo);
	if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
	{
		RecreateSwapchain();
	}

	return MDK_DRAW_PRESENTED;
}

// 垂直同期 ON : FIFO (必ず使える)
// 垂直同期 OFF : MAILBOX (ティアリングなし) > IMMEDIATE (ティアリングあり) > FIFO の順に、使えるものを選ぶ
int CMDKVulkan::ChoosePresentMode()
{
	if (m_p->m_bVSync)
	{
		return VK_PRESENT_MODE_FIFO_KHR;
	}

	uint32_t nCount = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_p->m_physicalDevice, m_p->m_surface, &nCount, NULL);
	std::vector<VkPresentModeKHR> modes(nCount);
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_p->m_physicalDevice, m_p->m_surface, &nCount, modes.data());

	const VkPresentModeKHR preferred[] = { VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR };
	for (VkPresentModeKHR mode : preferred)
	{
		if (std::find(modes.begin(), modes.end(), mode) != modes.end())
		{
			return mode;
		}
	}
	return VK_PRESENT_MODE_FIFO_KHR;
}
void CMDKVulkan::GetStats(MDKRenderStats* pStats) const
{
	const MDKCullStats& stats = m_p->m_stats;
	pStats->nObjects = stats.nObjects;
	pStats->nDrawn = stats.nDrawnEarly + stats.nDrawnLate;
	pStats->nOccluded = stats.nOccluded;
	pStats->nFrustumCulled = stats.nFrustumCulled;
	pStats->nLodSkipped = stats.nLodSkipped;
	pStats->nTriangles = stats.nTriangles;
	pStats->nDrawCalls = stats.nDrawCalls;
	pStats->nDrawCommands = stats.nDrawCommands;
}

bool CMDKVulkan::IsVSyncEnabled() const
{
	return m_p->m_bVSync;
}

void CMDKVulkan::SetVSync(bool bEnable)
{
	m_p->m_bVSync = bEnable;
	if (m_p->m_device != VK_NULL_HANDLE && m_p->m_swapchain != VK_NULL_HANDLE)
	{
		RecreateSwapchain();	// 表示モードはスワップチェーンを作るときに決まる
	}
}

const TCHAR* CMDKVulkan::GetPresentModeName() const
{
	switch (m_p->m_presentMode)
	{
	case VK_PRESENT_MODE_MAILBOX_KHR:
		return _T("MAILBOX");
	case VK_PRESENT_MODE_IMMEDIATE_KHR:
		return _T("IMMEDIATE");
	default:
		return _T("FIFO");
	}
}

bool CMDKVulkan::IsOcclusionCullingSupported() const
{
	return m_p->m_pScene != NULL && m_p->m_pScene->IsOcclusionCullingSupported();
}

bool CMDKVulkan::IsOcclusionCullingEnabled() const
{
	return m_p->m_pScene != NULL && m_p->m_pScene->IsOcclusionCullingEnabled();
}

void CMDKVulkan::SetOcclusionCulling(bool bEnable)
{
	if (m_p->m_pScene != NULL)
	{
		m_p->m_pScene->SetOcclusionCulling(bEnable);
	}
}

bool CMDKVulkan::IsFrustumCullingEnabled() const
{
	return m_p->m_pScene != NULL && m_p->m_pScene->IsFrustumCullingEnabled();
}

void CMDKVulkan::SetFrustumCulling(bool bEnable)
{
	if (m_p->m_pScene != NULL)
	{
		m_p->m_pScene->SetFrustumCulling(bEnable);
	}
}

bool CMDKVulkan::IsLodEnabled() const
{
	return m_p->m_pScene != NULL && m_p->m_pScene->IsLodEnabled();
}

void CMDKVulkan::SetLodEnabled(bool bEnable)
{
	if (m_p->m_pScene != NULL)
	{
		m_p->m_pScene->SetLodEnabled(bEnable);
	}
}
