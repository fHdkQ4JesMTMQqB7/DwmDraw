# DwmDraw — 驱动在 R0 光栅化绘制 + DirectComposition 呈现

一个「内核驱动 + 用户态程序」示例，**绘制（光栅化）发生在 Ring 0**：

- **驱动 `DwmDrawDrv.sys`**（KMDF non-PnP 控制设备，Ring0）：用**共享帧缓冲(section) + 事件**
  接收笔迹，在**内核里用 Bresenham 直线 + 圆盘笔刷逐像素写入 BGRA8 帧缓冲**——R0 绘制。
- **程序 `DwmDrawApp.exe`**：鼠标采集笔迹，点「确认绘制」通过 IOCTL 把笔迹交给驱动；等驱动
  画完后，用 **DirectComposition + CreateSwapChainForComposition** 把帧缓冲整块上屏。

> **平台约束**：Win10/11 上可见桌面的真实帧缓冲属于显卡驱动和 DWM，非显卡内核驱动
> **没有受支持的 API 把像素直接写到屏幕**。分工：**画线/算像素/写像素 = 驱动 R0；
> 上屏 = 用户态 DWM 呈现**。连呈现也要进内核的唯一正路是写 WDDM 显卡驱动。

---

## 1. 项目结构

```
DwmDraw/
├── DwmDraw.sln                VS 解决方案
├── shared/dwmdraw_shared.h    驱动与应用共用协议（IOCTL/笔迹/帧缓冲）
├── driver/
│   ├── DwmDrawDrv.vcxproj     KMDF 驱动工程
│   ├── driver.c               non-PnP 驱动：R0 光栅化
│   └── DwmDrawDrv.inf         安装 INF
├── app/
│   ├── DwmDrawApp.vcxproj     应用工程
│   └── DwmDrawApp.cpp         画图程序：采集笔迹 + DirectComposition 呈现
└── README.md
```

## 2. 数据流

```
画图程序(鼠标采集笔迹, 点"确认绘制")
   │  DeviceIoControl(COMMIT, 笔迹列表)
   ▼
DwmDrawDrv.sys  ── R0 光栅化（同步）
   │  清空帧缓冲 → 逐条笔迹 Bresenham+圆盘笔刷写像素 → SetEvent(DrvToApp)
   ▼
画图程序 呈现线程(只搬运不画线)
   │  读帧缓冲 → UpdateSubresource 上传 GPU 纹理 → 全屏三角形采样 → Present → DWM 合成
   ▼
桌面最上层显示笔迹
```

- 共享内存 section 只放**帧缓冲**（宽×高 个 BGRA8 像素），按实际分辨率动态创建（P2-9）。
- 笔迹走 `IOCTL_DWMDRAW_COMMIT` 输入缓冲；无工作线程、无"应用->驱动"事件（命令即 IOCTL）。

## 3. 呈现层（DirectComposition + swap chain）

- 窗口：`WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT |
  WS_EX_NOREDIRECTIONBITMAP`（**不设** `WS_EX_LAYERED`、**不调** `SetLayeredWindowAttributes`），
  `WM_NCHITTEST` 返回 `HTTRANSPARENT` 点击穿透。
- swap chain：`CreateSwapChainForComposition` + `DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL` +
  `DXGI_ALPHA_MODE_PREMULTIPLIED`（composition swap chain 才支持逐像素 alpha）。
- 上屏：`UpdateSubresource`(帧缓冲→纹理) → 全屏三角形 pixel shader 采样 → `Present`。

## 4. 编译

打开 `DwmDraw.sln`（Visual Studio 2022 + WDK），选 **x64 / Release**，生成解决方案。
产物在 `build\x64\Release\` 下（`DwmDrawDrv.sys` 与 `DwmDrawApp.exe`）。

- 驱动工程用 `WindowsKernelModeDriver10.0` 工具集（需 WDK）。
- 应用工程用 `v143` 工具集，链接 `d3d11/dxgi/dcomp/d3dcompiler`。

> 也可命令行编译应用：
> `cl /EHsc /std:c++17 DwmDrawApp.cpp /I..\shared /link user32.lib gdi32.lib d3d11.lib dxgi.lib dcomp.lib d3dcompiler.lib`

## 5. 安装 & 运行（测试签名模式）

### 5.1 开启测试签名

**Secure Boot 必须关闭**（否则 `bcdedit /set testsigning on` 报"该值受安全启动策略保护"）：
关 Secure Boot → 管理员运行 → 重启：

```
bcdedit /set testsigning on
```

### 5.2 测试签名

```powershell
New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=DwmDrawTest" `
    -CertStoreLocation Cert:\CurrentUser\My
signtool sign /v /s CurrentUser\My /n "DwmDrawTest" /fd sha256 DwmDrawDrv.sys
```

### 5.3 加载驱动（non-PnP，用 sc）

```
sc.exe create DwmDrawDrv type= kernel binPath= C:\path\DwmDrawDrv.sys
sc.exe start  DwmDrawDrv
```

卸载：

```
sc.exe stop DwmDrawDrv
sc.exe delete DwmDrawDrv
```

### 5.4 运行（需管理员）

```
DwmDrawApp.exe
```

## 6. 常见问题

| 现象 | 处理 |
|------|------|
| 提示「找不到设备」 | 驱动未启动：`sc start DwmDrawDrv`，确认已重启进入测试签名模式 |
| 提示「没有权限打开设备」 | 以管理员身份运行（设备 ACL 限 SYSTEM/Administrators） |
| 驱动加载报 577/签名错误 | 重新测试签名，确认 testsigning 已开启、Secure Boot 已关 |
| 叠加层不显示/全透明 | DWM 合成需开启；确认用 `CreateSwapChainForComposition` 而非 `CreateSwapChainForHwnd` |
| 叠加层挡鼠标 | 已用 `WM_NCHITTEST=HTTRANSPARENT` 穿透 |
| 编译报 `MmSectionObjectType` 未声明 | 已内置声明 `extern POBJECT_TYPE *MmSectionObjectType;` |

## 7. 注意事项

- Ring0 驱动务必在**虚拟机/测试机**里跑，崩溃会蓝屏。
- 帧缓冲为 BGRA8 预乘 alpha：背景 `0x00000000`（透明），笔迹 `0xFFFF0000`（不透明红）。
- 未文档化内核导出 `MmSectionObjectType` 仍导出可用，但仅限测试签名自用，HLK/WHQL 不认。

> 完整修复明细见 `修复报告.md`。
