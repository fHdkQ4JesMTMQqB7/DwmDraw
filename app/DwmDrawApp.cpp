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
 * 呈现层：WS_EX_LAYERED | WS_EX_TRANSPARENT 分层窗口 + UpdateLayeredWindow。
 *   帧缓冲是 BGRA8 预乘 alpha,天然可直接作为 per-pixel alpha 位图上屏;
 *   WS_EX_TRANSPARENT 让鼠标事件跨进程穿透到下层窗口(桌面/任务栏/其他应用)。
 *
 * 编译环境：Visual Studio (桌面 C++ 工程)。
 * 运行需要管理员权限（设备 ACL 限 SYSTEM/Administrators）。
 *============================================================================*/
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "../shared/dwmdraw_shared.h"

/* ---------------- 常量 ---------------- */
#define APP_TITLE      L"DwmDraw - 画图程序"
#define OVERLAY_CLASS  L"DwmDrawOverlay"
#define MAIN_CLASS     L"DwmDrawMain"
#define BTN_STRIP_H    44
#define IDC_BTN_COMMIT 1001
#define IDC_BTN_CLEAR  1002

static const DWORD kFrameWaitMs   = 5000;  /* 等上一帧拷走的超时 */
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

/* ---------------- 分层叠加窗口(UpdateLayeredWindow 呈现) ---------------- */
struct Overlay {
    HWND    hwnd = nullptr;
    int     width = 0, height = 0;
    HDC     memDC = nullptr;      /* 内存 DC */
    HBITMAP dib = nullptr;        /* DIB section(32bpp BGRA, 预乘 alpha) */
    void   *dibBits = nullptr;    /* DIB 内存指针,直接对应帧缓冲 */
    HBITMAP oldBmp = nullptr;     /* 选中前的老位图 */
};
static Overlay g_overlay;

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
 * 初始化分层窗口呈现:创建 DIB section(32bpp BGRA,预乘 alpha)+ 内存 DC。
 * 帧缓冲(共享内存 BGRA8)的布局与 DIB 完全一致,可直接 memcpy。
 *----------------------------------------------------------------------------*/
static bool OverlayInit(HWND hwnd, int w, int h)
{
    HDC screenDC = GetDC(nullptr);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = w;
    bmi.bmiHeader.biHeight      = -h;   /* 负值 = top-down DIB */
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    g_overlay.dib = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS,
                                     &g_overlay.dibBits, nullptr, 0);
    if (!g_overlay.dib) { ReleaseDC(nullptr, screenDC); return false; }

    g_overlay.memDC = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);
    if (!g_overlay.memDC) {
        DeleteObject(g_overlay.dib);
        g_overlay.dib = nullptr;
        return false;
    }

    g_overlay.oldBmp = (HBITMAP)SelectObject(g_overlay.memDC, g_overlay.dib);

    g_overlay.hwnd   = hwnd;
    g_overlay.width  = w;
    g_overlay.height = h;
    return true;
}

/*------------------------------------------------------------------------------
 * 呈现:把 R0 帧缓冲 memcpy 进 DIB,再 UpdateLayeredWindow 上屏。
 * 帧缓冲是共享内存,由驱动写入;应用只负责搬运与上屏,不参与光栅化。
 *----------------------------------------------------------------------------*/
static void OverlayUpload()
{
    if (!g_overlay.dibBits || !g_framebuffer) return;
    memcpy(g_overlay.dibBits, g_framebuffer,
           (SIZE_T)g_overlay.width * (SIZE_T)g_overlay.height * 4);
}

static void OverlayDraw()
{
    if (!g_overlay.hwnd || !g_overlay.memDC) return;

    POINT ptDst = { g_originX, g_originY };
    SIZE  size   = { g_overlay.width, g_overlay.height };
    POINT ptSrc  = { 0, 0 };
    BLENDFUNCTION blend = {};
    blend.BlendOp             = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat         = AC_SRC_ALPHA;   /* 逐像素 alpha(预乘) */

    UpdateLayeredWindow(g_overlay.hwnd, nullptr, &ptDst, &size,
                        g_overlay.memDC, &ptSrc, 0, &blend, ULW_ALPHA);
}

/*------------------------------------------------------------------------------
 * 呈现线程:先呈现一帧透明,再等驱动事件。
 * 帧缓冲一拷走就 SetEvent(g_evtFrameDone) 放行下一次提交。
 *----------------------------------------------------------------------------*/
static DWORD WINAPI RenderThreadProc(LPVOID)
{
    OverlayUpload();
    SetEvent(g_evtFrameDone);
    OverlayDraw();

    HANDLE waits[2] = { g_evtDrvToApp, g_evtQuit };
    for (;;) {
        DWORD r = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (r == WAIT_OBJECT_0) {
            OverlayUpload();
            SetEvent(g_evtFrameDone);
            OverlayDraw();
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

    /* 画板(主窗口客户区,扣除底部按钮区)坐标 → 帧缓冲(全屏)坐标,按比例缩放。
     * 缩放只做坐标换算,真正逐像素光栅化仍在驱动 R0 完成。 */
    RECT rc;
    GetClientRect(g_mainWnd, &rc);
    int boardW = rc.right - rc.left;
    int boardH = rc.bottom - rc.top - BTN_STRIP_H;
    if (boardW <= 0) boardW = 1;
    if (boardH <= 0) boardH = 1;
    double scaleX = (double)g_fbWidth  / (double)boardW;
    double scaleY = (double)g_fbHeight / (double)boardH;

    for (ULONG i = 0; i < n; i++) {
        DWMDRAW_STROKE &dst = commit->strokes[i];
        const Stroke &src = g_strokes[i];
        dst.pointCount = (ULONG)src.pts.size();
        if (dst.pointCount > DWMDRAW_MAX_POINTS) dst.pointCount = DWMDRAW_MAX_POINTS;
        for (ULONG j = 0; j < dst.pointCount; j++) {
            dst.points[j].x = BoundCoord((LONG)(src.pts[j].x * scaleX));
            dst.points[j].y = BoundCoord((LONG)(src.pts[j].y * scaleY));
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
        /* 单点：与驱动一致画一个小圆点(客户区坐标,直接预览) */
        Ellipse(hdc, s.pts[0].x - 2, s.pts[0].y - 2, s.pts[0].x + 3, s.pts[0].y + 3);
        return;
    }

    MoveToEx(hdc, s.pts[0].x, s.pts[0].y, nullptr);
    for (size_t i = 1; i < s.pts.size(); i++) {
        LineTo(hdc, s.pts[i].x, s.pts[i].y);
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
        /* 采集画板(客户区)坐标,提交时由驱动按比例缩放到全屏 */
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
    case WM_ERASEBKGND:
        return 1;
    }
    /* 分层窗口 + WS_EX_TRANSPARENT 会跨进程穿透鼠标,这里无需特殊处理。 */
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
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);   /* 默认箭头,避免忙等待光标 */
    wc.lpszClassName = OVERLAY_CLASS;
    RegisterClassW(&wc);

    /* 分层窗口 + WS_EX_TRANSPARENT:鼠标事件跨进程穿透到下层窗口 */
    DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                    WS_EX_LAYERED | WS_EX_TRANSPARENT;

    HWND hwnd = CreateWindowExW(exStyle, OVERLAY_CLASS, L"", WS_POPUP,
                                g_originX, g_originY, g_fbWidth, g_fbHeight,
                                nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return false;

    if (!OverlayInit(hwnd, g_fbWidth, g_fbHeight)) {
        /* OverlayInit 失败时已自行清理 DIB/DC,这里只销毁窗口 */
        DestroyWindow(hwnd);
        return false;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    return true;
}

static void DestroyOverlay()
{
    if (g_overlay.memDC) {
        if (g_overlay.oldBmp) SelectObject(g_overlay.memDC, g_overlay.oldBmp);
        DeleteDC(g_overlay.memDC);
        g_overlay.memDC = nullptr;
    }
    if (g_overlay.dib) {
        DeleteObject(g_overlay.dib);
        g_overlay.dib = nullptr;
    }
    g_overlay.dibBits = nullptr;
    g_overlay.oldBmp  = nullptr;

    if (g_overlay.hwnd) {
        HWND hwnd = g_overlay.hwnd;
        g_overlay.hwnd = nullptr;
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
