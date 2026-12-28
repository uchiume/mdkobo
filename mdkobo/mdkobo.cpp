#include "pch.h"
#include "mdkview.h"

HINSTANCE g_hInst;
int g_nMode = 1;			// 0 : リソースの立方体を表示しない、0 以外 : 立方体も表示する
const TCHAR* const* g_ppszFiles = NULL;	// コマンドラインで指定された glTF ファイル
int g_nFileCount = 0;


int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
	CMDKView viewer;
	viewer.SetMode(g_nMode);
	viewer.SetFileNames(g_ppszFiles, g_nFileCount);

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


// 使い方 : mdkobo.exe [mode] [file ...]
//   mode : 0       : リソースの立方体を表示しない (読み込みはする)
//          0 以外  : リソースの立方体も表示する (省略時は 1)
//   file : 表示する glTF ファイル (.gltf / .glb)。複数指定すると全部を一緒に表示する
int _tmain(int argc, _TCHAR* argv[])
{
	TCHAR szMode[4] = _T("1");
	g_nMode = 1;

	if (argc >= 2)
	{
		errno_t err = _tcsncpy_s(szMode, _countof(szMode), argv[1], _TRUNCATE);
		if (err != 0 && err != STRUNCATE) return -1;
	}
	g_nMode = _ttol(szMode);

	if (argc >= 3)
	{
		g_ppszFiles = argv + 2;
		g_nFileCount = argc - 2;
	}

	g_hInst = ::GetModuleHandle(NULL);

	int ret = WinMain(g_hInst, NULL, NULL, 1);

	return ret;
}
