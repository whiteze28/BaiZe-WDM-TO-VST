<#
  BaiZe 蓝屏信息采集
  ==================================================================
  双击同目录的「抓蓝屏信息.bat」（会自动请求管理员权限）。

  做三件事：
    1) 从事件日志里读出最近几次蓝屏的停止代码（STOP CODE）
    2) 把 C:\Windows\Minidump\*.dmp 拷到本目录下的 dumps\ 文件夹
    3) 生成 dumps\蓝屏报告.txt，包含停止代码 + dump 列表 + 当前驱动状态

  参数：
    -Quiet   只做采集，不打印长报告（供「一键卸载」调用）
    -Full    连 C:\Windows\MEMORY.DMP（可能几百 MB~1.5GB）一起拷

  采集完把 dumps 文件夹（或蓝屏报告.txt + .dmp）交给开发即可。
#>
[CmdletBinding()]
param(
    [switch]$Quiet,
    [switch]$Full
)

$ErrorActionPreference = 'Continue'
$ROOT = $PSScriptRoot
$dumpSrc = 'C:\Windows\Minidump'
$dumpDst = Join-Path $ROOT 'dumps'
$report  = Join-Path $dumpDst '蓝屏报告.txt'
$script:lines = New-Object System.Collections.Generic.List[string]

function Emit([string]$t, [string]$color = 'Gray') {
    $script:lines.Add($t) | Out-Null
    if (-not $Quiet) { Write-Host $t -ForegroundColor $color }
}
function Step([string]$t) {
    if ($Quiet) { Emit $t } else { Write-Host ''; Write-Host ("=" * 70) -ForegroundColor DarkCyan; Write-Host "  $t" -ForegroundColor Cyan; Write-Host ("=" * 70) -ForegroundColor DarkCyan }
    $script:lines.Add($t) | Out-Null
}

if (-not (Test-Path $dumpDst)) { New-Item -ItemType Directory -Path $dumpDst -Force | Out-Null }

Write-Host ''
Write-Host '  BaiZe 蓝屏信息采集' -ForegroundColor Magenta

# ---------------------------------------------------------------- 1. 停止代码
Step '1) 最近的蓝屏停止代码（事件日志）'
$found = 0
try {
    $evts = Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='Microsoft-Windows-WER-SystemErrorReporting'; Id=1001} -MaxEvents 8 -ErrorAction Stop
} catch { $evts = @() }
foreach ($e in $evts) {
    $found++
    $msg = ($e.Message -replace "`r`n", ' ')
    Emit ("  [{0}] {1}" -f $e.TimeCreated.ToString('yyyy-MM-dd HH:mm:ss'), $msg) 'Yellow'
}
if ($found -eq 0) { Emit '  事件日志里没有找到蓝屏记录（可能被快照回滚或被清空）。' }

# Kernel-Power 41 里也带 BugcheckCode（0 表示不是蓝屏）
try {
    $kp = Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='Microsoft-Windows-Kernel-Power'; Id=41} -MaxEvents 8 -ErrorAction Stop
    $any = $false
    foreach ($e in $kp) {
        $p = $e.Properties
        $code = 0
        if ($p.Count -gt 13) { $code = [int]$p[13].Value }
        if ($code -ne 0) {
            if (-not $any) { Emit '  --- Kernel-Power 41 里的 BugcheckCode ---' 'DarkGray'; $any = $true }
            Emit ("  [{0}] 0x{1:x8}" -f $e.TimeCreated.ToString('yyyy-MM-dd HH:mm:ss'), $code) 'Yellow'
        }
    }
} catch { }

# ---------------------------------------------------------------- 2. 拷 dump
Step '2) 收集 minidump 文件'
$dumps = @()
$readErr = $false
try {
    # .NET API：无权限时一定抛异常（PowerShell 的 Get-ChildItem 通配符会静默返回空）
    $paths = [System.IO.Directory]::GetFiles($dumpSrc, '*.dmp')
    $dumps = @($paths | ForEach-Object { Get-Item -LiteralPath $_ } | Sort-Object LastWriteTime -Descending)
} catch {
    $readErr = $true
    Emit ("  读不到 {0}：{1}" -f $dumpSrc, $_.Exception.Message) 'Red'
    Emit '  → 请用管理员身份运行（双击「抓蓝屏信息.bat」会自动提权）。' 'Red'
}
if ($dumps.Count -gt 0) {
    foreach ($f in $dumps) {
        try {
            Copy-Item $f.FullName $dumpDst -Force -ErrorAction Stop
            Emit ("  已拷出 {0}  ({1:N0} 字节, {2})" -f $f.Name, $f.Length, $f.LastWriteTime) 'Green'
        } catch {
            Emit ("  拷贝失败 {0}：{1}" -f $f.Name, $_.Exception.Message) 'Red'
        }
    }
} elseif (-not $readErr) {
    Emit '  没有 .dmp 文件。' 'Yellow'
    Emit '  → 若确实蓝屏过却没有 dump：确认转储类型不是「无」：' 'Yellow'
    Emit '     系统属性 → 高级 → 启动和故障恢复 → 设置 → 写入调试信息 = 小内存转储(256KB)' 'Yellow'
    Emit '     或运行「一键安装.bat」也会自动打开 minidump。' 'Yellow'
}

if ($Full) {
    $mem = 'C:\Windows\MEMORY.DMP'
    if (Test-Path $mem) {
        $sz = (Get-Item $mem).Length
        Emit ("  拷贝 MEMORY.DMP（{0:N0} 字节）..." -f $sz) 'Yellow'
        try { Copy-Item $mem (Join-Path $dumpDst 'MEMORY.DMP') -Force -ErrorAction Stop; Emit '  完成' 'Green' }
        catch { Emit ("  MEMORY.DMP 拷贝失败：{0}" -f $_.Exception.Message) 'Red' }
    } else {
        Emit '  C:\Windows\MEMORY.DMP 不存在（转储类型不是「内核/完整」时不会有它）。'
    }
}

# ---------------------------------------------------------------- 3. 现场状态
Step '3) 当前驱动/端点状态（现场快照）'
$dev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -match 'BaiZe|VirtualAudioDriver' }
if ($dev) {
    foreach ($d in @($dev)) { Emit ("  设备: {0}  [{1}]  {2}" -f $d.FriendlyName, $d.Status, $d.InstanceId) }
} else {
    Emit '  设备管理器里当前没有 BaiZe 设备（说明设备已卸载）。'
}
$pkgs = @()
try {
    # 注意：局部变量不能叫 $lines —— 它与 $script:lines（报告缓冲）同名会互相覆盖
    $pkgLines = @(& pnputil /enum-drivers 2>&1 | ForEach-Object { ([string]$_).Trim() })
    for ($i = 1; $i -lt $pkgLines.Count; $i++) {
        $cur  = ($pkgLines[$i]   -split ':', 2)[1]
        $prev = ($pkgLines[$i-1] -split ':', 2)[1]
        if (-not $cur -or -not $prev) { continue }
        if ($cur.Trim() -match '(?i)^(baizewdmdriver|virtualaudiodriver)\.inf$') { $pkgs += $prev.Trim() }
    }
} catch { }
if ($pkgs.Count -gt 0) { Emit ("  DriverStore 里还有驱动包: {0}" -f ($pkgs -join ', ')) }
else { Emit '  DriverStore 里没有 virtualaudiodriver.inf 驱动包。' }

try {
    $ts = (& bcdedit /enum '{current}' 2>&1 | Out-String)
    if ($ts -match '(?i)testsigning\s+(yes|on|是|开)') { Emit '  测试签名模式: 开启' } else { Emit '  测试签名模式: 关闭' }
} catch { }

# ---------------------------------------------------------------- 报告 + 收尾
$header = @(
    '==========================================================',
    ('BaiZe WDM 蓝屏报告   {0}' -f (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')),
    ('机器: {0}   用户: {1}' -f $env:COMPUTERNAME, $env:USERNAME),
    '=========================================================='
)
[System.IO.File]::WriteAllLines($report, ($header + $script:lines), (New-Object System.Text.UTF8Encoding($true)))

if (-not $Quiet) {
    Write-Host ''
    Write-Host ('=' * 70) -ForegroundColor Green
    Write-Host '  采集完成' -ForegroundColor Green
    Write-Host ('=' * 70) -ForegroundColor Green
    Write-Host ("  dumps 文件夹：{0}" -f $dumpDst) -ForegroundColor White
    Write-Host ("  报告文件    ：{0}" -f $report) -ForegroundColor White
    Write-Host '  把整个 dumps 文件夹（或里面的 .dmp）交给开发即可定位到具体函数。' -ForegroundColor Yellow
}
exit 0
