/*==============================================================================
 * dwmdraw_shared.h — 内核驱动(DwmDrawDrv.sys) 与 应用(DwmDrawApp.exe) 共享的
 * 协议定义。
 *
 * 设计（P2-9 动态 section）：
 *   - 共享内存 section 只放帧缓冲（宽*高 个 BGRA8 像素），尺寸按实际分辨率动态决定，
 *     无固定上限、无常驻超大映射；
 *   - 笔迹通过 IOCTL_DWMDRAW_COMMIT 的输入缓冲提交，不在共享内存里。
 *
 * 跨界结构体一律使用内核可识别的固定宽度类型(LONG/ULONG)，不用 Win32 类型。
 * 此头文件不包含任何系统头，由包含方先引入 windows.h(用户态) 或 ntddk.h/wdm.h(内核态)。
 *============================================================================*/
#pragma once

/* ---------------- 容量限制 ---------------- */
#define DWMDRAW_MAX_STROKES   64      /* 单次提交最多笔迹条数 */
#define DWMDRAW_MAX_POINTS    2048    /* 单条笔迹最多点数 */
#define DWMDRAW_MAX_DIMENSION 16384   /* 宽/高的 sanity 上限（仅防御，非真实限制） */
#define DWMDRAW_COORD_LIMIT   (1L << 20) /* 点坐标绝对值上限：超出视为非法输入，驱动整段丢弃 */

/* ---------------- 绘制参数（驱动 R0 光栅化时使用） ---------------- */
#define DWMDRAW_STROKE_THICKNESS 2           /* 笔迹半径(像素) */
#define DWMDRAW_COLOR_BG         0x00000000u /* 透明背景   (BGRA8: A=0) */
#define DWMDRAW_COLOR_STROKE     0xFFFF0000u /* 不透明红   (BGRA8: A=255,R=255) */

/* ---------------- 设备名 / 符号链接 ---------------- */
#define DWMDRAW_DEVICE_NAME  L"\\Device\\DwmDrawDrv"
#define DWMDRAW_SYMLINK_NAME L"\\DosDevices\\DwmDrawDrv"
#define DWMDRAW_WIN32_NAME   L"\\\\.\\DwmDrawDrv"

/* ---------------- IOCTL ---------------- */
#define DWMDRAW_DEVICE_TYPE   FILE_DEVICE_UNKNOWN
#define IOCTL_DWMDRAW_ATTACH  CTL_CODE(DWMDRAW_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_DWMDRAW_DETACH  CTL_CODE(DWMDRAW_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_DWMDRAW_COMMIT  CTL_CODE(DWMDRAW_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_DWMDRAW_CLEAR   CTL_CODE(DWMDRAW_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

#pragma pack(push, 8)

/* 屏幕坐标点 */
typedef struct _DWMDRAW_POINT {
    LONG x;
    LONG y;
} DWMDRAW_POINT;

/* 一条笔迹：由若干点连成的折线（帧缓冲坐标，应用提交前已换算好） */
typedef struct _DWMDRAW_STROKE {
    ULONG         pointCount;
    DWMDRAW_POINT points[DWMDRAW_MAX_POINTS];
} DWMDRAW_STROKE;

/* IOCTL_DWMDRAW_COMMIT 的输入：待光栅化的笔迹列表 */
typedef struct _DWMDRAW_COMMIT_IN {
    ULONG         strokeCount;
    DWMDRAW_STROKE strokes[DWMDRAW_MAX_STROKES];
} DWMDRAW_COMMIT_IN;

/* IOCTL_DWMDRAW_ATTACH 的输入：section + 事件句柄 + 帧缓冲尺寸 */
typedef struct _DWMDRAW_ATTACH_IN {
    HANDLE SectionHandle;   /* CreateFileMapping 得到的 section 句柄（仅帧缓冲） */
    HANDLE DrvToAppEvent;   /* 驱动 -> 应用 事件（帧缓冲就绪） */
    LONG   Width;           /* 帧缓冲宽(像素) */
    LONG   Height;          /* 帧缓冲高(像素) */
} DWMDRAW_ATTACH_IN;

#pragma pack(pop)
