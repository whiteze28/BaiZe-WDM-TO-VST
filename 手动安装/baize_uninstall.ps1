<#
  BaiZe WDM 一键卸载
  ==================================================================
  双击同目录的「一键卸载.bat」（会自动请求管理员权限）。

  顺序：
    1) 先把已有的蓝屏 dump 收进 dumps\（免得被清掉）
    2) 保证 minidump 落盘 + 把「蓝屏后自动重启」关掉（这样能看到 STOP CODE）
    3) 打印当前设备/驱动状态快照
    4) 移除设备 ROOT\VirtualAudioDriver     <-- 这一步就是崩溃现场
    5) 从 DriverStore 删除驱动包 oemNN.inf
    6) 清掉端点改名程序（开机启动项 + 计划任务）

  !! 警告 !! 目前「移除设备」这一步在 VM 上会蓝屏（正在排查）。
  想复现并抓到 dump，就一直让脚本跑下去；蓝屏后用「抓蓝屏信息.bat」收 dump。
  脚本可重复运行：重启后再跑一次就能把残留清干净。

  参数：
    -KeepAutoReboot  不关「蓝屏后自动重启」（默认关掉，方便看停止代码）
    -KeepRenamer     保留端点改名程序
    -DryRun          只打印要执行的命令，不动系统
#>
[CmdletBinding()]
param(
    [switch]$KeepAutoReboot,
    [switch]$KeepRenamer,
    [switch]$DryRun
)

$ErrorActionPreference = 'Continue'
$ROOT = $PSScriptRoot
$failCount = 0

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

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-Payload {
    $cands = @(
        (Join-Path $ROOT '01_驱动'),
        (Join-Path $ROOT 'driver-package')
    )
    foreach ($c in $cands) {
        if ((Test-Path (Join-Path $c 'BaiZeWdmDriver.inf')) -or (Test-Path (Join-Path $c 'VirtualAudioDriver.inf'))) { return $c }
    }
    return $null
}

function Get-BaizeDevice {
    return Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
           Where-Object { $_.FriendlyName -match 'BaiZe|VirtualAudioDriver|BaiZeWdmDriver' -or $_.InstanceId -like 'ROOT\BAIZEWDMDRIVER*' -or $_.InstanceId -like 'ROOT\VIRTUALAUDIODRIVER*' }
}

# ============================================================ 开场
Write-Host ''
Write-Host '  BaiZe WDM 虚拟声卡 · 一键卸载' -ForegroundColor Magenta
if ($DryRun) { Write-Host '  ** DRYRUN 预览模式：不会真正改动系统 **' -ForegroundColor Yellow }

if (-not (Test-Admin) -and -not $DryRun) {
    Bad '当前不是管理员权限。请关掉这个窗口，双击「一键卸载.bat」（它会自动提权）。'
    exit 1
}

$driverDir = Get-Payload
$devcon = $null
if ($driverDir) { $devcon = Join-Path $driverDir 'devcon.exe' }
if (-not $devcon -or -not (Test-Path $devcon)) {
    # 退回用系统的 pnputil 删包，但移除设备必须有 devcon
    Warn '没找到 devcon.exe（应放在 01_驱动\ 或 driver-package\ 里）'
}

# ============================================================ 1. 先收 dump
Step '步骤 1/6 · 先把已有的蓝屏 dump 收出来'
$gd = Join-Path $ROOT 'baize_getdump.ps1'
if (Test-Path $gd) {
    if ($DryRun) { Info ("DRYRUN: powershell -File {0} -Quiet" -f $gd) }
    else { & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $gd -Quiet 2>&1 | ForEach-Object { Info ([string]$_) } }
} else {
    Warn '找不到 baize_getdump.ps1，跳过 dump 采集'
}

# ============================================================ 2. 蓝屏现场设置
Step '步骤 2/6 · 蓝屏现场设置'
$ccKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl'
$curDump = (Get-ItemProperty -Path $ccKey -Name CrashDumpEnabled -ErrorAction SilentlyContinue).CrashDumpEnabled
if ($null -eq $curDump) { $curDump = -1 }
if ($curDump -eq 0) {
    if (-not $DryRun) { Set-ItemProperty -Path $ccKey -Name CrashDumpEnabled -Value 3 -Type DWord }
    OK '已把转储类型从「无」改为「小内存转储 (minidump)」'
} else {
    OK ("转储类型 = {0}（不变）" -f $curDump)
}
if (-not $DryRun) { Set-ItemProperty -Path $ccKey -Name LogEvent -Value 1 -Type DWord -ErrorAction SilentlyContinue }

$autoReboot = (Get-ItemProperty -Path $ccKey -Name AutoReboot -ErrorAction SilentlyContinue).AutoReboot
if (-not $KeepAutoReboot) {
    if ($autoReboot -ne 0) {
        if (-not $DryRun) { Set-ItemProperty -Path $ccKey -Name AutoReboot -Value 0 -Type DWord }
        OK '已关闭「蓝屏后自动重启」：蓝屏画面会停住，能看到 STOP CODE（按电源键/重置即可重启）'
    } else {
        OK '「蓝屏后自动重启」本来就是关的'
    }
} else {
    Info ("保持 AutoReboot = {0}" -f $autoReboot)
}

# ============================================================ 3. 现状
Step '步骤 3/6 · 卸载前状态快照'
$dev = Get-BaizeDevice
if ($dev) {
    foreach ($d in @($dev)) { Info ("{0}  [{1}]  {2}" -f $d.FriendlyName, $d.Status, $d.InstanceId) }
} else {
    Warn '当前没有 BaiZe 设备（可能已经卸载过）'
}
$pkgs = @()
if (-not $DryRun) {
    $lines = @(& pnputil /enum-drivers 2>&1 | ForEach-Object { ([string]$_).Trim() })
    for ($i = 1; $i -lt $lines.Count; $i++) {
        $cur  = ($lines[$i]   -split ':', 2)[1]
        $prev = ($lines[$i-1] -split ':', 2)[1]
        if (-not $cur -or -not $prev) { continue }
        if ($cur.Trim() -match '(?i)^(baizewdmdriver|virtualaudiodriver)\.inf$' -and $prev.Trim() -match '^oem\d+\.inf$') { $pkgs += $prev.Trim() }
    }
}
if ($pkgs.Count -gt 0) { Info ("DriverStore 里的驱动包: {0}" -f ($pkgs -join ', ')) }
else { Info 'DriverStore 里没有本驱动包' }

# ============================================================ 4. 移除设备
Step '步骤 4/6 · 移除设备 ROOT\BaiZeWdmDriver / ROOT\VirtualAudioDriver'
$needsReboot = $false
foreach ($hwId in @('ROOT\BaiZeWdmDriver', 'ROOT\VirtualAudioDriver')) {
    if ($devcon -and (Test-Path $devcon)) {
        $rc = Run $devcon @('remove', $hwId)
        if ($rc -eq 0) { OK ("设备 {0} 已移除" -f $hwId) }
        elseif ($rc -eq 1) { Warn ("devcon remove {0} 返回 1（设备正被占用，需要重启完成移除）" -f $hwId); $needsReboot = $true }
        else { Info ("devcon remove {0} 返回 {1}" -f $hwId, $rc) }
    } else {
        $rc = Run 'pnputil.exe' @('/remove-device', '/deviceid', $hwId)
        if ($rc -eq 3010) { Warn ("pnputil 移除 {0} 需要重启生效 (3010)" -f $hwId); $needsReboot = $true }
        elseif (-not $DryRun -and $rc -ne 0 -and $dev) {
            Info ("pnputil /remove-device {0} 返回 {1}" -f $hwId, $rc)
        }
    }
}

# ============================================================ 5. 删驱动包
Step '步骤 5/6 · 从 DriverStore 删除驱动包'
if ($pkgs.Count -eq 0 -and -not $DryRun) {
    Info '没有需要删除的驱动包'
}
foreach ($p in $pkgs) {
    Info ("删除 {0} ..." -f $p)
    $rc = Run 'pnputil.exe' @('/delete-driver', $p, '/uninstall', '/force')
    if ($rc -eq 0) { OK ("{0} 已删除" -f $p) }
    elseif ($rc -eq 3010) { Warn ("{0} 已卸载，需要重启计算机完成清理 (3010)" -f $p); $needsReboot = $true }
    else { Bad ("删除 {0} 返回 {1}" -f $p, $rc); $failCount++ }
}

# ============================================================ 6. 端点改名
Step '步骤 6/6 · 端点改名程序'
if ($KeepRenamer) {
    Info '保留端点改名程序 (-KeepRenamer)'
} else {
    $startup = [Environment]::GetFolderPath('Startup')
    $exe = Join-Path $startup 'BaiZeEndpointRenamer.exe'
    if (Test-Path $exe) {
        if (-not $DryRun) { Remove-Item $exe -Force -ErrorAction SilentlyContinue }
        OK '已移除启动文件夹里的 BaiZeEndpointRenamer.exe'
    } else { Info '启动文件夹里没有改名程序' }
    if (-not $DryRun) {
        Remove-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce' -Name 'BaiZeSetDefaultFormat' -ErrorAction SilentlyContinue
        foreach ($tn in @('BaiZeEndpointRenamer', 'BaiZeSetDefaultFormat')) {
            $t = Get-ScheduledTask -TaskName $tn -ErrorAction SilentlyContinue
            if ($t) {
                Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
                OK ("已删除计划任务 {0}" -f $tn)
            } else { Info ("没有 {0} 计划任务" -f $tn) }
        }
        # 计划任务指向 %ProgramData%\BaiZeAudio\BaizeEndpointRenamer.exe（提权副本）
        $pdDir = Join-Path $env:ProgramData 'BaiZeAudio'
        if (Test-Path $pdDir) {
            Remove-Item $pdDir -Recurse -Force -ErrorAction SilentlyContinue
            if (Test-Path $pdDir) { Bad '未能删除 ProgramData\BaiZeAudio（可能被占用）'; $failCount++ }
            else { OK '已删除 ProgramData\BaiZeAudio\BaizeEndpointRenamer.exe' }
        } else { Info 'ProgramData\BaiZeAudio 不存在' }
        $stageRoot = Join-Path $env:ProgramData 'BaiZeWDM'
        if (Test-Path $stageRoot) {
            Remove-Item $stageRoot -Recurse -Force -ErrorAction SilentlyContinue
            if (-not (Test-Path $stageRoot)) { OK '已删除 ProgramData\BaiZeWDM 暂存目录' }
        }
    }
}

# ============================================================ 验证
Step '验证'
Start-Sleep -Seconds 2
if (-not $DryRun) {
    $dev = Get-BaizeDevice
    if ($dev) {
        if ($needsReboot) {
            Warn ("仍有 {0} 个设备等待重启清理（重启电脑即可彻底生效）：" -f @($dev).Count)
            foreach ($d in @($dev)) { Info ("{0}  [{1}]" -f $d.FriendlyName, $d.Status) }
        } else {
            Bad ("还剩 {0} 个设备没清掉：" -f @($dev).Count)
            foreach ($d in @($dev)) { Info ("{0}  [{1}]" -f $d.FriendlyName, $d.Status) }
            Info '→ 重启后再运行一次本脚本即可清干净。'
            $failCount++
        }
    } else {
        OK '设备已清空'
    }
} else {
    Info 'DRYRUN: 跳过卸载后设备验证'
}

Write-Host ''
if ($failCount -gt 0) {
    Write-Host ('=' * 70) -ForegroundColor Red
    Write-Host ("  卸载未完全成功（{0} 项失败）" -f $failCount) -ForegroundColor Red
    Write-Host ('=' * 70) -ForegroundColor Red
    exit 1
}
Write-Host ('=' * 70) -ForegroundColor Green
Write-Host '  卸载流程结束' -ForegroundColor Green
Write-Host ('=' * 70) -ForegroundColor Green
Info '如果是从蓝屏后重启过来的：'
Info '  1. 双击「抓蓝屏信息.bat」→ 生成 .\dumps\蓝屏报告.txt + *.dmp'
Info '  2. 把整个 dumps 文件夹交给开发（有 dump 就能定位到具体函数）'
Info '  3. 然后可以再运行一次「一键卸载.bat」把残留清干净'
if ($needsReboot) {
    Write-Host ('=' * 70) -ForegroundColor Yellow
    Write-Host '  卸载已完成，但需要重启电脑使驱动清理彻底生效（退出码 2）' -ForegroundColor Yellow
    Write-Host ('=' * 70) -ForegroundColor Yellow
    exit 2
}
exit 0
