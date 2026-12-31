#==============================================================================
# install_driver.ps1 - BaiZe Audio WDM virtual-audio driver installer logic.
#
# Called by the Inno Setup wrapper (setup.iss). Two-phase because the driver
# is TEST-SIGNED (WDKTestCert): Windows only loads it after "test signing"
# mode is enabled, and bcdedit changes only take effect after a reboot.
#
# Exit codes:
#   0 = installed & configured
#   2 = reboot required (test signing enabled, or in-use driver replaced)
#   3 = Secure Boot is ON (cannot enable test signing until disabled in BIOS)
#   1 = error
#==============================================================================
param(
    [string]$AppDir,
    [int]$Bits = 24,
    [int]$Rate = 48000
)

$ErrorActionPreference = 'Stop'
$logFile = Join-Path $env:TEMP 'baize_setup_install.log'
try { Start-Transcript -Path $logFile -Force | Out-Null } catch { }

if ($Bits -notin @(24, 32)) { $Bits = 24 }
if ($Rate -notin @(44100, 48000, 88200, 96000, 176400, 192000)) { $Rate = 48000 }

$sysDir    = if ([IntPtr]::Size -eq 4 -and (Test-Path "$env:WINDIR\Sysnative")) { "$env:WINDIR\Sysnative" } else { "$env:WINDIR\System32" }
$bcdedit   = Join-Path $sysDir 'bcdedit.exe'
$certutil  = Join-Path $sysDir 'certutil.exe'
$pnputil   = Join-Path $sysDir 'pnputil.exe'

$sysPath   = Join-Path $AppDir 'driver\BaiZeWdmDriver.sys'
$infPath   = Join-Path $AppDir 'driver\BaiZeWdmDriver.inf'
$certPath  = Join-Path $AppDir 'driver\WDKTestCert.cer'
$devcon    = Join-Path $AppDir 'tools\devcon.exe'
$renamerPs = Join-Path $AppDir 'renamer\install_task.ps1'
$formatPs  = Join-Path $AppDir 'set_default_format_com.ps1'

function Write-Step([string]$m) { Write-Host "`n=== $m ===" -ForegroundColor Cyan }

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $p  = New-Object Security.Principal.WindowsPrincipal($id)
    return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-IsTestMode {
    try {
        $out = (& $bcdedit /enum '{current}' 2>&1 | Out-String)
        return ($out -match '(?i)testsigning\s+(yes|on|是|开)')
    } catch { return $false }
}

function Test-SecureBootOn {
    try { return [bool](Confirm-SecureBootUEFI -ErrorAction Stop) } catch { return $false }
}

function Install-Cert {
    Write-Step '安装测试证书 (Root + TrustedPublisher)'
    & $certutil -addstore -f Root $certPath | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "certutil -addstore Root 失败 (exit $LASTEXITCODE)" }
    & $certutil -addstore -f TrustedPublisher $certPath | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "certutil -addstore TrustedPublisher 失败 (exit $LASTEXITCODE)" }
    Write-Host '  完成'
}

function Enable-TestMode {
    Write-Step '开启测试签名模式'
    & $bcdedit /set testsigning on
    if ($LASTEXITCODE -ne 0) { throw "bcdedit /set testsigning on 失败 (exit $LASTEXITCODE)" }
    Write-Host '  完成'
}

function Test-DriverNodePresent([string]$hwId) {
    # Match by hardware ID with devcon (the actual PnP instance ID may be
    # ROOT\MEDIA\0001, so a Get-PnpDevice InstanceId prefix check is unreliable).
    try {
        $out = @(& $devcon find $hwId 2>&1 | ForEach-Object { ([string]$_).Trim() })
        return [bool]($out | Where-Object { $_ -match '^(?i)ROOT\\' })
    } catch { return $false }
}

function Remove-OldDriver {
    Write-Step '清理旧驱动'
    $retriedAudioSrv = $false
    $allRemoved = $true
    foreach ($hwId in @('ROOT\BaiZeWdmDriver', 'ROOT\VirtualAudioDriver')) {
        if (-not (Test-DriverNodePresent $hwId)) {
            Write-Host "  未发现旧设备节点 $hwId"
            continue
        }
        & $devcon remove $hwId 2>&1 | Out-Null
        $rc = $LASTEXITCODE
        if ($rc -eq 1 -and -not $retriedAudioSrv) {
            $retriedAudioSrv = $true
            Write-Host "  设备 $hwId 暂时被占用 (devcon=1)，尝试刷新 AudioSrv 释放句柄并重试移除..." -ForegroundColor Yellow
            try { Restart-Service -Name 'AudioSrv' -Force -ErrorAction SilentlyContinue } catch { }
            Start-Sleep -Milliseconds 900
            & $devcon remove $hwId 2>&1 | Out-Null
            $rc = $LASTEXITCODE
        }
        if ($rc -eq 0) {
            Write-Host "  已移除旧设备节点 $hwId"
        } else {
            $allRemoved = $false
            Write-Host "  [警告] 旧设备节点 $hwId 未能热移除 (devcon=$rc)，将跳过 devcon install 避免创建重复设备节点。" -ForegroundColor Yellow
        }
    }
    $lines = @(& $pnputil /enum-drivers | ForEach-Object { $_.Trim() })
    for ($i = 1; $i -lt $lines.Count; $i++) {
        $cur  = ($lines[$i]   -split ':', 2)[1]
        $prev = ($lines[$i-1] -split ':', 2)[1]
        if (-not $cur -or -not $prev) { continue }
        if ($cur.Trim() -match '(?i)^(baizewdmdriver|virtualaudiodriver)\.inf$' -and $prev.Trim() -match '^oem\d+\.inf$') {
            Write-Host "  删除旧驱动包 $($prev.Trim())"
            & $pnputil /delete-driver $prev.Trim() /uninstall /force | Out-Null
        }
    }
    return $allRemoved
}

function Install-Driver {
    param([bool]$OldDriverBlocked = $false)
    Write-Step '安装驱动包 (pnputil)'
    $needReboot = $false
    & $pnputil /add-driver $infPath /install
    $rc = $LASTEXITCODE
    if ($rc -eq 3010) {
        Write-Host '  驱动包已入库，系统提示需要重启 (3010)' -ForegroundColor Yellow
        $needReboot = $true
    } elseif ($rc -ne 0) {
        throw "pnputil /add-driver 失败 (exit $rc)"
    }
    Write-Host '  驱动包已入 DriverStore'

    if ($OldDriverBlocked) {
        Write-Host '  [注意] 旧设备节点未能热移除：驱动包已入库更新，跳过 devcon install（避免再创建一个 ROOT\BaiZeWdmDriver 节点），请重启电脑完成生效。' -ForegroundColor Yellow
        return 2
    }

    Write-Step '创建设备 ROOT\BaiZeWdmDriver'
    & $devcon install $infPath ROOT\BaiZeWdmDriver
    if ($LASTEXITCODE -eq 1) {
        Write-Host '  [注意] devcon 返回 1：设备已写入，但旧驱动仍被占用，需要重启电脑完成更新。' -ForegroundColor Yellow
        return 2
    }
    if ($LASTEXITCODE -ne 0) { throw "devcon 创建设备失败 (exit $LASTEXITCODE)" }
    Write-Host '  设备已创建'
    if ($needReboot) { return 2 }
    return 0
}

function Invoke-Renamer {
    param([switch]$NoApply)
    Write-Step '应用端点改名 (并注册开机自动重应用)'
    if (Test-Path $renamerPs) {
        $args = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $renamerPs)
        if ($NoApply) { $args += '-NoApply' }
        & powershell @args
        if ($LASTEXITCODE -ne 0) { throw "端点改名脚本失败 (exit $LASTEXITCODE)" }
    }
}

function Register-PostRebootFormat {
    Write-Step ("登记重启后自动应用默认格式 ({0}bit / {1}Hz)" -f $Bits, $Rate)
    if (-not (Test-Path $formatPs)) { return }
    $psExe = Join-Path $sysDir 'WindowsPowerShell\v1.0\powershell.exe'
    $cmd = "`"$psExe`" -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$formatPs`" -Rate $Rate -Bits $Bits -Only All -WaitForEndpoints 25 -NoPause"
    $runOnceKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce'
    if (Test-Path $runOnceKey) {
        Set-ItemProperty -Path $runOnceKey -Name 'BaiZeSetDefaultFormat' -Value $cmd -Type String -ErrorAction SilentlyContinue
        Write-Host '  已写入 RunOnce，重启登录后将自动应用默认格式'
    }
}

function Clear-PostRebootFormat {
    Remove-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce' -Name 'BaiZeSetDefaultFormat' -ErrorAction SilentlyContinue
}

function Wait-BaizeEndpoints {
    Write-Step '等待 Windows 音频端点就绪 (最多 15 秒)'
    $deadline = (Get-Date).AddSeconds(15)
    while ((Get-Date) -lt $deadline) {
        $eps = @(Get-PnpDevice -Class AudioEndpoint -Status OK -ErrorAction SilentlyContinue |
                 Where-Object { $_.FriendlyName -like '*BaiZe*' })
        if ($eps.Count -ge 8) {
            Write-Host ("  已就绪 {0} 个端点" -f $eps.Count)
            return
        }
        Start-Sleep -Milliseconds 500
    }
    Write-Host '  [注意] 等待超时，继续执行后续步骤' -ForegroundColor Yellow
}

function Invoke-DefaultFormat {
    Write-Step ("设置默认音频格式 ({0}bit / {1}Hz)" -f $Bits, $Rate)
    if (Test-Path $formatPs) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File $formatPs -Rate $Rate -Bits $Bits -Only All -NoPause
        if ($LASTEXITCODE -ne 0) {
            Write-Host "  [注意] 默认格式设置返回 $LASTEXITCODE，可在 BaiZeControl 中手动一键设置。" -ForegroundColor Yellow
        }
    }
}

function Get-BaizeDeviceState {
    try {
        return Get-PnpDevice -FriendlyName 'BaiZe*' -ErrorAction SilentlyContinue |
               Where-Object { $_.Class -eq 'MEDIA' -or $_.FriendlyName -match 'WDM Driver' } |
               Select-Object -First 1
    } catch { return $null }
}

function Test-DeviceOk {
    $d = Get-BaizeDeviceState
    return ($null -ne $d -and $d.Status -eq 'OK')
}

#------------------------------------------------------------------------------
$exitCode = 0
try {
    if (-not $AppDir -or -not (Test-Path $infPath)) {
        Write-Error "找不到驱动文件: $infPath"
        $exitCode = 1
    } elseif (-not (Test-Admin)) {
        Write-Error '需要管理员权限'
        $exitCode = 1
    } elseif (-not (Test-IsTestMode)) {
        if (Test-SecureBootOn) {
            Write-Host '检测到 Secure Boot（安全启动）处于开启状态，无法开启测试签名模式。' -ForegroundColor Red
            $exitCode = 3
        } else {
            Install-Cert
            Enable-TestMode
            Write-Host '已开启"测试签名模式"，请重启电脑后再运行一次本安装程序。' -ForegroundColor Yellow
            $exitCode = 2
        }
    } else {
        Install-Cert
        $oldDriverBlocked = -not (Remove-OldDriver)
        $instRc = Install-Driver -OldDriverBlocked $oldDriverBlocked
        if ($instRc -eq 2) {
            Invoke-Renamer -NoApply
            Register-PostRebootFormat
            Write-Host '驱动已写入，因旧驱动仍在占用，请重启电脑使新驱动生效（重启后将自动应用改名与默认格式）。' -ForegroundColor Yellow
            $exitCode = 2
        } else {
            Wait-BaizeEndpoints
            Invoke-Renamer
            Invoke-DefaultFormat
            $devState = Get-BaizeDeviceState
            if ($null -ne $devState -and $devState.Status -eq 'OK') {
                Clear-PostRebootFormat
                Write-Host '驱动安装与格式配置全部完成！' -ForegroundColor Green
                $exitCode = 0
            } else {
                Register-PostRebootFormat
                $prob = if ($devState) { "$($devState.Status) / $($devState.Problem)" } else { '未找到设备' }
                Write-Host "设备当前状态异常 ($prob)，通常因旧服务尚未完全卸载，需要重启电脑生效。" -ForegroundColor Yellow
                $exitCode = 2
            }
        }
    }
} catch {
    Write-Host ("安装失败: {0}" -f $_.Exception.Message) -ForegroundColor Red
    $exitCode = 1
} finally {
    try { Stop-Transcript | Out-Null } catch { }
}
exit $exitCode
