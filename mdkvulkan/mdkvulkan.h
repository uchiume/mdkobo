#pragma once

#ifdef MDKVULKAN_EXPORTS
#define MDKVULKAN_API __declspec(dllexport)
#else
#define MDKVULKAN_API __declspec(dllimport)
#endif

#include <windows.h>
#include <tchar.h>
#include <stdint.h>

// mdkobo は Vulkan に依存しないので、DLL の境界では Vulkan、glm、STL の型を使わない。
// Vulkan のオブジェクトは mdkvulkan.cpp の中の MDKVulkanState が持つ。

// Draw の結果
enum MDKDrawResult
{
	MDK_DRAW_PRESENTED = 0,		// 1 フレームを表示した
	MDK_DRAW_NOT_PRESENTED,		// スワップチェーンを作り直したなどで、このフレームは表示しなかった
	MDK_DRAW_MINIMIZED,			// 最小化中で描けない
};

// 前のフレームの描画の統計 (タイトルバーに表示する)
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
};

struct MDKVulkanState;

class MDKVULKAN_API CMDKVulkan {
public:
	virtual ~CMDKVulkan();
	static CMDKVulkan* GetInstance();

	// hWnd に描く。pszFile は表示する glTF ファイル (空なら立方体だけ)。
	// nMode が 0 のときはリソースの立方体を表示しない
	bool Init(HWND hWnd, const TCHAR* pszFile, int nMode);
	void Term();

	// 1 フレームを描いて表示する。行列は glm::mat4 と同じ列優先の 16 個の float
	// (投影行列は Vulkan 用 : 深度 0..1、Y 軸が下向き)
	MDKDrawResult Draw(const float* pView, const float* pProjection);

	void GetStats(MDKRenderStats* pStats) const;

	// 垂直同期 ON : FIFO、OFF : MAILBOX > IMMEDIATE > FIFO の順に使えるもの
	bool IsVSyncEnabled() const;
	void SetVSync(bool bEnable);
	const TCHAR* GetPresentModeName() const;

	bool IsOcclusionCullingSupported() const;
	bool IsOcclusionCullingEnabled() const;
	void SetOcclusionCulling(bool bEnable);

	bool IsFrustumCullingEnabled() const;
	void SetFrustumCulling(bool bEnable);

	bool IsLodEnabled() const;
	void SetLodEnabled(bool bEnable);

private:
	CMDKVulkan(void);
	CMDKVulkan(const CMDKVulkan&) = delete;
	CMDKVulkan& operator=(const CMDKVulkan&) = delete;

	bool InitVulkan();
	void TermVulkan();
	bool CreateSwapchain();
	void DestroySwapchain();
	void RecreateSwapchain();
	uint32_t FindMemoryType(uint32_t nTypeBits, uint32_t properties);
	int ChoosePresentMode();

	MDKVulkanState* m_p;
};
