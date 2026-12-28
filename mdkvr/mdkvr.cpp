#include "pch.h"
#include "mdkvview.h"

HINSTANCE g_hInst;
int g_nMode = 0;	// 0 : OpenXR (VR 機器)、0 以外 : Emulation (VR 機器なし)
const TCHAR* const* g_ppszglTFFiles = NULL;	// リソースの立方体と一緒に表示する glTF ファイル
int g_nglTFFileCount = 0;

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
	CMdkvView viewer;
	viewer.SetMode(g_nMode);
	viewer.SetglTFFiles(g_ppszglTFFiles, g_nglTFFileCount);

	bool bRet = viewer.Init(1124, 630);
	if (bRet != true)
	{
		return -1;
	}

	MSG msg;

	do
	{
		if (PeekMessage(&msg, 0, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		else
		{
			viewer.Draw();
		}

	} while (msg.message != WM_QUIT);

	return 0;
}

// 使い方 : mdkvr.exe [mode] [model.gltf | model.glb ...]
//   mode を省略または 0 : OpenXR で VR 機器に表示する
//   mode が 0 以外      : Emulation モード (VR 機器なしで、両目の画像をウィンドウに表示する)
//   model.gltf / .glb   : リソースの立方体と一緒に表示する glTF ファイル (複数指定できる。省略したら立方体だけ)
int _tmain(int argc, _TCHAR *argv[])
{
	TCHAR szMode[4] = _T("0");
	g_nMode = 0;

	if (argc >= 2) {
		errno_t err = _tcsncpy_s(szMode, _countof(szMode), argv[1], _TRUNCATE);
		if (err != 0 && err != STRUNCATE) return -1;
	}
	g_nMode = _ttol(szMode);
	if (argc >= 3) {
		g_ppszglTFFiles = argv + 2;
		g_nglTFFileCount = argc - 2;
	}

	g_hInst = ::GetModuleHandle(NULL);

	int ret = WinMain(g_hInst, NULL, NULL, 1);

	return ret;
}
