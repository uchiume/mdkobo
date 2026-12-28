#include "pch.h"

#include "resource.h"
#include "mdkview.h"
#include "mdkvulkan.h"
#include <glm/gtc/matrix_transform.hpp>
#include <windowsx.h>
#include <algorithm>
#include <stdio.h>
#include <math.h>

// アニメーションの姿勢を更新する間隔 (秒)。描画は毎フレーム行うが、姿勢の計算と GPU への転送はこの間隔 (20 FPS) で行う
static const double ANIMATION_INTERVAL = 0.05;

CMDKView::CMDKView()
	: m_hWnd(NULL)
	, m_pVulkan(NULL)
	, m_ViewMatrix(1.0f)
	, m_ProjectionMatrix(1.0f)
	// 初期の視点は (4,3,-3)。注視点 (0,0,0) への向き (-4,-3,3) を角度に直す
	, m_fHorizontalAngle(atan2f(-4.0f, 3.0f))
	, m_fVerticalAngle(asinf(-3.0f / sqrtf(34.0f)))
	, m_fDistance(sqrtf(34.0f))
	, m_target(0.0f, 0.0f, 0.0f)
	, m_fMinDistance(2.0f)	// 立方体の中に入らない距離
	, m_fMaxDistance(50.0f)
	, m_sceneCenter(0.0f, 0.0f, 0.0f)
	, m_fSceneRadius(0.0f)
	, m_fInitialFoV(45.0f)
	, m_fMouseSpeed(0.002f)
	, m_dPrevX(0.0)
	, m_dPrevY(0.0)
	, m_freq()
	, m_fpsStart()
	, m_nFrames(0)
	, m_nAnimation(0)
	, m_animationStart()
	, m_dAnimationUpdated(0.0)
	, m_nWidth(0)
	, m_nHeight(0)
	, m_nClientWidth(0)
	, m_nClientHeight(0)
{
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
		thisPtr->Term();
		::PostQuitMessage(0);
		break;
	case WM_SIZE:
		thisPtr->OnSize(LOWORD(lParam), HIWORD(lParam));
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

void CMDKView::SetFileNames(const TCHAR* const* ppszNames, int nCount)
{
	m_files.clear();
	for (int i = 0; ppszNames != NULL && i < nCount; i++)
	{
		if (ppszNames[i] != NULL && ppszNames[i][0] != _T('\0'))
		{
			m_files.push_back(ppszNames[i]);
		}
	}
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

	RECT rcClient;
	::GetClientRect(m_hWnd, &rcClient);
	OnSize(rcClient.right - rcClient.left, rcClient.bottom - rcClient.top);

	CMDKVulkan* pVulkan = CMDKVulkan::GetInstance();
	std::vector<const TCHAR*> files;
	for (const std::basic_string<TCHAR>& file : m_files)
	{
		files.push_back(file.c_str());
	}
	if (!pVulkan->Init(m_hWnd, files.data(), (uint32_t)files.size(), m_nMode))
	{
		::DestroyWindow(m_hWnd);
		m_hWnd = NULL;
		return false;
	}
	m_pVulkan = pVulkan;
	FitToScene();

	::ShowWindow(m_hWnd, SW_SHOW);

	::QueryPerformanceFrequency(&m_freq);
	ResetFrameRate();

	return true;
}

void CMDKView::Term()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->Term();
		m_pVulkan = NULL;
	}
}

void CMDKView::Draw()
{
	if (m_pVulkan == NULL)
	{
		return;
	}

	UpdateAnimation();
	MDKDrawResult result = m_pVulkan->Draw(&m_ViewMatrix[0][0], &m_ProjectionMatrix[0][0]);
	if (result == MDK_DRAW_PRESENTED)
	{
		UpdateFrameRate();
	}
	else if (result == MDK_DRAW_MINIMIZED)
	{
		ResetFrameRate();	// 最小化中の時間は計測に入れない
	}
}

void CMDKView::OnSize(int nWidth, int nHeight)
{
	if (nWidth <= 0 || nHeight <= 0)
	{
		return;	// 最小化中
	}
	m_nClientWidth = nWidth;
	m_nClientHeight = nHeight;
	InitializeVP();	// 縦横比が変わるので投影行列を作り直す
}

void CMDKView::ToggleVSync()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->SetVSync(!m_pVulkan->IsVSyncEnabled());
	}
	ResetFrameRate();
}

void CMDKView::ToggleOcclusionCulling()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->SetOcclusionCulling(!m_pVulkan->IsOcclusionCullingEnabled());
	}
	ResetFrameRate();
}

void CMDKView::ToggleFrustumCulling()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->SetFrustumCulling(!m_pVulkan->IsFrustumCullingEnabled());
	}
	ResetFrameRate();
}

void CMDKView::ToggleLod()
{
	if (m_pVulkan != NULL)
	{
		m_pVulkan->SetLodEnabled(!m_pVulkan->IsLodEnabled());
	}
	ResetFrameRate();
}

void CMDKView::ResetFrameRate()
{
	::QueryPerformanceCounter(&m_fpsStart);
	m_nFrames = 0;
}

// アニメーションを繰り返し再生する。最初のフレームからの経過時間が前の更新から ANIMATION_INTERVAL を越えたら、
// その時刻の姿勢にする。越えていなければ何もしないので、そのフレームは前の姿勢のまま描く
void CMDKView::UpdateAnimation()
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

// 表示したフレームを数え、0.5 秒ごとに平均のフレームレートとフレーム時間をタイトルバーに出す
void CMDKView::UpdateFrameRate()
{
	if (m_freq.QuadPart == 0 || m_pVulkan == NULL)
	{
		return;
	}

	LARGE_INTEGER now;
	::QueryPerformanceCounter(&now);
	m_nFrames++;
	double dElapsed = (double)(now.QuadPart - m_fpsStart.QuadPart) / (double)m_freq.QuadPart;
	if (dElapsed >= 0.5)
	{
		// 前のフレームのカリングの結果
		MDKRenderStats stats;
		m_pVulkan->GetStats(&stats);
		const TCHAR* pszOcclusion = _T("N/A");
		if (m_pVulkan->IsOcclusionCullingSupported())
		{
			pszOcclusion = m_pVulkan->IsOcclusionCullingEnabled() ? _T("ON") : _T("OFF");
		}
		const TCHAR* pszFrustum = m_pVulkan->IsFrustumCullingEnabled() ? _T("ON") : _T("OFF");
		const TCHAR* pszLod = m_pVulkan->IsLodEnabled() ? _T("ON") : _T("OFF");
		TCHAR szTitle[512];
		_stprintf_s(szTitle, _countof(szTitle), _T("MDKOBO - %.1f fps (%.2f ms) - VSync %s (%s) - LOD %s, Frustum %s, Occlusion %s: %u/%u drawn, %u other LOD, %u outside, %u occluded, %u draws (%u cmds), %.2fM tris"),
			m_nFrames / dElapsed, dElapsed * 1000.0 / m_nFrames, m_pVulkan->IsVSyncEnabled() ? _T("ON") : _T("OFF"), m_pVulkan->GetPresentModeName(),
			pszLod, pszFrustum, pszOcclusion, stats.nDrawn, stats.nObjects, stats.nLodSkipped, stats.nFrustumCulled, stats.nOccluded,
			stats.nDrawCalls, stats.nDrawCommands, stats.nTriangles / 1000000.0);
		if (stats.nHostBufferBytes > 0)
		{
			// VRAM に入らなかった頂点・インデックスはメインメモリから読むので、遅くなる
			size_t nLength = _tcslen(szTitle);
			_stprintf_s(szTitle + nLength, _countof(szTitle) - nLength, _T(", %.2f GB of geometry in main memory"), stats.nHostBufferBytes / 1073741824.0);
		}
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

	// 表示範囲は 0.1 - 100。モデルがはみ出すときは、どこから見ても全体が入るように広げる。
	// モデルの外から見るときは、深度の精度が落ちないように近クリップ面をモデルの手前まで離す
	float fNear = (std::min)(0.1f, m_fDistance * 0.1f);
	float fFar = 100.0f;
	if (m_fSceneRadius > 0.0f)
	{
		float fCenterDistance = glm::length(m_sceneCenter - (m_target - dist));
		fNear = (std::max)(fNear, (fCenterDistance - m_fSceneRadius) * 0.9f);
		fFar = (std::max)(fFar, (fCenterDistance + m_fSceneRadius) * 1.1f);
	}

	// Projection matrix : 45 Field of View, ウィンドウの縦横比
	// Vulkan は深度が 0..1 で、Y 軸が下向き
	float fAspect = (m_nClientHeight > 0) ? (float)m_nClientWidth / (float)m_nClientHeight : 4.0f / 3.0f;
	m_ProjectionMatrix = glm::perspectiveRH_ZO(glm::radians(m_fInitialFoV), fAspect, fNear, fFar);
	m_ProjectionMatrix[1][1] *= -1.0f;
}

// 表示中のモデル全体が画面に入るように、注視点と距離を決める (視線の向きは変えない)。
// glTF ファイルを指定していないとき (立方体だけ) は、初期の視点のままにする
void CMDKView::FitToScene()
{
	glm::vec3 vMin, vMax;
	if (m_files.empty() || !m_pVulkan->GetSceneBounds(&vMin[0], &vMax[0]))
	{
		return;
	}
	glm::vec3 center = (vMin + vMax) * 0.5f;
	float fRadius = glm::length(vMax - center);
	if (!(fRadius > 0.0f))
	{
		return;
	}

	// AABB の 8 つの角が視野に入る距離。カメラ座標では z が手前向きなので、角の奥行きは 距離 - z
	float fTanY = tanf(glm::radians(m_fInitialFoV) * 0.5f);
	float fTanX = fTanY * ((m_nClientHeight > 0) ? (float)m_nClientWidth / (float)m_nClientHeight : 4.0f / 3.0f);
	glm::mat3 rotation(m_ViewMatrix);
	float fDistance = 0.0f;
	for (int i = 0; i < 8; i++)
	{
		glm::vec3 corner((i & 1) ? vMax.x : vMin.x, (i & 2) ? vMax.y : vMin.y, (i & 4) ? vMax.z : vMin.z);
		glm::vec3 p = rotation * (corner - center);
		fDistance = (std::max)(fDistance, p.z + (std::max)(fabsf(p.x) / fTanX, fabsf(p.y) / fTanY));
	}

	m_target = center;
	m_fDistance = fDistance * 1.05f;	// 少し余白を付ける
	m_fMinDistance = (std::min)(2.0f, fRadius * 0.01f);
	m_fMaxDistance = (std::max)(50.0f, m_fDistance * 3.0f);
	m_sceneCenter = center;
	m_fSceneRadius = fRadius;
	InitializeVP();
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
	if (m_nClientHeight == 0)
	{
		return;
	}

	float fWorldPerPixel = 2.0f * m_fDistance * tanf(glm::radians(m_fInitialFoV) * 0.5f) / (float)m_nClientHeight;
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
	m_fDistance = (std::max)(m_fMinDistance, (std::min)(m_fMaxDistance, m_fDistance));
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
