#include "pch.h"
#include "resource.h"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <algorithm>
#include <string>
#include <cmath>
#include "mdkvview.h"

// アニメーションの姿勢を更新する間隔 (秒)。描画は毎フレーム行うが、姿勢の計算と GPU への転送はこの間隔 (20 FPS) で行う
static const double ANIMATION_INTERVAL = 0.05;

CMdkvView::CMdkvView() :
	m_hWnd(nullptr),
	m_pVulkan(nullptr),
	m_nWidth(0),
	m_nHeight(0),
	m_nMode(0),
	m_strTitle("MDKVR"),
	m_freq(),
	m_fpsStart(),
	m_nFrames(0),
	m_nAnimation(0),
	m_animationStart(),
	m_dAnimationUpdated(0.0),
	m_instance(XR_NULL_HANDLE),
	m_systemId(XR_NULL_SYSTEM_ID),
	m_session(XR_NULL_HANDLE),
	m_appSpace(XR_NULL_HANDLE),
	m_viewConfigType(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO),
	m_blendMode(XR_ENVIRONMENT_BLEND_MODE_OPAQUE),
	m_sessionState(XR_SESSION_STATE_UNKNOWN),
	m_bSessionRunning(false),
	m_nColorSwapchainFormat(0),
	m_mat4EyePosLeft(1.0f),
	m_mat4EyePosRight(1.0f),
	m_mat4ProjectionLeft(1.0f),
	m_mat4ProjectionRight(1.0f),
	m_fNearClip(0.1f),
	m_fFarClip(30.0f),
	m_nRenderWidth(0),
	m_nRenderHeight(0),
	m_eyeSwapchains()
{
}

void CMdkvView::SetglTFFiles(const TCHAR* const* ppszNames, int nCount)
{
	m_glTFFiles.clear();
	for (int i = 0; ppszNames != NULL && i < nCount; i++)
	{
		if (ppszNames[i] != NULL && ppszNames[i][0] != _T('\0'))
		{
			m_glTFFiles.push_back(ppszNames[i]);
		}
	}
}

CMdkvView::~CMdkvView()
{
}

LRESULT CALLBACK CMdkvView::WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	CMdkvView* thisPtr = (CMdkvView*)::GetWindowLongPtr(hWnd, GWLP_USERDATA);
	if (!thisPtr) {
		if (msg == WM_CREATE) {
			thisPtr = (CMdkvView*)((LPCREATESTRUCT)lParam)->lpCreateParams;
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
	case WM_KEYDOWN:
		if (!(lParam & 0x40000000))	// 押しっぱなしの自動リピートは無視する
		{
			if (wParam == 'O')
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
	default:
		break;
	}
	return ::DefWindowProc(hWnd, msg, wParam, lParam);
}

bool CMdkvView::Init(int nWidth, int nHeight)
{
	WNDCLASSEX wndClass;
	memset(&wndClass, 0, sizeof(wndClass));
	wndClass.cbSize = sizeof(wndClass);
	wndClass.style = CS_OWNDC;
	wndClass.lpszClassName = L"MDKV_VIEW_CLASS";
	wndClass.lpfnWndProc = this->WndProc;
	wndClass.hInstance = g_hInst;
	wndClass.hIcon = LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_ICON1));
	wndClass.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
	wndClass.hCursor = ::LoadCursor(NULL, IDC_ARROW);
	::RegisterClassEx(&wndClass);

	m_hWnd = ::CreateWindowEx(
		WS_EX_APPWINDOW | WS_EX_WINDOWEDGE,
		L"MDKV_VIEW_CLASS",
		L"MDKVR",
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

	// OpenXR → Vulkan (mdkvulkan.dll) → OpenXR セッションの順に初期化する (InitVR の中で CMDKVulkan::InitStereo を呼ぶ)
	// Emulation モードでは OpenXR を使わずに、固定の目の位置と 512x512 の描画先で動かす
	m_pVulkan = CMDKVulkan::GetInstance();

	// シーンの配置は変えない : モデルはファイルの座標 (単位 m) のまま、トラッキング空間の原点に置く。
	// ライトの位置も mdkobo と同じ既定値を使う
	bool bResult = IsEmulation() ? InitVR_Emu() : InitVR();
	if (bResult)
	{
		// 描画先とシーン (リソースの立方体と glTF ファイル)、コンパニオンウィンドウ、目の swapchain を用意する
		bResult = SetupStereoRenderTargets();
	}

	if (!bResult)
	{
		::DestroyWindow(m_hWnd);	// WM_DESTROY で TermVulkan が呼ばれる
		m_hWnd = NULL;
		return false;
	}

	::ShowWindow(m_hWnd, SW_SHOW);

	::QueryPerformanceFrequency(&m_freq);
	ResetFrameRate();

	return true;
}

void CMdkvView::ToggleOcclusionCulling()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->SetOcclusionCulling(!m_pVulkan->IsOcclusionCullingEnabled());
	}
	ResetFrameRate();
}

void CMdkvView::ToggleFrustumCulling()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->SetFrustumCulling(!m_pVulkan->IsFrustumCullingEnabled());
	}
	ResetFrameRate();
}

void CMdkvView::ToggleLod()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->SetLodEnabled(!m_pVulkan->IsLodEnabled());
	}
	ResetFrameRate();
}

// アニメーションを繰り返し再生する (mdkobo の CMDKView::UpdateAnimation と同じ)。最初のフレームからの経過時間が
// 前の更新から ANIMATION_INTERVAL を越えたら、その時刻の姿勢にする。越えていなければ何もしない
void CMdkvView::UpdateAnimation()
{
	if (m_freq.QuadPart == 0 || m_pVulkan->GetAnimationCount() <= m_nAnimation)
	{
		return;
	}

	LARGE_INTEGER now;
	::QueryPerformanceCounter(&now);
	if (m_animationStart.QuadPart == 0)
	{
		// 最初のフレームは時刻 0 の姿勢
		m_animationStart = now;
		m_dAnimationUpdated = 0.0;
		m_pVulkan->UpdateAnimation(m_nAnimation, 0.0);
		return;
	}

	double dElapsed = (double)(now.QuadPart - m_animationStart.QuadPart) / (double)m_freq.QuadPart;
	if (dElapsed - m_dAnimationUpdated < ANIMATION_INTERVAL)
	{
		return;
	}
	// 更新の時刻は間隔の倍数にそろえる (描画のフレームの時刻がずれても、更新の間隔がずれていかないように)
	m_dAnimationUpdated = floor(dElapsed / ANIMATION_INTERVAL) * ANIMATION_INTERVAL;
	m_pVulkan->UpdateAnimation(m_nAnimation, dElapsed);
}

void CMdkvView::ResetFrameRate()
{
	::QueryPerformanceCounter(&m_fpsStart);
	m_nFrames = 0;
}

// 両目を描いたフレームを数え、0.5 秒ごとに平均のフレームレートとフレーム時間、カリングの設定と結果をタイトルバーに出す
// (mdkobo と同じ表示。VR ではフレームの間隔は xrWaitFrame が決めるので、VSync の表示は無い)
void CMdkvView::UpdateFrameRate(bool bFrameDrawn)
{
	if (m_freq.QuadPart == 0 || m_pVulkan == NULL)
	{
		return;
	}

	LARGE_INTEGER now;
	::QueryPerformanceCounter(&now);
	if (bFrameDrawn)
	{
		m_nFrames++;
	}
	double dElapsed = (double)(now.QuadPart - m_fpsStart.QuadPart) / (double)m_freq.QuadPart;
	if (dElapsed < 0.5)
	{
		return;
	}
	if (m_nFrames == 0)
	{
		// 目を描かなかった (セッションが描画できる状態でない) 間は計測しない
		m_fpsStart = now;
		return;
	}

	// 前のフレームのカリングの結果
	MDKRenderStats stats;
	m_pVulkan->GetStats(&stats);
	const char* pszOcclusion = "N/A";
	if (m_pVulkan->IsOcclusionCullingSupported())
	{
		pszOcclusion = m_pVulkan->IsOcclusionCullingEnabled() ? "ON" : "OFF";
	}
	const char* pszFrustum = m_pVulkan->IsFrustumCullingEnabled() ? "ON" : "OFF";
	const char* pszLod = m_pVulkan->IsLodEnabled() ? "ON" : "OFF";
	char szTitle[512];
	sprintf_s(szTitle, _countof(szTitle), "%s - %.1f fps (%.2f ms) - LOD %s, Frustum %s, Occlusion %s: %u/%u drawn, %u other LOD, %u outside, %u occluded, %u draws (%u cmds), %.2fM tris",
		m_strTitle.c_str(), m_nFrames / dElapsed, dElapsed * 1000.0 / m_nFrames,
		pszLod, pszFrustum, pszOcclusion, stats.nDrawn, stats.nObjects, stats.nLodSkipped, stats.nFrustumCulled, stats.nOccluded,
		stats.nDrawCalls, stats.nDrawCommands, stats.nTriangles / 1000000.0);
	if (stats.nHostBufferBytes > 0)
	{
		// VRAM に入らなかった頂点・インデックスはメインメモリから読むので、遅くなる
		size_t nLength = strlen(szTitle);
		sprintf_s(szTitle + nLength, _countof(szTitle) - nLength, ", %.2f GB of geometry in main memory", stats.nHostBufferBytes / 1073741824.0);
	}
	::SetWindowTextA(m_hWnd, szTitle);
	m_nFrames = 0;
	m_fpsStart = now;
}

bool CMdkvView::ShowError(const char* pszMessage)
{
	::MessageBoxA(m_hWnd, pszMessage, "MDKVR Error", MB_OK | MB_ICONERROR);
	return false;
}

//-----------------------------------------------------------------------------
// Vulkan (IMDKVulkanCreator : CMDKVulkan::InitStereo から呼ばれる)
//-----------------------------------------------------------------------------

// OpenXR 経由で Vulkan のインスタンスを作る (ランタイムが必要な拡張を追加する)
bool CMdkvView::CreateVulkanInstance(const void* pCreateInfo, MDK_PFN_VOID pfnGetInstanceProcAddr, void** ppInstance)
{
	PFN_xrCreateVulkanInstanceKHR pfnCreateVulkanInstanceKHR = nullptr;
	XrResult xrResult = xrGetInstanceProcAddr(m_instance, "xrCreateVulkanInstanceKHR", reinterpret_cast<PFN_xrVoidFunction*>(&pfnCreateVulkanInstanceKHR));
	if (XR_FAILED(xrResult))
	{
		return ShowXrError(xrResult, "xrGetInstanceProcAddr");
	}

	VkResult vkResult = VK_SUCCESS;
	VkInstance instance = VK_NULL_HANDLE;
	XrVulkanInstanceCreateInfoKHR xrInstanceInfo{ XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR };
	xrInstanceInfo.systemId = m_systemId;
	xrInstanceInfo.pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(pfnGetInstanceProcAddr);
	xrInstanceInfo.vulkanCreateInfo = static_cast<const VkInstanceCreateInfo*>(pCreateInfo);
	xrResult = pfnCreateVulkanInstanceKHR(m_instance, &xrInstanceInfo, &instance, &vkResult);
	if (XR_FAILED(xrResult))
	{
		return ShowXrError(xrResult, "xrCreateVulkanInstanceKHR");
	}
	if (vkResult != VK_SUCCESS)
	{
		return ShowError("vkCreateInstance failed.");
	}
	*ppInstance = instance;
	return true;
}

// GPU は HMD がつながっているものを OpenXR に決めてもらう
bool CMdkvView::GetVulkanPhysicalDevice(void* pInstance, void** ppPhysicalDevice)
{
	PFN_xrGetVulkanGraphicsDevice2KHR pfnGetVulkanGraphicsDevice2KHR = nullptr;
	XrResult xrResult = xrGetInstanceProcAddr(m_instance, "xrGetVulkanGraphicsDevice2KHR", reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanGraphicsDevice2KHR));
	if (XR_FAILED(xrResult))
	{
		return ShowXrError(xrResult, "xrGetInstanceProcAddr");
	}

	VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
	XrVulkanGraphicsDeviceGetInfoKHR deviceGetInfo{ XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR };
	deviceGetInfo.systemId = m_systemId;
	deviceGetInfo.vulkanInstance = static_cast<VkInstance>(pInstance);
	xrResult = pfnGetVulkanGraphicsDevice2KHR(m_instance, &deviceGetInfo, &physicalDevice);
	if (XR_FAILED(xrResult))
	{
		return ShowXrError(xrResult, "xrGetVulkanGraphicsDevice2KHR");
	}
	*ppPhysicalDevice = physicalDevice;
	return true;
}

// OpenXR 経由で Vulkan のデバイスを作る (ランタイムが必要な拡張を追加する)
bool CMdkvView::CreateVulkanDevice(void* pPhysicalDevice, const void* pCreateInfo, MDK_PFN_VOID pfnGetInstanceProcAddr, void** ppDevice)
{
	PFN_xrCreateVulkanDeviceKHR pfnCreateVulkanDeviceKHR = nullptr;
	XrResult xrResult = xrGetInstanceProcAddr(m_instance, "xrCreateVulkanDeviceKHR", reinterpret_cast<PFN_xrVoidFunction*>(&pfnCreateVulkanDeviceKHR));
	if (XR_FAILED(xrResult))
	{
		return ShowXrError(xrResult, "xrGetInstanceProcAddr");
	}

	VkResult vkResult = VK_SUCCESS;
	VkDevice device = VK_NULL_HANDLE;
	XrVulkanDeviceCreateInfoKHR xrDeviceInfo{ XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR };
	xrDeviceInfo.systemId = m_systemId;
	xrDeviceInfo.pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(pfnGetInstanceProcAddr);
	xrDeviceInfo.vulkanCreateInfo = static_cast<const VkDeviceCreateInfo*>(pCreateInfo);
	xrDeviceInfo.vulkanPhysicalDevice = static_cast<VkPhysicalDevice>(pPhysicalDevice);
	xrResult = pfnCreateVulkanDeviceKHR(m_instance, &xrDeviceInfo, &device, &vkResult);
	if (XR_FAILED(xrResult))
	{
		return ShowXrError(xrResult, "xrCreateVulkanDeviceKHR");
	}
	if (vkResult != VK_SUCCESS)
	{
		return ShowError("vkCreateDevice failed.");
	}
	*ppDevice = device;
	return true;
}

// 終了の順 : GPU の処理を待つ → OpenXR の swapchain → セッション → Vulkan (CMDKVulkan::Term) → XrInstance
void CMdkvView::TermVulkan()
{
	if (m_pVulkan == NULL)
	{
		return;
	}
	m_pVulkan->WaitIdle();

	// OpenXR の swapchain はセッションより先に破棄する
	for (EyeSwapchain& eye : m_eyeSwapchains)
	{
		if (IsEmulation())
		{
			DeleteEyeSwapchain_Emu(eye);
		}
		else
		{
			DeleteEyeSwapchain(eye);
		}
	}

	// セッションは Vulkan のデバイスを参照しているので、デバイスより先に破棄する
	if (IsEmulation())
	{
		TermVR_Emu();
	}
	else
	{
		TermVR();
	}

	m_pVulkan->Term();
	m_pVulkan = NULL;

	// XrInstance は Vulkan のインスタンスより後に破棄する
	if (IsEmulation())
	{
		TermVRInstance_Emu();
	}
	else
	{
		TermVRInstance();
	}
}

//-----------------------------------------------------------------------------
// XR
//-----------------------------------------------------------------------------
bool CMdkvView::ShowXrError(XrResult result, const char* pszFunction)
{
	char szResult[XR_MAX_RESULT_STRING_SIZE] = "";
	if (m_instance == XR_NULL_HANDLE || XR_FAILED(xrResultToString(m_instance, result, szResult)))
	{
		sprintf_s(szResult, sizeof(szResult), "%d", (int)result);
	}

	char buf[1024];
	sprintf_s(buf, sizeof(buf), "%s failed: %s", pszFunction, szResult);
	::MessageBoxA(m_hWnd, buf, "OpenXR Error", MB_OK | MB_ICONERROR);
	return false;
}

bool CMdkvView::InitVR()
{
	XrResult result;

	// Vulkan 拡張がランタイムで使えるか確認する
	{
		uint32_t nCount = 0;
		result = xrEnumerateInstanceExtensionProperties(nullptr, 0, &nCount, nullptr);
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrEnumerateInstanceExtensionProperties");
		}
		std::vector<XrExtensionProperties> extensions(nCount, { XR_TYPE_EXTENSION_PROPERTIES });
		result = xrEnumerateInstanceExtensionProperties(nullptr, nCount, &nCount, extensions.data());
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrEnumerateInstanceExtensionProperties");
		}
		bool bFound = std::any_of(extensions.begin(), extensions.end(), [](const XrExtensionProperties& ext) {
			return strcmp(ext.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) == 0;
		});
		if (!bFound)
		{
			return ShowError("The OpenXR runtime does not support " XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME ".");
		}
	}

	// Instance
	{
		const char* extensionNames[] = { XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME };
		XrInstanceCreateInfo createInfo{ XR_TYPE_INSTANCE_CREATE_INFO };
		createInfo.enabledExtensionCount = (uint32_t)_countof(extensionNames);
		createInfo.enabledExtensionNames = extensionNames;
		strcpy_s(createInfo.applicationInfo.applicationName, "mdkvr");
		createInfo.applicationInfo.applicationVersion = XR_MAKE_VERSION(0, 0, 4);
		createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
		result = xrCreateInstance(&createInfo, &m_instance);
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrCreateInstance");
		}
	}

	// System (HMD)
	{
		XrSystemGetInfo systemInfo{ XR_TYPE_SYSTEM_GET_INFO };
		systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
		result = xrGetSystem(m_instance, &systemInfo, &m_systemId);
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrGetSystem");
		}

		XrSystemProperties systemProperties{ XR_TYPE_SYSTEM_PROPERTIES };
		if (XR_SUCCEEDED(xrGetSystemProperties(m_instance, m_systemId, &systemProperties)))
		{
			m_strTitle = std::string("MDKVR - ") + systemProperties.systemName;
			::SetWindowTextA(m_hWnd, m_strTitle.c_str());
		}
	}

	// Environment blend mode (ランタイムの優先順の先頭を使う)
	{
		uint32_t nCount = 0;
		result = xrEnumerateEnvironmentBlendModes(m_instance, m_systemId, m_viewConfigType, 0, &nCount, nullptr);
		if (XR_FAILED(result) || nCount == 0)
		{
			return ShowXrError(result, "xrEnumerateEnvironmentBlendModes");
		}
		std::vector<XrEnvironmentBlendMode> blendModes(nCount);
		result = xrEnumerateEnvironmentBlendModes(m_instance, m_systemId, m_viewConfigType, nCount, &nCount, blendModes.data());
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrEnumerateEnvironmentBlendModes");
		}
		m_blendMode = blendModes[0];
	}

	// Vulkan の要求バージョンを取得して、Vulkan を初期化する (xrCreateSession の前に必要)
	{
		PFN_xrGetVulkanGraphicsRequirements2KHR pfnGetVulkanGraphicsRequirements2KHR = nullptr;
		result = xrGetInstanceProcAddr(m_instance, "xrGetVulkanGraphicsRequirements2KHR",
			reinterpret_cast<PFN_xrVoidFunction*>(&pfnGetVulkanGraphicsRequirements2KHR));
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrGetInstanceProcAddr");
		}

		XrGraphicsRequirementsVulkan2KHR graphicsRequirements{ XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR };
		result = pfnGetVulkanGraphicsRequirements2KHR(m_instance, m_systemId, &graphicsRequirements);
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrGetVulkanGraphicsRequirements2KHR");
		}

		// multiview を標準機能として使うため Vulkan 1.1 以上にする (ランタイムがそれ以上を要求したらそちら)
		uint32_t nApiVersion = VK_API_VERSION_1_1;
		if (graphicsRequirements.minApiVersionSupported > XR_MAKE_VERSION(1, 1, 0))
		{
			nApiVersion = VK_MAKE_API_VERSION(0, XR_VERSION_MAJOR(graphicsRequirements.minApiVersionSupported),
				XR_VERSION_MINOR(graphicsRequirements.minApiVersionSupported), 0);
		}
		// インスタンスとデバイスは CreateVulkanInstance などでランタイムに作ってもらう。
		// フレームの同期は xrWaitFrame で取るので、コンパニオンウィンドウの表示では vsync を待たない
		std::vector<const TCHAR*> files;
		for (const std::basic_string<TCHAR>& file : m_glTFFiles)
		{
			files.push_back(file.c_str());
		}
		if (!m_pVulkan->InitStereo(m_hWnd, files.data(), (uint32_t)files.size(), this, nApiVersion, false))
		{
			return false;
		}
	}

	// Session (Vulkan のデバイスとキューを渡す)
	{
		MDKGraphicsBinding binding = {};
		m_pVulkan->GetGraphicsBinding(&binding);
		XrGraphicsBindingVulkan2KHR graphicsBinding{ XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR };
		graphicsBinding.instance = static_cast<VkInstance>(binding.pInstance);
		graphicsBinding.physicalDevice = static_cast<VkPhysicalDevice>(binding.pPhysicalDevice);
		graphicsBinding.device = static_cast<VkDevice>(binding.pDevice);
		graphicsBinding.queueFamilyIndex = binding.nQueueFamily;
		graphicsBinding.queueIndex = binding.nQueueIndex;

		XrSessionCreateInfo createInfo{ XR_TYPE_SESSION_CREATE_INFO };
		createInfo.next = &graphicsBinding;
		createInfo.systemId = m_systemId;
		result = xrCreateSession(m_instance, &createInfo, &m_session);
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrCreateSession");
		}
	}

	// アプリの基準空間: 床が y=0 の STAGE を優先し、無ければ LOCAL を床付近まで下げて使う
	{
		uint32_t nCount = 0;
		xrEnumerateReferenceSpaces(m_session, 0, &nCount, nullptr);
		std::vector<XrReferenceSpaceType> spaces(nCount);
		xrEnumerateReferenceSpaces(m_session, nCount, &nCount, spaces.data());
		bool bStage = std::find(spaces.begin(), spaces.end(), XR_REFERENCE_SPACE_TYPE_STAGE) != spaces.end();

		XrReferenceSpaceCreateInfo createInfo{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
		createInfo.poseInReferenceSpace.orientation.w = 1.0f;
		if (bStage)
		{
			createInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
		}
		else
		{
			// LOCAL の原点は起動時の頭の位置なので、目の高さ分だけ下げる
			createInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
			createInfo.poseInReferenceSpace.position.y = -1.6f;
		}
		result = xrCreateReferenceSpace(m_session, &createInfo, &m_appSpace);
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrCreateReferenceSpace");
		}
	}

	// View configuration (両眼)
	{
		uint32_t nViewCount = 0;
		result = xrEnumerateViewConfigurationViews(m_instance, m_systemId, m_viewConfigType, 0, &nViewCount, nullptr);
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrEnumerateViewConfigurationViews");
		}
		m_configViews.assign(nViewCount, { XR_TYPE_VIEW_CONFIGURATION_VIEW });
		result = xrEnumerateViewConfigurationViews(m_instance, m_systemId, m_viewConfigType, nViewCount, &nViewCount, m_configViews.data());
		if (XR_FAILED(result))
		{
			return ShowXrError(result, "xrEnumerateViewConfigurationViews");
		}
		if (nViewCount != Eye_Count)
		{
			return ShowError("Unexpected number of views.");
		}
		m_views.assign(nViewCount, { XR_TYPE_VIEW });
	}

	return true;
}

void CMdkvView::TermVR()
{
	if (m_appSpace != XR_NULL_HANDLE)
	{
		xrDestroySpace(m_appSpace);
		m_appSpace = XR_NULL_HANDLE;
	}
	if (m_session != XR_NULL_HANDLE)
	{
		xrDestroySession(m_session);
		m_session = XR_NULL_HANDLE;
	}
	m_bSessionRunning = false;
	// XrInstance は Vulkan のインスタンスより後に TermVulkan で破棄する (TermVRInstance)
}

void CMdkvView::TermVRInstance()
{
	if (m_instance != XR_NULL_HANDLE)
	{
		xrDestroyInstance(m_instance);
		m_instance = XR_NULL_HANDLE;
	}
}

//-----------------------------------------------------------------------------
// Emulation (VR 機器なしで動かすときに OpenXR の代わりに呼ぶ)
//-----------------------------------------------------------------------------
namespace
{
	const uint32_t EMU_EYE_WIDTH = 512;				// 片目の描画サイズ
	const uint32_t EMU_EYE_HEIGHT = 512;
	const float EMU_IPD = 0.065f;					// 両目の間隔 (m)
	// 頭の位置と注視点 (m)。mdkobo の (glTF を指定しないときの) 初期視点と同じく、(4,3,-3) から原点を見る (原点から約 5.8m 離れる)
	const glm::vec3 EMU_HEAD_POSITION(4.0f, 3.0f, -3.0f);
	const glm::vec3 EMU_TARGET(0.0f, 0.0f, 0.0f);
	const float EMU_HALF_FOV = glm::radians(45.0f);	// 上下左右の視野角 (片側)
}

bool CMdkvView::InitVR_Emu()
{
	m_strTitle = "MDKVR - Emulation";
	::SetWindowTextA(m_hWnd, m_strTitle.c_str());

	// ランタイムは無いので、Vulkan のインスタンスとデバイスは CMDKVulkan が直接作る (Vulkan 1.1)。
	// xrWaitFrame も無いので、コンパニオンウィンドウの vsync でループの速さを抑える
	std::vector<const TCHAR*> files;
	for (const std::basic_string<TCHAR>& file : m_glTFFiles)
	{
		files.push_back(file.c_str());
	}
	if (!m_pVulkan->InitStereo(m_hWnd, files.data(), (uint32_t)files.size(), NULL, VK_API_VERSION_1_1, true))
	{
		return false;
	}

	// HMD の代わりに、片目 512x512 の 2 ビューを用意する
	m_configViews.assign(Eye_Count, { XR_TYPE_VIEW_CONFIGURATION_VIEW });
	for (XrViewConfigurationView& view : m_configViews)
	{
		view.recommendedImageRectWidth = EMU_EYE_WIDTH;
		view.maxImageRectWidth = EMU_EYE_WIDTH;
		view.recommendedImageRectHeight = EMU_EYE_HEIGHT;
		view.maxImageRectHeight = EMU_EYE_HEIGHT;
		view.recommendedSwapchainSampleCount = 1;
		view.maxSwapchainSampleCount = 1;
	}

	// 目の位置と視野角は固定。頭は注視点を向き (上は +Y)、両目は頭の左右方向に 65mm 離す
	const glm::quat orientation = glm::quatLookAtRH(glm::normalize(EMU_TARGET - EMU_HEAD_POSITION), glm::vec3(0.0f, 1.0f, 0.0f));
	const glm::vec3 right = orientation * glm::vec3(1.0f, 0.0f, 0.0f);
	m_views.assign(Eye_Count, { XR_TYPE_VIEW });
	for (int i = 0; i < Eye_Count; i++)
	{
		XrView& view = m_views[i];
		const glm::vec3 position = EMU_HEAD_POSITION + right * ((i == Eye_Left ? -0.5f : 0.5f) * EMU_IPD);
		view.pose.orientation = { orientation.x, orientation.y, orientation.z, orientation.w };
		view.pose.position = { position.x, position.y, position.z };
		view.fov = { -EMU_HALF_FOV, EMU_HALF_FOV, EMU_HALF_FOV, -EMU_HALF_FOV };	// left, right, up, down
	}

	// セッションの状態遷移は無いので、最初から描画する
	m_bSessionRunning = true;
	return true;
}

void CMdkvView::TermVR_Emu()
{
	m_bSessionRunning = false;
}

void CMdkvView::TermVRInstance_Emu()
{
}

void CMdkvView::ProcessVREvents_Emu()
{
	// ランタイムからのイベントは無い
}

bool CMdkvView::UpdateHMDMatrixPose_Emu(XrTime predictedDisplayTime)
{
	(void)predictedDisplayTime;

	// 目の姿勢は InitVR_Emu で設定した固定値 (m_views) を使う
	m_mat4ProjectionLeft = GetHMDMatrixProjectionEye(Eye_Left);
	m_mat4ProjectionRight = GetHMDMatrixProjectionEye(Eye_Right);
	m_mat4EyePosLeft = GetHMDMatrixPoseEye(Eye_Left);
	m_mat4EyePosRight = GetHMDMatrixPoseEye(Eye_Right);
	return true;
}

void CMdkvView::ProcessVREvents()
{
	XrEventDataBuffer event{ XR_TYPE_EVENT_DATA_BUFFER };
	while (xrPollEvent(m_instance, &event) == XR_SUCCESS)
	{
		switch (event.type)
		{
		case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
			// ランタイムが終了する
			::PostMessage(m_hWnd, WM_CLOSE, 0, 0);
			break;
		case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:
		{
			const XrEventDataSessionStateChanged& stateChanged = *reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
			m_sessionState = stateChanged.state;
			switch (m_sessionState)
			{
			case XR_SESSION_STATE_READY:
			{
				XrSessionBeginInfo beginInfo{ XR_TYPE_SESSION_BEGIN_INFO };
				beginInfo.primaryViewConfigurationType = m_viewConfigType;
				if (XR_SUCCEEDED(xrBeginSession(m_session, &beginInfo)))
				{
					m_bSessionRunning = true;
				}
				break;
			}
			case XR_SESSION_STATE_STOPPING:
				m_bSessionRunning = false;
				xrEndSession(m_session);
				break;
			case XR_SESSION_STATE_EXITING:
			case XR_SESSION_STATE_LOSS_PENDING:
				// ランタイム側から終了された
				::PostMessage(m_hWnd, WM_CLOSE, 0, 0);
				break;
			default:
				break;
			}
			break;
		}
		default:
			break;
		}
		event = { XR_TYPE_EVENT_DATA_BUFFER };
	}
}

bool CMdkvView::UpdateHMDMatrixPose(XrTime predictedDisplayTime)
{
	XrViewLocateInfo locateInfo{ XR_TYPE_VIEW_LOCATE_INFO };
	locateInfo.viewConfigurationType = m_viewConfigType;
	locateInfo.displayTime = predictedDisplayTime;
	locateInfo.space = m_appSpace;

	XrViewState viewState{ XR_TYPE_VIEW_STATE };
	uint32_t nViewCount = 0;
	XrResult result = xrLocateViews(m_session, &locateInfo, &viewState, (uint32_t)m_views.size(), &nViewCount, m_views.data());
	if (XR_FAILED(result) || nViewCount != Eye_Count)
	{
		return false;
	}
	if ((viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0 ||
		(viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) == 0)
	{
		return false;	// トラッキングできていない
	}

	m_mat4ProjectionLeft = GetHMDMatrixProjectionEye(Eye_Left);
	m_mat4ProjectionRight = GetHMDMatrixProjectionEye(Eye_Right);
	m_mat4EyePosLeft = GetHMDMatrixPoseEye(Eye_Left);
	m_mat4EyePosRight = GetHMDMatrixPoseEye(Eye_Right);
	return true;
}

// 左右上下で非対称な視野角から Vulkan 用の射影行列 (深度 0..1、Y 軸下向き) を作る
glm::mat4 CMdkvView::GetHMDMatrixProjectionEye(EEye nEye)
{
	const XrFovf& fov = m_views[nEye].fov;
	glm::mat4 mat = glm::frustumRH_ZO(
		m_fNearClip * tanf(fov.angleLeft),
		m_fNearClip * tanf(fov.angleRight),
		m_fNearClip * tanf(fov.angleDown),
		m_fNearClip * tanf(fov.angleUp),
		m_fNearClip,
		m_fFarClip);
	// クリップ座標の Y を反転する (非対称な視野角では [1][1] だけでなく行全体を反転する)
	for (int col = 0; col < 4; col++)
	{
		mat[col][1] = -mat[col][1];
	}
	return mat;
}

// 目の姿勢 (アプリ空間) の逆行列 = view matrix
glm::mat4 CMdkvView::GetHMDMatrixPoseEye(EEye nEye)
{
	return glm::inverse(ConvertXrPose(m_views[nEye].pose));
}

glm::mat4 CMdkvView::GetCurrentViewMatrix(EEye nEye)
{
	return (nEye == Eye_Left) ? m_mat4EyePosLeft : m_mat4EyePosRight;
}

glm::mat4 CMdkvView::ConvertXrPose(const XrPosef& pose)
{
	const XrQuaternionf& q = pose.orientation;
	const XrVector3f& p = pose.position;
	glm::mat4 matRotation = glm::mat4_cast(glm::quat(q.w, q.x, q.y, q.z));
	return glm::translate(glm::mat4(1.0f), glm::vec3(p.x, p.y, p.z)) * matRotation;
}

//-----------------------------------------------------------------------------
// Render targets
//-----------------------------------------------------------------------------
bool CMdkvView::SetupStereoRenderTargets()
{
	bool bResult = IsEmulation() ? SelectSwapchainFormat_Emu() : SelectSwapchainFormat();
	if (!bResult)
	{
		return false;
	}

	// 左右で推奨サイズが違う場合に備えて大きい方に合わせる
	m_nRenderWidth = (std::max)(m_configViews[Eye_Left].recommendedImageRectWidth, m_configViews[Eye_Right].recommendedImageRectWidth);
	m_nRenderHeight = (std::max)(m_configViews[Eye_Left].recommendedImageRectHeight, m_configViews[Eye_Right].recommendedImageRectHeight);

	// 両目分の描画先、シーン、コンパニオンウィンドウ (エラーは CMDKVulkan が表示する)
	if (!m_pVulkan->SetupStereoRenderTargets(m_nRenderWidth, m_nRenderHeight))
	{
		return false;
	}

	for (int i = 0; i < Eye_Count; i++)
	{
		bResult = IsEmulation() ? CreateEyeSwapchain_Emu(m_nRenderWidth, m_nRenderHeight, (EEye)i)
			: CreateEyeSwapchain(m_nRenderWidth, m_nRenderHeight, (EEye)i);
		if (!bResult)
		{
			return false;
		}
	}
	return true;
}

// swapchain のフォーマットを選ぶ。ランタイムが使える形式から CMDKVulkan が選ぶ
bool CMdkvView::SelectSwapchainFormat()
{
	uint32_t nCount = 0;
	XrResult result = xrEnumerateSwapchainFormats(m_session, 0, &nCount, nullptr);
	if (XR_FAILED(result))
	{
		return ShowXrError(result, "xrEnumerateSwapchainFormats");
	}
	std::vector<int64_t> formats(nCount);
	result = xrEnumerateSwapchainFormats(m_session, nCount, &nCount, formats.data());
	if (XR_FAILED(result))
	{
		return ShowXrError(result, "xrEnumerateSwapchainFormats");
	}

	m_nColorSwapchainFormat = m_pVulkan->SelectSwapchainFormat(formats.data(), nCount);
	if (m_nColorSwapchainFormat == 0)
	{
		return ShowError("No supported swapchain format.");
	}
	return true;
}

// Emulation : OpenXR の swapchain は無いので、描画用の形式だけ決める
bool CMdkvView::SelectSwapchainFormat_Emu()
{
	m_nColorSwapchainFormat = m_pVulkan->SelectSwapchainFormat(NULL, 0);
	return true;
}

// 目ごとの OpenXR swapchain を作り、その画像を CMDKVulkan に渡す (色の画像の該当レイヤーからコピーで書き込む)
bool CMdkvView::CreateEyeSwapchain(int nWidth, int nHeight, EEye nEye)
{
	EyeSwapchain& eye = m_eyeSwapchains[nEye];
	XrSwapchainCreateInfo createInfo{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
	createInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
	createInfo.format = m_nColorSwapchainFormat;
	createInfo.sampleCount = 1;
	createInfo.width = nWidth;
	createInfo.height = nHeight;
	createInfo.faceCount = 1;
	createInfo.arraySize = 1;
	createInfo.mipCount = 1;
	XrResult result = xrCreateSwapchain(m_session, &createInfo, &eye.m_swapchain);
	if (XR_FAILED(result))
	{
		return ShowXrError(result, "xrCreateSwapchain");
	}

	uint32_t nImageCount = 0;
	result = xrEnumerateSwapchainImages(eye.m_swapchain, 0, &nImageCount, nullptr);
	if (XR_FAILED(result))
	{
		return ShowXrError(result, "xrEnumerateSwapchainImages");
	}
	eye.m_swapchainImages.assign(nImageCount, { XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR });
	result = xrEnumerateSwapchainImages(eye.m_swapchain, nImageCount, &nImageCount,
		reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.m_swapchainImages.data()));
	if (XR_FAILED(result))
	{
		return ShowXrError(result, "xrEnumerateSwapchainImages");
	}

	std::vector<uint64_t> images(nImageCount);
	for (uint32_t i = 0; i < nImageCount; i++)
	{
		images[i] = (uint64_t)eye.m_swapchainImages[i].image;
	}
	return m_pVulkan->SetEyeSwapchainImages((uint32_t)nEye, images.data(), nImageCount);
}

void CMdkvView::DeleteEyeSwapchain(EyeSwapchain& eye)
{
	if (eye.m_swapchain != XR_NULL_HANDLE)
	{
		xrDestroySwapchain(eye.m_swapchain);
		eye.m_swapchain = XR_NULL_HANDLE;
	}
	eye.m_swapchainImages.clear();
	eye.m_bAcquired = false;
}

// 目の swapchain image を取得して、書き込めるようになるまで待つ
bool CMdkvView::AcquireEyeImage(EyeSwapchain& eye)
{
	XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	if (XR_FAILED(xrAcquireSwapchainImage(eye.m_swapchain, &acquireInfo, &eye.m_nAcquiredIndex)))
	{
		return false;
	}
	eye.m_bAcquired = true;	// 失敗しても ReleaseEyeImages で返す

	XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	waitInfo.timeout = XR_INFINITE_DURATION;
	return XR_SUCCEEDED(xrWaitSwapchainImage(eye.m_swapchain, &waitInfo));
}

// 両目を描いて (CMDKVulkan::DrawStereo)、目ごとの swapchain image にコピーし、コンパニオンウィンドウに表示する
bool CMdkvView::RenderStereoTargets(std::vector<XrCompositionLayerProjectionView>& projectionViews)
{
	for (EyeSwapchain& eye : m_eyeSwapchains)
	{
		bool bAcquired = IsEmulation() ? AcquireEyeImage_Emu(eye) : AcquireEyeImage(eye);
		if (!bAcquired)
		{
			return false;
		}
	}

	// 行列は glm::mat4 と同じ列優先の 16 個の float を、左目、右目の順に並べて渡す
	const glm::mat4 matProjections[Eye_Count] = { m_mat4ProjectionLeft, m_mat4ProjectionRight };
	const glm::mat4 matViews[Eye_Count] = { GetCurrentViewMatrix(Eye_Left), GetCurrentViewMatrix(Eye_Right) };
	float views[Eye_Count * 16];
	float projections[Eye_Count * 16];
	uint32_t nImageIndices[Eye_Count];
	for (int i = 0; i < Eye_Count; i++)
	{
		memcpy(views + 16 * i, glm::value_ptr(matViews[i]), sizeof(float) * 16);
		memcpy(projections + 16 * i, glm::value_ptr(matProjections[i]), sizeof(float) * 16);
		nImageIndices[i] = m_eyeSwapchains[i].m_nAcquiredIndex;
	}
	// Emulation では目の swapchain が無いので、コピーしない (コンパニオンウィンドウにだけ表示する)
	m_pVulkan->DrawStereo(views, projections, IsEmulation() ? NULL : nImageIndices);

	projectionViews.assign(Eye_Count, { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW });
	for (int i = 0; i < Eye_Count; i++)
	{
		// 描いたときの目の姿勢と視野角をランタイムに伝える
		projectionViews[i].pose = m_views[i].pose;
		projectionViews[i].fov = m_views[i].fov;
		projectionViews[i].subImage.swapchain = m_eyeSwapchains[i].m_swapchain;
		projectionViews[i].subImage.imageRect.offset = { 0, 0 };
		projectionViews[i].subImage.imageRect.extent = { (int32_t)m_nRenderWidth, (int32_t)m_nRenderHeight };
	}
	return true;
}

// GPU にコマンドを投入した後で、取得した swapchain image を OpenXR に返す
void CMdkvView::ReleaseEyeImages()
{
	for (EyeSwapchain& eye : m_eyeSwapchains)
	{
		if (eye.m_bAcquired)
		{
			XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
			xrReleaseSwapchainImage(eye.m_swapchain, &releaseInfo);
			eye.m_bAcquired = false;
		}
	}
}

// Emulation : OpenXR の swapchain は無い。描いた画像は CMDKVulkan の色の画像に残り、
// コンパニオンウィンドウにはそこから表示する
bool CMdkvView::CreateEyeSwapchain_Emu(int nWidth, int nHeight, EEye nEye)
{
	(void)nWidth;
	(void)nHeight;
	EyeSwapchain& eye = m_eyeSwapchains[nEye];
	eye.m_swapchain = XR_NULL_HANDLE;
	eye.m_swapchainImages.clear();
	eye.m_nAcquiredIndex = 0;
	eye.m_bAcquired = false;
	return true;
}

void CMdkvView::DeleteEyeSwapchain_Emu(EyeSwapchain& eye)
{
	eye.m_swapchainImages.clear();
	eye.m_bAcquired = false;
}

bool CMdkvView::AcquireEyeImage_Emu(EyeSwapchain& eye)
{
	(void)eye;
	return true;
}

void CMdkvView::ReleaseEyeImages_Emu()
{
}

//-----------------------------------------------------------------------------
// Frame
//-----------------------------------------------------------------------------

// OpenXR のフレームを始める (xrWaitFrame で表示のタイミングに合わせる)
bool CMdkvView::BeginVRFrame(XrFrameState& frameState)
{
	if (!m_bSessionRunning)
	{
		// セッションが始まるまでは xrWaitFrame で待てないので、ループを間引く
		::Sleep(50);
		return false;
	}

	XrFrameWaitInfo frameWaitInfo{ XR_TYPE_FRAME_WAIT_INFO };
	if (XR_FAILED(xrWaitFrame(m_session, &frameWaitInfo, &frameState)))
	{
		return false;
	}
	XrFrameBeginInfo frameBeginInfo{ XR_TYPE_FRAME_BEGIN_INFO };
	return XR_SUCCEEDED(xrBeginFrame(m_session, &frameBeginInfo));
}

// Emulation : 毎フレーム描画する (ループの速さはコンパニオンウィンドウの vsync で抑える)
bool CMdkvView::BeginVRFrame_Emu(XrFrameState& frameState)
{
	frameState.shouldRender = XR_TRUE;
	frameState.predictedDisplayTime = 0;
	return m_bSessionRunning;
}

// xrBeginFrame したら、描画しなかったフレームも xrEndFrame で閉じる
void CMdkvView::EndVRFrame(XrTime displayTime, bool bLayer, std::vector<XrCompositionLayerProjectionView>& projectionViews)
{
	XrCompositionLayerProjection layer{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
	std::vector<XrCompositionLayerBaseHeader*> layers;
	if (bLayer)
	{
		layer.space = m_appSpace;
		layer.viewCount = (uint32_t)projectionViews.size();
		layer.views = projectionViews.data();
		layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer));
	}
	XrFrameEndInfo frameEndInfo{ XR_TYPE_FRAME_END_INFO };
	frameEndInfo.displayTime = displayTime;
	frameEndInfo.environmentBlendMode = m_blendMode;
	frameEndInfo.layerCount = (uint32_t)layers.size();
	frameEndInfo.layers = layers.data();
	xrEndFrame(m_session, &frameEndInfo);
}

void CMdkvView::EndVRFrame_Emu(XrTime displayTime, bool bLayer, std::vector<XrCompositionLayerProjectionView>& projectionViews)
{
	// ランタイムに渡す先は無い (描いた画像はコンパニオンウィンドウに表示している)
	(void)displayTime;
	(void)bLayer;
	(void)projectionViews;
}

void CMdkvView::Draw()
{
	if (m_pVulkan == NULL || (!IsEmulation() && m_session == XR_NULL_HANDLE))
	{
		return;
	}

	if (IsEmulation())
	{
		ProcessVREvents_Emu();
	}
	else
	{
		ProcessVREvents();
	}

	// アニメーションの姿勢 (目を描かないフレームで更新したら、次に描くフレームで GPU に送る)
	UpdateAnimation();

	// OpenXR のフレームを始める
	XrFrameState frameState{ XR_TYPE_FRAME_STATE };
	bool bFrameBegun = IsEmulation() ? BeginVRFrame_Emu(frameState) : BeginVRFrame(frameState);

	// 両目を描く (目の姿勢が分かったときだけ)
	std::vector<XrCompositionLayerProjectionView> projectionViews;
	bool bLayer = false;
	if (bFrameBegun && frameState.shouldRender == XR_TRUE)
	{
		bool bPose = IsEmulation() ? UpdateHMDMatrixPose_Emu(frameState.predictedDisplayTime)
			: UpdateHMDMatrixPose(frameState.predictedDisplayTime);
		if (bPose)
		{
			bLayer = RenderStereoTargets(projectionViews);
		}
	}
	if (!bLayer)
	{
		// 目を描かないフレームも、コンパニオンウィンドウには前の画像を表示する
		m_pVulkan->DrawStereo(NULL, NULL, NULL);
	}

	// コマンドを投入したので、swapchain image を OpenXR に返す
	if (IsEmulation())
	{
		ReleaseEyeImages_Emu();
	}
	else
	{
		ReleaseEyeImages();
	}

	if (bFrameBegun)
	{
		if (IsEmulation())
		{
			EndVRFrame_Emu(frameState.predictedDisplayTime, bLayer, projectionViews);
		}
		else
		{
			EndVRFrame(frameState.predictedDisplayTime, bLayer, projectionViews);
		}
	}

	UpdateFrameRate(bLayer);
}
