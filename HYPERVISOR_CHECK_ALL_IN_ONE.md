# 检查系统 Ring -1 是否被占用（hypervisor 检测操作手册）

> 目的：判断一台 Windows 机器当前是否运行在 hypervisor 之上，尤其是本外挂样本（`inner_client_new.dll` 内嵌的
> hvloader）这种**隐身、自研**的 hypervisor。
> 配套程序 `hvcheck.c` 的完整源码见文末附录，本文件可单独使用。样本背景见 `UNPACKING_REPORT.md` 4.4.8 / 4.4.9。

---

## 0. 先读：原则与风险

1. **只在专用测试机上做**，不要用日常机器或有重要数据的机器。
   - 外挂会通过带漏洞的签名驱动（NeacSafe，CVE-2025-45737）进入内核，有蓝屏、留下后门的风险。
   - 如果机器上装着游戏账号，外挂运行可能导致封号。
2. **只看对比，不看单次结果**。每项检查都做两轮：
   - **A 轮（基线）**：重启后，不运行外挂。
   - **B 轮（对照）**：运行外挂、确认外挂功能已生效后。
   两轮结果有明显差异，才是有效证据。
3. **结论只能是单向的**：查出异常可以作为有力佐证；查不出异常**不能**证明没有 hypervisor，
   因为隐身 hypervisor 可以伪造 CPUID，也可以修正计时。
4. 本样本是运行时加载的。按静态分析的结论，没有发现开机自启的迹象，所以**重启后不运行外挂**的状态可以当作干净基线。
   这一点仍需要实测确认，见第 5 节。

---

## 1. 系统自检（看有没有"正规" hypervisor）

用管理员权限打开 PowerShell：

```powershell
# 1) 系统是否报告存在 hypervisor
(Get-CimInstance Win32_ComputerSystem).HypervisorPresent
#    True = 有 hypervisor

# 2) VBS / HVCI 状态
Get-CimInstance -Namespace root\Microsoft\Windows\DeviceGuard -ClassName Win32_DeviceGuard |
  Select-Object VirtualizationBasedSecurityStatus, SecurityServicesRunning
#    VirtualizationBasedSecurityStatus: 0=未启用 1=已启用未运行 2=正在运行
#    SecurityServicesRunning: 1=Credential Guard 2=HVCI(内存完整性)

# 3) 启动时是否加载 Hyper-V
bcdedit /enum "{current}" | findstr /i hypervisorlaunchtype
#    Auto = 加载；Off = 不加载；没有这一行 = 默认（取决于功能是否安装）
```

补充手段：
- `systeminfo` 输出的最后几行如果是 "A hypervisor has been detected. Features required for Hyper-V will not be displayed."，说明有 hypervisor。
- `msinfo32` →"系统摘要"→"基于虚拟化的安全"。
- Sysinternals `coreinfo -v`：查看 hypervisor 标志，以及 VMX/SVM、EPT/NPT 的支持情况。

**怎么判读**：如果 VBS 正在运行（状态为 2）或 `hypervisorlaunchtype=Auto`，说明 Ring -1 已被 **Hyper-V 合法占用**。
这时后面所有的计时检测都会显示"有 hypervisor"，区分不出外挂，必须先做第 2 节。

---

## 2. 关闭 VBS / Hyper-V（让基线变干净）

> 测试完记得恢复（见本节末尾）。

1. Windows 安全中心 → 设备安全性 → 内核隔离 → **关闭"内存完整性"**。
2. 管理员命令行执行：
   ```cmd
   bcdedit /set hypervisorlaunchtype off
   ```
3. 如果装了以下功能，先在"启用或关闭 Windows 功能"里取消勾选：Hyper-V、虚拟机平台、Windows 虚拟机监控程序平台、
   Windows 沙盒。另外，WSL2 和 Docker Desktop 也会依赖 Hyper-V。
4. 重启后再跑一遍第 1 节，要看到 `HypervisorPresent = False`、`VirtualizationBasedSecurityStatus = 0`。
   如果组策略或 UEFI 锁强制开启了 VBS，单关开关可能不生效。

**顺带观察**：在**开着 VBS** 的状态下运行一次外挂，记录它是否报错、是否能正常使用。
- 正常情况下，Hyper-V 在场时第三方 hypervisor 拿不到 VMX，应该会失败。
- 如果开着 VBS 外挂仍然能用，这本身就很不寻常，值得重点记录。
- 另外，Windows 的"易受攻击驱动程序阻止列表"可能会拦截它投放的 NeacSafe 驱动，也请记下是否出现拦截提示。

**恢复**：
```cmd
bcdedit /set hypervisorlaunchtype auto
```
然后重新打开内存完整性并重启。

---

## 3. 用 `hvcheck` 做 CPU 层检测

### 3.1 编译

在 Windows 上打开 "x64 Native Tools Command Prompt for VS"：
```cmd
cl /O2 hvcheck.c
```

### 3.2 运行

```cmd
hvcheck.exe                 :: CPUID 信息 + 三种计时，安全
hvcheck.exe --hypercall     :: 额外做 vmcall/vmmcall 测试，仅限测试机
```

每轮建议运行 3~5 次，记录**中位数**。测的时候关掉其他高负载程序，笔记本要插上电源，并切到"高性能"电源模式。

### 3.3 输出含义

| 项目 | 测的是什么 | 无 hypervisor 时的大致情况 | 有 hypervisor 时的表现 |
|------|-----------|----------------------|--------------------|
| hypervisor 位 / 厂商串 | CPUID 自报 | 0 / 无意义 | 正规 HV 会报 1 和厂商串（如 `Microsoft Hv`）；**隐身 HV 会伪装成 0** |
| 计时 1（rdtsc） | 单次 CPUID 耗时（TSC 周期） | 一般一两百个周期 | 通常上千个周期（每次 CPUID 都会触发 VM-exit） |
| 计时 2（QPC） | 平均每次 CPUID 的纳秒数 | 几十纳秒量级 | 明显变大（通常数倍） |
| 计时 3（计数器线程） | 用另一个核心上的计数器测 CPUID，和基线比 | 比值较小 | 比值明显变大；hypervisor 改 TSC 也骗不过它 |
| 超调用测试 | 用户态执行 vmcall/vmmcall | `#UD`（0xC000001D） | Hyper-V 下也是 `#UD`；**没出现 `#UD`** 就说明有非微软的 hypervisor 接管了超调用 |

> 上表里的数字只是常见量级，不同 CPU 差别很大。**以本机 A 轮的结果为准**，B 轮和 A 轮对比。

### 3.4 关于 `--hypercall` 的风险

- 程序把 `rcx` 设成 0。这不是外挂使用的会话 key，外挂的 hypervisor 收到错误 key 会怎么处理，静态分析看不出来。
  最坏情况可能导致目标进程崩溃，甚至系统异常。
- 所以：先跑不带参数的版本，最后再跑 `--hypercall`，并且只在测试机上跑。

---

## 4. GitHub 现成工具（作为交叉验证）

| 工具 | 适用度 | 说明 |
|------|-------|------|
| [can1357/hvdetecc](https://github.com/can1357/hvdetecc) | ★★★ | 专门针对 VMX/SVM hypervisor 的实现缺陷：多时间源计时、PMC、MSR、中断、TLB 等，和本场景最对口 |
| [NotRequiem/VMAware](https://github.com/NotRequiem/VMAware) | ★★ | 约 90 种技术加打分。重点看它的 CPU 和计时类检查，注册表、文件类的检查对本场景没用 |
| [TheDuchy/rdtsc-cpuid-vm-check](https://github.com/TheDuchy/rdtsc-cpuid-vm-check) | ★★ | 只有 CPUID 计时，代码短，适合做第二个基线 |
| [ayoubfaouzi/al-khaser](https://github.com/ayoubfaouzi/al-khaser) | ★ | 综合工具，只看 CPU 和计时部分。注意：开着 VBS 时 CPUID 计时必然误报（见该仓库 PR #302） |
| [a0rtega/pafish](https://github.com/a0rtega/pafish) | ★ | 已归档，阈值固定（超过 1000 周期就判定），比较粗糙 |

> 这类工具大多是为"检测是否在 VMware/VirtualBox 里"设计的，对隐身 hypervisor 只有 CPU 层的检查有效。
> 另外，也有专门研究怎么绕过这些检测的项目（如 Hypervisor-Phantom），所以工具报"干净"不代表一定干净。

---

## 5. 推荐操作顺序

1. 第 1 节：记录系统现状。
2. 第 2 节：关闭 VBS/Hyper-V，重启，确认已经关干净。
3. **A 轮**：不运行外挂，`hvcheck.exe` 跑 3~5 次，加跑 hvdetecc 或 VMAware，保存输出。
4. 重启一次，再跑一遍 A 轮，确认结果稳定。这一步同时可以验证外挂**没有开机自启**。
5. **B 轮**：运行外挂，确认它的功能已经生效，再跑一遍相同的检测，最后跑 `hvcheck.exe --hypercall`。
6. 退出外挂，**不重启**，再测一次，看 hypervisor 是否仍然驻留。然后重启再测一次，确认恢复干净。
7. 可选：开着 VBS 运行外挂，观察它能不能用（见第 2 节"顺带观察"）。
8. 恢复 VBS 设置。

---

## 6. 结果判读

| 现象 | 结论 |
|------|------|
| B 轮计时 1/2/3 都比 A 轮明显升高，hypervisor 位仍然是 0 | **强烈提示**外挂启动了隐身 hypervisor（Ring -1 被占用，并且在隐藏自己） |
| B 轮 hypervisor 位变成 1，且厂商串不是 `Microsoft Hv` | 有非微软的 hypervisor，而且没有刻意隐藏 |
| B 轮 `--hypercall` 没出现 `#UD` | **基本可以确认**有非微软的 hypervisor 接管了超调用，和静态分析的协议（`vmcall`/`vmmcall` + key）吻合 |
| 只有计时 1 升高，计时 3 没变 | 可能只是 TSC 噪声或者省电降频，证据不足 |
| A、B 两轮没有差别 | 外挂可能没成功进入 Ring -1，或者隐藏做得很好，**不能下结论** |
| 退出外挂后异常还在，重启后才消失 | hypervisor 在外挂退出后**仍然驻留**，直到重启 |
| 重启后、未运行外挂时就有异常 | 需要排查是否有开机持久化，或者别的 hypervisor（BIOS 里的虚拟化功能、其他软件） |

> 这些检测**无法**判断"独占"和"嵌套 VT"。要回答这两个问题，需要找到 VMM 本体并分析它的 VM-exit 处理，
> 也就是静态路线 B1；或者做内核级的动态调试。

---

## 7. 记录模板

```
机器：CPU 型号 ______   Windows 版本 ______   BIOS 中 VT-x/SVM：开/关
VBS 状态：A 轮 ___  B 轮 ___

            | hv 位 | 厂商串 | 计时1 中位 | 计时2 ns | 计时3 比值 | hypercall
A 轮 #1     |       |        |            |          |            |  —
A 轮 #2     |       |        |            |          |            |  —
B 轮 #1     |       |        |            |          |            |
退出外挂未重启 |     |        |            |          |            |
重启后      |       |        |            |          |            |  —

外挂在 VBS 开启时能否运行：____   是否出现驱动拦截提示：____
其他工具（hvdetecc / VMAware）结论：____
```

把填好的结果发回来，我可以和静态分析的结论对照，再判断下一步怎么做。

---

## 附录：`hvcheck.c` 完整源码

> 把下面代码保存为 `hvcheck.c`，在 "x64 Native Tools Command Prompt for VS" 中执行 `cl /O2 hvcheck.c` 编译。
> 注意：本程序未在 Windows 上实际编译测试过。

```c
// hvcheck.c - 用户态检测当前系统是否运行在 hypervisor 之上
// 编译（VS 开发者命令行，x64）：cl /O2 hvcheck.c
// 用法：hvcheck.exe              只做 CPUID 信息 + 计时检测（安全）
//       hvcheck.exe --hypercall  额外执行 vmcall/vmmcall 的 #UD 测试（仅限测试机，见说明文档）
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAMPLES 20000
#define QPC_LOOPS 200000

static volatile LONG64 counter;
static volatile LONG stopFlag;

static int cmpU64(const void *a, const void *b) {
  unsigned long long x = *(const unsigned long long *)a;
  unsigned long long y = *(const unsigned long long *)b;
  return x < y ? -1 : (x > y ? 1 : 0);
}

static void printable(char *s, int n) {
  for (int i = 0; i < n; i++) {
    if (s[i] && (s[i] < 0x20 || s[i] > 0x7e)) s[i] = '?';
  }
}

// 打印 CPU 厂商、hypervisor 位、hypervisor 厂商串；返回是否为 AMD
static int cpuidInfo(void) {
  int r[4];
  char vendor[13] = {0};
  char hvVendor[13] = {0};

  __cpuid(r, 0);
  memcpy(vendor, &r[1], 4);
  memcpy(vendor + 4, &r[3], 4);
  memcpy(vendor + 8, &r[2], 4);

  __cpuid(r, 1);
  int hvBit = (r[2] >> 31) & 1;

  __cpuid(r, 0x40000000);
  memcpy(hvVendor, &r[1], 4);
  memcpy(hvVendor + 4, &r[2], 4);
  memcpy(hvVendor + 8, &r[3], 4);
  printable(hvVendor, 12);

  printf("[CPUID]\n");
  printf("  CPU 厂商            : %s\n", vendor);
  printf("  hypervisor 位(1.ECX[31]) : %d\n", hvBit);
  printf("  0x40000000 厂商串   : \"%s\"  (仅当 hypervisor 位=1 时有意义)\n", hvVendor);
  return strcmp(vendor, "AuthenticAMD") == 0;
}

// 方法 1：rdtsc 测 CPUID 耗时，并以 lfence 作为不会触发 VM-exit 的基线
static void rdtscTest(void) {
  static unsigned long long cpuidT[SAMPLES];
  static unsigned long long baseT[SAMPLES];
  int r[4];

  for (int i = 0; i < SAMPLES; i++) {
    unsigned long long t0 = __rdtsc();
    __cpuid(r, 0);
    cpuidT[i] = __rdtsc() - t0;

    t0 = __rdtsc();
    _mm_lfence();
    baseT[i] = __rdtsc() - t0;
  }
  qsort(cpuidT, SAMPLES, sizeof(cpuidT[0]), cmpU64);
  qsort(baseT, SAMPLES, sizeof(baseT[0]), cmpU64);

  printf("[计时 1：rdtsc，单位 TSC 周期，%d 次采样]\n", SAMPLES);
  printf("  CPUID  : 最小 %llu  中位 %llu  P90 %llu\n",
         cpuidT[0], cpuidT[SAMPLES / 2], cpuidT[SAMPLES * 9 / 10]);
  printf("  基线   : 最小 %llu  中位 %llu\n", baseT[0], baseT[SAMPLES / 2]);
  printf("  比值(CPUID中位/基线中位) : %.1f\n",
         baseT[SAMPLES / 2] ? (double)cpuidT[SAMPLES / 2] / baseT[SAMPLES / 2] : 0.0);
}

// 方法 2：QueryPerformanceCounter 测平均每次 CPUID 的纳秒数
static void qpcTest(void) {
  LARGE_INTEGER freq, a, b;
  int r[4];

  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&a);
  for (int i = 0; i < QPC_LOOPS; i++) __cpuid(r, 0);
  QueryPerformanceCounter(&b);

  double ns = (double)(b.QuadPart - a.QuadPart) * 1e9 / freq.QuadPart / QPC_LOOPS;
  printf("[计时 2：QPC]\n  平均每次 CPUID : %.1f ns\n", ns);
}

static DWORD WINAPI counterThread(LPVOID affinity) {
  SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)affinity);
  while (!stopFlag) counter++;
  return 0;
}

// 方法 3：另一个核心上的自增计数器作为独立时间源（hypervisor 改 TSC 偏移也骗不过它）
static void counterTest(void) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  if (si.dwNumberOfProcessors < 2) {
    printf("[计时 3：计数器线程] 跳过（只有 1 个逻辑处理器）\n");
    return;
  }

  HANDLE th = CreateThread(NULL, 0, counterThread, (LPVOID)(DWORD_PTR)2, 0, NULL);
  Sleep(200);
  int r[4];

  LONG64 c0 = counter;
  for (int i = 0; i < QPC_LOOPS; i++) __cpuid(r, 0);
  LONG64 cpuidTicks = counter - c0;

  volatile int sink = 0;
  c0 = counter;
  for (int i = 0; i < QPC_LOOPS; i++) {
    _mm_lfence();
    sink++;
  }
  LONG64 baseTicks = counter - c0;

  stopFlag = 1;
  WaitForSingleObject(th, INFINITE);
  CloseHandle(th);

  printf("[计时 3：计数器线程，%d 次]\n", QPC_LOOPS);
  printf("  CPUID 期间计数 : %lld\n  基线期间计数   : %lld\n", cpuidTicks, baseTicks);
  printf("  比值           : %.1f\n", baseTicks ? (double)cpuidTicks / baseTicks : 0.0);
}

// 用户态执行 vmcall(Intel)/vmmcall(AMD)：无 hypervisor 或 Hyper-V 下应触发 #UD
static void hypercallTest(int isAmd) {
  // mov rax, 0x1122334455667788 ; vmcall/vmmcall ; ret
  unsigned char code[] = {
    0x48, 0xB8, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
    0x0F, 0x01, 0xC1,
    0xC3
  };
  if (isAmd) code[12] = 0xD9;

  void *mem = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  if (!mem) {
    printf("[超调用测试] VirtualAlloc 失败\n");
    return;
  }
  memcpy(mem, code, sizeof(code));
  FlushInstructionCache(GetCurrentProcess(), mem, sizeof(code));

  typedef unsigned long long (*StubFn)(unsigned long long, unsigned long long, unsigned long long);
  StubFn fn = (StubFn)mem;
  unsigned long long ret = 0;
  DWORD exc = 0;

  __try {
    ret = fn(0, 0, 0);
  } __except (exc = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
  }
  VirtualFree(mem, 0, MEM_RELEASE);

  printf("[超调用测试：%s]\n", isAmd ? "vmmcall" : "vmcall");
  if (exc == EXCEPTION_ILLEGAL_INSTRUCTION) {
    printf("  结果：#UD（0xC000001D）—— 正常：无 hypervisor，或 Hyper-V 拒绝了用户态超调用\n");
  } else if (exc) {
    printf("  结果：异常 0x%08lX —— 非典型，记录下来\n", exc);
  } else if (ret != 0x1122334455667788ULL) {
    printf("  结果：无异常，rax 被改为 0x%016llX —— 【可疑】有 hypervisor 接管并处理了超调用\n", ret);
  } else {
    printf("  结果：无异常，rax 未变 —— 【可疑】有 hypervisor 静默吞掉了超调用\n");
  }
}

int main(int argc, char **argv) {
  int doHypercall = argc > 1 && strcmp(argv[1], "--hypercall") == 0;

  SetThreadAffinityMask(GetCurrentThread(), 1);
  SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

  int isAmd = cpuidInfo();
  rdtscTest();
  qpcTest();
  counterTest();
  if (doHypercall) hypercallTest(isAmd);
  else printf("[超调用测试] 未执行（加 --hypercall 开启，仅限测试机）\n");

  printf("\n提示：单次结果意义有限，请与\"干净重启、未运行外挂\"时的结果对比。\n");
  return 0;
}
```
