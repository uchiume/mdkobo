#pragma once

#ifdef MDKVULKAN_EXPORTS
#define MDKVULKAN_API __declspec(dllexport)
#else
#define MDKVULKAN_API __declspec(dllimport)
#endif

#include <windows.h>
#include <tchar.h>
#include <stdint.h>

// mdkobo (ウィンドウに描くビューア) と mdkvr (VR ビューア) で共通の Vulkan の描画 DLL。
//   ウィンドウ : Init → Draw (毎フレーム) → Term。1 つの視点で描いてウィンドウに表示する
//   VR         : InitStereo → ... → DrawStereo (毎フレーム) → WaitIdle → Term。両目を multiview で
//                1 回で描き、OpenXR の swapchain にコピーして、コンパニオンウィンドウにも表示する
// どちらも同じシーン (CMDKScene) を、multiview のレンダーパス (ビューが 1 つ、または 2 つ) で描く。
//
// アプリは Vulkan の関数を呼ばないので、DLL の境界では Vulkan、glm、STL の型を使わない。
// Vulkan のハンドルは VkInstance、VkPhysicalDevice、VkDevice を void*、VkImage を uint64_t、
// VkFormat を int64_t (OpenXR の swapchain の形式と同じ) で渡す。
// Vulkan のオブジェクトは mdkvulkan.cpp の中の MDKVulkanState が持つ。

// Draw の結果
enum MDKDrawResult
{
	MDK_DRAW_PRESENTED = 0,		// 1 フレームを表示した
	MDK_DRAW_NOT_PRESENTED,		// スワップチェーンを作り直したなどで、このフレームは表示しなかった
	MDK_DRAW_MINIMIZED,			// 最小化中で描けない
};

// 両目 (multiview で 1 回で描く)。レイヤー 0 が左目、1 が右目
static const uint32_t MDK_EYE_COUNT = 2;

// Vulkan の関数ポインタ (vkGetInstanceProcAddr を渡すのに使う)
typedef void (*MDK_PFN_VOID)(void);

// Vulkan のインスタンスとデバイスの作り方。
// OpenXR (XR_KHR_vulkan_enable2) ではランタイムが必要な拡張を加えて作るので、mdkvr が実装して InitStereo に渡す。
// InitStereo に NULL を渡すと、DLL が vkCreateInstance / vkCreateDevice で作る (Emulation)。
// エラーは実装側で表示して false を返す
class IMDKVulkanCreator
{
public:
	virtual ~IMDKVulkanCreator() {}
	// pCreateInfo : const VkInstanceCreateInfo*。*ppInstance に VkInstance を返す
	virtual bool CreateVulkanInstance(const void* pCreateInfo, MDK_PFN_VOID pfnGetInstanceProcAddr, void** ppInstance) = 0;
	// *ppPhysicalDevice に使う GPU (VkPhysicalDevice) を返す
	virtual bool GetVulkanPhysicalDevice(void* pInstance, void** ppPhysicalDevice) = 0;
	// pCreateInfo : const VkDeviceCreateInfo*。*ppDevice に VkDevice を返す
	virtual bool CreateVulkanDevice(void* pPhysicalDevice, const void* pCreateInfo, MDK_PFN_VOID pfnGetInstanceProcAddr, void** ppDevice) = 0;
};

// OpenXR のセッションに渡す Vulkan のオブジェクト (XrGraphicsBindingVulkan2KHR の中身)
struct MDKGraphicsBinding
{
	void* pInstance;					// VkInstance
	void* pPhysicalDevice;				// VkPhysicalDevice
	void* pDevice;						// VkDevice
	uint32_t nQueueFamily;
	uint32_t nQueueIndex;
};

// 前のフレームの描画の統計
struct MDKRenderStats
{
	uint32_t nObjects;					// 物体の数
	uint32_t nDrawn;					// 描いた数 (early と late の合計)
	uint32_t nOccluded;					// 隠れていて描かなかった数
	uint32_t nFrustumCulled;			// 視錐台の外にあって描かなかった数
	uint32_t nLodSkipped;				// 別の LOD を描くので描かなかった数
	uint32_t nTriangles;				// 描いた三角形の数
	uint32_t nDrawCalls;				// インスタンスが 1 つ以上あった間接描画コマンドの数
	uint32_t nDrawCommands;				// 1 パスの間接描画コマンドの数
	unsigned long long nHostBufferBytes;	// VRAM に入らず、メインメモリに置いた頂点・インデックスのバッファの大きさ (バイト。0 なら全て VRAM)
};

// ライトの種類。値と各項目の意味は glTF の KHR_lights_punctual に合わせてある
enum MDKLightType
{
	MDK_LIGHT_DIRECTIONAL = 0,
	MDK_LIGHT_POINT,
	MDK_LIGHT_SPOT,
};

// ライト 1 つ分 (ワールド座標)
struct MDKLight
{
	MDKLightType type;
	float color[3];
	float intensity;					// point と spot は距離の 2 乗で弱くなる
	float position[3];					// point, spot
	float direction[3];					// 光の進む向き (directional, spot)。正規化されていなくてもよい
	float range;						// 光の届く距離 (point, spot)。0 なら制限なし
	float innerConeAngle;				// 中心からの角度 (ラジアン、spot)。inner から outer にかけて弱くなる
	float outerConeAngle;
};

struct MDKVulkanState;

class MDKVULKAN_API CMDKVulkan {
public:
	virtual ~CMDKVulkan();
	static CMDKVulkan* GetInstance();

	// シーンの配置 (全モデルに掛けるワールド変換。glm::mat4 と同じ列優先の 16 個の float) とライト。
	// シーンを読み込む前 (Init、SetupStereoRenderTargets の前) に呼ぶ。
	// 呼ばなければ単位行列と、デフォルトのディレクショナルライト 1 つ (nCount が 0 のときもデフォルトにする)
	void SetSceneTransform(const float* pWorld);
	void SetLights(const MDKLight* pLights, uint32_t nCount);

	//-------------------------------------------------------------------------
	// ウィンドウ (mdkobo)
	//-------------------------------------------------------------------------
	// hWnd に描く。ppszFiles は表示する nFileCount 個の glTF ファイル (0 個なら立方体だけ)。
	// nMode が 0 のときはリソースの立方体を表示しない
	bool Init(HWND hWnd, const TCHAR* const* ppszFiles, uint32_t nFileCount, int nMode);
	// 1 フレームを描いて表示する。行列は glm::mat4 と同じ列優先の 16 個の float
	// (投影行列は Vulkan 用 : 深度 0..1、Y 軸が下向き)
	MDKDrawResult Draw(const float* pView, const float* pProjection);

	// 垂直同期 ON : FIFO、OFF : MAILBOX > IMMEDIATE > FIFO の順に使えるもの (VR ではコンパニオンウィンドウの表示)
	bool IsVSyncEnabled() const;
	void SetVSync(bool bEnable);
	const TCHAR* GetPresentModeName() const;

	//-------------------------------------------------------------------------
	// VR (mdkvr)
	//-------------------------------------------------------------------------
	// 初期化の順 : InitStereo → (OpenXR のセッション作成) → SelectSwapchainFormat → SetupStereoRenderTargets
	//             → (OpenXR の swapchain 作成) → SetEyeSwapchainImages
	// hWnd はコンパニオンウィンドウ。ppszFiles は表示する nFileCount 個の glTF ファイル (0 個なら立方体だけ)。
	// pCreator が NULL なら Vulkan のインスタンスとデバイスを直接作る。
	// nMinApiVersion は Vulkan の最低バージョン (VK_MAKE_API_VERSION の値。multiview のため 1.1 以上にする)。
	// bVSync が true ならコンパニオンウィンドウの表示で vsync を待つ (Emulation でループの速さを抑える)。
	// false なら待たない (フレームの同期は xrWaitFrame で取る)
	bool InitStereo(HWND hWnd, const TCHAR* const* ppszFiles, uint32_t nFileCount, IMDKVulkanCreator* pCreator, uint32_t nMinApiVersion, bool bVSync);

	// OpenXR のセッションを作るときに渡す
	void GetGraphicsBinding(MDKGraphicsBinding* pBinding) const;

	// 目の画像の形式を選ぶ。pFormats は OpenXR の swapchain が使える形式 (VkFormat)。選んだ形式を返す (無ければ 0)。
	// pFormats が NULL のとき (Emulation) は目の swapchain を使わないので、描画用の形式だけ決める
	int64_t SelectSwapchainFormat(const int64_t* pFormats, uint32_t nCount);
	// 片目 nWidth x nHeight の描画先を作り、シーン (立方体と glTF) を読み込み、コンパニオンウィンドウの swapchain を作る
	bool SetupStereoRenderTargets(uint32_t nWidth, uint32_t nHeight);
	// 目 nEye の OpenXR swapchain の画像 (VkImage)。描いた目の画像をここにコピーする (Emulation では呼ばない)
	bool SetEyeSwapchainImages(uint32_t nEye, const uint64_t* pImages, uint32_t nCount);

	// 前のフレームの GPU 処理を待ってから、両目を描いて目の swapchain image にコピーし、コンパニオンウィンドウに表示する。
	// pViews, pProjections : 両目分の行列 (glm::mat4 と同じ列優先の 16 個の float を、左目、右目の順に 2 つ)。
	//   投影行列は Vulkan 用 (深度 0..1、Y 軸が下向き)。NULL ならこのフレームは目を描かない
	// pnEyeImageIndex : 目ごとの、コピー先の swapchain image の番号 (NULL ならコピーしない)
	// 戻り値 : 目を描いたら true
	bool DrawStereo(const float* pViews, const float* pProjections, const uint32_t* pnEyeImageIndex);

	//-------------------------------------------------------------------------
	// 共通
	//-------------------------------------------------------------------------
	// 終了の順 (VR) : WaitIdle → (OpenXR の swapchain とセッションの破棄) → Term → (XrInstance の破棄)
	void WaitIdle();
	void Term();

	// 前のフレームのカリングの結果 (Draw / DrawStereo の中でフェンスを待った後に取り出した値)
	void GetStats(MDKRenderStats* pStats) const;

	// 表示中のモデル全体の範囲 (ワールド座標の AABB。float 3 つずつ)。表示中のモデルがなければ false。シーンを読み込んだ後に呼ぶ
	bool GetSceneBounds(float* pMin, float* pMax) const;

	bool IsOcclusionCullingSupported() const;
	bool IsOcclusionCullingEnabled() const;
	void SetOcclusionCulling(bool bEnable);

	bool IsFrustumCullingEnabled() const;
	void SetFrustumCulling(bool bEnable);

	bool IsLodEnabled() const;
	void SetLodEnabled(bool bEnable);

	// 表示中の glTF のアニメーションの数 (動く物体がなければ 0)。シーンを読み込んだ後に呼ぶ
	int GetAnimationCount() const;
	// アニメーション nAnimation を、再生開始から dTime 秒の姿勢にする (アニメーションの長さで繰り返す)。
	// 物体の位置は CPU で計算し、GPU には次の Draw / DrawStereo で送る。呼ぶたびに動く物体をすべて計算し直すので、
	// 毎フレームではなく決めた間隔で呼ぶとよい
	bool UpdateAnimation(int nAnimation, double dTime);

	// モデルとノード単位の表示の切り替え。nglTFModel は CMDKglTF の中のモデルの番号 (0 番はリソースの立方体、
	// 1 番から読んだ glTF ファイル。CMDKglTF::SelectModel の番号)、nNode は glTF のノードのインデックス。
	// ノードの表示の初めの値はファイルの KHR_node_visibility (なければ表示)。
	// 非表示のノードは子孫 (MSFT_lod の LOD ノードも) を描かない。子孫の表示の状態は変えない。
	// 次の Draw / DrawStereo から反映する。シーンを読み込んだ後に呼ぶ
	bool IsModelVisible(int nglTFModel) const;
	void SetModelVisible(int nglTFModel, bool bVisible);
	bool IsNodeVisible(int nglTFModel, int nNode) const;
	void SetNodeVisible(int nglTFModel, int nNode, bool bVisible);

private:
	CMDKVulkan(void);
	CMDKVulkan(const CMDKVulkan&) = delete;
	CMDKVulkan& operator=(const CMDKVulkan&) = delete;

	bool InitVulkan(IMDKVulkanCreator* pCreator, uint32_t nMinApiVersion);
	void TermVulkan();
	bool CreateRenderPass();
	bool CreateFrameBuffer();
	void DeleteFrameBuffer();
	bool LoadScene();
	bool CreateSwapchain();
	void DestroySwapchain();
	void RecreateSwapchain();
	void RenderTargets(const float* pViews, const float* pProjections, uint32_t nWindowImageIndex);
	void CopyEyeToSwapchain(uint32_t nEye, uint32_t nImageIndex);
	void RenderWindow(uint32_t nImageIndex);
	void SubmitAndPresent(bool bWindow, uint32_t nImageIndex);
	bool ShowError(const char* pszMessage);

	MDKVulkanState* m_p;
};
