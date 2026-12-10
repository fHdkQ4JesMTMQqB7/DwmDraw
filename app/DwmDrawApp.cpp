/*==============================================================================
 * DwmDrawApp.cpp — 画图程序（用户态）
 *
 * 三个职责：
 *   1) 画图 UI：鼠标采集笔迹点（换算成帧缓冲坐标）；
 *   2) 提交：把笔迹通过 IOCTL_DWMDRAW_COMMIT 交给驱动去 R0 光栅化；
 *   3) 呈现：等驱动光栅化完成，用 DirectComposition + swap chain 上屏。
 *
 * 真正的绘制（Bresenham + 圆盘笔刷逐像素写入）发生在驱动(R0)里；本程序只负责呈现。
 *
 * 通信（P2-9 动态 section）：
 *   - 共享内存 section 只放帧缓冲（宽*高 个 BGRA8 像素），按实际分辨率创建；
 *   - 笔迹走 IOCTL 输入缓冲；帧就绪用"驱动->应用"事件通知；应用内部用 g_evtFrameDone
 *     保证上一帧已从帧缓冲拷走后再发下一次提交。
 *
 * 呈现层：DirectComposition + CreateSwapChainForComposition（PREMULTIPLIED 逐像素透明）。
 *
 * 编译环境：Visual Studio (桌面 C++ 工程)，链接 d3d11/dxgi/dcomp/d3dcompiler。
 * 运行需要管理员权限（设备 ACL 限 SYSTEM/Administrators）。
 *============================================================================*/
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "../shared/dwmdraw_shared.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3dcompiler.lib")

#pragma comment(linker, "/MANIFESTUAC:\"level='requireAdministrator' uiAccess='false'\"")

using Microsoft::WRL::ComPtr;

/* ---------------- 常量 ---------------- */
#define APP_TITLE      L"DwmDraw - 画图程序"
#define OVERLAY_CLASS  L"DwmDrawOverlay"
#define MAIN_CLASS     L"DwmDrawMain"
#define BTN_STRIP_H    44
#define IDC_BTN_COMMIT 1001
#define IDC_BTN_CLEAR  1002

static const DWORD kFrameWaitMs   = 5000;  /* 等上一帧拷走的超时 */
static const DWORD kRetryMs       = 100;   /* Present 被遮挡/失败后的重试间隔 */
static const DWORD kRenderStopMs  = 3000;  /* 退出时等呈现线程的超时 */

/* ---------------- 全局状态 ---------------- */
static HANDLE   g_hDevice      = INVALID_HANDLE_VALUE;
static HANDLE   g_hMapping     = NULL;
static ULONG   *g_framebuffer  = nullptr;   /* 帧缓冲（共享内存，仅像素） */
static HANDLE   g_evtDrvToApp  = NULL;      /* 驱动 -> 应用：帧就绪 */
static HANDLE   g_evtFrameDone = NULL;      /* 应用内部：上一帧已从帧缓冲拷走 */
static HANDLE   g_evtQuit      = NULL;
static HANDLE   g_renderThread = NULL;

static HWND     g_mainWnd      = nullptr;
static HWND     g_btnCommit    = nullptr;
static HWND     g_btnClear     = nullptr;

/* 主屏原点与帧缓冲尺寸（启动时确定） */
static int g_originX = 0, g_originY = 0;
static int g_fbWidth = 0, g_fbHeight = 0;

/* 本地笔迹（屏幕坐标系，仅供预览） */
struct Stroke { std::vector<DWMDRAW_POINT> pts; };
static std::vector<Stroke> g_strokes;
static Stroke              g_current;
static bool                g_drawing = false;

/* ---------------- DirectComposition + swap chain 叠加窗口 ---------------- */
struct Overlay {
    HWND hwnd = nullptr;
    int  width = 0, height = 0;
    ComPtr<ID3D11Device>              d3dDevice;
    ComPtr<ID3D11DeviceContext>       d3dContext;
    ComPtr<IDXGISwapChain1>           swapchain;
    ComPtr<IDCompositionDevice>       dcompDevice;
    ComPtr<IDCompositionTarget>       target;
    ComPtr<IDCompositionVisual>       rootVisual;
    ComPtr<IDCompositionVisual>       contentVisual;
    ComPtr<ID3D11Texture2D>           fbTexture;
    ComPtr<ID3D11ShaderResourceView>  fbSRV;
    ComPtr<ID3D11VertexShader>        vs;
    ComPtr<ID3D11PixelShader>         ps;
    ComPtr<ID3D11SamplerState>        sampler;
};
static Overlay g_overlay;

/*------------------------------------------------------------------------------
 * 全屏三角形 shader
 *----------------------------------------------------------------------------*/
static const char *kVsSrc = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    o.pos = float4(p[id], 0.0, 1.0);
    o.uv = float2(o.pos.x, -o.pos.y) * 0.5 + 0.5;
    return o;
}
)";

static const char *kPsSrc = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return tex.Sample(samp, uv);
}
)";

/*------------------------------------------------------------------------------
 * DPI：动态取 SetProcessDpiAwarenessContext（Win10 1703+），取不到再回退。
 * 直接静态调用会让 1703 之前的系统根本加载不了 exe。
 *----------------------------------------------------------------------------*/
static void EnablePerMonitorDpi()
{
    typedef BOOL (WINAPI *SetDpiCtxFn)(DPI_AWARENESS_CONTEXT);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    SetDpiCtxFn fn = user32
        ? reinterpret_cast<SetDpiCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"))
        : nullptr;
    if (!fn || !fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }
}

/*------------------------------------------------------------------------------
 * 初始化 D3D11 + DirectComposition + swap chain + 帧缓冲纹理 + shader
 *----------------------------------------------------------------------------*/
static bool OverlayInit(HWND hwnd, int w, int h)
{
    HRESULT hr;

    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                           D3D11_SDK_VERSION,
                           g_overlay.d3dDevice.GetAddressOf(), nullptr,
                           g_overlay.d3dContext.GetAddressOf());
    if (FAILED(hr)) return false;

    ComPtr<IDXGIDevice> dxgiDevice;
    hr = g_overlay.d3dDevice.As(&dxgiDevice);
    if (FAILED(hr)) return false;

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(adapter.GetAddressOf());
    if (FAILED(hr)) return false;

    ComPtr<IDXGIFactory2> factory;
    hr = adapter->GetParent(__uuidof(IDXGIFactory2),
                            reinterpret_cast<void **>(factory.GetAddressOf()));
    if (FAILED(hr)) return false;

    hr = DCompositionCreateDevice(dxgiDevice.Get(), __uuidof(IDCompositionDevice),
                                  reinterpret_cast<void **>(g_overlay.dcompDevice.GetAddressOf()));
    if (FAILED(hr)) return false;

    hr = g_overlay.dcompDevice->CreateTargetForHwnd(hwnd, TRUE, g_overlay.target.GetAddressOf());
    if (FAILED(hr)) return false;

    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width       = (UINT)w;
    desc.Height      = (UINT)h;
    desc.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode   = DXGI_ALPHA_MODE_PREMULTIPLIED;

    hr = factory->CreateSwapChainForComposition(g_overlay.d3dDevice.Get(), &desc,
                                                nullptr, g_overlay.swapchain.GetAddressOf());
    if (FAILED(hr)) return false;

    hr = g_overlay.dcompDevice->CreateVisual(g_overlay.rootVisual.GetAddressOf());
    if (FAILED(hr)) return false;
    hr = g_overlay.target->SetRoot(g_overlay.rootVisual.Get());
    if (FAILED(hr)) return false;

    hr = g_overlay.dcompDevice->CreateVisual(g_overlay.contentVisual.GetAddressOf());
    if (FAILED(hr)) return false;
    hr = g_overlay.contentVisual->SetContent(g_overlay.swapchain.Get());
    if (FAILED(hr)) return false;
    hr = g_overlay.rootVisual->AddVisual(g_overlay.contentVisual.Get(), FALSE, nullptr);
    if (FAILED(hr)) return false;
    hr = g_overlay.dcompDevice->Commit();
    if (FAILED(hr)) return false;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width          = (UINT)w;
    td.Height         = (UINT)h;
    td.MipLevels      = 1;
    td.ArraySize      = 1;
    td.Format         = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage          = D3D11_USAGE_DEFAULT;
    td.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
    hr = g_overlay.d3dDevice->CreateTexture2D(&td, nullptr, g_overlay.fbTexture.GetAddressOf());
    if (FAILED(hr)) return false;

    hr = g_overlay.d3dDevice->CreateShaderResourceView(g_overlay.fbTexture.Get(), nullptr,
                                                       g_overlay.fbSRV.GetAddressOf());
    if (FAILED(hr)) return false;

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter   = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = g_overlay.d3dDevice->CreateSamplerState(&sd, g_overlay.sampler.GetAddressOf());
    if (FAILED(hr)) return false;

    ComPtr<ID3DBlob> vsBlob, psBlob, vsErr, psErr;
    hr = D3DCompile(kVsSrc, strlen(kVsSrc), "vs", nullptr, nullptr, "main",
                    "vs_5_0", 0, 0, vsBlob.GetAddressOf(), vsErr.GetAddressOf());
    if (FAILED(hr)) {
        if (vsErr) OutputDebugStringA((const char *)vsErr->GetBufferPointer());
        return false;
    }
    hr = D3DCompile(kPsSrc, strlen(kPsSrc), "ps", nullptr, nullptr, "main",
                    "ps_5_0", 0, 0, psBlob.GetAddressOf(), psErr.GetAddressOf());
    if (FAILED(hr)) {
        if (psErr) OutputDebugStringA((const char *)psErr->GetBufferPointer());
        return false;
    }

    hr = g_overlay.d3dDevice->CreateVertexShader(vsBlob->GetBufferPointer(),
                                                 vsBlob->GetBufferSize(), nullptr,
                                                 g_overlay.vs.GetAddressOf());
    if (FAILED(hr)) return false;
    hr = g_overlay.d3dDevice->CreatePixelShader(psBlob->GetBufferPointer(),
                                                psBlob->GetBufferSize(), nullptr,
                                                g_overlay.ps.GetAddressOf());
    if (FAILED(hr)) return false;

    g_overlay.hwnd   = hwnd;
    g_overlay.width  = w;
    g_overlay.height = h;
    return true;
}

/*------------------------------------------------------------------------------
 * 呈现分两步：
 *   1) OverlayUpload：R0 帧缓冲 -> GPU 纹理。UpdateSubresource 返回时数据已被运行时
 *      拷走，之后驱动即可再次改写帧缓冲；
 *   2) OverlayDraw：全屏三角形采样纹理 -> Present。被遮挡/失败时只重做这一步。
 *----------------------------------------------------------------------------*/
enum class DrawResult { Ok, Retry, Failed };

static void OverlayUpload()
{
    if (!g_overlay.fbTexture || !g_framebuffer) return;
    g_overlay.d3dContext->UpdateSubresource(g_overlay.fbTexture.Get(), 0, nullptr,
                                            g_framebuffer, (UINT)(g_overlay.width * 4), 0);
}

static DrawResult OverlayDraw()
{
    if (!g_overlay.swapchain) return DrawResult::Failed;

    int w = g_overlay.width;
    int h = g_overlay.height;
    if (w <= 0 || h <= 0) return DrawResult::Failed;

    ComPtr<ID3D11Texture2D> backbuffer;
    HRESULT hr = g_overlay.swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                                reinterpret_cast<void **>(backbuffer.GetAddressOf()));
    if (FAILED(hr)) return DrawResult::Retry;

    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g_overlay.d3dDevice->CreateRenderTargetView(backbuffer.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) return DrawResult::Retry;

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)w, (FLOAT)h, 0.0f, 1.0f };
    g_overlay.d3dContext->RSSetViewports(1, &vp);
    g_overlay.d3dContext->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g_overlay.d3dContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_overlay.d3dContext->VSSetShader(g_overlay.vs.Get(), nullptr, 0);
    g_overlay.d3dContext->PSSetShader(g_overlay.ps.Get(), nullptr, 0);
    g_overlay.d3dContext->PSSetShaderResources(0, 1, g_overlay.fbSRV.GetAddressOf());
    g_overlay.d3dContext->PSSetSamplers(0, 1, g_overlay.sampler.GetAddressOf());
    g_overlay.d3dContext->Draw(3, 0);

    hr = g_overlay.swapchain->Present(1, 0);
    if (hr == DXGI_STATUS_OCCLUDED) return DrawResult::Retry;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        char msg[96];
        sprintf_s(msg, "DwmDraw: D3D device removed/reset, reason=0x%08lX\n",
                  (unsigned long)g_overlay.d3dDevice->GetDeviceRemovedReason());
        OutputDebugStringA(msg);
        return DrawResult::Failed;   /* 设备重建未实现（P2-10 遗留） */
    }
    if (FAILED(hr)) return DrawResult::Retry;
    return DrawResult::Ok;
}

/*------------------------------------------------------------------------------
 * 呈现线程：先呈现一帧透明，再等驱动事件。
 * 帧缓冲一拷走就 SetEvent(g_evtFrameDone) 放行下一次提交；Present 被遮挡则定时重试。
 *----------------------------------------------------------------------------*/
static DWORD WINAPI RenderThreadProc(LPVOID)
{
    OverlayUpload();
    SetEvent(g_evtFrameDone);
    bool pending = (OverlayDraw() == DrawResult::Retry);

    HANDLE waits[2] = { g_evtDrvToApp, g_evtQuit };
    for (;;) {
        DWORD r = WaitForMultipleObjects(2, waits, FALSE, pending ? kRetryMs : INFINITE);
        if (r == WAIT_OBJECT_0) {
            OverlayUpload();
            SetEvent(g_evtFrameDone);
            pending = (OverlayDraw() == DrawResult::Retry);
        } else if (r == WAIT_TIMEOUT) {
            pending = (OverlayDraw() == DrawResult::Retry);
        } else {
            break;
        }
    }
    return 0;
}

/*------------------------------------------------------------------------------
 * 驱动通信
 *----------------------------------------------------------------------------*/
enum class AttachStage { Ok, OpenDevice, Resource, Attach };

static void CleanupSharedResources()
{
    if (g_evtQuit)      { CloseHandle(g_evtQuit);      g_evtQuit      = NULL; }
    if (g_evtDrvToApp)  { CloseHandle(g_evtDrvToApp);  g_evtDrvToApp  = NULL; }
    if (g_evtFrameDone) { CloseHandle(g_evtFrameDone); g_evtFrameDone = NULL; }
    if (g_framebuffer)  { UnmapViewOfFile(g_framebuffer); g_framebuffer = nullptr; }
    if (g_hMapping)     { CloseHandle(g_hMapping);     g_hMapping     = NULL; }
    if (g_hDevice != INVALID_HANDLE_VALUE) { CloseHandle(g_hDevice); g_hDevice = INVALID_HANDLE_VALUE; }
}

/* 失败时先保存错误码再清理，避免 CloseHandle 等调用覆盖 GetLastError */
static AttachStage FailAt(AttachStage stage, DWORD *errOut)
{
    *errOut = GetLastError();
    CleanupSharedResources();
    return stage;
}

static AttachStage OpenDriverAndAttach(int w, int h, DWORD *errOut)
{
    *errOut = ERROR_SUCCESS;

    g_hDevice = CreateFileW(DWMDRAW_WIN32_NAME, GENERIC_READ | GENERIC_WRITE,
                            0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (g_hDevice == INVALID_HANDLE_VALUE) return FailAt(AttachStage::OpenDevice, errOut);

    /* section 只放帧缓冲，按实际分辨率动态决定大小（P2-9）；w,h <= 16384，不超过 1GB */
    g_hMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    0, (DWORD)((SIZE_T)w * h * 4), nullptr);
    if (!g_hMapping) return FailAt(AttachStage::Resource, errOut);

    g_framebuffer = (ULONG *)MapViewOfFile(g_hMapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!g_framebuffer) return FailAt(AttachStage::Resource, errOut);
    ZeroMemory(g_framebuffer, (SIZE_T)w * h * 4);

    g_evtDrvToApp  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    /* 初始无信号：由呈现线程完成首帧后置位，避免首帧未拷走就放行提交 */
    g_evtFrameDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_evtQuit      = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_evtDrvToApp || !g_evtFrameDone || !g_evtQuit) return FailAt(AttachStage::Resource, errOut);

    DWMDRAW_ATTACH_IN in;
    in.SectionHandle = g_hMapping;
    in.DrvToAppEvent = g_evtDrvToApp;
    in.Width  = w;
    in.Height = h;

    DWORD bytes = 0;
    if (!DeviceIoControl(g_hDevice, IOCTL_DWMDRAW_ATTACH,
                         &in, sizeof(in), nullptr, 0, &bytes, nullptr)) {
        return FailAt(AttachStage::Attach, errOut);
    }
    return AttachStage::Ok;
}

static void ShowAttachError(AttachStage stage, DWORD err)
{
    wchar_t msg[256];
    if (stage == AttachStage::OpenDevice && err == ERROR_FILE_NOT_FOUND) {
        wcscpy_s(msg, L"找不到设备 \\\\.\\DwmDrawDrv。\n请确认驱动已启动：sc start DwmDrawDrv");
    } else if (stage == AttachStage::OpenDevice && err == ERROR_ACCESS_DENIED) {
        wcscpy_s(msg, L"没有权限打开设备（设备 ACL 限管理员）。\n请以管理员身份运行本程序。");
    } else if (stage == AttachStage::Attach && err == ERROR_BUSY) {
        wcscpy_s(msg, L"驱动已被另一个 DwmDraw 实例占用，请先关闭它。");
    } else {
        swprintf_s(msg, L"打开驱动或建立通信失败（阶段 %d，错误码 %lu）。", (int)stage, err);
    }
    MessageBoxW(nullptr, msg, APP_TITLE, MB_ICONERROR);
}

/* 返回呈现线程是否已停止；未停止时调用方不得释放 D3D 对象 */
static bool DetachAndClose()
{
    bool renderStopped = true;
    if (g_renderThread) {
        SetEvent(g_evtQuit);
        renderStopped = (WaitForSingleObject(g_renderThread, kRenderStopMs) == WAIT_OBJECT_0);
        CloseHandle(g_renderThread);
        g_renderThread = NULL;
    }

    if (g_hDevice != INVALID_HANDLE_VALUE) {
        DWORD bytes = 0;
        DeviceIoControl(g_hDevice, IOCTL_DWMDRAW_DETACH, nullptr, 0, nullptr, 0, &bytes, nullptr);
    }

    if (!renderStopped) {
        /* 呈现线程可能仍在读帧缓冲/等事件：不解除映射、不关事件，交给进程退出回收 */
        if (g_hDevice != INVALID_HANDLE_VALUE) { CloseHandle(g_hDevice); g_hDevice = INVALID_HANDLE_VALUE; }
        return false;
    }
    CleanupSharedResources();
    return true;
}

/*------------------------------------------------------------------------------
 * 应用 -> 驱动：提交 / 清屏
 *----------------------------------------------------------------------------*/

/* 只做 sanity 限幅，不夹到屏幕边缘：越界线段交给驱动按几何裁剪，
 * 夹到边缘会在屏幕边上画出一段原本不存在的沿边线。 */
static inline LONG BoundCoord(LONG v)
{
    if (v < -DWMDRAW_COORD_LIMIT) return -DWMDRAW_COORD_LIMIT;
    if (v >  DWMDRAW_COORD_LIMIT) return  DWMDRAW_COORD_LIMIT;
    return v;
}

static bool WaitPreviousFrame()
{
    if (WaitForSingleObject(g_evtFrameDone, kFrameWaitMs) == WAIT_OBJECT_0) return true;
    MessageBoxW(g_mainWnd, L"上一帧呈现超时，本次操作已取消。", APP_TITLE, MB_ICONWARNING);
    return false;
}

/* 发 IOCTL；失败时驱动不会触发"帧就绪"，必须自己把 g_evtFrameDone 置回，否则下次永久卡死 */
static void SendToDriver(DWORD ioctl, void *in, DWORD inSize)
{
    DWORD bytes = 0;
    if (!DeviceIoControl(g_hDevice, ioctl, in, inSize, nullptr, 0, &bytes, nullptr)) {
        DWORD err = GetLastError();
        SetEvent(g_evtFrameDone);
        wchar_t msg[128];
        swprintf_s(msg, L"驱动处理失败（错误码 %lu）。", err);
        MessageBoxW(g_mainWnd, msg, APP_TITLE, MB_ICONERROR);
    }
}

static void CommitToDriver()
{
    if (g_hDevice == INVALID_HANDLE_VALUE || !g_framebuffer) return;

    /* DWMDRAW_COMMIT_IN 约 1MB，放栈上会撑爆默认 1MB 线程栈，必须堆分配 */
    std::unique_ptr<DWMDRAW_COMMIT_IN> commit(new (std::nothrow) DWMDRAW_COMMIT_IN());
    if (!commit) {
        MessageBoxW(g_mainWnd, L"内存不足，无法提交。", APP_TITLE, MB_ICONERROR);
        return;
    }

    ULONG n = (ULONG)g_strokes.size();
    if (n > DWMDRAW_MAX_STROKES) n = DWMDRAW_MAX_STROKES;

    for (ULONG i = 0; i < n; i++) {
        DWMDRAW_STROKE &dst = commit->strokes[i];
        const Stroke &src = g_strokes[i];
        dst.pointCount = (ULONG)src.pts.size();
        if (dst.pointCount > DWMDRAW_MAX_POINTS) dst.pointCount = DWMDRAW_MAX_POINTS;
        for (ULONG j = 0; j < dst.pointCount; j++) {
            dst.points[j].x = BoundCoord(src.pts[j].x - g_originX);
            dst.points[j].y = BoundCoord(src.pts[j].y - g_originY);
        }
    }
    commit->strokeCount = n;

    /* 等上一帧从帧缓冲拷走，避免驱动覆盖帧缓冲时呈现线程仍在读 */
    if (!WaitPreviousFrame()) return;
    SendToDriver(IOCTL_DWMDRAW_COMMIT, commit.get(), (DWORD)sizeof(DWMDRAW_COMMIT_IN));
}

static void ClearToDriver()
{
    if (g_hDevice == INVALID_HANDLE_VALUE) return;
    if (!WaitPreviousFrame()) return;
    SendToDriver(IOCTL_DWMDRAW_CLEAR, nullptr, 0);
}

/*------------------------------------------------------------------------------
 * 主窗口：鼠标采集笔迹 + 底部按钮
 *----------------------------------------------------------------------------*/
static void PaintStroke(HDC hdc, const Stroke &s)
{
    if (s.pts.empty()) return;

    if (s.pts.size() == 1) {
        /* 单点：与驱动一致画一个小圆点 */
        POINT p = { s.pts[0].x, s.pts[0].y };
        ScreenToClient(g_mainWnd, &p);
        Ellipse(hdc, p.x - 2, p.y - 2, p.x + 3, p.y + 3);
        return;
    }

    POINT prev = { s.pts[0].x, s.pts[0].y };
    ScreenToClient(g_mainWnd, &prev);
    MoveToEx(hdc, prev.x, prev.y, nullptr);
    for (size_t i = 1; i < s.pts.size(); i++) {
        POINT p = { s.pts[i].x, s.pts[i].y };
        ScreenToClient(g_mainWnd, &p);
        LineTo(hdc, p.x, p.y);
    }
}

static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE:
        g_btnCommit = CreateWindowW(L"BUTTON", L"确认绘制",
                                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    0, 0, 120, 28, hwnd, (HMENU)(INT_PTR)IDC_BTN_COMMIT,
                                    GetModuleHandleW(nullptr), nullptr);
        g_btnClear  = CreateWindowW(L"BUTTON", L"清空",
                                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    140, 0, 120, 28, hwnd, (HMENU)(INT_PTR)IDC_BTN_CLEAR,
                                    GetModuleHandleW(nullptr), nullptr);
        return 0;

    case WM_SIZE: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        int y = rc.bottom - BTN_STRIP_H + 8;
        MoveWindow(g_btnCommit, 12, y, 120, 28, TRUE);
        MoveWindow(g_btnClear, 140, y, 120, 28, TRUE);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }

    case WM_DPICHANGED: {
        /* PerMonitorV2：窗口拖到不同缩放的显示器时按系统建议矩形调整。
         * 笔迹存的是物理像素屏幕坐标，不需要随 DPI 缩放。 */
        const RECT *r = reinterpret_cast<const RECT *>(lParam);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_BTN_COMMIT:
            CommitToDriver();
            return 0;
        case IDC_BTN_CLEAR:
            g_strokes.clear();
            ClearToDriver();
            InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        }
        break;

    case WM_LBUTTONDOWN: {
        POINT pt = { (LONG)(short)LOWORD(lParam), (LONG)(short)HIWORD(lParam) };
        RECT rc; GetClientRect(hwnd, &rc);
        if (pt.y >= rc.bottom - BTN_STRIP_H) break;
        ClientToScreen(hwnd, &pt);
        g_current.pts.clear();
        g_current.pts.push_back({ pt.x, pt.y });
        g_drawing = true;
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (g_drawing) {
            POINT pt = { (LONG)(short)LOWORD(lParam), (LONG)(short)HIWORD(lParam) };
            ClientToScreen(hwnd, &pt);
            g_current.pts.push_back({ pt.x, pt.y });
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONUP:
        if (g_drawing) {
            ReleaseCapture();
            g_drawing = false;
            if (!g_current.pts.empty()) g_strokes.push_back(g_current);
            g_current.pts.clear();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));

        HPEN   pen      = CreatePen(PS_SOLID, 2, RGB(0, 0, 0));
        HPEN   oldPen   = (HPEN)SelectObject(hdc, pen);
        HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, GetStockObject(BLACK_BRUSH));
        for (auto &s : g_strokes) PaintStroke(hdc, s);
        PaintStroke(hdc, g_current);
        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(pen);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/*------------------------------------------------------------------------------
 * 叠加层窗口：透明、置顶、点击穿透
 *----------------------------------------------------------------------------*/
static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/*------------------------------------------------------------------------------
 * 创建叠加窗口 + 初始化 DirectComposition/swap chain
 *----------------------------------------------------------------------------*/
static bool CreateOverlay(HINSTANCE hInst)
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc   = OverlayWndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = OVERLAY_CLASS;
    RegisterClassW(&wc);

    DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                    WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP;

    HWND hwnd = CreateWindowExW(exStyle, OVERLAY_CLASS, L"", WS_POPUP,
                                g_originX, g_originY, g_fbWidth, g_fbHeight,
                                nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return false;

    if (!OverlayInit(hwnd, g_fbWidth, g_fbHeight)) {
        g_overlay = Overlay();   /* 释放已创建的 D3D/DComp 对象 */
        DestroyWindow(hwnd);
        return false;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    return true;
}

static void DestroyOverlay()
{
    if (g_overlay.hwnd) {
        HWND hwnd = g_overlay.hwnd;
        g_overlay = Overlay();
        DestroyWindow(hwnd);
    }
}

/*------------------------------------------------------------------------------
 * WinMain
 *----------------------------------------------------------------------------*/
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int)
{
    EnablePerMonitorDpi();

    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
    g_originX  = mi.rcMonitor.left;
    g_originY  = mi.rcMonitor.top;
    g_fbWidth  = mi.rcMonitor.right  - mi.rcMonitor.left;
    g_fbHeight = mi.rcMonitor.bottom - mi.rcMonitor.top;

    if (g_fbWidth < 1 || g_fbHeight < 1 ||
        g_fbWidth > DWMDRAW_MAX_DIMENSION || g_fbHeight > DWMDRAW_MAX_DIMENSION) {
        MessageBoxW(nullptr, L"屏幕分辨率非法或超出上限。", APP_TITLE, MB_ICONERROR);
        return 1;
    }

    /* 1. 打开驱动并建立共享帧缓冲 + 事件 */
    DWORD err = ERROR_SUCCESS;
    AttachStage stage = OpenDriverAndAttach(g_fbWidth, g_fbHeight, &err);
    if (stage != AttachStage::Ok) {
        ShowAttachError(stage, err);
        return 1;
    }

    /* 2. 创建叠加窗口 */
    if (!CreateOverlay(hInst)) {
        DetachAndClose();
        MessageBoxW(nullptr, L"DirectComposition 叠加窗口初始化失败。", APP_TITLE, MB_ICONERROR);
        return 1;
    }

    /* 3. 呈现线程：在主窗口之前启动，首帧完成后才放行提交 */
    g_renderThread = CreateThread(nullptr, 0, RenderThreadProc, nullptr, 0, nullptr);
    if (!g_renderThread) {
        DetachAndClose();
        DestroyOverlay();
        MessageBoxW(nullptr, L"无法创建呈现线程。", APP_TITLE, MB_ICONERROR);
        return 1;
    }

    /* 4. 主画图窗口 */
    WNDCLASSW wc = {};
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_CROSS);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = MAIN_CLASS;
    RegisterClassW(&wc);

    g_mainWnd = CreateWindowExW(0, MAIN_CLASS, APP_TITLE,
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                CW_USEDEFAULT, CW_USEDEFAULT, 760, 520,
                                nullptr, nullptr, hInst, nullptr);
    if (!g_mainWnd) {
        if (DetachAndClose()) DestroyOverlay();
        return 1;
    }

    /* 5. 消息循环 */
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    /* 先停呈现线程（DetachAndClose 内部），确认停下后才释放 D3D 对象 */
    if (DetachAndClose()) {
        DestroyOverlay();
    }
    return (int)msg.wParam;
}
