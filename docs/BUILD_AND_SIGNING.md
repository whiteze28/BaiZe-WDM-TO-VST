# 编译、打包与驱动签名指南

本文面向希望从源码编译 `BaiZe-WDM-TO-VST` 或提交微软官方数字签名的开发者。

---

## 1. 开发环境要求

- **操作系统**：Windows 10 / 11 x64
- **IDE 与编译器**：Visual Studio 2022 或 Visual Studio 2026（勾选“使用 C++ 的桌面开发”）
- **Windows Driver Kit (WDK)**：与当前 Windows SDK 匹配的 WDK（例如 `10.0.26100.0`，需同时安装 Visual Studio WDK 集成扩展）
- **CMake**：>= 3.20（建议加入 `PATH`）
- **vcpkg**：已配置并安装 `juce:x64-windows`
- **Inno Setup 6 或 7**（可选，用于生成 `.exe` 安装器）

---

## 2. 一次性环境准备

### 2.1 安装 JUCE 8
```powershell
git clone https://github.com/microsoft/vcpkg.git C:\vcpkg
C:\vcpkg\bootstrap-vcpkg.bat
C:\vcpkg\vcpkg.exe install juce:x64-windows
```
建议设置系统或用户环境变量：
```powershell
setx VCPKG_ROOT "C:\vcpkg"
```
（`build_driver.ps1` 会自动读取 `VCPKG_ROOT` / `VCPKG_INSTALLATION_ROOT` 或常见路径下的 `vcpkg`。）

### 2.2 VS 18 / 2026 下注册 WDK 工具集（视本机环境）
如果在较新的 Visual Studio 18 / 2026 上编译 `VirtualAudioDriver.sln` 时遇到找不到 `WindowsKernelModeDriver10.0` 工具集，可以以管理员身份运行仓库根目录脚本：
```powershell
powershell -ExecutionPolicy Bypass -File .\install_wdk_toolset.ps1
```

### 2.3 生成本地测试签名证书（仅开发自测阶段）
编译与刷新驱动 `.cat` 时，`build_driver.ps1` 会在 `Cert:\CurrentUser\My` 或 `Cert:\LocalMachine\My` 中寻找带有私钥、主题匹配 `WDKTestCert` 的测试证书。
如果本机尚未生成过，可在管理员 PowerShell 中创建一个自签测试证书用于本地调试：
```powershell
New-SelfSignedCertificate -Type CodeSigningCert `
  -Subject "CN=WDKTestCert BaiZeDev" `
  -FriendlyName "WDKTestCert BaiZeDev" `
  -CertStoreLocation "Cert:\CurrentUser\My"
```

---

## 3. 一键编译与打包

在仓库根目录执行：

```powershell
# 仅编译驱动 + 重新生成并签名 .cat + 刷新驱动分发目录
powershell -NoProfile -ExecutionPolicy Bypass -File .\build_driver.ps1

# 完整编译：驱动 + WDM-TO-VST / VST-TO-WDM + BaiZeControl + BaiZeEndpointRenamer + diag_endpoints
powershell -NoProfile -ExecutionPolicy Bypass -File .\build_driver.ps1 -WithPlugins

# 完整编译并生成 Inno Setup 安装程序 (driver-wdm\BaiZeAudio_WDM_Driver_Setup_v*.exe)
powershell -NoProfile -ExecutionPolicy Bypass -File .\build_driver.ps1 -WithPlugins -WithInstaller
```

也可直接双击仓库根目录的批处理：
- `一键重编驱动.bat`
- `一键重编全部.bat`

脚本参数说明：
- `-Jobs N`：并行编译数上限（默认 `2`，防止编译期间占满前台交互资源；可传 `-Jobs 4 -HighPriority` 提速）。
- `-SkipBuild`：跳过驱动 `msbuild`，仅重签 `.cat` 或配合 `-WithPlugins` 仅重编插件/工具。

---

## 4. INF 与代码规范注意事项

1. **`.inf` / `.inx` 行尾必须是 CRLF**：`.cat` 目录哈希按 CRLF 计算，若转为 LF 会导致 `signtool verify` 报 `File not found in the specified catalog`。仓库内的 `.gitattributes` 已强制锁定 CRLF。
2. **PowerShell 脚本编码**：包含中文注释/字符串的 `.ps1` 文件需使用 **UTF-8 with BOM** 保存，避免 Windows PowerShell 5.1 默认按 ANSI 解析导致语法报错。
3. **批处理脚本编码**：`.bat` 文件应保持纯 ASCII（或仅注释中文、可执行命令行保持纯 ASCII），避免在非简体中文系统代码页下异常。
4. **插件 UI 文本编码**：`wdm-vst3-juce/WdmDeviceEditor.h` 与 `baize-control/` 的中文界面字符串采用纯 ASCII + UTF-8 转义（如 `WdmUi::C()` / `BzUi::C()`），保证跨区域编译器 `/utf-8` 行为一致。

---

## 5. 测试签名 vs 微软 Attestation 正式签名

| 对比项 | 本地测试签名 (`WDKTestCert`) | 微软 Partner Center Attestation 签名 |
|---|---|---|
| 适用场景 | 本地开发、技术测试 | 面向大众用户的正式版发行 |
| 目标机是否需要开 `testsigning` | **是**（且会显示桌面右下角“测试模式”水印） | **否**（直接以 WHQL/微软签名加载，无水印） |
| 兼容游戏反作弊 / Secure Boot | 仅开启 `testsigning` 时部分反作弊会拦截 | 正常兼容 |

### 打包提交微软 Attestation
准备好正式商业版本（在 `Virtual-Audio-Driver-main/Source/Main/BaiZeWdmDriver.inx` 中确定版本并完成构建）后，可使用：
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\driver-wdm\make_attestation_cab.ps1
```
该脚本会做两件事：
1. 自动调用 WDK 的 `infverif.exe /u` 执行通用驱动 INF 合规校验；
2. 将 `BaiZeWdmDriver.inf`、`BaiZeWdmDriver.sys`、`BaiZeWdmDriver.cat` 打包为纯 ASCII 无路径的 `driver-wdm\attestation\BaiZeWdmDriver.cab`。

随后可使用企业 EV 代码签名证书对 `.cab` 签名，并上传至 **Microsoft Partner Center → Hardware → Submit new hardware → Attestation signing**（目标勾选 `Windows 10/11 x64`）。签回后即可用微软签名的 `.sys`/`.cat` 直接替换打包并撤掉安装流程中的 `testsigning` 步骤。
