#ifndef MDKVIEW_H
#define MDKVIEW_H

#include <vulkan/vulkan.h>
#include <glm/glm.hpp>
#include <vector>

extern HINSTANCE g_hInst;

class CMDKScene;

class CMDKView
{
public:
    CMDKView();
    virtual ~CMDKView();

	bool SetFileName(const TCHAR* pszName);
	// 0 : リソースの立方体を表示しない、0 以外 : 立方体も表示する。Init の前に設定する
	void SetMode(int nMode) { m_nMode = nMode; }
	bool Init(int nWidth, int nHeight);
	void Draw();
	static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

private:
	bool InitVulkan();
	void TermVulkan();
	bool CreateSwapchain();
	void DestroySwapchain();
	void RecreateSwapchain();
	uint32_t FindMemoryType(uint32_t nTypeBits, VkMemoryPropertyFlags properties);
	void UpdateFrameRate();
	void ResetFrameRate();
	VkPresentModeKHR ChoosePresentMode();
	void ToggleVSync();
	void ToggleOcclusionCulling();
	void ToggleFrustumCulling();
	void ToggleLod();

	// マウスによるビュー操作 (Tutorial10 の controls.cpp から移植)
	void InitializeVP();
	void OnLButtonDown(int pixelX, int pixelY);
	void OnMouseMove(int pixelX, int pixelY, DWORD flags);
	void OnLButtonUp(int pixelX, int pixelY);
	void OnMButtonDown(int pixelX, int pixelY);
	void OnMouseWheel(int nDelta);
	void PanFromInputs(int pixelX, int pixelY);
	void computeMatricesFromInputs(int pixelX, int pixelY);
	glm::mat4 getViewMatrix();
	glm::mat4 getProjectionMatrix();

	HWND m_hWnd;
	VkInstance m_instance;
	VkSurfaceKHR m_surface;
	VkPhysicalDevice m_physicalDevice;
	VkDevice m_device;
	uint32_t m_nQueueFamily;
	VkQueue m_queue;
	VkSurfaceFormatKHR m_surfaceFormat;
	VkFormat m_depthFormat;
	VkRenderPass m_renderPass;			// early パス : 色と深度をクリアして描く
	VkRenderPass m_renderPassLate;		// late パス : early パスの結果に続けて描く

	// デバイスで使える機能 (CMDKScene に渡す)
	bool m_bMultiDrawIndirect;
	uint32_t m_nMaxDrawIndirectCount;
	bool m_bSamplerMinMax;
	VkCommandPool m_commandPool;
	VkCommandBuffer m_commandBuffer;
	VkSemaphore m_imageAvailable;
	VkFence m_inFlight;

	// ウィンドウサイズが変わったら作り直すもの
	VkSwapchainKHR m_swapchain;
	VkExtent2D m_extent;
	std::vector<VkImage> m_swapchainImages;
	std::vector<VkImageView> m_swapchainImageViews;
	std::vector<VkFramebuffer> m_framebuffers;
	std::vector<VkSemaphore> m_renderFinished;
	VkImage m_depthImage;
	VkDeviceMemory m_depthMemory;
	VkImageView m_depthImageView;

	CMDKScene* m_pScene;
	TCHAR m_szFile[_MAX_PATH];	// 読み込む glTF ファイル (空なら読み込まない)
	int m_nMode;

	glm::mat4 m_ViewMatrix;
	glm::mat4 m_ProjectionMatrix;
	float m_fHorizontalAngle;
	float m_fVerticalAngle;
	float m_fDistance;			// 視点から注視点までの距離
	glm::vec3 m_target;			// 注視点 (中ボタンドラッグで移動する)
	float m_fInitialFoV;		// Initial Field of View
	float m_fMouseSpeed;
	double m_dPrevX;
	double m_dPrevY;

	// フレームレートの計測 (0.5 秒ごとにタイトルバーに表示する)
	LARGE_INTEGER m_freq;
	LARGE_INTEGER m_fpsStart;
	int m_nFrames;

	// 垂直同期 (V キーで切り替える)。OFF のときは MAILBOX、なければ IMMEDIATE を使う
	bool m_bVSync;
	VkPresentModeKHR m_presentMode;		// 今のスワップチェーンで使っている表示モード

	// カリングの結果 (タイトルバーに表示する)
	uint32_t m_nStatObjects;
	uint32_t m_nStatDrawn;
	uint32_t m_nStatOccluded;
	uint32_t m_nStatFrustumCulled;
	uint32_t m_nStatLodSkipped;
	uint32_t m_nStatTriangles;
	uint32_t m_nStatDrawCalls;
	uint32_t m_nStatDrawCommands;

	int m_nWidth;
	int m_nHeight;
};

#endif //MDKVIEW_H
