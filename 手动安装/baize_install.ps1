<#
  BaiZe WDM 一键安装（驱动 + VST3 插件 + 端点改名）
  ==================================================================
  双击同目录的「一键安装.bat」即可（bat 会自动请求管理员权限）。

  脚本做的事：
    1) 打开蓝屏 dump 落盘（排查用）+ 环境检查
    2) 安装测试证书（Root + TrustedPublisher）
    3) 打开测试签名模式（首次需要重启一次，重启后再运行一次本脚本）
    4) 清理旧驱动包 + 装新驱动 + 创建 ROOT\VirtualAudioDriver 设备
    5) 拷两个 VST3 插件到 C:\Program Files\Common Files\VST3\BaiZeAudio
    6) 装端点改名程序（开机自动刷成 BaiZe Play/Mic N）
    7) 验证：设备状态 + 8 个端点清点
    8) 设置 8 个端点的默认格式（默认 24bit/48000Hz；可跳过或自定义）

  可选参数：
    -NoPlugins     不安装 VST3 插件
    -SkipClean     不清理旧驱动（直接覆盖安装）
    -SkipRenamer   不改端点名
    -Format '24/48000'  指定端点默认格式（位深/采样率），不询问
    -NoFormat      跳过默认格式设置
    -NoTestSigning 不启用测试签名模式（仅当驱动已用 EV 证书 + 微软 attestation 签名时可用；
                    自签驱动跳过此步会以设备管理器代码 52 加载失败）
    -DryRun        只打印将要执行的命令，不真正改动系统（安全预览）

  退出码：0 = 安装完成   2 = 需要重启后再运行一次   1 = 出错
#>
[CmdletBinding()]
param(
    [switch]$NoPlugins,
    [switch]$SkipClean,
    [switch]$SkipRenamer,
    [switch]$DryRun,
    [string]$Format = '',      # 例：'24/48000'（位深/采样率）
    [switch]$NoFormat,
    [switch]$NoTestSigning,
    [switch]$Force
)

# 交互提问（非交互环境下返回默认值，不阻塞）
function Ask([string]$prompt, [string]$default = '') {
    try { $a = Read-Host $prompt } catch { $a = '' }
    if ([string]::IsNullOrWhiteSpace($a)) { return $default }
    return $a
}

$ErrorActionPreference = 'Continue'
$ROOT = $PSScriptRoot

# ------------------------------------------------------------------ 输出 helper
function Line([string]$t = '') { Write-Host $t }
function Step([string]$t) {
    Write-Host ''
    Write-Host ('=' * 70) -ForegroundColor DarkCyan
    Write-Host ("  $t") -ForegroundColor Cyan
    Write-Host ('=' * 70) -ForegroundColor DarkCyan
}
function OK([string]$t)   { if ($DryRun) { Write-Host "  [预览] $t" -ForegroundColor DarkGray } else { Write-Host "  [OK]   $t" -ForegroundColor Green } }
function Warn([string]$t) { Write-Host "  [注意] $t" -ForegroundColor Yellow }
function Bad([string]$t)  { Write-Host "  [失败] $t" -ForegroundColor Red }
function Info([string]$t) { Write-Host "         $t" -ForegroundColor Gray }

function Run([string]$exe, [string[]]$arguments) {
    if ($DryRun) { Info ("DRYRUN: {0} {1}" -f $exe, ($arguments -join ' ')); return 0 }
    $out = & $exe @arguments 2>&1
    $code = $LASTEXITCODE
    if ($out) { $out | Select-Object -First 6 | ForEach-Object { Info ([string]$_) } }
    return $code
}

# ------------------------------------------------------------------ 环境
function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-TestSigning {
    # bcdedit 输出随语言本地化（Yes/是），两种都认。
    $out = (& bcdedit /enum '{current}' 2>&1 | Out-String)
    if ($out -match '(?i)testsigning\s+(yes|on|是|开)') { return $true }
    return $false
}

function Test-SecureBootOn {
    # 安全启动开启时，内核驱动必须由微软签名（硬件开发中心 attestation 签名）；
    # 自签证书链只在安全启动关闭时才被内核接受。
    # Confirm-SecureBootUEFI 在传统 BIOS / 不支持的机器上会抛异常 -> 视为关闭。
    try { return [bool](Confirm-SecureBootUEFI -ErrorAction Stop) } catch { return $false }
}

function Get-Payload {
    # 支持两种摆放：①自包含安装包 / 「手动安装」快照（01_驱动/02_插件/03_端点改名）
    #                 ②工程根目录（driver-package + vst3-plugins + driver-wdm\renamer）
    $cands = @(
        [pscustomobject]@{
            Name    = '安装包快照 (01_驱动 + 02_插件 + 03_端点改名)'
            Driver  = (Join-Path $ROOT '01_驱动')
            Plugins = (Join-Path $ROOT '02_插件')
            Renamer = (Join-Path $ROOT '03_端点改名')
        },
        [pscustomobject]@{
            Name    = '工程目录 (driver-package + vst3-plugins)'
            Driver  = (Join-Path $ROOT 'driver-package')
            Plugins = (Join-Path $ROOT 'vst3-plugins')
            Renamer = (Join-Path $ROOT 'driver-wdm\renamer')
        }
    )
    foreach ($c in $cands) {
        if (Test-Path (Join-Path $c.Driver 'BaiZeWdmDriver.inf')) { return $c }
    }
    return $null
}

function Reg-Text($v) {
    if ($null -eq $v) { return '' }
    if ($v -is [byte[]]) {
        $sb = New-Object System.Text.StringBuilder
        foreach ($b in $v) { if ($b -eq 0) { break }; [void]$sb.Append([char]$b) }
        return $sb.ToString()
    }
    return [string]$v
}

function Get-BaizeEndpoints {
    # 以 MMDevices 注册表为 ground truth：
    #   显示名 = PKEY_Device_DeviceDesc  {a45c254e-...},2
    #   参考串 = 设备接口路径           {233164c8-...},1  （waveplayN / wavemicN）
    $res = @{ Play = @(); Mic = @() }
    foreach ($kind in 'Render', 'Capture') {
        $key = if ($kind -eq 'Render') { 'Play' } else { 'Mic' }
        $base = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\$kind"
        foreach ($k in (Get-ChildItem $base -ErrorAction SilentlyContinue)) {
            $propsKey = Join-Path $k.PSPath 'Properties'
            if (-not (Test-Path $propsKey)) { continue }
            $p = Get-ItemProperty -Path $propsKey -ErrorAction SilentlyContinue
            if (-not $p) { continue }
            $desc = ''; $iface = ''
            foreach ($n in @($p.PSObject.Properties.Name)) {
                $ln = $n.ToLowerInvariant()
                if ($ln -eq '{a45c254e-df1c-4efd-8020-67d146a850e0},2') { $desc  = Reg-Text $p.$n }
                if ($ln -eq '{233164c8-1b2c-4c7d-bc68-b671687a2567},1') { $iface = Reg-Text $p.$n }
            }
            if ($desc -match 'BaiZe' -or $iface -match '(?i)waveplay|wavemic') {
                if ($desc) { $res[$key] += $desc } else { $res[$key] += $iface }
            }
        }
    }
    return $res
}

function Get-BaizeDevice {
    return Get-PnpDevice -ErrorAction SilentlyContinue |
           Where-Object { $_.FriendlyName -match 'BaiZe|VirtualAudioDriver|BaiZeWdmDriver' }
}

function Test-DriverNodePresent([string]$hwId) {
    # Match by hardware ID with devcon (the actual PnP instance ID may be
    # ROOT\MEDIA\0001, so a Get-PnpDevice InstanceId prefix check is unreliable).
    try {
        $out = @(& $devcon find $hwId 2>&1 | ForEach-Object { ([string]$_).Trim() })
        return [bool]($out | Where-Object { $_ -match '^(?i)ROOT\\' })
    } catch { return $false }
}

# ============================================================ 开场
Write-Host ''
Write-Host '  BaiZe WDM 虚拟声卡 · 一键安装' -ForegroundColor Magenta
Write-Host '  (驱动 4x2=8 端点 + 两个 VST3 桥接插件 + 端点改名)' -ForegroundColor DarkGray
if ($DryRun) { Write-Host '  ** DRYRUN 预览模式：不会真正改动系统 **' -ForegroundColor Yellow }

# ============================================================ 1. 环境检查
Step '步骤 1/6 · 环境检查'
if (-not (Test-Admin) -and -not $DryRun) {
    Bad '当前不是管理员权限。请关掉这个窗口，双击「一键安装.bat」（它会自动提权）。'
    exit 1
}
if (Test-Admin) { OK '管理员权限' } else { Warn '当前未提权（DRYRUN 预览不需要提权）' }

$payload = Get-Payload
if (-not $payload) {
    Bad "找不到驱动文件（BaiZeWdmDriver.inf）。本脚本放在「手动安装」文件夹或工程根目录下运行。"
    Info "脚本位置：$ROOT"
    exit 1
}
OK ("驱动来源：{0}" -f $payload.Name)
$infPath  = Join-Path $payload.Driver 'BaiZeWdmDriver.inf'
$sysPath  = Join-Path $payload.Driver 'BaiZeWdmDriver.sys'
$catPath  = Join-Path $payload.Driver 'BaiZeWdmDriver.cat'
if (-not (Test-Path $catPath)) { $catPath = Join-Path $payload.Driver 'baizewdmdriver.cat' }
$certPath = Join-Path $payload.Driver 'WDKTestCert.cer'
$devcon   = Join-Path $payload.Driver 'devcon.exe'
$renamerPs = Join-Path $payload.Renamer 'install_task.ps1'

foreach ($f in @($infPath, $sysPath, $certPath)) {
    if (Test-Path $f) {
        $fi = Get-Item $f
        Info ("{0,-26} {1,8} 字节  {2}" -f $fi.Name, $fi.Length, $fi.LastWriteTime)
    } else {
        Bad "缺少文件：$f"; exit 1
    }
}
if (Test-Path $sysPath) {
    $h = (Get-FileHash $sysPath -Algorithm SHA256).Hash
    Info ("驱动 .sys SHA256(前16位) = {0}" -f $h.Substring(0, 16))
}
if (-not (Test-Path $devcon)) {
    Bad "缺少 devcon.exe：$devcon"; exit 1
}

# 把驱动文件暂存到纯 ASCII 路径再交给 certutil / pnputil / devcon。
# （本目录路径可能含中文/空格，例如「手动安装\01_驱动」；暂存后所有传给
#   系统工具的路径都是纯 ASCII，杜绝编码/长路径问题。）
$stageDir = Join-Path $env:ProgramData 'BaiZeWDM\driver'
if ($DryRun) {
    Info ("DRYRUN: 暂存驱动文件 -> {0}" -f $stageDir)
} else {
    if (Test-Path $stageDir) { Remove-Item $stageDir -Recurse -Force }
    New-Item -ItemType Directory -Path $stageDir -Force | Out-Null
    Copy-Item (Join-Path $payload.Driver '*') $stageDir -Force -Recurse
}
$infPath  = Join-Path $stageDir 'BaiZeWdmDriver.inf'
$certPath = Join-Path $stageDir 'WDKTestCert.cer'
$stagedDevcon = Join-Path $stageDir 'devcon.exe'
if (Test-Path $stagedDevcon) { $devcon = $stagedDevcon }
Info ("驱动暂存目录：{0}" -f $stageDir)

$tsOn = Test-TestSigning
if ($tsOn) { OK '测试签名模式：已开启' } else { Warn '测试签名模式：未开启（下一步会开启，需要重启一次）' }

$dev = Get-BaizeDevice
if ($dev) {
    Warn ("检测到已存在的设备：{0} 个" -f @($dev).Count)
    @($dev) | Select-Object -First 4 | ForEach-Object { Info ("{0}  [{1}]" -f $_.FriendlyName, $_.Status) }
} else {
    Info '当前没有检测到 BaiZe 设备（全新安装）'
}

# ============================================================ 2. dump 设置
Step '步骤 2/6 · 蓝屏 dump 落盘设置（排查用，不装驱动也要开）'
$ccKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl'
$curDump = (Get-ItemProperty -Path $ccKey -Name CrashDumpEnabled -ErrorAction SilentlyContinue).CrashDumpEnabled
if ($null -eq $curDump) { $curDump = -1 }
if ($curDump -eq 0) {
    if (-not $DryRun) { Set-ItemProperty -Path $ccKey -Name CrashDumpEnabled -Value 3 -Type DWord }
    OK '已把转储类型从「无」改为「小内存转储 (minidump)」'
} else {
    OK ("转储类型 = {0}（1=完整 2=内核 3=小内存转储 7=自动，保持不变）" -f $curDump)
}
if (-not $DryRun) { Set-ItemProperty -Path $ccKey -Name LogEvent -Value 1 -Type DWord -ErrorAction SilentlyContinue }
if (-not (Test-Path 'C:\Windows\Minidump')) {
    if (-not $DryRun) { New-Item -ItemType Directory -Path 'C:\Windows\Minidump' -Force | Out-Null }
}
Info 'dump 目录：C:\Windows\Minidump（蓝屏后双击「抓蓝屏信息.bat」把它们收出来）'

# ============================================================ 3. 证书
Step '步骤 3/6 · 安装测试证书 (WDKTestCert.cer)'
$rcRoot = Run 'certutil.exe' @('-addstore', '-f', 'Root', $certPath)
if (-not $DryRun -and $rcRoot -ne 0) { Bad "certutil -addstore Root 失败 (exit $rcRoot)"; exit 1 }
$rcPub = Run 'certutil.exe' @('-addstore', '-f', 'TrustedPublisher', $certPath)
if (-not $DryRun -and $rcPub -ne 0) { Bad "certutil -addstore TrustedPublisher 失败 (exit $rcPub)"; exit 1 }
OK '证书已装入 Root + TrustedPublisher（.sys 由 WDKTestCert 签名，必须装）'

# ============================================================ 4. 测试签名
Step '步骤 4/6 · 测试签名模式'
$sbOn = Test-SecureBootOn
if ($tsOn) {
    OK '测试签名模式已开启，继续安装'
    Write-Host '  （测试模式下桌面右下角会有"测试模式"水印，属正常现象）' -ForegroundColor DarkGray
} elseif ($NoTestSigning) {
    # 2026-12-07 更正：此前以为"Secure Boot 关闭 + 证书已进 Root/TrustedPublisher"就能免测试签名，
    # 实测 Windows 10 22H2（Secure Boot 关闭的虚拟机）加载自签 .sys 仍报设备管理器代码 52 ——
    # Win10 1607 之后内核要求内核态驱动链到微软签名，自签只能在测试签名模式（或 EV+attestation）下生效。
    # 因此这里只有显式 -NoTestSigning 才跳过，且必须提示后果。
    Warn '按 -NoTestSigning 跳过测试签名模式'
    Warn '自签驱动在未开测试签名的系统上会被内核拒绝 —— 设备管理器报「代码 52」。'
    Warn '只有在驱动用 EV 证书 + 微软硬件开发中心 attestation 签名时才可以省这一步。'
    $tsOn = $false
} else {
    if ($sbOn) {
        Bad 'Secure Boot 处于开启状态，bcdedit 无法开启测试签名。'
        Info '解决：进 UEFI 关闭 Secure Boot 后重跑本脚本。'
        exit 1
    }
    Run 'bcdedit.exe' @('/set', 'testsigning', 'on') | Out-Null
    $nowTs = Test-TestSigning
    if (-not $DryRun -and -not $nowTs) {
        Bad 'bcdedit /set testsigning on 失败（可能被 BIOS/UEFI 的安全启动阻止）。'
        Info '解决：进 UEFI 关掉 Secure Boot 后重试。'
        exit 1
    }
    OK '已开启测试签名模式'
    Write-Host ''
    Write-Host '  ┌──────────────────────────────────────────────────────────────┐' -ForegroundColor Yellow
    Write-Host '  │  第一次安装：请【重启电脑】，重启后【再运行一次「一键安装」】│' -ForegroundColor Yellow
    Write-Host '  │  重启是必须的：测试签名模式只有重启后才生效。                │' -ForegroundColor Yellow
    Write-Host '  └──────────────────────────────────────────────────────────────┘' -ForegroundColor Yellow
    exit 2
}

# ============================================================ 5. 驱动
Step '步骤 5/6 · 安装驱动'
$oldNodeBlocked = $false
if (-not $SkipClean) {
    if ($dev) {
        Write-Host ''
        Write-Host '  ┌────────────────────────────────────────────────────────────────┐' -ForegroundColor Yellow
        Write-Host '  │ 检测到已存在 BaiZe 虚拟声卡设备：清理旧设备 ROOT\BaiZeWdmDriver │' -ForegroundColor Yellow
        Write-Host '  │ （同步兼容清理旧版 ROOT\VirtualAudioDriver）                  │' -ForegroundColor Yellow
        Write-Host '  └────────────────────────────────────────────────────────────────┘' -ForegroundColor Yellow
        if (-not $DryRun -and -not $Force) {
            $ansRm = Ask '  继续移除旧设备并重装？[Y/n] (默认 Y)' 'Y'
            if ($ansRm -match '^(?i)n') {
                Warn '已取消移除旧设备。可先运行「一键卸载.bat」或稍后再重试。'
                exit 1
            }
        } elseif ($DryRun) {
            Info 'DRYRUN: 检测到已存在设备，真机安装前将提示确认再移除'
        }
    }
    Info '清理旧设备与旧驱动包 ...'
    $retriedAudioSrv = $false
    foreach ($hwId in @('ROOT\BaiZeWdmDriver', 'ROOT\VirtualAudioDriver')) {
        if ($DryRun) {
            Run $devcon @('remove', $hwId) | Out-Null
            continue
        }
        if (-not (Test-DriverNodePresent $hwId)) {
            Info ("未发现旧设备节点 {0}" -f $hwId)
            continue
        }
        $rcRm = Run $devcon @('remove', $hwId)
        if ($rcRm -eq 1 -and -not $retriedAudioSrv) {
            $retriedAudioSrv = $true
            Info ("devcon remove {0} 返回 1，尝试刷新 AudioSrv 后重试..." -f $hwId)
            try { Restart-Service -Name 'AudioSrv' -Force -ErrorAction SilentlyContinue } catch { }
            Start-Sleep -Milliseconds 900
            $rcRm = Run $devcon @('remove', $hwId)
        }
        if ($rcRm -eq 0) {
            OK ("旧设备节点 {0} 已移除" -f $hwId)
        } elseif ($hwId -eq 'ROOT\BaiZeWdmDriver') {
            $oldNodeBlocked = $true
            Warn ("旧设备节点 {0} 未能热移除（devcon={1}），稍后将跳过 devcon install 以避免创建重复设备节点。" -f $hwId, $rcRm)
        } else {
            Info ("devcon remove {0} 返回 {1}" -f $hwId, $rcRm)
        }
    }
    $lines = @()
    if (-not $DryRun) { $lines = @(& pnputil /enum-drivers 2>&1 | ForEach-Object { ([string]$_).Trim() }) }
    for ($i = 1; $i -lt $lines.Count; $i++) {
        $cur  = ($lines[$i]   -split ':', 2)[1]
        $prev = ($lines[$i-1] -split ':', 2)[1]
        if (-not $cur -or -not $prev) { continue }
        if ($cur.Trim() -match '(?i)^(baizewdmdriver|virtualaudiodriver)\.inf$' -and $prev.Trim() -match '^oem\d+\.inf$') {
            Info ("删除旧驱动包 {0}" -f $prev.Trim())
            Run 'pnputil.exe' @('/delete-driver', $prev.Trim(), '/uninstall', '/force') | Out-Null
        }
    }
} else {
    Info '跳过旧驱动清理 (-SkipClean)'
}

Info '把驱动包放进 DriverStore ...'
$devconNeedReboot = $false
$rc = Run 'pnputil.exe' @('/add-driver', $infPath, '/install')
if (-not $DryRun) {
    if ($rc -eq 3010) {
        $devconNeedReboot = $true
        Warn '驱动包已入库，系统返回 3010（需要重启生效）'
    } elseif ($rc -ne 0) {
        Bad "pnputil /add-driver 失败 (exit $rc)"
        exit 1
    }
}
OK '驱动包已入库'

if ($oldNodeBlocked) {
    $devconNeedReboot = $true
    Warn '旧设备节点未能热移除：驱动包已入库更新，已跳过 devcon install（避免创建重复的 ROOT\BaiZeWdmDriver 节点）；请重启电脑完成生效。'
} else {
    Info '创建 ROOT\BaiZeWdmDriver 设备（这一步才会出现 8 个端点）...'
    $rc = Run $devcon @('install', $infPath, 'ROOT\BaiZeWdmDriver')
    if (-not $DryRun) {
        if ($rc -eq 1) {
            $devconNeedReboot = $true
            Warn '设备已写入，但旧驱动仍被 DAW/音频进程占用未能热卸载（devcon exit 1 = 需要重启完成生效）'
        } elseif ($rc -ne 0) {
            Bad "devcon install 失败 (exit $rc)"
            exit 1
        } else {
            OK '设备已创建'
        }
    } else {
        OK '设备已创建'
    }
}

# ============================================================ 6. 插件 + 改名
Step '步骤 6/6 · VST3 插件 + 端点改名'
if ($NoPlugins) {
    Info '跳过插件安装 (-NoPlugins)'
} elseif (-not (Test-Path $payload.Plugins)) {
    Warn ("找不到插件目录：{0}" -f $payload.Plugins)
} else {
    # 插件必须装在 VST3\BaiZeAudio 子目录：JUCE 的 COPY_PLUGIN_AFTER_BUILD 也指到这里。
    # 若同一 CID 在 VST3 根目录还有一份（旧版遗留），Studio One 会判定「插件产生了无效的数据」并停用。
    $vst3Root = Join-Path $env:ProgramFiles 'Common Files\VST3'
    $vst3Dir  = Join-Path $vst3Root 'BaiZeAudio'
    if (-not (Test-Path $vst3Dir)) { New-Item -ItemType Directory -Path $vst3Dir -Force | Out-Null }
    foreach ($stale in @('WDM-TO-VST.vst3', 'VST-TO-WDM.vst3')) {
        $sp = Join-Path $vst3Root $stale
        if (Test-Path $sp) {
            if (-not $DryRun) { Remove-Item $sp -Recurse -Force -ErrorAction SilentlyContinue }
            Info ("清掉 VST3 根目录的旧副本：{0}" -f $sp)
        }
    }
    $found = @(Get-ChildItem $payload.Plugins -Directory -Filter '*.vst3' -ErrorAction SilentlyContinue)
    foreach ($d in $found) {
        if (-not $DryRun) {
            $dstPlugin = Join-Path $vst3Dir $d.Name
            if (Test-Path $dstPlugin) { Remove-Item $dstPlugin -Recurse -Force }
            Copy-Item $d.FullName $vst3Dir -Recurse -Force
        }
        OK ("插件 {0} -> {1}" -f $d.Name, $vst3Dir)
    }
    if ($found.Count -eq 0) { Warn '插件目录里没有 .vst3 文件夹' }
}

if ($SkipRenamer) {
    Info '跳过端点改名 (-SkipRenamer)'
} elseif (Test-Path $renamerPs) {
    if (-not $DryRun) {
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $renamerPs 2>&1 |
            ForEach-Object { Info ([string]$_) }
    } else {
        Info ("DRYRUN: powershell -File {0}" -f $renamerPs)
    }
    OK '端点改名程序已装好（每次开机自动把端点名刷成 BaiZe Play/Mic N）'
} else {
    Warn ("找不到端点改名脚本：{0}" -f $renamerPs)
}

# ============================================================ 验证
if ($devconNeedReboot) {
    Step '等待重启生效'
    Warn '驱动已安装（build 已写入 DriverStore），但旧版内核当时仍被占用（Problem 14 / 需要重启）。'
    Info '请【重启电脑】：开机后新内核会自动生效，登录任务会自动应用端点名称；'
    Info '重启后可顺手双击「设置默认格式.bat」把 8 个端点统一设成 24bit / 48000Hz。'
    exit 2
}

Step '验证'
Start-Sleep -Seconds 2
$dev = Get-BaizeDevice
if ($dev) {
    @($dev) | ForEach-Object { OK ("{0}  [{1}]" -f $_.FriendlyName, $_.Status) }
} else {
    Warn 'PnP 里没查到 BaiZe 设备，请到设备管理器确认。'
}

$eps = $null
for ($try = 1; $try -le 3; $try++) {
    $eps = Get-BaizeEndpoints
    if ($eps.Play.Count -ge 4 -and $eps.Mic.Count -ge 4) { break }
    Start-Sleep -Seconds 2
}
if ($eps -and $eps.Play.Count -ge 4 -and $eps.Mic.Count -ge 4) {
    OK ("播放端点 {0} 个 / 录制端点 {1} 个（期望各 4 个）" -f $eps.Play.Count, $eps.Mic.Count)
    if ($eps.Play.Count -gt 0) { Info ('播放: ' + ($eps.Play -join ' | ')) }
    if ($eps.Mic.Count  -gt 0) { Info ('录制: ' + ($eps.Mic  -join ' | ')) }
} elseif ($eps) {
    Warn ("播放端点 {0} 个 / 录制端点 {1} 个（期望各 4 个，端点可能尚未完全就绪）" -f $eps.Play.Count, $eps.Mic.Count)
    if ($eps.Play.Count -gt 0) { Info ('播放: ' + ($eps.Play -join ' | ')) }
    if ($eps.Mic.Count  -gt 0) { Info ('录制: ' + ($eps.Mic  -join ' | ')) }
} else {
    Warn '端点清点失败（注册表读不到）'
}

# ============================================================ 端点默认格式
Step '端点默认格式（第 8 步）'
$fmtRate = 0; $fmtBits = 0; $fmtSkip = $false

if ($NoFormat) {
    Info '已指定 -NoFormat：跳过（以后可双击「设置默认格式.bat」随时改）'
    $fmtSkip = $true
} elseif ($Format -match '^\s*(\d{1,2})\s*/\s*(\d{2,6})\s*$') {
    $fmtBits = [int]$Matches[1]; $fmtRate = [int]$Matches[2]
    Info ("按参数 -Format 指定：{0}bit / {1}Hz" -f $fmtBits, $fmtRate)
} elseif ($DryRun) {
    Info '预览模式：这里会询问用户选哪种默认格式（真机安装时）'
    $fmtSkip = $true
} else {
    Line '  Windows 安装后常把 8 个端点的默认格式自动挑成 32bit / 192000Hz。'
    Line '  可以现在统一改掉（之后也能双击「设置默认格式.bat」随时改）：'
    Line ''
    Line '    1)  24bit / 48000Hz   （推荐，驱动默认）'
    Line '    2)  24bit / 44100Hz'
    Line '    3)  24bit / 88200Hz'
    Line '    4)  24bit / 96000Hz'
    Line '    5)  32bit / 48000Hz'
    Line '    6)  自定义（自选位深 24/32 与采样率）'
    Line '    0)  跳过'
    Line ''
    Line '  注意：Play 1~4 与 Mic 1~4 均支持 44.1/48/88.2/96/176.4/192 kHz（24/32-bit PCM）。'
    Line ''
    $sel = Ask '  请选择 [默认 1]' '1'
    switch ($sel.Trim()) {
        '2' { $fmtBits = 24; $fmtRate = 44100 }
        '3' { $fmtBits = 24; $fmtRate = 88200 }
        '4' { $fmtBits = 24; $fmtRate = 96000 }
        '5' { $fmtBits = 32; $fmtRate = 48000 }
        '6' {
            $b = Ask '  位深 Bit（24 / 32）[24]' '24'
            $fmtBits = if ($b.Trim() -eq '32') { 32 } else { 24 }
            $r = Ask '  采样率 Hz（44100 / 48000 / 88200 / 96000 / 176400 / 192000）[48000]' '48000'
            if ($r -match '^\d+$') { $fmtRate = [int]$r }
            if ($fmtRate -le 0) { Warn '输入无法识别，改用 24bit/48000Hz'; $fmtRate = 48000 }
        }
        '0' { $fmtSkip = $true }
        default { $fmtBits = 24; $fmtRate = 48000 }
    }
}

if (-not $fmtSkip -and $fmtRate -gt 0 -and $fmtBits -gt 0) {
    $fmtTool = Join-Path $ROOT 'set_default_format.ps1'
    if (Test-Path $fmtTool) {
        Info ("正在设置：{0}bit / {1}Hz（只改名字含 BaiZe 的端点）" -f $fmtBits, $fmtRate)
        & $fmtTool -Rate $fmtRate -Bits $fmtBits -Force -NoPause | Out-Host
        if ($LASTEXITCODE -eq 0) {
            OK ("端点默认格式 = {0}bit / {1}Hz（报告见桌面 BaiZe默认格式报告.txt）" -f $fmtBits, $fmtRate)
        } else {
            Warn '默认格式没设成功，可稍后双击「设置默认格式.bat」重试'
        }
        $LASTEXITCODE = 0
    } else {
        Warn '找不到 set_default_format.ps1，跳过默认格式设置'
    }
}

Write-Host ''
Write-Host ('=' * 70) -ForegroundColor Green
Write-Host '  安装流程结束' -ForegroundColor Green
Write-Host ('=' * 70) -ForegroundColor Green
Info '下一步：'
Info '  1. 打开「声音设置」应能看到 播放 BaiZe Play 1~4 / 录制 BaiZe Mic 1~4'
Info '  2. 端点名字不对时：右键「以管理员身份运行」03_端点改名\install_task.bat 立即重刷'
Info '  3. 端点默认格式可在安装时选，之后也能双击「设置默认格式.bat」改（支持自定义）'
Info '  4. 要卸载：双击「一键卸载.bat」'
Info '  5. 卸载时若蓝屏：重启后双击「抓蓝屏信息.bat」，把 dumps 文件夹交给开发'
exit 0
