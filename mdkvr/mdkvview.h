#ifndef MDKVVIEW_H
#define MDKVVIEW_H

// Vulkan の描画は mdkvulkan.dll (CMDKVulkan) が行う。ここではウィンドウと OpenXR を扱う。
// vulkan.h は OpenXR の Vulkan 用の型 (XrGraphicsBindingVulkan2KHR など) のためだけに使い、Vulkan の関数は呼ばない
#include <vulkan/vulkan.h>
#include <glm/glm.hpp>
#include <string>
#include <vector>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "mdkvulkan.h"

extern HINSTANCE g_hInst;

// OpenXR (XR_KHR_vulkan_enable2) では、Vulkan のインスタンスとデバイスをランタイムに作ってもらうので、
// その方法を IMDKVulkanCreator として CMDKVulkan に渡す
class CMdkvView : public IMDKVulkanCreator
{
public:
	CMdkvView();
	virtual ~CMdkvView();
	bool Init(int nWidth, int nHeight);
	void Draw();
	static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
	// 0 : OpenXR (VR 機器)、0 以外 : Emulation (VR 機器なし)。Init の前に設定する
	void SetMode(int nMode) { m_nMode = nMode; }
	// リソースの立方体と一緒に表示する glTF ファイル (空なら立方体だけ)。Init の前に設定する
	void SetglTFFile(const TCHAR* pszName) { m_glTFFile = (pszName != NULL) ? pszName : _T(""); }

	// IMDKVulkanCreator : OpenXR 経由で Vulkan のインスタンスとデバイスを作る
	bool CreateVulkanInstance(const void* pCreateInfo, MDK_PFN_VOID pfnGetInstanceProcAddr, void** ppInstance) override;
	bool GetVulkanPhysicalDevice(void* pInstance, void** ppPhysicalDevice) override;
	bool CreateVulkanDevice(void* pPhysicalDevice, const void* pCreateInfo, MDK_PFN_VOID pfnGetInstanceProcAddr, void** ppDevice) override;

private:
	bool IsEmulation() const { return m_nMode != 0; }

	enum EEye
	{
		Eye_Left = 0,
		Eye_Right = 1,
		Eye_Count = 2,
	};

	struct EyeSwapchain
	{
		XrSwapchain m_swapchain;
		std::vector<XrSwapchainImageVulkan2KHR> m_swapchainImages;
		uint32_t m_nAcquiredIndex;
		bool m_bAcquired;				// xrAcquireSwapchainImage 済みで、まだ release していない
	};

	void TermVulkan();
	bool ShowError(const char* pszMessage);

	void ToggleOcclusionCulling();
	void ToggleFrustumCulling();
	void ToggleLod();
	void ResetFrameRate();
	void UpdateFrameRate(bool bFrameDrawn);
	void UpdateAnimation();

	bool InitVR();
	void TermVR();
	void TermVRInstance();
	void ProcessVREvents();
	bool UpdateHMDMatrixPose(XrTime predictedDisplayTime);
	bool BeginVRFrame(XrFrameState& frameState);
	void EndVRFrame(XrTime displayTime, bool bLayer, std::vector<XrCompositionLayerProjectionView>& projectionViews);
	glm::mat4 GetHMDMatrixProjectionEye(EEye nEye);
	glm::mat4 GetHMDMatrixPoseEye(EEye nEye);
	glm::mat4 GetCurrentViewMatrix(EEye nEye);
	static glm::mat4 ConvertXrPose(const XrPosef& pose);
	bool ShowXrError(XrResult result, const char* pszFunction);

	bool InitVR_Emu();
	void TermVR_Emu();
	void TermVRInstance_Emu();
	void ProcessVREvents_Emu();
	bool UpdateHMDMatrixPose_Emu(XrTime predictedDisplayTime);
	bool BeginVRFrame_Emu(XrFrameState& frameState);
	void EndVRFrame_Emu(XrTime displayTime, bool bLayer, std::vector<XrCompositionLayerProjectionView>& projectionViews);
	bool SelectSwapchainFormat_Emu();
	bool CreateEyeSwapchain_Emu(int nWidth, int nHeight, EEye nEye);
	void DeleteEyeSwapchain_Emu(EyeSwapchain& eye);
	bool AcquireEyeImage_Emu(EyeSwapchain& eye);
	void ReleaseEyeImages_Emu();

	bool SetupStereoRenderTargets();
	bool SelectSwapchainFormat();
	bool CreateEyeSwapchain(int nWidth, int nHeight, EEye nEye);
	void DeleteEyeSwapchain(EyeSwapchain& eye);
	bool RenderStereoTargets(std::vector<XrCompositionLayerProjectionView>& projectionViews);
	bool AcquireEyeImage(EyeSwapchain& eye);
	void ReleaseEyeImages();

	HWND m_hWnd;
	CMDKVulkan* m_pVulkan;		// mdkvulkan.dll。Vulkan の描画をすべて行う

	int m_nWidth;	// companion window size
	int m_nHeight;
	int m_nMode;	// 0 : OpenXR、0 以外 : Emulation
	std::basic_string<TCHAR> m_glTFFile;

	// フレームレートの表示 (タイトルバー)
	std::string m_strTitle;		// "MDKVR - <HMD の名前>" または "MDKVR - Emulation"
	LARGE_INTEGER m_freq;
	LARGE_INTEGER m_fpsStart;
	uint32_t m_nFrames;			// m_fpsStart から両目を描いたフレームの数

	// アニメーションの再生 (mdkobo の CMDKView と同じ)
	int m_nAnimation;			// 再生するアニメーション
	LARGE_INTEGER m_animationStart;	// 再生を始めた時刻 (QuadPart が 0 ならまだ始めていない)
	double m_dAnimationUpdated;	// 最後に姿勢を更新した経過時間 (秒。ANIMATION_INTERVAL の倍数)

	// OpenXR
	XrInstance m_instance;
	XrSystemId m_systemId;
	XrSession m_session;
	XrSpace m_appSpace;
	XrViewConfigurationType m_viewConfigType;
	XrEnvironmentBlendMode m_blendMode;
	XrSessionState m_sessionState;
	bool m_bSessionRunning;
	int64_t m_nColorSwapchainFormat;
	std::vector<XrViewConfigurationView> m_configViews;
	std::vector<XrView> m_views;

	glm::mat4 m_mat4EyePosLeft;		// view matrix (左目)
	glm::mat4 m_mat4EyePosRight;	// view matrix (右目)
	glm::mat4 m_mat4ProjectionLeft;
	glm::mat4 m_mat4ProjectionRight;
	float m_fNearClip;
	float m_fFarClip;

	uint32_t m_nRenderWidth;
	uint32_t m_nRenderHeight;
	EyeSwapchain m_eyeSwapchains[Eye_Count];
};

#endif
