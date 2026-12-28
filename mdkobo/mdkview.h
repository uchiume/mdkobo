#ifndef MDKVIEW_H
#define MDKVIEW_H

#include <glm/glm.hpp>
#include <string>
#include <vector>

extern HINSTANCE g_hInst;

class CMDKVulkan;

// ウィンドウ、マウスによる視点の操作、フレームレートの表示。描画は mdkvulkan.dll の CMDKVulkan が行う
class CMDKView
{
public:
	CMDKView();
	virtual ~CMDKView();

	// 表示する glTF ファイル (0 個なら立方体だけ)。Init の前に設定する
	void SetFileNames(const TCHAR* const* ppszNames, int nCount);
	void SetMode(int nMode) { m_nMode = nMode; }
	bool Init(int nWidth, int nHeight);
	void Draw();

	static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

private:
	void Term();
	void UpdateFrameRate();
	void UpdateAnimation();
	void ResetFrameRate();
	void ToggleVSync();
	void ToggleOcclusionCulling();
	void ToggleFrustumCulling();
	void ToggleLod();
	void OnSize(int nWidth, int nHeight);

	void InitializeVP();
	void FitToScene();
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
	CMDKVulkan* m_pVulkan;		// 初期化に成功したら設定する
	std::vector<std::basic_string<TCHAR>> m_files;	// 読み込む glTF ファイル (空なら読み込まない)
	int m_nMode;

	glm::mat4 m_ViewMatrix;
	glm::mat4 m_ProjectionMatrix;
	float m_fHorizontalAngle;
	float m_fVerticalAngle;
	float m_fDistance;			// 視点から注視点までの距離
	glm::vec3 m_target;			// 注視点 (中ボタンドラッグで移動する)
	float m_fMinDistance;		// ホイールで動かせる m_fDistance の範囲
	float m_fMaxDistance;
	glm::vec3 m_sceneCenter;	// 表示中のモデル全体を囲む球 (クリップ面の位置を決める。半径 0 は未設定)
	float m_fSceneRadius;
	float m_fInitialFoV;		// Initial Field of View
	float m_fMouseSpeed;
	double m_dPrevX;
	double m_dPrevY;

	// フレームレートの計測
	LARGE_INTEGER m_freq;
	LARGE_INTEGER m_fpsStart;
	int m_nFrames;

	// アニメーションの再生
	int m_nAnimation;			// 再生するアニメーション
	LARGE_INTEGER m_animationStart;	// 再生を始めた時刻 (QuadPart が 0 ならまだ始めていない)
	double m_dAnimationUpdated;	// 最後に姿勢を更新した経過時間 (秒。ANIMATION_INTERVAL の倍数)

	int m_nWidth;				// ウィンドウの大きさ
	int m_nHeight;
	int m_nClientWidth;			// 描画する領域の大きさ (投影行列の縦横比とパンの移動量に使う)
	int m_nClientHeight;
};

#endif //MDKVIEW_H
