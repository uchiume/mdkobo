#include "pch.h"
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <shellapi.h>     // CommandLineToArgvW
#include <windowsx.h>     // GET_X_LPARAM, GET_Y_LPARAM
#include <string>
#include <vector>
#include <unordered_map>
#include "MDKApp.h"
#include "MDKCamera.h"
#include "../version.h"

// windows.h のマクロ GetCurrentTime が C++/WinRT の同名のメソッドとぶつかるので消す
#undef GetCurrentTime
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.system.h>
#include <winrt/windows.ui.xaml.hosting.h>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <winrt/windows.ui.xaml.controls.h>
#include <winrt/Windows.ui.xaml.media.h>
#include <winrt/Windows.UI.Xaml.Markup.h>

#include <glm/glm.hpp>
#include "mdkvulkan.h"
#include "mdkgltf.h"

using namespace winrt;
using namespace Windows::UI;
using namespace Windows::UI::Composition;
using namespace Windows::UI::Xaml::Hosting;
using namespace Windows::Foundation::Numerics;
namespace Xaml = Windows::UI::Xaml;
namespace Controls = Windows::UI::Xaml::Controls;

#define MAX_LOADSTRING 100

// グローバル変数:
HINSTANCE hInst;                                // 現在のインターフェイス
WCHAR szTitle[MAX_LOADSTRING];                  // タイトル バーのテキスト
WCHAR szWindowClass[MAX_LOADSTRING];            // メイン ウィンドウ クラス名
const WCHAR szViewClass[] = L"MDKAPPVIEW";      // 3D を描く子ウィンドウのクラス名

const int TREE_WIDTH = 320;                     // 左のノードツリーの幅 (ピクセル)

HWND g_hWnd = nullptr;                          // メイン ウィンドウ
HWND g_hXamlIsland = nullptr;                   // XAML Island の子ウィンドウ (ノードツリー)
HWND g_hView = nullptr;                         // CMDKVulkan が描く子ウィンドウ
DesktopWindowXamlSource g_xamlSource{ nullptr };
Controls::TextBlock g_status{ nullptr };        // ツリーの上の 1 行 (選んだノードなど)
Controls::TreeView g_tree{ nullptr };

// ツリーの項目が指す glTF のモデルとノード (子は開いたときに作る)
struct TreeItem
{
    int nModel;                                 // CMDKglTF のモデル番号
    int nNode;                                  // ノードのインデックス (-1 はモデルの項目)
};
std::unordered_map<void*, TreeItem> g_treeItems; // キーは TreeViewNode の ABI ポインタ

CMDKCamera g_camera;                            // 3D の視点 (3D の子ウィンドウでマウス操作する)

// このコード モジュールに含まれる関数の宣言を転送します:
ATOM                MyRegisterClass(HINSTANCE hInstance);
BOOL                InitInstance(HINSTANCE, int);
LRESULT CALLBACK    WndProc(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK    ViewWndProc(HWND, UINT, WPARAM, LPARAM);
INT_PTR CALLBACK    About(HWND, UINT, WPARAM, LPARAM);
bool                InitXamlIsland(HWND hWnd);
void                LayoutChildren();
void                BuildNodeTree();

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
                     _In_opt_ HINSTANCE hPrevInstance,
                     _In_ LPWSTR    lpCmdLine,
                     _In_ int       nCmdShow)
{
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);

    // XAML Island : COM をシングルスレッドで初期化し、このスレッドで XAML を使えるようにする
    winrt::init_apartment(apartment_type::single_threaded);
    WindowsXamlManager xamlManager = WindowsXamlManager::InitializeForCurrentThread();

    // グローバル文字列を初期化する
    LoadStringW(hInstance, IDS_APP_TITLE, szTitle, MAX_LOADSTRING);
    LoadStringW(hInstance, IDC_MDKAPP, szWindowClass, MAX_LOADSTRING);
    MyRegisterClass(hInstance);

    // アプリケーション初期化の実行:
    if (!InitInstance (hInstance, nCmdShow))
    {
        return FALSE;
    }

    // コマンドライン : MDKApp.exe [mode] [file ...] (mdkobo.exe と同じ)
    //   mode : 0 ならリソースの立方体を表示しない (省略時は 1)
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int nMode = (argv != nullptr && argc >= 2) ? _wtoi(argv[1]) : 1;
    std::vector<const TCHAR*> files;
    for (int i = 2; argv != nullptr && i < argc; i++)
    {
        files.push_back(argv[i]);
    }

    CMDKVulkan* pVulkan = CMDKVulkan::GetInstance();
    if (!pVulkan->Init(g_hView, files.data(), (uint32_t)files.size(), nMode))
    {
        MessageBoxW(g_hWnd, L"Vulkan を初期化できませんでした", szTitle, MB_OK | MB_ICONERROR);
        LocalFree(argv);
        return FALSE;
    }
    const bool bHasFiles = !files.empty();
    files.clear();
    LocalFree(argv);    // ファイル名は CMDKVulkan がコピーしている

    // mdkvulkan.dll が CMDKglTF に読み込んだモデルからノードツリーを作る
    BuildNodeTree();

    // 視点 : glTF ファイルを指定したときは、表示中のモデル全体が画面に入るようにする (mdkobo と同じ)。
    // 立方体だけのときは初期の視点 (4, 3, -3) のまま
    glm::vec3 vMin, vMax;
    if (bHasFiles && pVulkan->GetSceneBounds(&vMin[0], &vMax[0]))
    {
        g_camera.FitToBounds(vMin, vMax);
    }

    // アニメーション : 最初のアニメーションを 20 FPS で更新する (mdkobo と同じ)
    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    double dAnimationUpdated = -1.0;

    HACCEL hAccelTable = LoadAccelerators(hInstance, MAKEINTRESOURCE(IDC_MDKAPP));
    auto xamlSourceNative2 = g_xamlSource.as<IDesktopWindowXamlSourceNative2>();

    MSG msg = {};

    // メイン メッセージ ループ: メッセージがなければ 1 フレーム描く
    while (msg.message != WM_QUIT)
    {
        if (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            // XAML のキーボード入力 (Tab や矢印キー) は XAML Island に先に渡す
            BOOL bXamlHandled = FALSE;
            if (msg.message != WM_QUIT)
            {
                xamlSourceNative2->PreTranslateMessage(&msg, &bXamlHandled);
            }
            if (!bXamlHandled && !TranslateAccelerator(msg.hwnd, hAccelTable, &msg))
            {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
            continue;
        }

        QueryPerformanceCounter(&now);
        double dTime = double(now.QuadPart - start.QuadPart) / freq.QuadPart;
        if (pVulkan->GetAnimationCount() > 0 && dTime - dAnimationUpdated >= 0.05)
        {
            pVulkan->UpdateAnimation(0, dTime);
            dAnimationUpdated = dTime;
        }

        pVulkan->Draw(&g_camera.GetViewMatrix()[0][0], &g_camera.GetProjectionMatrix()[0][0]);
    }

    pVulkan->Term();
    g_treeItems.clear();
    g_tree = nullptr;
    g_status = nullptr;
    g_xamlSource.Close();
    g_xamlSource = nullptr;
    xamlManager.Close();

    return (int) msg.wParam;
}



//
//  関数: MyRegisterClass()
//
//  目的: ウィンドウ クラスを登録します。
//
ATOM MyRegisterClass(HINSTANCE hInstance)
{
    WNDCLASSEXW wcex;

    wcex.cbSize = sizeof(WNDCLASSEX);

    wcex.style          = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc    = WndProc;
    wcex.cbClsExtra     = 0;
    wcex.cbWndExtra     = 0;
    wcex.hInstance      = hInstance;
    wcex.hIcon          = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_MDKAPP));
    wcex.hCursor        = LoadCursor(nullptr, IDC_ARROW);
    wcex.hbrBackground  = (HBRUSH)(COLOR_WINDOW+1);
    wcex.lpszMenuName   = MAKEINTRESOURCEW(IDC_MDKAPP);
    wcex.lpszClassName  = szWindowClass;
    wcex.hIconSm        = LoadIcon(wcex.hInstance, MAKEINTRESOURCE(IDI_SMALL));

    // 3D を描く子ウィンドウ (背景は Vulkan が描くので消さない)
    WNDCLASSEXW wcView = {};
    wcView.cbSize        = sizeof(WNDCLASSEX);
    wcView.style         = CS_HREDRAW | CS_VREDRAW;
    wcView.lpfnWndProc   = ViewWndProc;
    wcView.hInstance     = hInstance;
    wcView.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wcView.lpszClassName = szViewClass;
    RegisterClassExW(&wcView);

    return RegisterClassExW(&wcex);
}

//
//   関数: InitInstance(HINSTANCE, int)
//
//   目的: インスタンス ハンドルを保存して、メイン ウィンドウを作成します
//
//   コメント:
//
//        この関数で、グローバル変数でインスタンス ハンドルを保存し、
//        メイン プログラム ウィンドウを作成および表示します。
//        左に XAML Island (ノードツリー)、右に 3D を描く子ウィンドウを置きます。
//
BOOL InitInstance(HINSTANCE hInstance, int nCmdShow)
{
   hInst = hInstance; // グローバル変数にインスタンス ハンドルを格納する

   HWND hWnd = CreateWindowW(szWindowClass, szTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
      CW_USEDEFAULT, 0, 1280, 720, nullptr, nullptr, hInstance, nullptr);

   if (!hWnd)
   {
      return FALSE;
   }
   g_hWnd = hWnd;

   g_hView = CreateWindowExW(0, szViewClass, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
      0, 0, 1, 1, hWnd, nullptr, hInstance, nullptr);
   if (!g_hView || !InitXamlIsland(hWnd))
   {
      DestroyWindow(hWnd);
      return FALSE;
   }

   ShowWindow(hWnd, nCmdShow);
   UpdateWindow(hWnd);
   LayoutChildren();

   return TRUE;
}

//
//  関数: InitXamlIsland(HWND)
//
//  目的: hWnd に XAML Island を付けて、ノードツリーの画面を作ります。
//
bool InitXamlIsland(HWND hWnd)
{
    // DesktopWindowXamlSource で、Win32 のウィンドウに XAML のコントロールを置く
    g_xamlSource = DesktopWindowXamlSource();
    auto interop = g_xamlSource.as<IDesktopWindowXamlSourceNative>();
    if (FAILED(interop->AttachToWindow(hWnd)))
    {
        return false;
    }
    // XAML Island の子ウィンドウ (最初は大きさが 0 なので LayoutChildren で決める)
    interop->get_WindowHandle(&g_hXamlIsland);

    // 上に 1 行の表示、その下にノードツリー
    Controls::Grid grid;
    Controls::RowDefinition rowStatus;
    rowStatus.Height(Xaml::GridLengthHelper::Auto());
    Controls::RowDefinition rowTree;
    rowTree.Height(Xaml::GridLength{ 1.0, Xaml::GridUnitType::Star });
    grid.RowDefinitions().Append(rowStatus);
    grid.RowDefinitions().Append(rowTree);

    g_status = Controls::TextBlock();
    g_status.Margin(Xaml::ThicknessHelper::FromUniformLength(6.0));
    g_status.TextTrimming(Xaml::TextTrimming::CharacterEllipsis);

    g_tree = Controls::TreeView();
    // 項目には TreeViewNode の Content (文字列) を表示する (テンプレートが無いと型の名前が表示される)
    g_tree.ItemTemplate(Xaml::Markup::XamlReader::Load(
        L"<DataTemplate xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation'>"
        L"<TextBlock Text='{Binding Content}'/></DataTemplate>").as<Xaml::DataTemplate>());
    Controls::Grid::SetRow(g_tree, 1);

    grid.Children().Append(g_status);
    grid.Children().Append(g_tree);
    g_xamlSource.Content(grid);
    return true;
}

//
//  関数: LayoutChildren()
//
//  目的: 左にノードツリー (XAML Island)、残りに 3D の子ウィンドウを並べます。
//
void LayoutChildren()
{
    if (g_hWnd == nullptr || g_hXamlIsland == nullptr || g_hView == nullptr)
    {
        return;
    }
    RECT rc;
    GetClientRect(g_hWnd, &rc);
    int nTreeWidth = (std::min)(TREE_WIDTH, (int)rc.right);
    SetWindowPos(g_hXamlIsland, nullptr, 0, 0, nTreeWidth, rc.bottom, SWP_SHOWWINDOW | SWP_NOZORDER);
    SetWindowPos(g_hView, nullptr, nTreeWidth, 0, (std::max)(1, (int)rc.right - nTreeWidth), (std::max)(1, (int)rc.bottom),
        SWP_SHOWWINDOW | SWP_NOZORDER);
}

// ノード nNode の項目を作る。子があれば、開いたときに作る (Expanding)
static Controls::TreeViewNode CreateNodeItem(CMDKglTF* pglTF, int nModel, int nNode)
{
    MDKglTFNode node = {};
    pglTF->GetNode(nNode, &node);
    std::wstring label = std::to_wstring(nNode) + L": " + std::wstring(winrt::to_hstring(node.pszName));
    if (node.nMesh >= 0)
    {
        label += L"  [mesh " + std::to_wstring(node.nMesh) + L"]";
    }
    Controls::TreeViewNode item;
    item.Content(winrt::box_value(winrt::hstring(label)));
    item.HasUnrealizedChildren(node.nChildCount > 0);
    g_treeItems[winrt::get_abi(item)] = { nModel, nNode };
    return item;
}

// 項目の子 (モデルならルートノード、ノードなら子ノード) を作る
static void RealizeChildren(Controls::TreeViewNode const& item)
{
    auto it = g_treeItems.find(winrt::get_abi(item));
    if (it == g_treeItems.end() || !item.HasUnrealizedChildren())
    {
        return;
    }
    const TreeItem treeItem = it->second;
    CMDKglTF* pglTF = CMDKglTF::GetInstance();
    pglTF->SelectModel(treeItem.nModel);
    if (treeItem.nNode < 0)
    {
        for (int i = 0; i < pglTF->GetRootNodeCount(); i++)
        {
            item.Children().Append(CreateNodeItem(pglTF, treeItem.nModel, pglTF->GetRootNode(i)));
        }
    }
    else
    {
        MDKglTFNode node = {};
        pglTF->GetNode(treeItem.nNode, &node);
        for (unsigned int i = 0; i < node.nChildCount; i++)
        {
            item.Children().Append(CreateNodeItem(pglTF, treeItem.nModel, node.pChildren[i]));
        }
    }
    item.HasUnrealizedChildren(false);
}

//
//  関数: BuildNodeTree()
//
//  目的: CMDKglTF が持っている全モデルのノードツリーを作ります。
//        項目はモデルごとに 1 つ (0 番はリソースの立方体)。子は開いたときに作ります。
//
void BuildNodeTree()
{
    CMDKglTF* pglTF = CMDKglTF::GetInstance();
    int nNodeCount = 0;
    for (int nModel = 0; nModel < pglTF->GetModelCount(); nModel++)
    {
        pglTF->SelectModel(nModel);
        nNodeCount += pglTF->GetNodeCount();
        std::wstring label = L"model " + std::to_wstring(nModel) + L" (" + std::to_wstring(pglTF->GetNodeCount()) + L" nodes)";
        Controls::TreeViewNode item;
        item.Content(winrt::box_value(winrt::hstring(label)));
        item.HasUnrealizedChildren(pglTF->GetRootNodeCount() > 0);
        g_treeItems[winrt::get_abi(item)] = { nModel, -1 };
        g_tree.RootNodes().Append(item);
        RealizeChildren(item);
        item.IsExpanded(true);
    }

    g_tree.Expanding([](Controls::TreeView const&, Controls::TreeViewExpandingEventArgs const& args)
    {
        RealizeChildren(args.Node());
    });
    g_tree.ItemInvoked([](Controls::TreeView const&, Controls::TreeViewItemInvokedEventArgs const& args)
    {
        auto item = args.InvokedItem().as<Controls::TreeViewNode>();
        g_status.Text(L"選択 : " + winrt::unbox_value<winrt::hstring>(item.Content()));
    });

    g_status.Text(L"モデル " + winrt::to_hstring(pglTF->GetModelCount()) + L" 個、ノード " + winrt::to_hstring(nNodeCount) + L" 個");
}

//
//  関数: WndProc(HWND, UINT, WPARAM, LPARAM)
//
//  目的: メイン ウィンドウのメッセージを処理します。
//
//  WM_COMMAND  - アプリケーション メニューの処理
//  WM_SIZE     - ノードツリーと 3D の子ウィンドウを並べ直す
//  WM_PAINT    - メイン ウィンドウを描画する
//  WM_DESTROY  - 中止メッセージを表示して戻る
//
//
LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_COMMAND:
        {
            int wmId = LOWORD(wParam);
            // 選択されたメニューの解析:
            switch (wmId)
            {
            case IDM_ABOUT:
                DialogBox(hInst, MAKEINTRESOURCE(IDD_ABOUTBOX), hWnd, About);
                break;
            case IDM_EXIT:
                DestroyWindow(hWnd);
                break;
            default:
                return DefWindowProc(hWnd, message, wParam, lParam);
            }
        }
        break;
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED)
        {
            LayoutChildren();
        }
        break;
    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);
            // 子ウィンドウ (XAML Island と 3D) で覆うので、ここでは何も描かない
            EndPaint(hWnd, &ps);
        }
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        break;
    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
    return 0;
}

//
//  関数: ViewWndProc(HWND, UINT, WPARAM, LPARAM)
//
//  目的: 3D の子ウィンドウのメッセージを処理します (マウスによる視点の操作)。
//
//  左ドラッグ : 回転、中ドラッグ : 平行移動、ホイール : 近づく / 遠ざかる
//
LRESULT CALLBACK ViewWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_SIZE:
        g_camera.SetViewSize(LOWORD(lParam), HIWORD(lParam));
        return 0;
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
        // ホイールのメッセージはフォーカスのあるウィンドウに来るので、クリックしたらフォーカスを移す。
        // ウィンドウの外までドラッグしても続けて受け取る
        SetFocus(hWnd);
        SetCapture(hWnd);
        g_camera.BeginDrag(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    case WM_MOUSEMOVE:
        if (wParam & MK_LBUTTON)
        {
            g_camera.Rotate(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        }
        else if (wParam & MK_MBUTTON)
        {
            g_camera.Pan(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        }
        return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
        // もう一方のボタンでドラッグ中ならキャプチャを続ける (wParam は離した後に押されているボタン)
        if (!(wParam & (MK_LBUTTON | MK_MBUTTON)))
        {
            ReleaseCapture();
        }
        return 0;
    case WM_MOUSEWHEEL:
        g_camera.Zoom(GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;
    }
    return DefWindowProc(hWnd, message, wParam, lParam);
}

// バージョン情報ボックスのメッセージ ハンドラーです。
INT_PTR CALLBACK About(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
    UNREFERENCED_PARAMETER(lParam);
    switch (message)
    {
    case WM_INITDIALOG:
        // バージョン番号は ../version.h (mdkobo.exe、mdkvr.exe と同じ)
        SetDlgItemTextW(hDlg, IDC_VERSION, L"MDKApp, バージョン " _CRT_WIDE(MDKOBO_VERSION_STRING));
        return (INT_PTR)TRUE;

    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)
        {
            EndDialog(hDlg, LOWORD(wParam));
            return (INT_PTR)TRUE;
        }
        break;
    }
    return (INT_PTR)FALSE;
}
