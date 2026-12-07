#include "pch.h"

#include "resource.h"
#include "mdkview.h"
#include "mdkscene.h"
#include <vulkan/vulkan_win32.h>
#include <glm/gtc/matrix_transform.hpp>
#include <windowsx.h>
#include <algorithm>
#include <stdio.h>

CMDKView::CMDKView()
	: m_hWnd(NULL)
	, m_instance(VK_NULL_HANDLE)
	, m_surface(VK_NULL_HANDLE)
	, m_physicalDevice(VK_NULL_HANDLE)
	, m_device(VK_NULL_HANDLE)
	, m_nQueueFamily(0)
	, m_queue(VK_NULL_HANDLE)
	, m_surfaceFormat()
	, m_depthFormat(VK_FORMAT_D32_SFLOAT)
	, m_renderPass(VK_NULL_HANDLE)
	, m_renderPassLate(VK_NULL_HANDLE)
	, m_bMultiDrawIndirect(false)
	, m_nMaxDrawIndirectCount(1)
	, m_bSamplerMinMax(false)
	, m_commandPool(VK_NULL_HANDLE)
	, m_commandBuffer(VK_NULL_HANDLE)
	, m_imageAvailable(VK_NULL_HANDLE)
	, m_inFlight(VK_NULL_HANDLE)
	, m_swapchain(VK_NULL_HANDLE)
	, m_extent()
	, m_depthImage(VK_NULL_HANDLE)
	, m_depthMemory(VK_NULL_HANDLE)
	, m_depthImageView(VK_NULL_HANDLE)
	, m_pScene(NULL)
	, m_ViewMatrix(1.0f)
	, m_ProjectionMatrix(1.0f)
	// 初期の視点は (4,3,-3)。注視点 (0,0,0) への向き (-4,-3,3) を角度に直す
	, m_fHorizontalAngle(atan2f(-4.0f, 3.0f))
	, m_fVerticalAngle(asinf(-3.0f / sqrtf(34.0f)))
	, m_fDistance(sqrtf(34.0f))
	, m_target(0.0f, 0.0f, 0.0f)
	, m_fInitialFoV(45.0f)
	, m_fMouseSpeed(0.002f)
	, m_dPrevX(0.0)
	, m_dPrevY(0.0)
	, m_freq()
	, m_fpsStart()
	, m_nFrames(0)
	, m_bVSync(true)
	, m_presentMode(VK_PRESENT_MODE_FIFO_KHR)
	, m_nStatObjects(0)
	, m_nStatDrawn(0)
	, m_nStatOccluded(0)
	, m_nStatFrustumCulled(0)
	, m_nStatLodSkipped(0)
	, m_nStatTriangles(0)
	, m_nStatDrawCalls(0)
	, m_nStatDrawCommands(0)
	, m_nWidth(0)
	, m_nHeight(0)
{
	m_szFile[0] = _T('\0');
	m_nMode = 1;
}

CMDKView::~CMDKView()
{
}

LRESULT CALLBACK CMDKView::WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	CMDKView* thisPtr = (CMDKView*)::GetWindowLongPtr(hWnd, GWLP_USERDATA);
	if (!thisPtr) {
		if (msg == WM_CREATE) {
			thisPtr = (CMDKView*)((LPCREATESTRUCT)lParam)->lpCreateParams;
			if (thisPtr) {
				::SetWindowLongPtr(hWnd, GWLP_USERDATA, (ULONG_PTR)thisPtr);
			}
		}
		if (!thisPtr) {
			return DefWindowProc(hWnd, msg, wParam, lParam);
		}
	}

	switch (msg) {
	case WM_CREATE:
		break;
	case WM_CLOSE:
		::DestroyWindow(hWnd);
		break;
	case WM_DESTROY:
		thisPtr->TermVulkan();
		::PostQuitMessage(0);
		break;
	case WM_LBUTTONDOWN:
		// ウィンドウの外までドラッグしても続けて受け取る
		::SetCapture(hWnd);
		thisPtr->OnLButtonDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
		break;
	case WM_MOUSEMOVE:
		thisPtr->OnMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), (DWORD)wParam);
		break;
	case WM_LBUTTONUP:
		thisPtr->OnLButtonUp(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
		// もう一方のボタンでドラッグ中ならキャプチャを続ける (wParam は離した後に押されているボタン)
		if (!(wParam & (MK_LBUTTON | MK_MBUTTON)))
		{
			::ReleaseCapture();
		}
		break;
	case WM_MBUTTONDOWN:
		::SetCapture(hWnd);
		thisPtr->OnMButtonDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
		break;
	case WM_MBUTTONUP:
		if (!(wParam & (MK_LBUTTON | MK_MBUTTON)))
		{
			::ReleaseCapture();
		}
		break;
	case WM_KEYDOWN:
		if (!(lParam & 0x40000000))	// 押しっぱなしの自動リピートは無視する
		{
			if (wParam == 'V')
			{
				thisPtr->ToggleVSync();
			}
			else if (wParam == 'O')
			{
				thisPtr->ToggleOcclusionCulling();
			}
			else if (wParam == 'F')
			{
				thisPtr->ToggleFrustumCulling();
			}
			else if (wParam == 'L')
			{
				thisPtr->ToggleLod();
			}
		}
		break;
	case WM_MOUSEWHEEL:
		thisPtr->OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
		break;
	default:
		break;
	}
	return ::DefWindowProc(hWnd, msg, wParam, lParam);
}

bool CMDKView::SetFileName(const TCHAR* pszName)
{
	errno_t err = _tcsncpy_s(m_szFile, _countof(m_szFile), pszName, _TRUNCATE);
	if (err != 0)
	{
		return false;
	}
	return true;
}

bool CMDKView::Init(int nWidth, int nHeight)
{
	WNDCLASSEX wndClass;
	memset(&wndClass, 0, sizeof(wndClass));
	wndClass.cbSize = sizeof(wndClass);
	wndClass.style = CS_OWNDC;
	wndClass.lpszClassName = L"MDK_VIEW_CLASS";
	wndClass.lpfnWndProc = this->WndProc;
	wndClass.hInstance = g_hInst;
	wndClass.hIcon = LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_ICON1));
	wndClass.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
	wndClass.hCursor = ::LoadCursor(NULL, IDC_ARROW);
	::RegisterClassEx(&wndClass);

	m_hWnd = ::CreateWindowEx(
		WS_EX_APPWINDOW | WS_EX_WINDOWEDGE,
		L"MDK_VIEW_CLASS",
		L"MDKOBO",
		WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SIZEBOX,
		0,
		0,
		nWidth,
		nHeight,
		nullptr,
		nullptr,
		g_hInst,
		this);

	if (m_hWnd == NULL)
	{
		return false;
	}

	m_nWidth = nWidth;	// companion window size
	m_nHeight = nHeight;

	if (!InitVulkan())
	{
		::DestroyWindow(m_hWnd);
		m_hWnd = NULL;
		return false;
	}

	::ShowWindow(m_hWnd, SW_SHOW);

	::QueryPerformanceFrequency(&m_freq);
	ResetFrameRate();

	return true;
}

bool CMDKView::InitVulkan()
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
	if (vkCreateInstance(&instanceInfo, NULL, &m_instance) != VK_SUCCESS)
	{
		return false;
	}

	// Surface
	VkWin32SurfaceCreateInfoKHR surfaceInfo = {};
	surfaceInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
	surfaceInfo.hinstance = g_hInst;
	surfaceInfo.hwnd = m_hWnd;
	if (vkCreateWin32SurfaceKHR(m_instance, &surfaceInfo, NULL, &m_surface) != VK_SUCCESS)
	{
		return false;
	}

	// 描画と表示ができるキューを持つ GPU を選ぶ (ディスクリート GPU を優先)
	uint32_t nDeviceCount = 0;
	vkEnumeratePhysicalDevices(m_instance, &nDeviceCount, NULL);
	std::vector<VkPhysicalDevice> devices(nDeviceCount);
	vkEnumeratePhysicalDevices(m_instance, &nDeviceCount, devices.data());
	for (VkPhysicalDevice device : devices)
	{
		uint32_t nFamilyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(device, &nFamilyCount, NULL);
		std::vector<VkQueueFamilyProperties> families(nFamilyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(device, &nFamilyCount, families.data());
		for (uint32_t i = 0; i < nFamilyCount; i++)
		{
			VkBool32 bPresent = VK_FALSE;
			vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_surface, &bPresent);
			if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && bPresent)
			{
				VkPhysicalDeviceProperties properties;
				vkGetPhysicalDeviceProperties(device, &properties);
				if (m_physicalDevice == VK_NULL_HANDLE || properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
				{
					m_physicalDevice = device;
					m_nQueueFamily = i;
				}
				break;
			}
		}
	}
	if (m_physicalDevice == VK_NULL_HANDLE)
	{
		return false;
	}

	// Logical device
	float fPriority = 1.0f;
	VkDeviceQueueCreateInfo queueInfo = {};
	queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	queueInfo.queueFamilyIndex = m_nQueueFamily;
	queueInfo.queueCount = 1;
	queueInfo.pQueuePriorities = &fPriority;
	// GPU 主導の描画 : インスタンスの物体番号の開始位置を firstInstance で渡すので drawIndirectFirstInstance は必須。
	// multiDrawIndirect があれば 1 回の vkCmdDrawIndexedIndirect でまとめて描く
	VkPhysicalDeviceFeatures supported = {};
	vkGetPhysicalDeviceFeatures(m_physicalDevice, &supported);
	if (!supported.drawIndirectFirstInstance)
	{
		::MessageBox(m_hWnd, L"This GPU does not support drawIndirectFirstInstance.", L"MDKOBO", MB_OK | MB_ICONERROR);
		return false;
	}
	VkPhysicalDeviceFeatures enabledFeatures = {};
	enabledFeatures.drawIndirectFirstInstance = VK_TRUE;
	enabledFeatures.multiDrawIndirect = supported.multiDrawIndirect;
	m_bMultiDrawIndirect = supported.multiDrawIndirect == VK_TRUE;
	VkPhysicalDeviceProperties deviceProperties;
	vkGetPhysicalDeviceProperties(m_physicalDevice, &deviceProperties);
	m_nMaxDrawIndirectCount = m_bMultiDrawIndirect ? deviceProperties.limits.maxDrawIndirectCount : 1;

	// オクルージョンカリングの深度ピラミッドには MAX リダクションのサンプラー (VK_EXT_sampler_filter_minmax) が要る。
	// 深度バッファ (D32) とピラミッド (R32) の両方で使えるときだけ有効にする
	uint32_t nExtCount = 0;
	vkEnumerateDeviceExtensionProperties(m_physicalDevice, NULL, &nExtCount, NULL);
	std::vector<VkExtensionProperties> extensions(nExtCount);
	vkEnumerateDeviceExtensionProperties(m_physicalDevice, NULL, &nExtCount, extensions.data());
	bool bMinMaxExtension = false;
	for (const VkExtensionProperties& extension : extensions)
	{
		if (strcmp(extension.extensionName, VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME) == 0)
		{
			bMinMaxExtension = true;
		}
	}
	VkFormatProperties depthProps, pyramidProps;
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, m_depthFormat, &depthProps);
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_R32_SFLOAT, &pyramidProps);
	m_bSamplerMinMax = bMinMaxExtension
		&& (depthProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT_EXT)
		&& (pyramidProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT_EXT)
		&& (pyramidProps.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);

	std::vector<const char*> deviceExtensions = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
	if (m_bSamplerMinMax)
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
	if (vkCreateDevice(m_physicalDevice, &deviceInfo, NULL, &m_device) != VK_SUCCESS)
	{
		return false;
	}
	vkGetDeviceQueue(m_device, m_nQueueFamily, 0, &m_queue);

	// 表示用の形式 (OpenGL のデフォルトと同じく sRGB 変換しない UNORM を優先)
	uint32_t nFormatCount = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &nFormatCount, NULL);
	std::vector<VkSurfaceFormatKHR> formats(nFormatCount);
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_physicalDevice, m_surface, &nFormatCount, formats.data());
	if (nFormatCount == 0)
	{
		return false;
	}
	m_surfaceFormat = formats[0];
	for (const VkSurfaceFormatKHR& format : formats)
	{
		if (format.format == VK_FORMAT_B8G8R8A8_UNORM && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
		{
			m_surfaceFormat = format;
			break;
		}
	}

	// Render pass : 1 フレームを 2 つのレンダーパスで描く (2 パスのオクルージョンカリング)
	//   early : 色と深度をクリアして、前のフレームで見えていた物体を描く。深度は深度ピラミッドの作成で読む
	//   late  : early の色と深度に続けて、新しく見えるようになった物体を描いて表示する
	// 2 つは添付の形式が同じなので互換性があり、同じフレームバッファとパイプラインを使える
	VkAttachmentDescription attachments[2] = {};
	attachments[0].format = m_surfaceFormat.format;
	attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachments[1].format = m_depthFormat;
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
	if (vkCreateRenderPass(m_device, &renderPassInfo, NULL, &m_renderPass) != VK_SUCCESS)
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
	if (vkCreateRenderPass(m_device, &renderPassInfo, NULL, &m_renderPassLate) != VK_SUCCESS)
	{
		return false;
	}

	// Command buffer
	VkCommandPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	poolInfo.queueFamilyIndex = m_nQueueFamily;
	if (vkCreateCommandPool(m_device, &poolInfo, NULL, &m_commandPool) != VK_SUCCESS)
	{
		return false;
	}
	VkCommandBufferAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	allocInfo.commandPool = m_commandPool;
	allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	allocInfo.commandBufferCount = 1;
	if (vkAllocateCommandBuffers(m_device, &allocInfo, &m_commandBuffer) != VK_SUCCESS)
	{
		return false;
	}

	// Synchronization
	VkSemaphoreCreateInfo semaphoreInfo = {};
	semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	VkFenceCreateInfo fenceInfo = {};
	fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	if (vkCreateSemaphore(m_device, &semaphoreInfo, NULL, &m_imageAvailable) != VK_SUCCESS
		|| vkCreateFence(m_device, &fenceInfo, NULL, &m_inFlight) != VK_SUCCESS)
	{
		return false;
	}

	if (!CreateSwapchain())
	{
		return false;
	}
	InitializeVP();

	MDKVulkanContext context = { m_physicalDevice, m_device, m_queue, m_commandPool, m_renderPass,
		m_bMultiDrawIndirect, m_nMaxDrawIndirectCount, m_bSamplerMinMax };
	m_pScene = new CMDKScene();
	if (m_szFile[0] != _T('\0'))
	{
		m_pScene->LoadglTF(m_szFile);
	}
	if (!m_pScene->Init(context, (int)m_extent.width, (int)m_extent.height)
		|| !m_pScene->SetDepthTarget(m_depthImage, m_depthImageView, m_extent))
	{
		return false;
	}

	// 立方体はモードに関係なく読み込み、モード 0 では表示だけ OFF にする
	m_pScene->SetModelVisible(MDK_MODEL_RESOURCE, m_nMode != 0);
	return true;
}

void CMDKView::TermVulkan()
{
	if (m_device != VK_NULL_HANDLE)
	{
		vkDeviceWaitIdle(m_device);

		if (m_pScene != NULL)
		{
			m_pScene->Term();
			delete m_pScene;
			m_pScene = NULL;
		}

		DestroySwapchain();
		vkDestroyFence(m_device, m_inFlight, NULL);
		vkDestroySemaphore(m_device, m_imageAvailable, NULL);
		vkDestroyCommandPool(m_device, m_commandPool, NULL);
		vkDestroyRenderPass(m_device, m_renderPass, NULL);
		vkDestroyRenderPass(m_device, m_renderPassLate, NULL);
		m_renderPassLate = VK_NULL_HANDLE;
		vkDestroyDevice(m_device, NULL);
		m_inFlight = VK_NULL_HANDLE;
		m_imageAvailable = VK_NULL_HANDLE;
		m_commandBuffer = VK_NULL_HANDLE;
		m_commandPool = VK_NULL_HANDLE;
		m_renderPass = VK_NULL_HANDLE;
		m_device = VK_NULL_HANDLE;
	}

	if (m_instance != VK_NULL_HANDLE)
	{
		vkDestroySurfaceKHR(m_instance, m_surface, NULL);
		vkDestroyInstance(m_instance, NULL);
		m_surface = VK_NULL_HANDLE;
		m_instance = VK_NULL_HANDLE;
	}
}

bool CMDKView::CreateSwapchain()
{
	VkSurfaceCapabilitiesKHR caps;
	vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physicalDevice, m_surface, &caps);
	VkExtent2D extent = caps.currentExtent;
	if (extent.width == 0xFFFFFFFF)
	{
		RECT rcClient;
		::GetClientRect(m_hWnd, &rcClient);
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
	swapchainInfo.surface = m_surface;
	swapchainInfo.minImageCount = nImageCount;
	swapchainInfo.imageFormat = m_surfaceFormat.format;
	swapchainInfo.imageColorSpace = m_surfaceFormat.colorSpace;
	swapchainInfo.imageExtent = extent;
	swapchainInfo.imageArrayLayers = 1;
	swapchainInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	swapchainInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	swapchainInfo.preTransform = caps.currentTransform;
	swapchainInfo.compositeAlpha = compositeAlpha;
	m_presentMode = ChoosePresentMode();
	swapchainInfo.presentMode = m_presentMode;
	swapchainInfo.clipped = VK_TRUE;
	if (vkCreateSwapchainKHR(m_device, &swapchainInfo, NULL, &m_swapchain) != VK_SUCCESS)
	{
		m_swapchain = VK_NULL_HANDLE;
		return false;
	}
	m_extent = extent;

	uint32_t nCount = 0;
	vkGetSwapchainImagesKHR(m_device, m_swapchain, &nCount, NULL);
	m_swapchainImages.resize(nCount);
	vkGetSwapchainImagesKHR(m_device, m_swapchain, &nCount, m_swapchainImages.data());

	// Depth buffer
	VkImageCreateInfo imageInfo = {};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = m_depthFormat;
	imageInfo.extent = { extent.width, extent.height, 1 };
	imageInfo.mipLevels = 1;
	imageInfo.arrayLayers = 1;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;	// 深度ピラミッドの作成で読む
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(m_device, &imageInfo, NULL, &m_depthImage) != VK_SUCCESS)
	{
		return false;
	}
	VkMemoryRequirements memReq;
	vkGetImageMemoryRequirements(m_device, m_depthImage, &memReq);
	VkMemoryAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (vkAllocateMemory(m_device, &allocInfo, NULL, &m_depthMemory) != VK_SUCCESS)
	{
		return false;
	}
	vkBindImageMemory(m_device, m_depthImage, m_depthMemory, 0);

	VkImageViewCreateInfo viewInfo = {};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.image = m_depthImage;
	viewInfo.format = m_depthFormat;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
	if (vkCreateImageView(m_device, &viewInfo, NULL, &m_depthImageView) != VK_SUCCESS)
	{
		return false;
	}

	// スワップチェーンのイメージごとにビュー、フレームバッファ、描画完了のセマフォを作る
	VkSemaphoreCreateInfo semaphoreInfo = {};
	semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	m_swapchainImageViews.resize(nCount, VK_NULL_HANDLE);
	m_framebuffers.resize(nCount, VK_NULL_HANDLE);
	m_renderFinished.resize(nCount, VK_NULL_HANDLE);
	for (uint32_t i = 0; i < nCount; i++)
	{
		viewInfo.image = m_swapchainImages[i];
		viewInfo.format = m_surfaceFormat.format;
		viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		if (vkCreateImageView(m_device, &viewInfo, NULL, &m_swapchainImageViews[i]) != VK_SUCCESS)
		{
			return false;
		}

		VkImageView views[2] = { m_swapchainImageViews[i], m_depthImageView };
		VkFramebufferCreateInfo framebufferInfo = {};
		framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		framebufferInfo.renderPass = m_renderPass;
		framebufferInfo.attachmentCount = 2;
		framebufferInfo.pAttachments = views;
		framebufferInfo.width = extent.width;
		framebufferInfo.height = extent.height;
		framebufferInfo.layers = 1;
		if (vkCreateFramebuffer(m_device, &framebufferInfo, NULL, &m_framebuffers[i]) != VK_SUCCESS)
		{
			return false;
		}

		if (vkCreateSemaphore(m_device, &semaphoreInfo, NULL, &m_renderFinished[i]) != VK_SUCCESS)
		{
			return false;
		}
	}

	// 深度バッファが変わったので、シーンの深度ピラミッドを作り直す (最初は InitVulkan で設定する)
	if (m_pScene != NULL && !m_pScene->SetDepthTarget(m_depthImage, m_depthImageView, m_extent))
	{
		return false;
	}

	return true;
}

void CMDKView::DestroySwapchain()
{
	if (m_pScene != NULL)
	{
		m_pScene->ReleaseDepthTarget();
	}
	for (VkSemaphore semaphore : m_renderFinished)
	{
		vkDestroySemaphore(m_device, semaphore, NULL);
	}
	for (VkFramebuffer framebuffer : m_framebuffers)
	{
		vkDestroyFramebuffer(m_device, framebuffer, NULL);
	}
	for (VkImageView view : m_swapchainImageViews)
	{
		vkDestroyImageView(m_device, view, NULL);
	}
	m_renderFinished.clear();
	m_framebuffers.clear();
	m_swapchainImageViews.clear();
	m_swapchainImages.clear();

	vkDestroyImageView(m_device, m_depthImageView, NULL);
	vkDestroyImage(m_device, m_depthImage, NULL);
	vkFreeMemory(m_device, m_depthMemory, NULL);
	// 仕様では NULL でもよいが、NULL を渡すと落ちるレイヤー (Bandicam など) があるので呼ばない
	if (m_swapchain != VK_NULL_HANDLE)
	{
		vkDestroySwapchainKHR(m_device, m_swapchain, NULL);
	}
	m_depthImageView = VK_NULL_HANDLE;
	m_depthImage = VK_NULL_HANDLE;
	m_depthMemory = VK_NULL_HANDLE;
	m_swapchain = VK_NULL_HANDLE;
}

void CMDKView::RecreateSwapchain()
{
	vkDeviceWaitIdle(m_device);
	DestroySwapchain();
	if (!CreateSwapchain())
	{
		DestroySwapchain();	// 次の Draw でもう一度作る
		return;
	}
	InitializeVP();	// 縦横比が変わるので投影行列を作り直す
}

uint32_t CMDKView::FindMemoryType(uint32_t nTypeBits, VkMemoryPropertyFlags properties)
{
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memProperties);
	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if ((nTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
		{
			return i;
		}
	}
	return 0;
}

void CMDKView::Draw()
{
	if (m_device == VK_NULL_HANDLE)
	{
		return;
	}
	if (m_swapchain == VK_NULL_HANDLE)
	{
		RecreateSwapchain();
		if (m_swapchain == VK_NULL_HANDLE)
		{
			ResetFrameRate();	// 最小化中の時間は計測に入れない
			return;	// 最小化中
		}
	}

	// 前のフレームの描画が終わるのを待つ
	vkWaitForFences(m_device, 1, &m_inFlight, VK_TRUE, UINT64_MAX);

	uint32_t nImageIndex = 0;
	VkResult result = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX, m_imageAvailable, VK_NULL_HANDLE, &nImageIndex);
	if (result == VK_ERROR_OUT_OF_DATE_KHR)
	{
		RecreateSwapchain();
		return;
	}
	if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
	{
		return;
	}
	vkResetFences(m_device, 1, &m_inFlight);

	// 前のフレームのカリングの結果 (タイトルバーに表示する)
	MDKCullStats stats;
	m_pScene->GetCullStats(&stats);
	m_nStatObjects = stats.nObjects;
	m_nStatDrawn = stats.nDrawnEarly + stats.nDrawnLate;
	m_nStatOccluded = stats.nOccluded;
	m_nStatFrustumCulled = stats.nFrustumCulled;
	m_nStatLodSkipped = stats.nLodSkipped;
	m_nStatTriangles = stats.nTriangles;
	m_nStatDrawCalls = stats.nDrawCalls;
	m_nStatDrawCommands = stats.nDrawCommands;

	// 前のフレームの描画は終わっているので、ユニフォームバッファを書き換えてよい
	m_pScene->SetViewProjection(getViewMatrix(), getProjectionMatrix());

	vkResetCommandBuffer(m_commandBuffer, 0);
	VkCommandBufferBeginInfo beginInfo = {};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	vkBeginCommandBuffer(m_commandBuffer, &beginInfo);

	// 2 パスのオクルージョンカリング
	//   1. early のカリング : 前のフレームで見えていた物体を選ぶ
	//   2. early のレンダーパス : 選んだ物体を描く (深度が埋まる)
	//   3. 深度ピラミッドを作る
	//   4. late のカリング : 全物体を深度ピラミッドで判定し、まだ描いていない見える物体を選ぶ
	//   5. late のレンダーパス : 選んだ物体を描いて表示する
	m_pScene->BeginFrame(m_commandBuffer);
	m_pScene->Cull(m_commandBuffer, MDK_PASS_EARLY);

	// Clear the screen
	VkClearValue clearValues[2] = {};
	clearValues[0].color = { { 0.0f, 0.0f, 0.4f, 0.0f } };
	clearValues[1].depthStencil = { 1.0f, 0 };
	VkRenderPassBeginInfo renderPassBegin = {};
	renderPassBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	renderPassBegin.renderPass = m_renderPass;
	renderPassBegin.framebuffer = m_framebuffers[nImageIndex];
	renderPassBegin.renderArea.extent = m_extent;
	renderPassBegin.clearValueCount = 2;
	renderPassBegin.pClearValues = clearValues;
	vkCmdBeginRenderPass(m_commandBuffer, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
	m_pScene->Draw(m_commandBuffer, m_extent, MDK_PASS_EARLY);
	vkCmdEndRenderPass(m_commandBuffer);

	m_pScene->BuildDepthPyramid(m_commandBuffer);
	m_pScene->Cull(m_commandBuffer, MDK_PASS_LATE);

	renderPassBegin.renderPass = m_renderPassLate;
	renderPassBegin.clearValueCount = 0;
	renderPassBegin.pClearValues = NULL;
	vkCmdBeginRenderPass(m_commandBuffer, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
	m_pScene->Draw(m_commandBuffer, m_extent, MDK_PASS_LATE);
	vkCmdEndRenderPass(m_commandBuffer);

	vkEndCommandBuffer(m_commandBuffer);

	VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSubmitInfo submitInfo = {};
	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submitInfo.waitSemaphoreCount = 1;
	submitInfo.pWaitSemaphores = &m_imageAvailable;
	submitInfo.pWaitDstStageMask = &waitStage;
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &m_commandBuffer;
	submitInfo.signalSemaphoreCount = 1;
	submitInfo.pSignalSemaphores = &m_renderFinished[nImageIndex];
	vkQueueSubmit(m_queue, 1, &submitInfo, m_inFlight);

	VkPresentInfoKHR presentInfo = {};
	presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	presentInfo.waitSemaphoreCount = 1;
	presentInfo.pWaitSemaphores = &m_renderFinished[nImageIndex];
	presentInfo.swapchainCount = 1;
	presentInfo.pSwapchains = &m_swapchain;
	presentInfo.pImageIndices = &nImageIndex;
	result = vkQueuePresentKHR(m_queue, &presentInfo);
	if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
	{
		RecreateSwapchain();
	}

	UpdateFrameRate();
}

// 垂直同期 ON : FIFO (必ず使える)
// 垂直同期 OFF : MAILBOX (ティアリングなし) > IMMEDIATE (ティアリングあり) > FIFO の順に、使えるものを選ぶ
VkPresentModeKHR CMDKView::ChoosePresentMode()
{
	if (m_bVSync)
	{
		return VK_PRESENT_MODE_FIFO_KHR;
	}

	uint32_t nCount = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_physicalDevice, m_surface, &nCount, NULL);
	std::vector<VkPresentModeKHR> modes(nCount);
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_physicalDevice, m_surface, &nCount, modes.data());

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

void CMDKView::ToggleVSync()
{
	m_bVSync = !m_bVSync;
	if (m_device != VK_NULL_HANDLE && m_swapchain != VK_NULL_HANDLE)
	{
		RecreateSwapchain();	// 表示モードはスワップチェーンを作るときに決まる
	}
	ResetFrameRate();
}

void CMDKView::ToggleOcclusionCulling()
{
	if (m_pScene != NULL)
	{
		m_pScene->SetOcclusionCulling(!m_pScene->IsOcclusionCullingEnabled());
	}
	ResetFrameRate();
}

void CMDKView::ToggleFrustumCulling()
{
	if (m_pScene != NULL)
	{
		m_pScene->SetFrustumCulling(!m_pScene->IsFrustumCullingEnabled());
	}
	ResetFrameRate();
}

void CMDKView::ToggleLod()
{
	if (m_pScene != NULL)
	{
		m_pScene->SetLodEnabled(!m_pScene->IsLodEnabled());
	}
	ResetFrameRate();
}

void CMDKView::ResetFrameRate()
{
	::QueryPerformanceCounter(&m_fpsStart);
	m_nFrames = 0;
}

// 表示したフレームを数え、0.5 秒ごとに平均のフレームレートとフレーム時間をタイトルバーに出す
void CMDKView::UpdateFrameRate()
{
	if (m_freq.QuadPart == 0)
	{
		return;
	}

	LARGE_INTEGER now;
	::QueryPerformanceCounter(&now);
	m_nFrames++;
	double dElapsed = (double)(now.QuadPart - m_fpsStart.QuadPart) / (double)m_freq.QuadPart;
	if (dElapsed >= 0.5)
	{
		const TCHAR* pszMode = _T("FIFO");
		if (m_presentMode == VK_PRESENT_MODE_MAILBOX_KHR)
		{
			pszMode = _T("MAILBOX");
		}
		else if (m_presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR)
		{
			pszMode = _T("IMMEDIATE");
		}
		const TCHAR* pszOcclusion = _T("N/A");
		if (m_pScene != NULL && m_pScene->IsOcclusionCullingSupported())
		{
			pszOcclusion = m_pScene->IsOcclusionCullingEnabled() ? _T("ON") : _T("OFF");
		}
		const TCHAR* pszFrustum = (m_pScene != NULL && m_pScene->IsFrustumCullingEnabled()) ? _T("ON") : _T("OFF");
		const TCHAR* pszLod = (m_pScene != NULL && m_pScene->IsLodEnabled()) ? _T("ON") : _T("OFF");
		TCHAR szTitle[512];
		_stprintf_s(szTitle, _countof(szTitle), _T("MDKOBO - %.1f fps (%.2f ms) - VSync %s (%s) - LOD %s, Frustum %s, Occlusion %s: %u/%u drawn, %u other LOD, %u outside, %u occluded, %u draws (%u cmds), %.2fM tris"),
			m_nFrames / dElapsed, dElapsed * 1000.0 / m_nFrames, m_bVSync ? _T("ON") : _T("OFF"), pszMode,
			pszLod, pszFrustum, pszOcclusion, m_nStatDrawn, m_nStatObjects, m_nStatLodSkipped, m_nStatFrustumCulled, m_nStatOccluded,
			m_nStatDrawCalls, m_nStatDrawCommands, m_nStatTriangles / 1000000.0);
		::SetWindowText(m_hWnd, szTitle);
		m_nFrames = 0;
		m_fpsStart = now;
	}
}

glm::mat4 CMDKView::getViewMatrix()
{
	return m_ViewMatrix;
}

glm::mat4 CMDKView::getProjectionMatrix()
{
	return m_ProjectionMatrix;
}

void CMDKView::InitializeVP()
{
	// Projection matrix : 45 Field of View, ウィンドウの縦横比, display range : 0.1 unit <-> 100 units
	// Vulkan は深度が 0..1 で、Y 軸が下向き
	float fAspect = (m_extent.height > 0) ? (float)m_extent.width / (float)m_extent.height : 4.0f / 3.0f;
	m_ProjectionMatrix = glm::perspectiveRH_ZO(glm::radians(m_fInitialFoV), fAspect, 0.1f, 100.0f);
	m_ProjectionMatrix[1][1] *= -1.0f;

	glm::vec3 direction(
		cos(m_fVerticalAngle) * sin(m_fHorizontalAngle),
		sin(m_fVerticalAngle),
		cos(m_fVerticalAngle) * cos(m_fHorizontalAngle)
	);
	// Right vector
	glm::vec3 right = glm::vec3(
		sin(m_fHorizontalAngle - 3.14f / 2.0f),
		0,
		cos(m_fHorizontalAngle - 3.14f / 2.0f)
	);
	// Up vector
	glm::vec3 up = glm::cross(right, direction);

	glm::vec3 dist = direction * m_fDistance;
	m_ViewMatrix = glm::lookAt(m_target - dist, m_target, up);
}

void CMDKView::OnLButtonDown(int pixelX, int pixelY)
{
	m_dPrevX = (double)pixelX;
	m_dPrevY = (double)pixelY;
}

void CMDKView::OnMouseMove(int pixelX, int pixelY, DWORD flags)
{
	if (flags & MK_LBUTTON)
	{
		computeMatricesFromInputs(pixelX, pixelY);
	}
	else if (flags & MK_MBUTTON)
	{
		PanFromInputs(pixelX, pixelY);
	}
}

void CMDKView::OnMButtonDown(int pixelX, int pixelY)
{
	m_dPrevX = (double)pixelX;
	m_dPrevY = (double)pixelY;
}

// 注視点を画面の左右・上下方向に動かす。注視点の位置にあるものがマウスと一緒に動くように、
// 1 ピクセルあたりの移動量を 注視点の距離での画面の高さ / ウィンドウの高さ にする
void CMDKView::PanFromInputs(int pixelX, int pixelY)
{
	if (m_extent.height == 0)
	{
		return;
	}

	float fWorldPerPixel = 2.0f * m_fDistance * tanf(glm::radians(m_fInitialFoV) * 0.5f) / (float)m_extent.height;
	float dx = (float)(pixelX - m_dPrevX) * fWorldPerPixel;
	float dy = (float)(pixelY - m_dPrevY) * fWorldPerPixel;

	// ビュー行列の 1 行目と 2 行目が、ワールド座標での画面の右方向と上方向
	glm::vec3 right(m_ViewMatrix[0][0], m_ViewMatrix[1][0], m_ViewMatrix[2][0]);
	glm::vec3 up(m_ViewMatrix[0][1], m_ViewMatrix[1][1], m_ViewMatrix[2][1]);

	// 右にドラッグすると物が右に動く (注視点は左に動く)。画面の Y は下向き
	m_target += -right * dx + up * dy;
	InitializeVP();

	m_dPrevX = pixelX;
	m_dPrevY = pixelY;
}

void CMDKView::OnLButtonUp(int pixelX, int pixelY)
{
}

void CMDKView::OnMouseWheel(int nDelta)
{
	// 奥に回すと近づき、手前に回すと遠ざかる (1 ノッチで 10%)。視野角は変えない
	m_fDistance *= powf(0.9f, (float)nDelta / WHEEL_DELTA);
	// 立方体の中に入らないように、また遠クリップ面 (100) を越えないように制限する
	m_fDistance = (std::max)(2.0f, (std::min)(50.0f, m_fDistance));
	InitializeVP();
}

void CMDKView::computeMatricesFromInputs(int pixelX, int pixelY)
{
	// Compute new orientation
	m_fHorizontalAngle += m_fMouseSpeed * float(m_dPrevX - pixelX);
	m_fVerticalAngle += m_fMouseSpeed * float(m_dPrevY - pixelY);

	// 角度から投影行列とビュー行列を作る
	InitializeVP();

	m_dPrevX = pixelX;
	m_dPrevY = pixelY;
}
