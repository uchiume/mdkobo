#include "framework.h"
#include "mdkvulkan.h"
#include "mdkscene.h"
#include <vulkan/vulkan_win32.h>
#include <glm/gtc/type_ptr.hpp>
#include <algorithm>
#include <vector>

extern HINSTANCE g_hInst;	// mdkvulkan.dll

// CMDKVulkan が持つ Vulkan のオブジェクト (mdkvulkan.h に Vulkan の型を出さないため、ここで定義する)
struct MDKVulkanState
{
	HWND m_hWnd = NULL;
	std::vector<std::basic_string<TCHAR>> m_files;		// 表示する glTF ファイル
	bool m_bStereo = false;								// true : VR (両目)、false : ウィンドウ
	uint32_t m_nViewCount = 1;							// multiview のビューの数 (ウィンドウ : 1、VR : 2)
	int m_nMode = 1;									// ウィンドウ : 0 ならリソースの立方体を表示しない
	bool m_bVSync = true;
	VkPresentModeKHR m_presentMode = VK_PRESENT_MODE_FIFO_KHR;
	glm::mat4 m_World = glm::mat4(1.0f);				// シーンの配置
	std::vector<MDKLight> m_lights;						// 空ならデフォルトのライト

	VkInstance m_instance = VK_NULL_HANDLE;
	VkSurfaceKHR m_surface = VK_NULL_HANDLE;
	VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
	VkDevice m_device = VK_NULL_HANDLE;
	uint32_t m_nQueueFamily = 0;
	VkQueue m_queue = VK_NULL_HANDLE;
	VkSurfaceFormatKHR m_surfaceFormat = {};
	VkFormat m_depthFormat = VK_FORMAT_D32_SFLOAT;
	VkFormat m_colorFormat = VK_FORMAT_R8G8B8A8_UNORM;		// 描画に使う形式 (VR では目の swapchain と同じ並びの UNORM)
	VkRenderPass m_renderPass = VK_NULL_HANDLE;			// early : クリアして描く
	VkRenderPass m_renderPassLate = VK_NULL_HANDLE;		// late : early に続けて描き、コピー元のレイアウトにする
	bool m_bMultiDrawIndirect = false;
	uint32_t m_nMaxDrawIndirectCount = 1;
	bool m_bSamplerMinMax = false;
	bool m_bMemoryBudget = false;						// VK_EXT_memory_budget (VRAM に入らない頂点・インデックスはメインメモリに置く判断に使う)
	bool m_bTextureCompressionBC = false;				// DDS (DXT1, DXT3, DXT5) のテクスチャを圧縮したまま使える
	VkCommandPool m_commandPool = VK_NULL_HANDLE;
	VkCommandBuffer m_commandBuffer = VK_NULL_HANDLE;
	VkSemaphore m_imageAvailable = VK_NULL_HANDLE;
	VkFence m_inFlight = VK_NULL_HANDLE;

	// 描画先 (深度と VR の色は、ビューごとのレイヤーの配列画像。VR ではレイヤー 0 が左目、1 が右目)
	uint32_t m_nRenderWidth = 0;						// 1 ビューの大きさ (ウィンドウではウィンドウの大きさ、VR では片目の大きさ)
	uint32_t m_nRenderHeight = 0;
	VkImage m_depthImage = VK_NULL_HANDLE;				// 深度 (深度ピラミッドの作成で読む)
	VkDeviceMemory m_depthMemory = VK_NULL_HANDLE;
	VkImageView m_depthImageView = VK_NULL_HANDLE;		// 全ビュー (レンダーパス用)
	VkImageView m_depthLayerViews[CMDKScene::MAX_VIEWS] = {};	// ビューごとのレイヤーだけの 2D ビュー (深度ピラミッド用)
	// VR : 両目の色の画像 (目の swapchain へのコピー元、コンパニオンウィンドウへの表示元) とフレームバッファ
	VkImage m_colorImage = VK_NULL_HANDLE;
	VkDeviceMemory m_colorMemory = VK_NULL_HANDLE;
	VkImageView m_colorImageView = VK_NULL_HANDLE;
	VkFramebuffer m_framebuffer = VK_NULL_HANDLE;
	bool m_bRendered = false;							// 色の画像に一度でも描いたか
	// ウィンドウ : swapchain のイメージに直接描く。イメージごとのビューとフレームバッファ
	std::vector<VkImageView> m_swapchainImageViews;
	std::vector<VkFramebuffer> m_windowFramebuffers;

	// 目ごとの OpenXR swapchain の画像 (OpenXR が持つ。ここではコピー先として使うだけ)
	std::vector<VkImage> m_eyeImages[MDK_EYE_COUNT];

	// ウィンドウ (VR ではコンパニオンウィンドウ) の swapchain
	VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
	VkExtent2D m_extent = {};
	std::vector<VkImage> m_swapchainImages;
	std::vector<VkSemaphore> m_renderFinished;			// スワップチェーンのイメージごと

	CMDKScene* m_pScene = NULL;
	MDKCullStats m_stats = {};							// 前のフレームのカリングの結果
};

// 1 ビューの大きさで、レイヤーが nLayers 枚の配列画像と、全レイヤーの配列ビューを作る
static bool CreateImage(MDKVulkanState* p, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t nLayers,
	VkImage* pImage, VkDeviceMemory* pMemory, VkImageView* pView)
{
	VkImageCreateInfo imageInfo = {};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = format;
	imageInfo.extent = { p->m_nRenderWidth, p->m_nRenderHeight, 1 };
	imageInfo.mipLevels = 1;
	imageInfo.arrayLayers = nLayers;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = usage;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(p->m_device, &imageInfo, NULL, pImage) != VK_SUCCESS)
	{
		*pImage = VK_NULL_HANDLE;
		return false;
	}
	VkMemoryRequirements memReq;
	vkGetImageMemoryRequirements(p->m_device, *pImage, &memReq);
	VkMemoryAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = 0;
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(p->m_physicalDevice, &memProperties);
	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if ((memReq.memoryTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
		{
			allocInfo.memoryTypeIndex = i;
			break;
		}
	}
	if (vkAllocateMemory(p->m_device, &allocInfo, NULL, pMemory) != VK_SUCCESS)
	{
		*pMemory = VK_NULL_HANDLE;
		return false;
	}
	vkBindImageMemory(p->m_device, *pImage, *pMemory, 0);

	// multiview のアタッチメントには全レイヤーを含む配列ビューを使う
	VkImageViewCreateInfo viewInfo = {};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	viewInfo.image = *pImage;
	viewInfo.format = format;
	viewInfo.subresourceRange = { aspect, 0, 1, 0, nLayers };
	if (vkCreateImageView(p->m_device, &viewInfo, NULL, pView) != VK_SUCCESS)
	{
		*pView = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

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

void CMDKVulkan::SetSceneTransform(const float* pWorld)
{
	m_p->m_World = (pWorld != NULL) ? glm::make_mat4(pWorld) : glm::mat4(1.0f);
}

void CMDKVulkan::SetLights(const MDKLight* pLights, uint32_t nCount)
{
	m_p->m_lights.clear();
	if (pLights != NULL)
	{
		m_p->m_lights.assign(pLights, pLights + nCount);
	}
}

//-----------------------------------------------------------------------------
// ウィンドウ (mdkobo)
//-----------------------------------------------------------------------------
bool CMDKVulkan::Init(HWND hWnd, const TCHAR* const* ppszFiles, uint32_t nFileCount, int nMode)
{
	if (m_p->m_instance != VK_NULL_HANDLE)
	{
		return false;	// 初期化済み
	}
	m_p->m_hWnd = hWnd;
	m_p->m_bStereo = false;
	m_p->m_nViewCount = 1;
	m_p->m_nMode = nMode;
	m_p->m_files.clear();
	for (uint32_t i = 0; ppszFiles != NULL && i < nFileCount; i++)
	{
		if (ppszFiles[i] != NULL && ppszFiles[i][0] != _T('\0'))
		{
			m_p->m_files.push_back(ppszFiles[i]);
		}
	}

	bool bResult = InitVulkan(NULL, VK_API_VERSION_1_1);
	if (bResult)
	{
		// swapchain のイメージに直接描く (描画の形式は表示の形式と同じ)。描画先はウィンドウと同じ大きさで、
		// ウィンドウの大きさが変わったら RecreateSwapchain で作り直す
		m_p->m_colorFormat = m_p->m_surfaceFormat.format;
		bResult = CreateSwapchain();
	}
	if (bResult)
	{
		m_p->m_nRenderWidth = m_p->m_extent.width;
		m_p->m_nRenderHeight = m_p->m_extent.height;
		bResult = CreateRenderPass() && CreateFrameBuffer() && LoadScene();
	}
	if (!bResult)
	{
		TermVulkan();
		return false;
	}

	// 立方体はモードに関係なく読み込み、モード 0 では表示だけ OFF にする
	m_p->m_pScene->SetModelVisible(MDK_MODEL_RESOURCE, m_p->m_nMode != 0);
	return true;
}

MDKDrawResult CMDKVulkan::Draw(const float* pView, const float* pProjection)
{
	if (m_p->m_device == VK_NULL_HANDLE || m_p->m_pScene == NULL || m_p->m_bStereo)
	{
		return MDK_DRAW_NOT_PRESENTED;
	}
	if (m_p->m_swapchain == VK_NULL_HANDLE || m_p->m_windowFramebuffers.empty())
	{
		RecreateSwapchain();
		if (m_p->m_swapchain == VK_NULL_HANDLE)
		{
			return MDK_DRAW_MINIMIZED;	// 最小化中
		}
		if (m_p->m_windowFramebuffers.empty())
		{
			return MDK_DRAW_NOT_PRESENTED;
		}
	}

	// 前のフレームの描画が終わるのを待つ (コマンドバッファとユニフォームバッファを使い回すため)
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

	// 前のフレームのカリングの結果 (タイトルバーに表示する)
	m_p->m_pScene->GetCullStats(&m_p->m_stats);

	VkCommandBuffer commandBuffer = m_p->m_commandBuffer;
	vkResetCommandBuffer(commandBuffer, 0);
	VkCommandBufferBeginInfo beginInfo = {};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	vkBeginCommandBuffer(commandBuffer, &beginInfo);

	// ビューは 1 つ。シーンには 2 番目のビューにも同じ行列を渡す
	float views[16 * CMDKScene::MAX_VIEWS];
	float projections[16 * CMDKScene::MAX_VIEWS];
	for (uint32_t i = 0; i < CMDKScene::MAX_VIEWS; i++)
	{
		memcpy(views + 16 * i, pView, sizeof(float) * 16);
		memcpy(projections + 16 * i, pProjection, sizeof(float) * 16);
	}
	RenderTargets(views, projections, nImageIndex);	// 描いた画像は表示用のレイアウトになる

	vkEndCommandBuffer(commandBuffer);
	SubmitAndPresent(true, nImageIndex);
	return MDK_DRAW_PRESENTED;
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

//-----------------------------------------------------------------------------
// VR (mdkvr)
//-----------------------------------------------------------------------------
bool CMDKVulkan::InitStereo(HWND hWnd, const TCHAR* const* ppszFiles, uint32_t nFileCount, IMDKVulkanCreator* pCreator, uint32_t nMinApiVersion, bool bVSync)
{
	if (m_p->m_instance != VK_NULL_HANDLE)
	{
		return false;	// 初期化済み
	}
	m_p->m_hWnd = hWnd;
	m_p->m_bStereo = true;
	m_p->m_nViewCount = MDK_EYE_COUNT;
	m_p->m_bVSync = bVSync;
	m_p->m_files.clear();
	for (uint32_t i = 0; ppszFiles != NULL && i < nFileCount; i++)
	{
		if (ppszFiles[i] != NULL && ppszFiles[i][0] != _T('\0'))
		{
			m_p->m_files.push_back(ppszFiles[i]);
		}
	}

	if (!InitVulkan(pCreator, nMinApiVersion))
	{
		TermVulkan();
		return false;
	}
	return true;
}

void CMDKVulkan::GetGraphicsBinding(MDKGraphicsBinding* pBinding) const
{
	pBinding->pInstance = m_p->m_instance;
	pBinding->pPhysicalDevice = m_p->m_physicalDevice;
	pBinding->pDevice = m_p->m_device;
	pBinding->nQueueFamily = m_p->m_nQueueFamily;
	pBinding->nQueueIndex = 0;
}

int64_t CMDKVulkan::SelectSwapchainFormat(const int64_t* pFormats, uint32_t nCount)
{
	if (pFormats == NULL)
	{
		// Emulation : OpenXR の swapchain は無いので、描画用の形式だけ決める
		m_p->m_colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
		return m_p->m_colorFormat;
	}

	// シーンはガンマ空間の値で描いているので、UNORM で描いた値を sRGB の swapchain にそのままコピーして
	// ランタイムに「sRGB エンコード済み」として扱わせる。vkCmdCopyImage は値を変換しないので、
	// 描画用の形式は swapchain と同じ並び (RGBA / BGRA) の UNORM にする。
	const struct { VkFormat swapchain; VkFormat render; } preferredFormats[] = {
		{ VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM },
		{ VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM },
		{ VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM },
		{ VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM },
	};
	for (const auto& pair : preferredFormats)
	{
		if (std::find(pFormats, pFormats + nCount, (int64_t)pair.swapchain) != pFormats + nCount)
		{
			m_p->m_colorFormat = pair.render;
			return pair.swapchain;
		}
	}
	return 0;
}

bool CMDKVulkan::SetupStereoRenderTargets(uint32_t nWidth, uint32_t nHeight)
{
	m_p->m_nRenderWidth = nWidth;
	m_p->m_nRenderHeight = nHeight;

	// 描画先を作り、リソースの立方体と glTF ファイルを読み込んで、GPU 主導の描画の準備をする
	if (!CreateRenderPass() || !CreateFrameBuffer() || !LoadScene())
	{
		return false;
	}

	// コンパニオンウィンドウ (最小化中などで作れなくても、次の DrawStereo でもう一度作る)
	if (!CreateSwapchain())
	{
		DestroySwapchain();
	}
	return true;
}

bool CMDKVulkan::SetEyeSwapchainImages(uint32_t nEye, const uint64_t* pImages, uint32_t nCount)
{
	if (nEye >= MDK_EYE_COUNT || pImages == NULL)
	{
		return false;
	}
	m_p->m_eyeImages[nEye].resize(nCount);
	for (uint32_t i = 0; i < nCount; i++)
	{
		m_p->m_eyeImages[nEye][i] = (VkImage)pImages[i];
	}
	return true;
}

bool CMDKVulkan::DrawStereo(const float* pViews, const float* pProjections, const uint32_t* pnEyeImageIndex)
{
	if (m_p->m_device == VK_NULL_HANDLE || m_p->m_pScene == NULL || !m_p->m_bStereo)
	{
		return false;
	}

	// 前のフレームの GPU 処理が終わるのを待つ (コマンドバッファとユニフォームバッファを使い回すため)
	vkWaitForFences(m_p->m_device, 1, &m_p->m_inFlight, VK_TRUE, UINT64_MAX);
	m_p->m_pScene->GetCullStats(&m_p->m_stats);

	// コンパニオンウィンドウのイメージを取得する
	if (m_p->m_swapchain == VK_NULL_HANDLE)
	{
		RecreateSwapchain();
	}
	uint32_t nCompanionIndex = 0;
	bool bCompanion = false;
	if (m_p->m_swapchain != VK_NULL_HANDLE)
	{
		VkResult result = vkAcquireNextImageKHR(m_p->m_device, m_p->m_swapchain, UINT64_MAX, m_p->m_imageAvailable, VK_NULL_HANDLE, &nCompanionIndex);
		if (result == VK_ERROR_OUT_OF_DATE_KHR)
		{
			RecreateSwapchain();
		}
		else if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
		{
			bCompanion = true;
		}
	}

	// 両目の描画、目の swapchain へのコピー、コンパニオンウィンドウへの転送を 1 つのコマンドバッファに記録する
	VkCommandBuffer commandBuffer = m_p->m_commandBuffer;
	vkResetCommandBuffer(commandBuffer, 0);
	VkCommandBufferBeginInfo beginInfo = {};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	vkBeginCommandBuffer(commandBuffer, &beginInfo);

	bool bEyes = pViews != NULL && pProjections != NULL;
	if (bEyes)
	{
		RenderTargets(pViews, pProjections, 0);
		for (uint32_t i = 0; i < MDK_EYE_COUNT && pnEyeImageIndex != NULL; i++)
		{
			if (pnEyeImageIndex[i] < m_p->m_eyeImages[i].size())
			{
				CopyEyeToSwapchain(i, pnEyeImageIndex[i]);
			}
		}
	}
	if (bCompanion)
	{
		RenderWindow(nCompanionIndex);
	}

	vkEndCommandBuffer(commandBuffer);
	SubmitAndPresent(bCompanion, nCompanionIndex);
	return bEyes;
}

// m_commandBuffer に、色の画像のレイヤー nEye を目の swapchain image へコピーするコマンドを記録する
void CMDKVulkan::CopyEyeToSwapchain(uint32_t nEye, uint32_t nImageIndex)
{
	VkCommandBuffer commandBuffer = m_p->m_commandBuffer;
	VkImage swapchainImage = m_p->m_eyeImages[nEye][nImageIndex];
	VkImageMemoryBarrier barrier = {};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = swapchainImage;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.srcAccessMask = 0;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

	// 値をそのままコピーする (コピー元はレイヤー nEye)
	VkImageCopy region = {};
	region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, nEye, 1 };
	region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.extent = { m_p->m_nRenderWidth, m_p->m_nRenderHeight, 1 };
	vkCmdCopyImage(commandBuffer, m_p->m_colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	// OpenXR には COLOR_ATTACHMENT_OPTIMAL の状態で返す
	barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
}

//-----------------------------------------------------------------------------
// 共通
//-----------------------------------------------------------------------------
void CMDKVulkan::WaitIdle()
{
	if (m_p->m_device != VK_NULL_HANDLE)
	{
		vkDeviceWaitIdle(m_p->m_device);
	}
}

void CMDKVulkan::Term()
{
	TermVulkan();
}

bool CMDKVulkan::ShowError(const char* pszMessage)
{
	::MessageBoxA(m_p->m_hWnd, pszMessage, "Vulkan Error", MB_OK | MB_ICONERROR);
	return false;
}

// Vulkan のインスタンス、デバイス、コマンドバッファ、同期オブジェクトを作る。
// pCreator が NULL でなければ、インスタンスとデバイスは pCreator (OpenXR のランタイム) が作る
bool CMDKVulkan::InitVulkan(IMDKVulkanCreator* pCreator, uint32_t nMinApiVersion)
{
	// Instance (ウィンドウに表示するためにサーフェスの拡張を有効にする)
	// multiview と vkGetPhysicalDeviceProperties2 を標準機能として使うため Vulkan 1.1 以上にする
	const char* instanceExtensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
	VkApplicationInfo appInfo = {};
	appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	appInfo.pApplicationName = m_p->m_bStereo ? "MDKVR" : "MDKOBO";
	appInfo.apiVersion = (std::max)(nMinApiVersion, (uint32_t)VK_API_VERSION_1_1);
	VkInstanceCreateInfo instanceInfo = {};
	instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	instanceInfo.pApplicationInfo = &appInfo;
	instanceInfo.enabledExtensionCount = (uint32_t)_countof(instanceExtensions);
	instanceInfo.ppEnabledExtensionNames = instanceExtensions;
	if (pCreator != NULL)
	{
		// OpenXR のランタイムが作る (ランタイムが必要な拡張を加える)
		void* pInstance = NULL;
		if (!pCreator->CreateVulkanInstance(&instanceInfo, (MDK_PFN_VOID)&vkGetInstanceProcAddr, &pInstance))
		{
			return false;
		}
		m_p->m_instance = (VkInstance)pInstance;
	}
	else if (vkCreateInstance(&instanceInfo, NULL, &m_p->m_instance) != VK_SUCCESS)
	{
		m_p->m_instance = VK_NULL_HANDLE;
		return ShowError("vkCreateInstance failed.");
	}

	// Surface
	VkWin32SurfaceCreateInfoKHR surfaceInfo = {};
	surfaceInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
	surfaceInfo.hinstance = (HINSTANCE)::GetWindowLongPtr(m_p->m_hWnd, GWLP_HINSTANCE);
	surfaceInfo.hwnd = m_p->m_hWnd;
	if (vkCreateWin32SurfaceKHR(m_p->m_instance, &surfaceInfo, NULL, &m_p->m_surface) != VK_SUCCESS)
	{
		return ShowError("vkCreateWin32SurfaceKHR failed.");
	}

	// 使う GPU を決める
	if (pCreator != NULL)
	{
		// HMD がつながっている GPU を OpenXR に決めてもらう
		void* pPhysicalDevice = NULL;
		if (!pCreator->GetVulkanPhysicalDevice(m_p->m_instance, &pPhysicalDevice))
		{
			return false;
		}
		m_p->m_physicalDevice = (VkPhysicalDevice)pPhysicalDevice;
	}
	else
	{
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
					}
					break;
				}
			}
		}
		if (m_p->m_physicalDevice == VK_NULL_HANDLE)
		{
			return ShowError("No Vulkan GPU supports both graphics and presentation.");
		}
	}

	// ウィンドウ (ビュー 1 つ) も両目 (ビュー 2 つ) も multiview のレンダーパスで描くので、
	// multiview に対応していない GPU では動かさない
	VkPhysicalDeviceProperties deviceProperties;
	vkGetPhysicalDeviceProperties(m_p->m_physicalDevice, &deviceProperties);
	if (deviceProperties.apiVersion < VK_API_VERSION_1_1)
	{
		return ShowError("This GPU or driver does not support Vulkan 1.1, which is required for multiview rendering.\nPlease update the graphics driver.");
	}
	VkPhysicalDeviceMultiviewFeatures multiviewFeatures = {};
	multiviewFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
	VkPhysicalDeviceFeatures2 features2 = {};
	features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	features2.pNext = &multiviewFeatures;
	vkGetPhysicalDeviceFeatures2(m_p->m_physicalDevice, &features2);
	VkPhysicalDeviceMultiviewProperties multiviewProperties = {};
	multiviewProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES;
	VkPhysicalDeviceProperties2 properties2 = {};
	properties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	properties2.pNext = &multiviewProperties;
	vkGetPhysicalDeviceProperties2(m_p->m_physicalDevice, &properties2);
	if (multiviewFeatures.multiview != VK_TRUE || multiviewProperties.maxMultiviewViewCount < m_p->m_nViewCount)
	{
		return ShowError("This GPU does not support Vulkan multiview rendering (VK_KHR_multiview).");
	}

	// 描画とウィンドウへの表示ができるキューを選ぶ
	uint32_t nFamilyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(m_p->m_physicalDevice, &nFamilyCount, NULL);
	std::vector<VkQueueFamilyProperties> families(nFamilyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(m_p->m_physicalDevice, &nFamilyCount, families.data());
	bool bFound = false;
	for (uint32_t i = 0; i < nFamilyCount; i++)
	{
		VkBool32 bPresent = VK_FALSE;
		vkGetPhysicalDeviceSurfaceSupportKHR(m_p->m_physicalDevice, i, m_p->m_surface, &bPresent);
		if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && bPresent)
		{
			m_p->m_nQueueFamily = i;
			bFound = true;
			break;
		}
	}
	if (!bFound)
	{
		return ShowError("No Vulkan queue supports both graphics and presentation.");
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
		return ShowError("This GPU does not support drawIndirectFirstInstance.");
	}
	VkPhysicalDeviceFeatures enabledFeatures = {};
	enabledFeatures.drawIndirectFirstInstance = VK_TRUE;
	enabledFeatures.multiDrawIndirect = supported.multiDrawIndirect;
	// DDS のテクスチャ (BC1 - BC3) は使えるときだけ有効にする。使えなければ DDS のテクスチャは白になる
	enabledFeatures.textureCompressionBC = supported.textureCompressionBC;
	m_p->m_bTextureCompressionBC = supported.textureCompressionBC == VK_TRUE;
	m_p->m_bMultiDrawIndirect = supported.multiDrawIndirect == VK_TRUE;
	m_p->m_nMaxDrawIndirectCount = m_p->m_bMultiDrawIndirect ? deviceProperties.limits.maxDrawIndirectCount : 1;

	// オクルージョンカリングの深度ピラミッドには MAX リダクションのサンプラー (VK_EXT_sampler_filter_minmax) が要る。
	// 深度バッファ (D32) とピラミッド (R32) の両方で使えるときだけ有効にする
	uint32_t nExtCount = 0;
	vkEnumerateDeviceExtensionProperties(m_p->m_physicalDevice, NULL, &nExtCount, NULL);
	std::vector<VkExtensionProperties> extensions(nExtCount);
	vkEnumerateDeviceExtensionProperties(m_p->m_physicalDevice, NULL, &nExtCount, extensions.data());
	bool bMinMaxExtension = std::any_of(extensions.begin(), extensions.end(), [](const VkExtensionProperties& extension) {
		return strcmp(extension.extensionName, VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME) == 0;
	});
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
	// VRAM の予算と使用量 (VK_EXT_memory_budget)。使えれば、頂点・インデックスのバッファを VRAM に置けるかを予算で判断する
	m_p->m_bMemoryBudget = std::any_of(extensions.begin(), extensions.end(), [](const VkExtensionProperties& extension) {
		return strcmp(extension.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0;
	});
	if (m_p->m_bMemoryBudget)
	{
		deviceExtensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
	}
	VkPhysicalDeviceMultiviewFeatures enableMultiview = {};
	enableMultiview.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
	enableMultiview.multiview = VK_TRUE;
	VkDeviceCreateInfo deviceInfo = {};
	deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	deviceInfo.pNext = &enableMultiview;
	deviceInfo.queueCreateInfoCount = 1;
	deviceInfo.pQueueCreateInfos = &queueInfo;
	deviceInfo.enabledExtensionCount = (uint32_t)deviceExtensions.size();
	deviceInfo.ppEnabledExtensionNames = deviceExtensions.data();
	deviceInfo.pEnabledFeatures = &enabledFeatures;
	if (pCreator != NULL)
	{
		// OpenXR のランタイムが作る (ランタイムが必要な拡張を加える)
		void* pDevice = NULL;
		if (!pCreator->CreateVulkanDevice(m_p->m_physicalDevice, &deviceInfo, (MDK_PFN_VOID)&vkGetInstanceProcAddr, &pDevice))
		{
			return false;
		}
		m_p->m_device = (VkDevice)pDevice;
	}
	else if (vkCreateDevice(m_p->m_physicalDevice, &deviceInfo, NULL, &m_p->m_device) != VK_SUCCESS)
	{
		m_p->m_device = VK_NULL_HANDLE;
		return ShowError("vkCreateDevice failed.");
	}
	vkGetDeviceQueue(m_p->m_device, m_p->m_nQueueFamily, 0, &m_p->m_queue);

	// ウィンドウの表示形式 (OpenGL のデフォルトと同じく sRGB 変換しない UNORM を優先)
	uint32_t nFormatCount = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_p->m_physicalDevice, m_p->m_surface, &nFormatCount, NULL);
	std::vector<VkSurfaceFormatKHR> formats(nFormatCount);
	vkGetPhysicalDeviceSurfaceFormatsKHR(m_p->m_physicalDevice, m_p->m_surface, &nFormatCount, formats.data());
	if (nFormatCount == 0)
	{
		return ShowError("No surface format is available.");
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

	// Command buffer
	VkCommandPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	poolInfo.queueFamilyIndex = m_p->m_nQueueFamily;
	if (vkCreateCommandPool(m_p->m_device, &poolInfo, NULL, &m_p->m_commandPool) != VK_SUCCESS)
	{
		return ShowError("vkCreateCommandPool failed.");
	}
	VkCommandBufferAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	allocInfo.commandPool = m_p->m_commandPool;
	allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	allocInfo.commandBufferCount = 1;
	if (vkAllocateCommandBuffers(m_p->m_device, &allocInfo, &m_p->m_commandBuffer) != VK_SUCCESS)
	{
		return ShowError("vkAllocateCommandBuffers failed.");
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
		return ShowError("Failed to create synchronization objects.");
	}

	return true;
}

// Vulkan のオブジェクトをすべて破棄する。VR では OpenXR のセッションと swapchain を、この前に mdkvr が破棄しておく
void CMDKVulkan::TermVulkan()
{
	if (m_p == NULL)
	{
		return;
	}
	if (m_p->m_device != VK_NULL_HANDLE)
	{
		vkDeviceWaitIdle(m_p->m_device);

		if (m_p->m_pScene != NULL)
		{
			m_p->m_pScene->Term();
			delete m_p->m_pScene;
			m_p->m_pScene = NULL;
		}

		for (std::vector<VkImage>& images : m_p->m_eyeImages)
		{
			images.clear();
		}
		DeleteFrameBuffer();
		DestroySwapchain();
		vkDestroyFence(m_p->m_device, m_p->m_inFlight, NULL);
		vkDestroySemaphore(m_p->m_device, m_p->m_imageAvailable, NULL);
		vkDestroyCommandPool(m_p->m_device, m_p->m_commandPool, NULL);
		vkDestroyRenderPass(m_p->m_device, m_p->m_renderPass, NULL);
		vkDestroyRenderPass(m_p->m_device, m_p->m_renderPassLate, NULL);
		m_p->m_renderPassLate = VK_NULL_HANDLE;
		m_p->m_inFlight = VK_NULL_HANDLE;
		m_p->m_imageAvailable = VK_NULL_HANDLE;
		m_p->m_commandBuffer = VK_NULL_HANDLE;
		m_p->m_commandPool = VK_NULL_HANDLE;
		m_p->m_renderPass = VK_NULL_HANDLE;

		vkDestroyDevice(m_p->m_device, NULL);
		m_p->m_device = VK_NULL_HANDLE;
	}

	if (m_p->m_instance != VK_NULL_HANDLE)
	{
		if (m_p->m_surface != VK_NULL_HANDLE)
		{
			vkDestroySurfaceKHR(m_p->m_instance, m_p->m_surface, NULL);
		}
		vkDestroyInstance(m_p->m_instance, NULL);
		m_p->m_surface = VK_NULL_HANDLE;
		m_p->m_instance = VK_NULL_HANDLE;
	}
	m_p->m_physicalDevice = VK_NULL_HANDLE;
	m_p->m_queue = VK_NULL_HANDLE;
	m_p->m_bRendered = false;
	m_p->m_nRenderWidth = 0;
	m_p->m_nRenderHeight = 0;
}

bool CMDKVulkan::CreateRenderPass()
{
	// 1 フレームを 2 つのレンダーパスで描く (2 パスのオクルージョンカリング)
	//   early : 色と深度をクリアして、前のフレームで見えていた物体を描く。深度は深度ピラミッドの作成で読む
	//   late  : early の色と深度に続けて、新しく見えるようになった物体を描き、色を
	//           表示用 (ウィンドウ) またはコピー元 (VR) のレイアウトにする
	// 2 つは添付の形式が同じなので互換性があり、同じフレームバッファとパイプラインを使える
	VkAttachmentDescription attachments[2] = {};
	// 0 : 色
	attachments[0].format = m_p->m_colorFormat;
	attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	// 1 : 深度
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
	//   前 : 前の描画 (色・深度の書き込み)、深度ピラミッドの作成 (深度の読み込み)、
	//        目の swapchain とコンパニオンウィンドウへのコピー (色の読み込み) が終わってから描く
	//   後 : 書き込みが終わってから、深度ピラミッドの作成と、目の swapchain・コンパニオンウィンドウへのコピーをする
	//   (ウィンドウでは、swapchain のイメージの取得を待つセマフォの待ちも、前の依存の COLOR_ATTACHMENT_OUTPUT で受ける)
	VkSubpassDependency dependencies[2] = {};
	dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	dependencies[0].dstSubpass = 0;
	dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
		| VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
	dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	dependencies[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
		| VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependencies[1].srcSubpass = 0;
	dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
	dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	dependencies[1].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
	dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

	// multiview : サブパスの描画をビュー 0 .. m_nViewCount - 1 に同時に行う (VR ではビュー 0 が左目、1 が右目)。
	// 各アタッチメントの配列レイヤーがそれぞれのビューになり、シェーダの gl_ViewIndex に入る。
	// correlation mask は両目がほぼ同じ絵になることをドライバーに伝えるヒント (ビューが 2 つのときだけ)。
	const uint32_t nViewMask = (1u << m_p->m_nViewCount) - 1;	// ウィンドウ : 0b1、VR : 0b11
	const uint32_t nCorrelationMask = nViewMask;
	VkRenderPassMultiviewCreateInfo multiviewInfo = {};
	multiviewInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO;
	multiviewInfo.subpassCount = 1;
	multiviewInfo.pViewMasks = &nViewMask;
	multiviewInfo.correlationMaskCount = (m_p->m_nViewCount > 1) ? 1 : 0;
	multiviewInfo.pCorrelationMasks = (m_p->m_nViewCount > 1) ? &nCorrelationMask : NULL;

	VkRenderPassCreateInfo renderPassInfo = {};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	renderPassInfo.pNext = &multiviewInfo;
	renderPassInfo.attachmentCount = 2;
	renderPassInfo.pAttachments = attachments;
	renderPassInfo.subpassCount = 1;
	renderPassInfo.pSubpasses = &subpass;
	renderPassInfo.dependencyCount = 2;
	renderPassInfo.pDependencies = dependencies;
	if (vkCreateRenderPass(m_p->m_device, &renderPassInfo, NULL, &m_p->m_renderPass) != VK_SUCCESS)
	{
		return ShowError("vkCreateRenderPass failed.");
	}

	// late : early の結果を読み込んで続けて描き、色はウィンドウでは表示用、VR では目の swapchain・
	// コンパニオンウィンドウへのコピー用のレイアウトにする
	attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachments[0].finalLayout = m_p->m_bStereo ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	if (vkCreateRenderPass(m_p->m_device, &renderPassInfo, NULL, &m_p->m_renderPassLate) != VK_SUCCESS)
	{
		return ShowError("vkCreateRenderPass failed.");
	}
	return true;
}

// 描画先を作る。深度はビューごとのレイヤーの配列画像。
// 色は、ウィンドウでは swapchain のイメージ (swapchain を作った後に呼ぶ)、VR では両目のレイヤーの配列画像
bool CMDKVulkan::CreateFrameBuffer()
{
	// 深度 (深度ピラミッドの作成で読むので SAMPLED も付ける)
	if (!CreateImage(m_p, m_p->m_depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
		VK_IMAGE_ASPECT_DEPTH_BIT, m_p->m_nViewCount, &m_p->m_depthImage, &m_p->m_depthMemory, &m_p->m_depthImageView))
	{
		return ShowError("Failed to create the depth buffer.");
	}
	// 深度ピラミッド用の、ビューごとのレイヤーだけの 2D ビュー (ビューごとに深度ピラミッドを作る)
	for (uint32_t nView = 0; nView < m_p->m_nViewCount; nView++)
	{
		VkImageViewCreateInfo viewInfo = {};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.image = m_p->m_depthImage;
		viewInfo.format = m_p->m_depthFormat;
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, nView, 1 };
		if (vkCreateImageView(m_p->m_device, &viewInfo, NULL, &m_p->m_depthLayerViews[nView]) != VK_SUCCESS)
		{
			m_p->m_depthLayerViews[nView] = VK_NULL_HANDLE;
			return ShowError("Failed to create the depth view.");
		}
	}

	// CreateRenderPass のアタッチメントの並び (色, 深度) に合わせる。
	// multiview ではビューごとのレイヤーをレンダーパスが選ぶので、フレームバッファの layers は 1 にする
	VkFramebufferCreateInfo framebufferInfo = {};
	framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	framebufferInfo.renderPass = m_p->m_renderPass;
	framebufferInfo.attachmentCount = 2;
	framebufferInfo.width = m_p->m_nRenderWidth;
	framebufferInfo.height = m_p->m_nRenderHeight;
	framebufferInfo.layers = 1;

	if (m_p->m_bStereo)
	{
		// 両目の色 (目の swapchain へのコピー元とコンパニオンウィンドウへの表示元)
		if (!CreateImage(m_p, m_p->m_colorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
			VK_IMAGE_ASPECT_COLOR_BIT, m_p->m_nViewCount, &m_p->m_colorImage, &m_p->m_colorMemory, &m_p->m_colorImageView))
		{
			return ShowError("Failed to create the color buffer.");
		}
		VkImageView views[2] = { m_p->m_colorImageView, m_p->m_depthImageView };
		framebufferInfo.pAttachments = views;
		if (vkCreateFramebuffer(m_p->m_device, &framebufferInfo, NULL, &m_p->m_framebuffer) != VK_SUCCESS)
		{
			m_p->m_framebuffer = VK_NULL_HANDLE;
			return ShowError("vkCreateFramebuffer failed.");
		}
		return true;
	}

	// ウィンドウ : swapchain のイメージごとにビューとフレームバッファを作る
	size_t nCount = m_p->m_swapchainImages.size();
	m_p->m_swapchainImageViews.resize(nCount, VK_NULL_HANDLE);
	m_p->m_windowFramebuffers.resize(nCount, VK_NULL_HANDLE);
	for (size_t i = 0; i < nCount; i++)
	{
		VkImageViewCreateInfo viewInfo = {};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.image = m_p->m_swapchainImages[i];
		viewInfo.format = m_p->m_surfaceFormat.format;
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		if (vkCreateImageView(m_p->m_device, &viewInfo, NULL, &m_p->m_swapchainImageViews[i]) != VK_SUCCESS)
		{
			m_p->m_swapchainImageViews[i] = VK_NULL_HANDLE;
			return ShowError("Failed to create the swapchain image view.");
		}
		VkImageView views[2] = { m_p->m_swapchainImageViews[i], m_p->m_depthImageView };
		framebufferInfo.pAttachments = views;
		if (vkCreateFramebuffer(m_p->m_device, &framebufferInfo, NULL, &m_p->m_windowFramebuffers[i]) != VK_SUCCESS)
		{
			m_p->m_windowFramebuffers[i] = VK_NULL_HANDLE;
			return ShowError("vkCreateFramebuffer failed.");
		}
	}
	return true;
}

void CMDKVulkan::DeleteFrameBuffer()
{
	VkDevice device = m_p->m_device;
	for (VkFramebuffer framebuffer : m_p->m_windowFramebuffers)
	{
		vkDestroyFramebuffer(device, framebuffer, NULL);
	}
	for (VkImageView view : m_p->m_swapchainImageViews)
	{
		vkDestroyImageView(device, view, NULL);
	}
	m_p->m_windowFramebuffers.clear();
	m_p->m_swapchainImageViews.clear();
	vkDestroyFramebuffer(device, m_p->m_framebuffer, NULL);
	vkDestroyImageView(device, m_p->m_colorImageView, NULL);
	vkDestroyImage(device, m_p->m_colorImage, NULL);
	vkFreeMemory(device, m_p->m_colorMemory, NULL);
	for (VkImageView& view : m_p->m_depthLayerViews)
	{
		vkDestroyImageView(device, view, NULL);
		view = VK_NULL_HANDLE;
	}
	vkDestroyImageView(device, m_p->m_depthImageView, NULL);
	vkDestroyImage(device, m_p->m_depthImage, NULL);
	vkFreeMemory(device, m_p->m_depthMemory, NULL);
	m_p->m_framebuffer = VK_NULL_HANDLE;
	m_p->m_colorImageView = VK_NULL_HANDLE;
	m_p->m_colorImage = VK_NULL_HANDLE;
	m_p->m_colorMemory = VK_NULL_HANDLE;
	m_p->m_depthImageView = VK_NULL_HANDLE;
	m_p->m_depthImage = VK_NULL_HANDLE;
	m_p->m_depthMemory = VK_NULL_HANDLE;
	m_p->m_bRendered = false;
}

// リソースの立方体と glTF ファイルを読み込んで、GPU 主導の描画の準備をする。描画先を作った後に呼ぶ
bool CMDKVulkan::LoadScene()
{
	MDKVulkanContext context = { m_p->m_physicalDevice, m_p->m_device, m_p->m_queue, m_p->m_commandPool, m_p->m_renderPass,
		m_p->m_nViewCount, m_p->m_bMultiDrawIndirect, m_p->m_nMaxDrawIndirectCount, m_p->m_bSamplerMinMax, m_p->m_bTextureCompressionBC, m_p->m_bMemoryBudget };
	m_p->m_pScene = new CMDKScene();
	m_p->m_pScene->SetglTFFiles(m_p->m_files);
	m_p->m_pScene->SetWorld(m_p->m_World);
	m_p->m_pScene->SetLights(m_p->m_lights);
	VkExtent2D extent = { m_p->m_nRenderWidth, m_p->m_nRenderHeight };
	if (!m_p->m_pScene->Init(context)
		|| !m_p->m_pScene->SetDepthTarget(m_p->m_depthImage, m_p->m_depthLayerViews, extent))
	{
		return ShowError("Failed to load the scene (models, textures or shaders).");
	}
	return true;
}

//-----------------------------------------------------------------------------
// Window (VR ではコンパニオンウィンドウ)
//-----------------------------------------------------------------------------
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
	// VR では目の画像を vkCmdBlitImage で転送して表示する
	if (m_p->m_bStereo && !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
	{
		return false;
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

	// 垂直同期 ON : FIFO (必ず使える)
	// 垂直同期 OFF : MAILBOX (ティアリングなし) > IMMEDIATE (ティアリングあり) > FIFO の順に、使えるものを選ぶ。
	// VR ではフレームの同期を xrWaitFrame で取るので OFF にする。Emulation には xrWaitFrame が無いので ON にする
	uint32_t nModeCount = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_p->m_physicalDevice, m_p->m_surface, &nModeCount, NULL);
	std::vector<VkPresentModeKHR> presentModes(nModeCount);
	vkGetPhysicalDeviceSurfacePresentModesKHR(m_p->m_physicalDevice, m_p->m_surface, &nModeCount, presentModes.data());
	VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
	if (!m_p->m_bVSync)
	{
		for (VkPresentModeKHR mode : { VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR })
		{
			if (std::find(presentModes.begin(), presentModes.end(), mode) != presentModes.end())
			{
				presentMode = mode;
				break;
			}
		}
	}

	VkSwapchainCreateInfoKHR swapchainInfo = {};
	swapchainInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	swapchainInfo.surface = m_p->m_surface;
	swapchainInfo.minImageCount = nImageCount;
	swapchainInfo.imageFormat = m_p->m_surfaceFormat.format;
	swapchainInfo.imageColorSpace = m_p->m_surfaceFormat.colorSpace;
	swapchainInfo.imageExtent = extent;
	swapchainInfo.imageArrayLayers = 1;
	// ウィンドウでは直接描く (COLOR_ATTACHMENT はどの surface でも使える)。VR では目の画像を転送で書き込むが、
	// COLOR_ATTACHMENT も付ける (swapchain のイメージに描き込む録画・オーバーレイのレイヤー (Bandicam など) のため)
	swapchainInfo.imageUsage = m_p->m_bStereo ? (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
		: VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	swapchainInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	swapchainInfo.preTransform = caps.currentTransform;
	swapchainInfo.compositeAlpha = compositeAlpha;
	swapchainInfo.presentMode = presentMode;
	swapchainInfo.clipped = VK_TRUE;
	if (vkCreateSwapchainKHR(m_p->m_device, &swapchainInfo, NULL, &m_p->m_swapchain) != VK_SUCCESS)
	{
		m_p->m_swapchain = VK_NULL_HANDLE;
		return false;
	}
	m_p->m_extent = extent;
	m_p->m_presentMode = presentMode;

	uint32_t nCount = 0;
	vkGetSwapchainImagesKHR(m_p->m_device, m_p->m_swapchain, &nCount, NULL);
	m_p->m_swapchainImages.resize(nCount);
	vkGetSwapchainImagesKHR(m_p->m_device, m_p->m_swapchain, &nCount, m_p->m_swapchainImages.data());

	// スワップチェーンのイメージごとに描画完了のセマフォを作る
	VkSemaphoreCreateInfo semaphoreInfo = {};
	semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	m_p->m_renderFinished.resize(nCount, VK_NULL_HANDLE);
	for (uint32_t i = 0; i < nCount; i++)
	{
		if (vkCreateSemaphore(m_p->m_device, &semaphoreInfo, NULL, &m_p->m_renderFinished[i]) != VK_SUCCESS)
		{
			return false;
		}
	}

	return true;
}

void CMDKVulkan::DestroySwapchain()
{
	for (VkSemaphore semaphore : m_p->m_renderFinished)
	{
		vkDestroySemaphore(m_p->m_device, semaphore, NULL);
	}
	m_p->m_renderFinished.clear();
	m_p->m_swapchainImages.clear();

	// 仕様では NULL でもよいが、NULL を渡すと落ちるレイヤー (Bandicam など) があるので呼ばない
	if (m_p->m_swapchain != VK_NULL_HANDLE)
	{
		vkDestroySwapchainKHR(m_p->m_device, m_p->m_swapchain, NULL);
	}
	m_p->m_swapchain = VK_NULL_HANDLE;
}

void CMDKVulkan::RecreateSwapchain()
{
	vkDeviceWaitIdle(m_p->m_device);
	if (!m_p->m_bStereo)
	{
		// ウィンドウでは swapchain のイメージに直接描くので、描画先 (深度、swapchain のイメージごとの
		// フレームバッファ) と深度ピラミッドも、新しい swapchain の大きさで作り直す
		if (m_p->m_pScene != NULL)
		{
			m_p->m_pScene->ReleaseDepthTarget();
		}
		DeleteFrameBuffer();
	}
	DestroySwapchain();
	if (!CreateSwapchain())
	{
		DestroySwapchain();	// 次の Draw でもう一度作る
		return;
	}

	if (!m_p->m_bStereo)
	{
		m_p->m_nRenderWidth = m_p->m_extent.width;
		m_p->m_nRenderHeight = m_p->m_extent.height;
		VkExtent2D extent = m_p->m_extent;
		if (!CreateFrameBuffer()
			|| (m_p->m_pScene != NULL && !m_p->m_pScene->SetDepthTarget(m_p->m_depthImage, m_p->m_depthLayerViews, extent)))
		{
			// 次の Draw でもう一度作る
			if (m_p->m_pScene != NULL)
			{
				m_p->m_pScene->ReleaseDepthTarget();
			}
			DeleteFrameBuffer();
		}
	}
}

// m_commandBuffer に、左右の目の画像をコンパニオンウィンドウの左半分・右半分に転送するコマンドを記録する (VR)
void CMDKVulkan::RenderWindow(uint32_t nImageIndex)
{
	VkCommandBuffer commandBuffer = m_p->m_commandBuffer;
	VkImage image = m_p->m_swapchainImages[nImageIndex];

	VkImageMemoryBarrier barrier = {};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.srcAccessMask = 0;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

	if (m_p->m_bRendered)
	{
		// 色の画像は描画後 TRANSFER_SRC_OPTIMAL のままになっている。レイヤー i が目 i の画像
		int32_t nHalf = (int32_t)m_p->m_extent.width / 2;
		for (uint32_t i = 0; i < MDK_EYE_COUNT; i++)
		{
			VkImageBlit blit = {};
			blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, i, 1 };
			blit.srcOffsets[0] = { 0, 0, 0 };
			blit.srcOffsets[1] = { (int32_t)m_p->m_nRenderWidth, (int32_t)m_p->m_nRenderHeight, 1 };
			blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			blit.dstOffsets[0] = { (int32_t)i * nHalf, 0, 0 };
			blit.dstOffsets[1] = { (i == 0) ? nHalf : (int32_t)m_p->m_extent.width, (int32_t)m_p->m_extent.height, 1 };
			vkCmdBlitImage(commandBuffer, m_p->m_colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
		}
	}
	else
	{
		// まだ一度も描いていないときは黒で塗る
		VkClearColorValue black = { { 0.0f, 0.0f, 0.0f, 1.0f } };
		VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		vkCmdClearColorImage(commandBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
	}

	barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = 0;
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
}

// 記録したコマンドバッファを投入し、bWindow ならウィンドウのイメージ nImageIndex を表示する
void CMDKVulkan::SubmitAndPresent(bool bWindow, uint32_t nImageIndex)
{
	vkResetFences(m_p->m_device, 1, &m_p->m_inFlight);
	// ウィンドウのイメージには、ウィンドウでは色の出力で、VR (コンパニオンウィンドウ) では転送で書く
	VkPipelineStageFlags waitStage = m_p->m_bStereo ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSubmitInfo submitInfo = {};
	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submitInfo.waitSemaphoreCount = bWindow ? 1 : 0;
	submitInfo.pWaitSemaphores = &m_p->m_imageAvailable;
	submitInfo.pWaitDstStageMask = &waitStage;
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &m_p->m_commandBuffer;
	submitInfo.signalSemaphoreCount = bWindow ? 1 : 0;
	submitInfo.pSignalSemaphores = bWindow ? &m_p->m_renderFinished[nImageIndex] : NULL;
	vkQueueSubmit(m_p->m_queue, 1, &submitInfo, m_p->m_inFlight);

	if (bWindow)
	{
		VkPresentInfoKHR presentInfo = {};
		presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
		presentInfo.waitSemaphoreCount = 1;
		presentInfo.pWaitSemaphores = &m_p->m_renderFinished[nImageIndex];
		presentInfo.swapchainCount = 1;
		presentInfo.pSwapchains = &m_p->m_swapchain;
		presentInfo.pImageIndices = &nImageIndex;
		VkResult result = vkQueuePresentKHR(m_p->m_queue, &presentInfo);
		if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
		{
			RecreateSwapchain();
		}
	}
}

//-----------------------------------------------------------------------------
// Scene
//-----------------------------------------------------------------------------

// m_commandBuffer に、全ビューの描画 (multiview で 1 回) を記録する。
// pViews, pProjections はシーンの MAX_VIEWS 個分 (ビューが 1 つのときは同じ行列を並べたもの)。
// ウィンドウでは swapchain のイメージ nWindowImageIndex に描く
void CMDKVulkan::RenderTargets(const float* pViews, const float* pProjections, uint32_t nWindowImageIndex)
{
	VkCommandBuffer commandBuffer = m_p->m_commandBuffer;
	CMDKScene* pScene = m_p->m_pScene;
	VkExtent2D extent = { m_p->m_nRenderWidth, m_p->m_nRenderHeight };

	// 前のフレームの GPU 処理はフェンスで待ってあるので、ユニフォームバッファを書き換えてよい
	glm::mat4 matViews[CMDKScene::MAX_VIEWS];
	glm::mat4 matProjections[CMDKScene::MAX_VIEWS];
	for (uint32_t i = 0; i < CMDKScene::MAX_VIEWS; i++)
	{
		matViews[i] = glm::make_mat4(pViews + 16 * i);
		matProjections[i] = glm::make_mat4(pProjections + 16 * i);
	}
	pScene->SetViewProjection(matViews, matProjections);

	// 2 パスの GPU 主導の描画。どちらのレンダーパスも multiview で、全ビューを 1 回で描く
	//   1. early のカリング : 前のフレームで見えていた物体を選ぶ
	//   2. early のレンダーパス : 選んだ物体を描く (深度が埋まる)
	//   3. ビューごとの深度ピラミッドを作る
	//   4. late のカリング : まだ描いていない見える物体を選ぶ
	//   5. late のレンダーパス : 選んだ物体を描く (色は表示用またはコピー元のレイアウトになる)
	pScene->BeginFrame(commandBuffer);
	pScene->Cull(commandBuffer, MDK_PASS_EARLY);

	VkClearValue clearValues[2] = {};
	clearValues[0].color = { { 0.0f, 0.0f, 0.4f, 1.0f } };
	clearValues[1].depthStencil = { 1.0f, 0 };
	VkRenderPassBeginInfo renderPassBegin = {};
	renderPassBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	renderPassBegin.renderPass = m_p->m_renderPass;
	renderPassBegin.framebuffer = m_p->m_bStereo ? m_p->m_framebuffer : m_p->m_windowFramebuffers[nWindowImageIndex];
	renderPassBegin.renderArea.extent = extent;
	renderPassBegin.clearValueCount = 2;
	renderPassBegin.pClearValues = clearValues;
	vkCmdBeginRenderPass(commandBuffer, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
	pScene->Draw(commandBuffer, extent, MDK_PASS_EARLY);
	vkCmdEndRenderPass(commandBuffer);

	pScene->BuildDepthPyramid(commandBuffer);
	pScene->Cull(commandBuffer, MDK_PASS_LATE);

	renderPassBegin.renderPass = m_p->m_renderPassLate;
	renderPassBegin.clearValueCount = 0;
	renderPassBegin.pClearValues = NULL;
	vkCmdBeginRenderPass(commandBuffer, &renderPassBegin, VK_SUBPASS_CONTENTS_INLINE);
	pScene->Draw(commandBuffer, extent, MDK_PASS_LATE);
	vkCmdEndRenderPass(commandBuffer);

	m_p->m_bRendered = true;
}

bool CMDKVulkan::GetSceneBounds(float* pMin, float* pMax) const
{
	glm::vec3 vMin, vMax;
	if (m_p->m_pScene == NULL || !m_p->m_pScene->GetVisibleBounds(&vMin, &vMax))
	{
		return false;
	}
	for (int i = 0; i < 3; i++)
	{
		pMin[i] = vMin[i];
		pMax[i] = vMax[i];
	}
	return true;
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
	pStats->nHostBufferBytes = stats.nHostBufferBytes;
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

int CMDKVulkan::GetAnimationCount() const
{
	return (m_p->m_pScene != NULL) ? m_p->m_pScene->GetAnimationCount() : 0;
}

bool CMDKVulkan::UpdateAnimation(int nAnimation, double dTime)
{
	return m_p->m_pScene != NULL && m_p->m_pScene->UpdateAnimation(nAnimation, dTime);
}

bool CMDKVulkan::IsModelVisible(int nglTFModel) const
{
	return m_p->m_pScene != NULL && m_p->m_pScene->IsModelVisible(m_p->m_pScene->FindModel(nglTFModel));
}

void CMDKVulkan::SetModelVisible(int nglTFModel, bool bVisible)
{
	if (m_p->m_pScene != NULL)
	{
		m_p->m_pScene->SetModelVisible(m_p->m_pScene->FindModel(nglTFModel), bVisible);
	}
}

bool CMDKVulkan::IsNodeVisible(int nglTFModel, int nNode) const
{
	return m_p->m_pScene != NULL && m_p->m_pScene->IsNodeVisible(nglTFModel, nNode);
}

void CMDKVulkan::SetNodeVisible(int nglTFModel, int nNode, bool bVisible)
{
	if (m_p->m_pScene != NULL)
	{
		m_p->m_pScene->SetNodeVisible(nglTFModel, nNode, bVisible);
	}
}
