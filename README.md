# BaiZe-WDM-TO-VST

> **Windows 内核级 WDM 虚拟音频驱动 + 共享内存低延迟 VST3 音频桥接套件**  
> Windows Kernel WDM Virtual Audio Driver + Low-Latency Shared-Memory IPC VST3 Audio Bridge

`BaiZe-WDM-TO-VST` 是一套专为 Windows 音频工作站（DAW）、直播推流与桌面音频路由打造的开源虚拟音频系统。它由 **Windows 内核 WDM WaveRT 虚拟声卡驱动**、**双向 VST3 桥接插件**（`WDM-TO-VST` / `VST-TO-WDM`）以及 **桌面控制台**（`BaiZeControl`）组成，提供 **4 组播放 + 4 组录制（共 8 条完全独立音频通道）**，无需修改系统或占用声卡独占模式即可把系统播放音实时送入 DAW 处理，并将 DAW 处理后的湿声回传给系统虚拟麦克风。

> 产品展示页：[`showcase.html`](showcase.html) — 单文件 HTML，可直接在浏览器中打开。

---

## 核心特性

- **4 × 2 完全独立通道架构**：提供 `BaiZe Play 1~4`（渲染/播放端点）与 `BaiZe Mic 1~4`（采集/录制端点），采用独立内核非分页环形缓冲区与用户态镜像段，互不串音。
- **双通道 IPC 低延迟共享内存环形缓冲传输**：
  - 播放内录通道：`BaiZe Play N` → 内核 `Local\BaiZeRingN` → `WDM-TO-VST.vst3`（支持不可用时自动回退至 WASAPI Loopback）
  - 麦回传通道：`VST-TO-WDM.vst3` → 用户态/内核 `Local\BaiZeMicN` → `BaiZe Mic N`（带单写者互斥保护，防止多实例并发写入撕裂）
- **广泛采样率与位深支持**：虚拟声卡端点提供 `44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz` 的 `24-bit` 与 `32-bit` 整数 PCM；插件内部处理与 WASAPI 转换兼容 `16 / 24 / 32-bit PCM` 及 `32-bit IEEE Float`。插件自动探测采样率变化并执行无毛刺交叉淡入重采样（tiny-block carry）。
- **低延迟与高稳定性设计**：
  - 内核 DPC 层仅操作非分页内存，IPC 线程在 `PASSIVE_LEVEL` 进行缓冲搬运与自适应退避休眠；
  - 音频回调路径（`processBlock`）全程无锁、无内存分配、无文件 I/O，兼容高频缓冲块与格式热切换。
- **配套控制台与自动化工具**：
  - `BaiZeControl`（桌面控制端）：统一查看驱动签名状态、8 个端点状态与默认格式、IPC 实时读写水位、日志与版本校验；
  - `BaiZeEndpointRenamer`：通过 Windows Core Audio 属性存储安全刷新端点名称（开机自动保持 `BaiZe Play 1~4` / `BaiZe Mic 1~4`）；端点改名刷新与默认格式设置需管理员权限，计划任务已配置高权限运行；
  - PowerShell + Inno Setup 自动化编译、签名与打包脚本。

---

## 系统架构

```text
  ┌─────────────────────────── 通道组 N (N = 1..4) ───────────────────────────┐
  │                                                                           │
  │  系统/播放器 ──▶ [BaiZe Play N] (WaveRT 渲染)                              │
  │                       │                                                   │
  │                       ▼ (IPC Thread / NonPaged Ring)                      │
  │               Local\BaiZeRingN  ──▶ [WDM-TO-VST.vst3] ──▶ DAW 输入轨      │
  │               (或 WASAPI Loopback)                                        │
  │                                                                           │
  │  直播/会议软件 ◀── [BaiZe Mic N] (WaveRT 采集)                             │
  │                       ▲                                                   │
  │                       │ (IPC Thread / NonPaged Ring)                      │
  │               Local\BaiZeMicN   ◀── [VST-TO-WDM.vst3] ◀── DAW 主输出/总线 │
  └───────────────────────────────────────────────────────────────────────────┘
```

- 默认组数：**4 组独立虚拟通道**（`BaiZe Play 1~4` 与 `BaiZe Mic 1~4`），每组均可单独在系统声音面板或控制台中切换格式与增益策略。
- 在同一通道号 `N` 上，`Play N` 与 `Mic N` 使用各自的共享内存段，不会产生内部直通自激啸叫。

---

## 仓库目录结构

| 目录 / 文件 | 说明 |
|---|---|
| [Virtual-Audio-Driver-main/](Virtual-Audio-Driver-main/) | Windows 内核 WDM WaveRT 虚拟声卡驱动源码（`BaiZeWdmDriver.sys` / `BaiZeWdmDriver.inx`） |
| [wdm-vst3-juce/](wdm-vst3-juce/) | VST3 桥接插件源码（`WDM-TO-VST`、`VST-TO-WDM`、`vd_ipc.h`、`diag_endpoints.cpp`） |
| [baize-control/](baize-control/) | 桌面控制台 `BaiZeControl`（JUCE 8 GUI + Win32/MMDevice 后端） |
| [endpoint-renamer/](endpoint-renamer/) | 音频端点自动改名工具 `BaiZeEndpointRenamer` 与计划任务脚本 |
| [driver-wdm/](driver-wdm/) | Inno Setup 安装包脚本（`setup.iss`）、安装/卸载脚本与微软 Attestation CAB 打包脚本 |
| [手动安装/](手动安装/) | 免安装器的一键部署、卸载、默认格式批量设置、IPC 诊断与蓝屏 Dump 采集脚本 |
| [ui_preview/](ui_preview/) | VST3 插件 UI 离屏 DPI 渲染预览工具（100% / 150% / 200%） |
| [docs/](docs/) | 路由使用手册（[ROUTING_GUIDE.md](docs/ROUTING_GUIDE.md)）与编译签名文档（[BUILD_AND_SIGNING.md](docs/BUILD_AND_SIGNING.md)） |
| [build_driver.ps1](build_driver.ps1) | 一键编译驱动、VST3 插件、工具、重新签名 `.cat` 与生成安装器的主构建脚本 |
| [install_wdk_toolset.ps1](install_wdk_toolset.ps1) | 在 VS 环境中注册 `WindowsKernelModeDriver10.0` 工具集的辅助脚本 |

> 本仓库仅托管源代码、构建脚本与文档；编译产物（`.exe` / `.vst3` / `.sys` / `.cat` 安装包）通过 **GitHub Releases** 分发或按文档从源码本地编译生成。

---

## 快速安装与使用

### 方式一：下载已编译安装包（推荐普通用户）

1. 前往本仓库 **Releases** 页面下载最新发布的安装程序（`BaiZeAudio_WDM_Driver_Setup_v*.exe`）或便携包。
2. **关于驱动签名**：
   - 若发行版为 **测试签名（Test-Signed）**：Windows 10 1607+ / Windows 11 要求开启系统测试模式（`bcdedit /set testsigning on` 并重启一次电脑，桌面右下角会出现“测试模式”水印）并导入随包测试证书后，内核驱动才能加载。
   - 若发行版已完成 **微软 Partner Center Attestation 签名**：可直接安装使用，无需开启测试模式。
3. 安装完成后，在 Windows **声音设置** 中即可看到 `BaiZe Play 1~4`（播放）与 `BaiZe Mic 1~4`（录制）。
4. 在 DAW 中的完整接法请参阅：**[路由配置与使用手册 (docs/ROUTING_GUIDE.md)](docs/ROUTING_GUIDE.md)**。

### 方式二：从源码编译（开发者）

需要 **Windows 10/11 x64**、**Visual Studio 2022/2026（含 C++ 桌面开发）**、**Windows WDK 10.0.26100.0**、**CMake**、**vcpkg（含 `juce`）** 以及可选的 **Inno Setup 6/7**：

```powershell
# 1. 安装 JUCE 依赖（如尚未安装）
vcpkg install juce:x64-windows

# 2. 若在 Visual Studio 18 / 2026 下首次编译驱动，按需注册 WDK 工具集（管理员运行）
powershell -ExecutionPolicy Bypass -File .\install_wdk_toolset.ps1

# 3. 编译驱动 + VST3 插件 + 控制台 + 工具，并自动生成安装包（可选 -WithInstaller）
powershell -ExecutionPolicy Bypass -File .\build_driver.ps1 -WithPlugins -WithInstaller
```

详细步骤、测试证书生成与微软 Attestation 签名提交流程请见：**[编译与驱动签名指南 (docs/BUILD_AND_SIGNING.md)](docs/BUILD_AND_SIGNING.md)**。

---

## 许可证与致谢

- 驱动部分（`Virtual-Audio-Driver-main/`）基于 [MikeTheTech/Virtual-Audio-Driver](https://github.com/MikeTheTech/Virtual-Audio-Driver)（MIT License）及 Microsoft Windows Driver Samples（MS-PL）二次开发并重构。
- 插件与桌面控制台（`wdm-vst3-juce/`、`baize-control/`）基于 **JUCE 8** 构建，开源分发遵循 **AGPL-3.0**（详情及多组件授权边界请查看 [LICENSE](LICENSE)）。
