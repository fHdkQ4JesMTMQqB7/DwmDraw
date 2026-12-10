/*==============================================================================
 * DwmDrawDrv.c — 内核态 non-PnP KMDF 驱动 (DwmDrawDrv.sys)
 *
 * 职责：
 *   1. non-PnP 控制设备（配合 `sc create type= kernel`），设备 ACL 限
 *      SYSTEM/Administrators。
 *   2. IOCTL_DWMDRAW_ATTACH：引用 section + 事件，MmMapViewInSystemSpace 把帧缓冲
 *      section 映射进系统地址空间；记录发起 ATTACH 的文件对象为"所有者"。
 *   3. IOCTL_DWMDRAW_COMMIT / CLEAR：在 Ring 0 用 Bresenham + 圆盘笔刷把笔迹逐像素
 *      光栅化写入帧缓冲，再用事件通知应用呈现。无工作线程，命令同步处理。
 *
 * 关键点（对应代码审查）：
 *   - MmMapViewInSystemSpace（P0-1）；MmSectionObjectType 声明为 POBJECT_TYPE*（P0-2）；
 *   - 协议头用 ULONG（P0-2）；non-PnP 控制设备（P0-4）；
 *   - 内核侧 clamp 计数 + 线段裁剪 + 单次提交步数预算（P1-1/P1-2）；
 *   - EvtFileClose + EvtDriverUnload 兜底清理，只清理所有者自己的连接（P1-3）；
 *   - WDFWAITLOCK 串行化，队列强制 PASSIVE_LEVEL（P1-4）；
 *   - SDDL 限权（P1-6）；动态 section，笔迹走 IOCTL（P2-9）。
 *
 * 目标系统：Windows 10 / 11 x64（测试签名模式）。
 *============================================================================*/
#include <ntddk.h>
#include <wdf.h>
#include <wdmsec.h>     /* SDDL_DEVOBJ_SYS_ALL_ADM_ALL（实体在 wdmsec.lib） */

#include "../shared/dwmdraw_shared.h"

/* MmSectionObjectType 未在 ntddk.h / wdm.h 中声明。按 wdm.h 里其它对象类型的写法
 * 声明为"指向指针的指针"：*MmSectionObjectType 才是 POBJECT_TYPE。 */
extern POBJECT_TYPE *MmSectionObjectType;

/* 单次 COMMIT 最多走的 Bresenham 步数：防止恶意输入长时间占住锁和 CPU。
 * 正常手绘远低于此值（4K 屏上一笔划满屏也只有几千步）。 */
#define DWMDRAW_RASTER_STEP_BUDGET (16UL * 1024UL * 1024UL)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_UNLOAD DwmDrawEvtDriverUnload;
EVT_WDF_FILE_CLOSE DwmDrawEvtFileClose;
EVT_WDF_IO_IN_CALLER_CONTEXT DwmDrawEvtIoInCallerContext;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL DwmDrawEvtIoDeviceControl;

typedef struct _DEVICE_CONTEXT {
    ULONG        *Framebuffer;    /* 帧缓冲的系统地址 */
    PVOID         SectionObject;  /* 引用的 section 对象 */
    PKEVENT       DrvToAppEvent;  /* 驱动 -> 应用 事件 */
    LONG          FbWidth;        /* ATTACH 时固化 */
    LONG          FbHeight;
    WDFFILEOBJECT Owner;          /* 发起 ATTACH 的文件对象；只有它能 COMMIT/CLEAR/DETACH */
    WDFWAITLOCK   Lock;           /* 串行化 attach/detach/commit/clear/close */
    BOOLEAN       Attached;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, DeviceGetContext);

static WDFDEVICE g_ControlDevice = NULL;

/*------------------------------------------------------------------------------
 * R0 光栅化：以 (cx,cy) 为圆心、r 为半径的实心圆盘。
 * 调用方保证 cx/cy 已被裁剪到帧缓冲外扩 r 的范围内，加减 r 不会溢出。
 *----------------------------------------------------------------------------*/
static
VOID
DwmDrawStamp(
    _Inout_ ULONG *fb,
    _In_    LONG   w,
    _In_    LONG   h,
    _In_    LONG   cx,
    _In_    LONG   cy,
    _In_    LONG   r,
    _In_    ULONG  color
    )
{
    LONG r2 = r * r;
    LONG dy, dx;

    for (dy = -r; dy <= r; dy++) {
        LONG y = cy + dy;
        if (y < 0 || y >= h) continue;
        for (dx = -r; dx <= r; dx++) {
            LONG x = cx + dx;
            if (x < 0 || x >= w) continue;
            if (dx * dx + dy * dy <= r2) {
                fb[(SIZE_T)y * w + x] = color;
            }
        }
    }
}

/*------------------------------------------------------------------------------
 * R0 光栅化：Bresenham 直线，沿线用圆盘笔刷加粗。
 * 端点已裁剪到小范围内，差值用 LONG 不会溢出；每走一步消耗一格预算。
 *----------------------------------------------------------------------------*/
static
VOID
DwmDrawLine(
    _Inout_ ULONG *fb,
    _In_    LONG   w,
    _In_    LONG   h,
    _In_    LONG   x0,
    _In_    LONG   y0,
    _In_    LONG   x1,
    _In_    LONG   y1,
    _In_    LONG   thickness,
    _In_    ULONG  color,
    _Inout_ ULONG *budget
    )
{
    LONG dx  = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    LONG sx  = (x0 < x1) ? 1 : -1;
    LONG dy  = -((y1 > y0) ? (y1 - y0) : (y0 - y1));
    LONG sy  = (y0 < y1) ? 1 : -1;
    LONG err = dx + dy;
    LONG x = x0;
    LONG y = y0;

    while (*budget > 0) {
        (*budget)--;
        DwmDrawStamp(fb, w, h, x, y, thickness, color);
        if (x == x1 && y == y1) break;

        LONG e2 = 2 * err;
        if (e2 >= dy) { err += dy; x += sx; }
        if (e2 <= dx) { err += dx; y += sy; }
    }
}

/*------------------------------------------------------------------------------
 * Cohen–Sutherland 线段裁剪：把线段裁到 [xmin,xmax]×[ymin,ymax]，保持线的几何形状
 * （不同于直接把端点夹到边界，后者会在屏幕边缘画出一段原本不存在的沿边线）。
 * 输入坐标已限制在 ±DWMDRAW_COORD_LIMIT 内，乘积最多约 2^42，LONG64 不会溢出。
 *----------------------------------------------------------------------------*/
#define DWMDRAW_CS_LEFT   1u
#define DWMDRAW_CS_RIGHT  2u
#define DWMDRAW_CS_TOP    4u
#define DWMDRAW_CS_BOTTOM 8u

static
ULONG
DwmDrawOutCode(
    _In_ LONG64 x,
    _In_ LONG64 y,
    _In_ LONG64 xmin,
    _In_ LONG64 ymin,
    _In_ LONG64 xmax,
    _In_ LONG64 ymax
    )
{
    ULONG code = 0;
    if (x < xmin)      code |= DWMDRAW_CS_LEFT;
    else if (x > xmax) code |= DWMDRAW_CS_RIGHT;
    if (y < ymin)      code |= DWMDRAW_CS_TOP;
    else if (y > ymax) code |= DWMDRAW_CS_BOTTOM;
    return code;
}

static
LONG64
DwmDrawClamp64(
    _In_ LONG64 v,
    _In_ LONG64 lo,
    _In_ LONG64 hi
    )
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static
BOOLEAN
DwmDrawClipLine(
    _Inout_ LONG64 *x0,
    _Inout_ LONG64 *y0,
    _Inout_ LONG64 *x1,
    _Inout_ LONG64 *y1,
    _In_    LONG64  xmin,
    _In_    LONG64  ymin,
    _In_    LONG64  xmax,
    _In_    LONG64  ymax
    )
{
    ULONG c0 = DwmDrawOutCode(*x0, *y0, xmin, ymin, xmax, ymax);
    ULONG c1 = DwmDrawOutCode(*x1, *y1, xmin, ymin, xmax, ymax);
    int iter;

    for (iter = 0; iter < 8; iter++) {
        ULONG  c;
        LONG64 x, y, dx, dy;

        if ((c0 | c1) == 0) return TRUE;      /* 完全在内 */
        if ((c0 & c1) != 0) return FALSE;     /* 完全在同一侧外，丢弃 */

        /* 被裁的那一维两端必然不同侧，对应差值不为 0，不会除零 */
        c  = c0 ? c0 : c1;
        dx = *x1 - *x0;
        dy = *y1 - *y0;
        if (c & DWMDRAW_CS_BOTTOM) {
            y = ymax; x = *x0 + dx * (ymax - *y0) / dy;
        } else if (c & DWMDRAW_CS_TOP) {
            y = ymin; x = *x0 + dx * (ymin - *y0) / dy;
        } else if (c & DWMDRAW_CS_RIGHT) {
            x = xmax; y = *y0 + dy * (xmax - *x0) / dx;
        } else {
            x = xmin; y = *y0 + dy * (xmin - *x0) / dx;
        }

        if (c == c0) {
            *x0 = x; *y0 = y;
            c0 = DwmDrawOutCode(*x0, *y0, xmin, ymin, xmax, ymax);
        } else {
            *x1 = x; *y1 = y;
            c1 = DwmDrawOutCode(*x1, *y1, xmin, ymin, xmax, ymax);
        }
    }

    /* 整数除法截断可能留下亚像素偏差：此时端点已贴着边界，收进矩形即可 */
    *x0 = DwmDrawClamp64(*x0, xmin, xmax);
    *y0 = DwmDrawClamp64(*y0, ymin, ymax);
    *x1 = DwmDrawClamp64(*x1, xmin, xmax);
    *y1 = DwmDrawClamp64(*y1, ymin, ymax);
    return TRUE;
}

static
BOOLEAN
DwmDrawPointSane(
    _In_ const DWMDRAW_POINT *p
    )
{
    return p->x >= -DWMDRAW_COORD_LIMIT && p->x <= DWMDRAW_COORD_LIMIT &&
           p->y >= -DWMDRAW_COORD_LIMIT && p->y <= DWMDRAW_COORD_LIMIT;
}

/*------------------------------------------------------------------------------
 * R0 光栅化：把 COMMIT 里的笔迹逐像素写入帧缓冲。
 * commit 位于 METHOD_BUFFERED 的系统缓冲区（内核拷贝），用户态无法在处理期间改写。
 *----------------------------------------------------------------------------*/
static
VOID
DwmDrawRasterize(
    _Inout_ ULONG *fb,
    _In_    LONG   w,
    _In_    LONG   h,
    _In_    const DWMDRAW_COMMIT_IN *commit
    )
{
    const LONG   r    = DWMDRAW_STROKE_THICKNESS;
    const LONG64 xmin = -r;
    const LONG64 ymin = -r;
    const LONG64 xmax = (LONG64)w - 1 + r;
    const LONG64 ymax = (LONG64)h - 1 + r;
    ULONG budget = DWMDRAW_RASTER_STEP_BUDGET;
    ULONG n = commit->strokeCount;
    ULONG i, j;

    if (n > DWMDRAW_MAX_STROKES) n = DWMDRAW_MAX_STROKES;

    RtlZeroMemory(fb, (SIZE_T)w * (SIZE_T)h * sizeof(ULONG));

    for (i = 0; i < n && budget > 0; i++) {
        const DWMDRAW_STROKE *s = &commit->strokes[i];
        ULONG count = s->pointCount;
        if (count > DWMDRAW_MAX_POINTS) count = DWMDRAW_MAX_POINTS;

        if (count == 1) {
            const DWMDRAW_POINT *p = &s->points[0];
            if (DwmDrawPointSane(p) &&
                p->x >= xmin && p->x <= xmax && p->y >= ymin && p->y <= ymax) {
                DwmDrawStamp(fb, w, h, p->x, p->y, r, DWMDRAW_COLOR_STROKE);
                budget--;
            }
            continue;
        }

        for (j = 1; j < count && budget > 0; j++) {
            const DWMDRAW_POINT *a = &s->points[j - 1];
            const DWMDRAW_POINT *b = &s->points[j];
            LONG64 x0, y0, x1, y1;

            if (!DwmDrawPointSane(a) || !DwmDrawPointSane(b)) continue;

            x0 = a->x; y0 = a->y;
            x1 = b->x; y1 = b->y;
            if (!DwmDrawClipLine(&x0, &y0, &x1, &y1, xmin, ymin, xmax, ymax)) continue;

            DwmDrawLine(fb, w, h, (LONG)x0, (LONG)y0, (LONG)x1, (LONG)y1,
                        r, DWMDRAW_COLOR_STROKE, &budget);
        }
    }
}

/*------------------------------------------------------------------------------
 * IOCTL_DWMDRAW_ATTACH（在调用者进程上下文执行，已持有锁）
 *----------------------------------------------------------------------------*/
static
NTSTATUS
DwmDrawAttach(
    _In_ PDEVICE_CONTEXT ctx,
    _In_ WDFFILEOBJECT   File,
    _In_ PVOID           Buffer,
    _In_ ULONG           Length
    )
{
    NTSTATUS status;
    DWMDRAW_ATTACH_IN in;
    PVOID   sectionObj = NULL;
    PKEVENT evt        = NULL;
    PVOID   mapping    = NULL;
    SIZE_T  viewSize   = 0;
    SIZE_T  required;

    if (Buffer == NULL || Length < sizeof(in)) return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(&in, Buffer, sizeof(in));

    /* 已被（其它实例）占用：返回 BUSY，用户态对应 ERROR_BUSY */
    if (ctx->Attached) return STATUS_DEVICE_BUSY;

    if (in.Width < 1 || in.Width > DWMDRAW_MAX_DIMENSION ||
        in.Height < 1 || in.Height > DWMDRAW_MAX_DIMENSION) {
        return STATUS_INVALID_PARAMETER;
    }
    required = (SIZE_T)in.Width * (SIZE_T)in.Height * sizeof(ULONG);

    status = ObReferenceObjectByHandle(in.SectionHandle,
                                       SECTION_MAP_READ | SECTION_MAP_WRITE,
                                       *MmSectionObjectType, UserMode, &sectionObj, NULL);
    if (!NT_SUCCESS(status)) goto fail;

    status = ObReferenceObjectByHandle(in.DrvToAppEvent,
                                       EVENT_MODIFY_STATE | SYNCHRONIZE,
                                       *ExEventObjectType, UserMode, (PVOID *)&evt, NULL);
    if (!NT_SUCCESS(status)) goto fail;

    status = MmMapViewInSystemSpace(sectionObj, &mapping, &viewSize);
    if (!NT_SUCCESS(status)) goto fail;
    if (viewSize < required) {
        status = STATUS_BUFFER_TOO_SMALL;
        goto fail;
    }

    ctx->Framebuffer   = (ULONG *)mapping;
    ctx->SectionObject = sectionObj;
    ctx->DrvToAppEvent = evt;
    ctx->FbWidth       = in.Width;
    ctx->FbHeight      = in.Height;
    ctx->Owner         = File;
    ctx->Attached      = TRUE;
    return STATUS_SUCCESS;

fail:
    if (mapping)    MmUnmapViewInSystemSpace(mapping);
    if (sectionObj) ObDereferenceObject(sectionObj);
    if (evt)        ObDereferenceObject(evt);
    return status;
}

/*------------------------------------------------------------------------------
 * 释放连接（已持有锁；幂等）。
 * File == NULL 表示强制释放（驱动卸载）；否则只有所有者能释放。
 *----------------------------------------------------------------------------*/
static
NTSTATUS
DwmDrawDetach(
    _In_     PDEVICE_CONTEXT ctx,
    _In_opt_ WDFFILEOBJECT   File
    )
{
    if (!ctx->Attached) return STATUS_SUCCESS;
    if (File != NULL && File != ctx->Owner) return STATUS_ACCESS_DENIED;

    if (ctx->Framebuffer) {
        MmUnmapViewInSystemSpace(ctx->Framebuffer);
        ctx->Framebuffer = NULL;
    }
    if (ctx->SectionObject) {
        ObDereferenceObject(ctx->SectionObject);
        ctx->SectionObject = NULL;
    }
    if (ctx->DrvToAppEvent) {
        ObDereferenceObject(ctx->DrvToAppEvent);
        ctx->DrvToAppEvent = NULL;
    }
    ctx->Owner    = NULL;
    ctx->Attached = FALSE;
    return STATUS_SUCCESS;
}

/*------------------------------------------------------------------------------
 * In-caller-context 回调：ATTACH/DETACH 需在调用者上下文做句柄引用，其它请求交回
 * 默认队列。
 *----------------------------------------------------------------------------*/
VOID
DwmDrawEvtIoInCallerContext(
    _In_ WDFDEVICE  Device,
    _In_ WDFREQUEST Request
    )
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(Device);
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status;

    if (sp->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
        ULONG ioctl = sp->Parameters.DeviceIoControl.IoControlCode;

        if (ioctl == IOCTL_DWMDRAW_ATTACH || ioctl == IOCTL_DWMDRAW_DETACH) {
            WDFFILEOBJECT file = WdfRequestGetFileObject(Request);

            WdfWaitLockAcquire(ctx->Lock, NULL);
            if (ioctl == IOCTL_DWMDRAW_ATTACH) {
                status = DwmDrawAttach(ctx, file,
                                       irp->AssociatedIrp.SystemBuffer,
                                       sp->Parameters.DeviceIoControl.InputBufferLength);
            } else {
                status = DwmDrawDetach(ctx, file);
            }
            WdfWaitLockRelease(ctx->Lock);
            WdfRequestComplete(Request, status);
            return;
        }
    }

    status = WdfDeviceEnqueueRequest(Device, Request);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
    }
}

/*------------------------------------------------------------------------------
 * 默认队列的 EvtIoDeviceControl：处理 COMMIT / CLEAR（同步光栅化）。
 * 队列 ExecutionLevel = Passive：等锁和访问可分页的帧缓冲映射都要求 PASSIVE_LEVEL。
 *----------------------------------------------------------------------------*/
VOID
DwmDrawEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
    )
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(WdfIoQueueGetDevice(Queue));
    WDFFILEOBJECT file = WdfRequestGetFileObject(Request);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    WdfWaitLockAcquire(ctx->Lock, NULL);

    switch (IoControlCode) {
    case IOCTL_DWMDRAW_COMMIT: {
        PVOID buf = NULL;
        size_t len = 0;

        if (!ctx->Attached)     { status = STATUS_INVALID_DEVICE_STATE; break; }
        if (file != ctx->Owner) { status = STATUS_ACCESS_DENIED; break; }

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(DWMDRAW_COMMIT_IN), &buf, &len);
        if (!NT_SUCCESS(status) || len < sizeof(DWMDRAW_COMMIT_IN)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DwmDrawRasterize(ctx->Framebuffer, ctx->FbWidth, ctx->FbHeight,
                         (const DWMDRAW_COMMIT_IN *)buf);
        KeSetEvent(ctx->DrvToAppEvent, IO_NO_INCREMENT, FALSE);
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_DWMDRAW_CLEAR:
        if (!ctx->Attached)     { status = STATUS_INVALID_DEVICE_STATE; break; }
        if (file != ctx->Owner) { status = STATUS_ACCESS_DENIED; break; }

        RtlZeroMemory(ctx->Framebuffer,
                      (SIZE_T)ctx->FbWidth * (SIZE_T)ctx->FbHeight * sizeof(ULONG));
        KeSetEvent(ctx->DrvToAppEvent, IO_NO_INCREMENT, FALSE);
        status = STATUS_SUCCESS;
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfWaitLockRelease(ctx->Lock);
    WdfRequestComplete(Request, status);
}

/*------------------------------------------------------------------------------
 * 文件对象关闭：应用退出/崩溃时由系统关闭句柄触发清理（P1-3）。
 * 只清理"这个句柄自己建立的"连接，其它句柄（如被拒绝的第二个实例）关闭时不影响所有者。
 *----------------------------------------------------------------------------*/
VOID
DwmDrawEvtFileClose(
    _In_ WDFFILEOBJECT FileObject
    )
{
    PDEVICE_CONTEXT ctx = DeviceGetContext(WdfFileObjectGetDevice(FileObject));

    WdfWaitLockAcquire(ctx->Lock, NULL);
    (VOID)DwmDrawDetach(ctx, FileObject);   /* 非所有者返回 ACCESS_DENIED，忽略即可 */
    WdfWaitLockRelease(ctx->Lock);
}

/*------------------------------------------------------------------------------
 * 驱动卸载：兜底清理（P1-3）
 *----------------------------------------------------------------------------*/
VOID
DwmDrawEvtDriverUnload(
    _In_ WDFDRIVER Driver
    )
{
    UNREFERENCED_PARAMETER(Driver);

    if (g_ControlDevice != NULL) {
        PDEVICE_CONTEXT ctx = DeviceGetContext(g_ControlDevice);
        if (ctx != NULL && ctx->Attached) {
            (VOID)DwmDrawDetach(ctx, NULL);  /* 卸载阶段无新 IRP，不加锁，强制释放 */
        }
        g_ControlDevice = NULL;
    }
}

/*------------------------------------------------------------------------------
 * DriverEntry：non-PnP 控制设备（P0-4）
 *----------------------------------------------------------------------------*/
NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG     config;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES queueAttrs;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_IO_QUEUE_CONFIG   queueConfig;
    WDFDRIVER       driver;
    WDFQUEUE        queue;
    WDFDEVICE       controlDevice = NULL;
    PWDFDEVICE_INIT init;
    PDEVICE_CONTEXT ctx;
    NTSTATUS        status;
    DECLARE_CONST_UNICODE_STRING(ntDevName, DWMDRAW_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(symlinkName, DWMDRAW_SYMLINK_NAME);

    WDF_DRIVER_CONFIG_INIT(&config, WDF_NO_EVENT_CALLBACK);
    config.DriverInitFlags |= WdfDriverInitNonPnpDriver;
    config.EvtDriverUnload = DwmDrawEvtDriverUnload;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    status = WdfDriverCreate(DriverObject, RegistryPath, &attrs, &config, &driver);
    if (!NT_SUCCESS(status)) return status;

    /* 设备 ACL：仅 SYSTEM / Administrators（P1-6） */
    init = WdfControlDeviceInitAllocate(driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (init == NULL) return STATUS_INSUFFICIENT_RESOURCES;

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoInCallerContextCallback(init, DwmDrawEvtIoInCallerContext);

    status = WdfDeviceInitAssignName(init, &ntDevName);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(init);
        return status;
    }

    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, WDF_NO_EVENT_CALLBACK, DwmDrawEvtFileClose,
                               WDF_NO_EVENT_CALLBACK);
    WdfDeviceInitSetFileObjectConfig(init, &fileConfig, WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&init, &attrs, &controlDevice);
    if (!NT_SUCCESS(status)) {
        /* 控制设备：WdfDeviceCreate 失败时由驱动负责释放 init */
        WdfDeviceInitFree(init);
        return status;
    }

    /* 先建锁再建队列，保证任何回调拿到的锁都已有效 */
    ctx = DeviceGetContext(controlDevice);
    ctx->Attached = FALSE;
    ctx->Owner    = NULL;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = controlDevice;
    status = WdfWaitLockCreate(&lockAttrs, &ctx->Lock);
    if (!NT_SUCCESS(status)) goto failDevice;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = DwmDrawEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttrs);
    queueAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(controlDevice, &queueConfig, &queueAttrs, &queue);
    if (!NT_SUCCESS(status)) goto failDevice;

    status = WdfDeviceCreateSymbolicLink(controlDevice, &symlinkName);
    if (!NT_SUCCESS(status)) goto failDevice;

    WdfControlFinishInitializing(controlDevice);

    g_ControlDevice = controlDevice;
    return STATUS_SUCCESS;

failDevice:
    WdfObjectDelete(controlDevice);
    return status;
}
