#include "pch.h"
#include "mdkview.h"

HINSTANCE g_hInst;
TCHAR g_szFile[_MAX_PATH];	// コマンドラインで指定された glTF ファイル (なければ空)


int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
	CMDKView viewer;
	viewer.SetFileName(g_szFile);
	//viewer.SetPassword(g_szPass);
	//viewer.SetMode(g_szMode);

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


int _tmain(int argc, _TCHAR* argv[])
{
	if (argc >= 2)
	{
		errno_t err = _tcsncpy_s(g_szFile, _countof(g_szFile), argv[1], _TRUNCATE);
		if (err != 0) return -1;
	}

	g_hInst = ::GetModuleHandle(NULL);

	int ret = WinMain(g_hInst, NULL, NULL, 1);

	return ret;
}
