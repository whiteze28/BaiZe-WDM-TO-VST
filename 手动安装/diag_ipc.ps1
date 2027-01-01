# =============================================================================
# BaiZe WDM 虚拟声卡 —— IPC 自检
#
# 用法：右键“使用 PowerShell 运行”，或双击 诊断IPC.bat（会自动提权）。
#
# 它回答三个问题：
#   1) 现在装的是哪一版驱动？（文件大小/时间/SHA256 —— 对照成品指纹）
#   2) 驱动的共享内存 section 到底存不存在？（驱动建没建成功）
#   3) 插件最近说了什么？（wdm_vst3_diag.log 尾部）
# =============================================================================
# 控制台按 UTF-8 输出（批处理里已 chcp 65001），保证中文不乱码
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }
$OutputEncoding = [System.Text.Encoding]::UTF8
$ErrorActionPreference = 'Continue'
$out = @()
function Say([string]$s) { $script:out += $s }

Say "=================================================================="
Say " BaiZe WDM 虚拟声卡 · IPC 自检       $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
Say " 机器: $env:COMPUTERNAME    用户: $env:USERNAME"
Say "=================================================================="

# ---------------------------------------------------------------- 1) 驱动文件
Say ""
Say "[1] 已安装的驱动文件"
# 注意: 本驱动的 INF 里是 ServiceBinary = %13%\BaiZeWdmDriver.sys,
#       也就是说 .sys 装在 **DriverStore** 里, 而不是 System32\drivers!
$paths = @()
$paths += (Get-ChildItem 'C:\Windows\System32\DriverStore\FileRepository' -Directory -Filter 'baizewdmdriver*' -ErrorAction SilentlyContinue |
           ForEach-Object { Join-Path $_.FullName 'BaiZeWdmDriver.sys' })
$paths += 'C:\Windows\System32\drivers\BaiZeWdmDriver.sys'
$paths += (Get-ChildItem 'C:\Windows\System32\DriverStore\FileRepository' -Directory -Filter 'virtualaudiodriver*' -ErrorAction SilentlyContinue |
           ForEach-Object { Join-Path $_.FullName 'VirtualAudioDriver.sys' })
$paths += 'C:\Windows\System32\drivers\VirtualAudioDriver.sys'
$found = $false
$driverTime = $null
foreach ($p in $paths) {
    if (Test-Path $p) {
        $found = $true
        $f = Get-Item $p
        $driverTime = $f.LastWriteTime
        $h = (Get-FileHash $p -Algorithm SHA256).Hash
        Say ("    {0}" -f $p)
        Say ("      大小 {0} 字节   时间 {1}   SHA256 {2}" -f $f.Length, $f.LastWriteTime, $h)
    }
}
if (-not $found) { Say "    !! 没找到 BaiZeWdmDriver.sys / VirtualAudioDriver.sys —— 驱动没装？" }
Say ""
Say "    对照表（成品指纹，前16位）："
Say "      build 11 (v1.1.1) 71880 字节 553249037EB5B00C"
Say "      build 13 (v1.2.1) 78096 字节 3CA19832BCB73A4C"
Say "      build 14 (v1.2.2) 79192 字节 3E996C5CA6E337E8"
Say "      build 15 (v1.2.3) 79192 字节 60265FDF3E9C9441   <-- 名字错，IPC 必失败"
Say "      build 16 (v1.2.4) 79192 字节 66C4BD94F1621B49"
Say "      build 17 (v1.2.5) 78648 字节 067C4B3F421BE037"
Say "      build 19 (v1.2.8) 81752 字节 45F1C433D6BD5E68
      build 20 (v1.2.10) 81752 字节 53315534C240F833
      build 21/22/23   81752 字节 (名字/上下文几轮尝试, 均已作废)
      build 24 (v1.2.14) 82776 字节 42C18FD2B4C37948
      build 33 (v1.2.18) 79704 字节 20D6FDB3B1FCCAB5
      build 37 (v1.2.25) 80216 字节 A0DB6DED0BC9A3FC
      build 38 (v1.2.27) 80728 字节 F003F65536805AB4
      build 39 (v1.2.32) 78680 字节 6090BD7A6BA22E71   (旧 VirtualAudioDriver)
      build 40 (v1.2.34) 78680 字节 C8607BB930A51323
      build 41 (v1.2.35) 78680 字节 BCCC467BACC0A6AC
      build 50 (v1.2.38) 84352 字节 BDA6E1E944A25A0C
      build 51          88992 字节 5F3BC52D15A53176
      build 52          89504 字节 AEF5D8C0EF0E912B
      build 53          89504 字节 0F9009760F60351B
      build 54          89504 字节 015CE89A1D17BC5D
      build 55          91080 字节 6ADC9838D033D8E0
      build 56          91080 字节 87E497B5A2055768
      build 57          91080 字节 40741D51369D00B9
      build 58          91592 字节 961950DD290C9007
      build 61          93640 字节 975980307EEF8623   <-- 当前基线 (二次审查 R-1~R-7 修复)"
Say "      (build 24 起: 共享内存由插件创建, 驱动去打开 => 跑自检前请先加载一次插件!)"
Say ""
$boot = (Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue).LastBootUpTime
if ($boot) { Say ("    系统上次启动: {0}" -f $boot) }
if ($driverTime -and $boot -and $driverTime -gt $boot) {
    Say "    !! 驱动文件比开机时间新：**当前运行的可能还是旧镜像** —— 先重启一次再测，否则等于没换驱动"
} elseif ($driverTime) {
    Say "    (驱动文件早于开机时间，说明这次开机加载的就是这个文件)"
}

# ------------------------------------------------- 1b) 驱动自报的 IPC 状态
Say ""
Say "[1b] 驱动上报的 IPC 状态（注册表 Parameters\IpcStatus）"
Say "     这是驱动自己写的：哪个桥建失败/映射失败、错误码是多少"
try {
    $regPath = 'HKLM:\SYSTEM\CurrentControlSet\Services\BaiZeWdmDriver\Parameters'
    if (-not (Test-Path $regPath)) { $regPath = 'HKLM:\SYSTEM\CurrentControlSet\Services\VirtualAudioDriver\Parameters' }
    $st = (Get-ItemProperty -Path $regPath -Name IpcStatus -ErrorAction Stop).IpcStatus
    Say ("     " + $st)
    Say ""
    Say "     错误码速查: 0x00000000=成功  0xC000003A=对象路径不存在(名字/目录问题)"
    Say "                 0xC0000034=STATUS_OBJECT_NAME_NOT_FOUND —— 预期值, 见下"
    Say "                 0xC0000061=权限不足(缺 SeCreateGlobalPrivilege)"
    Say "                 0xC0000018=地址冲突  0xC000010A=对象已存在"
    Say "                 0xC0000141=STATUS_INVALID_ADDRESS(map 报这个 = 驱动自己拒绝了映射)"
    Say ""
    Say "     map= 那 8 个十六进制是 8 个桥的映射结果, 顺序固定:"
    Say "        [0..3]=Play1..Play4   [4..7]=Mic1..Mic4"
    Say "     0xC0000034 出现在这里表示 **这条线从来没有被任何插件用过** ——"
    Say "     驱动的桥是按需打开的, 没插件的线本来就找不到 section, 不是故障。"
    Say "     只有 mapped= 某一位为 0 且你确实在用那条线时才算问题。"
} catch {
    Say "     (读不到: 驱动还没上报过 —— 可能装的是 build 18 及更早, 或者设备没重启)"
}

# build 51: IPC 唤醒间隔 / 搬运耗时 / 环形缓冲溢出欠载统计
Say ""
Say "[1c] IPC 性能统计（注册表 Parameters\IpcStats，驱动 build 51+ 每 10 秒刷新）"
try {
    $regStatsPath = 'HKLM:\SYSTEM\CurrentControlSet\Services\BaiZeWdmDriver\Parameters'
    if (-not (Test-Path $regStatsPath)) { $regStatsPath = 'HKLM:\SYSTEM\CurrentControlSet\Services\VirtualAudioDriver\Parameters' }
    $stat = (Get-ItemProperty -Path $regStatsPath -Name IpcStats -ErrorAction Stop).IpcStats
    Say ("     " + $stat)
    Say "     active=2ms 活跃周期唤醒样本数  avg/max/p95/p99_us=唤醒间隔统计  copy_max_us=单次搬运最大耗时"
    Say "     ovf/und=8 路环形缓冲溢出/欠载事件数  ses=8 个桥当前绑定的 Session 号"
} catch {
    Say "     (读不到: 驱动可能早于 build 51，或尚未到达首次 10 秒刷新)"
}

# ---------------------------------------------------------------- 2) section
Say ""
Say "[2] IPC 共享内存 section 是否存在"
Say "    （驱动建成功 = 存在；全部不存在 = 驱动的桥初始化失败，插件必然 FILE_NOT_FOUND）"
# 直接用 Win32 OpenFileMapping 拿真实 GetLastError（.NET 的 OpenExisting 会把
# 权限不足也报成"不存在"，需要区分 0x2=名字找不到 / 0x5=权限不足）
if (-not ([System.Management.Automation.PSTypeName]'BzIpcProbe').Type) {
    Add-Type -Namespace '' -Name 'BzIpcProbe' -MemberDefinition @"
[DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
public static extern IntPtr OpenFileMappingW(uint access, bool inherit, string name);
[DllImport("kernel32.dll", SetLastError=true)]
public static extern bool CloseHandle(IntPtr h);
"@
}
function Probe-Section([string]$nm, [uint32]$access) {
    $h = [BzIpcProbe]::OpenFileMappingW($access, $false, $nm)
    if ($h -ne [IntPtr]::Zero) { [BzIpcProbe]::CloseHandle($h) | Out-Null; return 'OK' }
    return ('err=0x{0:X}' -f [Runtime.InteropServices.Marshal]::GetLastWin32Error())
}

$names = @()
foreach ($n in 1..4) {
    $names += "BaiZeRing$n"
    $names += "BaiZeMic$n"
}
$spellings = @('Global\{0}', 'Global\Global\{0}', 'Local\{0}', '{0}')
$any = $false
foreach ($base in $names) {
    $line = "    {0,-14} : " -f $base
    $hits = @()
    $detail = @()
    foreach ($sp in $spellings) {
        $nm = $sp -f $base
        $rw = Probe-Section $nm 0x0006     # FILE_MAP_READ|WRITE
        if ($rw -eq 'OK') { $hits += $nm } else { $detail += ("{0}:{1}" -f $nm, $rw) }
    }
    if ($hits.Count -gt 0) { $any = $true; $line += ("存在 -> " + ($hits -join ' , ')) }
    else { $line += ("不存在  [" + ($detail -join '  ') + "]") }
    Say $line
}
if (-not $any) {
    Say ""
    Say "    !! 一个都没有：驱动的 IPC 桥没有创建成功（或驱动版本不对）。"
    Say "       看上面的错误码: 0x2=名字找不到(命名空间/前缀问题)  0x5=权限不足(DACL/完整性级别)
       0xC1/0x5 之外的码也一并发我。"
}

# ---------------------------------------------------------------- 3) 设备
Say ""
Say "[3] BaiZe 音频设备"
$svc = Get-CimInstance Win32_SystemDriver -ErrorAction SilentlyContinue | Where-Object { $_.Name -eq 'BaiZeWdmDriver' -or $_.Name -eq 'VirtualAudioDriver' } | Select-Object -First 1
if ($svc) { Say ("    服务 {0}: {1}   ImagePath={2}" -f $svc.Name, $svc.State, $svc.PathName) }
else { Say "    服务 BaiZeWdmDriver: 未找到（驱动服务没装？）" }
$devs = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like '*BaiZe*' }
if ($devs) {
    $root = $devs | Where-Object { $_.InstanceId -like 'ROOT\*' } | Select-Object -First 1
    if ($root) {
        $dv = (Get-PnpDeviceProperty -InstanceId $root.InstanceId -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue).Data
        $di = (Get-PnpDeviceProperty -InstanceId $root.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath' -ErrorAction SilentlyContinue).Data
        Say ("    根设备 {0}: 驱动版本 {1}   INF {2}" -f $root.InstanceId, $dv, $di)
    }
    foreach ($d in $devs) { Say ("    {0,-28} {1,-10} {2}" -f $d.FriendlyName, $d.Status, $d.InstanceId) }
} else { Say "    没找到（设备管理器里没有 BaiZe 设备）" }

# ---------------------------------------------- 3b) 端点当前协商的格式
Say ""
Say "[3b] 端点当前协商的格式（MMDevices\Properties 的 PKEY_AudioEngine_DeviceFormat）"
# 端点实际在跑什么格式，只有音频服务知道：它把选定的 WAVEFORMATEX 以
# REG_BINARY 存在 MMDevices\Audio\{Render,Capture}\<guid>\Properties 里。
# 共享内存头里的 SampleRate/BlockAlign 是驱动在流打开时写进去的镜像值，插件
# 只有真的连上才看得到；这里读的是端点自己，所以没开 DAW 也能查。
$mmKey   = '{f19f064d-082c-4e27-bc73-688e3386f188},0'   # PKEY_AudioEngine_DeviceFormat
$oemKey  = '{e4870e26-3cc5-4cd2-ba46-ca0a9a70ed04},3'   # PKEY_AudioEngine_OEMFormat
$ctrlKey = '{b3f8fa53-0004-438e-9003-51a46e139bfc},6'   # Controller FriendlyName ("BaiZe WDM Driver")
$descKey = '{a45c254e-df1c-4efd-8020-67d146a850e0},2'   # PKEY_Device_DeviceDesc ("网易云" / "BaiZe Mic N")
$ifaceKey = '{233164c8-1b2c-4c7d-bc68-b671687a2567},1'  # PKEY_Endpoint_InterfacePath (waveplayN/wavemicN)
$fmtRows = 0
foreach ($kind in @('Render', 'Capture')) {
    $base = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\$kind"
    if (-not (Test-Path $base)) { continue }
    foreach ($dev in Get-ChildItem $base -ErrorAction SilentlyContinue) {
        $props = Join-Path $dev.PSPath 'Properties'
        if (-not (Test-Path $props)) { continue }
        $pv = Get-ItemProperty -Path $props -ErrorAction SilentlyContinue
        if (-not $pv) { continue }
        $ctrl = $null; $desc = $null; $blob = $null; $oem = $null; $iface = $null
        foreach ($pr in $pv.PSObject.Properties) {
            if ($pr.Name -eq $ctrlKey)  { $ctrl = $pr.Value }
            if ($pr.Name -eq $descKey)  { $desc = $pr.Value }
            if ($pr.Name -eq $mmKey)    { $blob = $pr.Value }
            if ($pr.Name -eq $oemKey)   { $oem  = $pr.Value }
            if ($pr.Name -eq $ifaceKey) { $iface = [string]$pr.Value }
        }
        # Match by interface path (waveplay/wavemic) so renamed endpoints are found too.
        if (("$ctrl $desc" -notlike '*BaiZe*') -and ($iface -notmatch '(?i)wave(play|mic)[1-4]')) { continue }
        $label = if ($desc) { [string]$desc } else { [string]$ctrl }
        $raw = if ($blob -is [byte[]] -and $blob.Length -ge 18) { $blob }
               elseif ($oem -is [byte[]] -and $oem.Length -ge 18) { $oem }
               else { $null }
        if ($raw) {
            $tag  = [BitConverter]::ToUInt16($raw, 0)
            $ch   = [BitConverter]::ToUInt16($raw, 2)
            $rate = [BitConverter]::ToUInt32($raw, 4)
            $bits = [BitConverter]::ToUInt16($raw, 14)
            if ($tag -eq 0xFFFE -and $raw.Length -ge 24) {
                $valid = [BitConverter]::ToUInt16($raw, 18)
                if ($valid -gt 0 -and $valid -le $bits) { $bits = $valid }
            }
            $mask = if ($tag -eq 0xFFFE -and $raw.Length -ge 24) { [BitConverter]::ToUInt32($raw, 20) } else { 0 }
            Say ("    {0,-7} {1,-26} {2,6} Hz / {3,2} bit / {4} ch  tag=0x{5:X4} mask=0x{6:X8}" -f $kind, $label, $rate, $bits, $ch, $tag, $mask)
            $fmtRows++
        } else {
            Say ("    {0,-7} {1,-26} (未写自定义格式 —— 由驱动默认协商 24bit/48kHz)" -f $kind, $label)
            $fmtRows++
        }
    }
}
if ($fmtRows -eq 0) { Say "    （没读到 BaiZe 端点 —— 设备没装或 MMDevices 里还没登记）" }
else { Say "    对照: 驱动接受 44100/48000/88200/96000/176400/192000 Hz, 24/32bit PCM, 2ch" }

# ---------------------------------------------------------------- 4) 插件日志
Say ""
Say "[4] 插件日志尾部  (%TEMP%\wdm_vst3_diag.log)"
$log = Join-Path $env:TEMP 'wdm_vst3_diag.log'
if (Test-Path $log) {
    Say ("    文件 {0}  ({1} 字节)" -f $log, (Get-Item $log).Length)
    Say "    ---- 最后 40 行 ----"
    Get-Content $log -Tail 40 -ErrorAction SilentlyContinue | ForEach-Object { Say ("    " + $_) }
} else { Say "    没有日志（插件还没运行过）" }

# ---------------------------------------------------------------- 输出
Say ""
Say "================== 结束：把以上全部内容发给我 =================="
$text = $out -join "`r`n"
Write-Host $text
$report = Join-Path ([Environment]::GetFolderPath('Desktop')) 'IPC自检报告.txt'
try { [System.IO.File]::WriteAllText($report, $text, (New-Object System.Text.UTF8Encoding($true))); Write-Host ""; Write-Host "已保存到桌面: $report" -ForegroundColor Green } catch { }
Write-Host ""
if ($Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) {
    Write-Host "按任意键关闭..." -ForegroundColor Yellow
    try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { }
}
exit 0
