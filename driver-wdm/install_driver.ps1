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

function Invoke-NativeCapture {
    # P1-3.4: native stderr with 2>&1 under $ErrorActionPreference='Stop' can be
    # turned into a terminating NativeCommandError in Windows PowerShell 5.1.
    # Run native tools with ErrorActionPreference=Continue and return code + text.
    param([Parameter(Mandatory)][string]$Exe, [Parameter(Mandatory)][string[]]$ArgList)
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = @(& $Exe @ArgList 2>&1 | ForEach-Object { ([string]$_).Trim() })
        return @{ Code = $LASTEXITCODE; Out = $out }
    } finally {
        $ErrorActionPreference = $prev
    }
}

function Test-DriverNodePresent([string]$hwId) {
    # Match by hardware ID with devcon (the actual PnP instance ID may be
    # ROOT\MEDIA\0001, so a Get-PnpDevice InstanceId prefix check is unreliable).
    try {
        $r = Invoke-NativeCapture -Exe $devcon -ArgList @('find', $hwId)
        return [bool]($r.Out | Where-Object { $_ -match '^(?i)ROOT\\' })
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
        $rr = Invoke-NativeCapture -Exe $devcon -ArgList @('remove', $hwId)
        $rc = $rr.Code
        if ($rc -eq 1 -and -not $retriedAudioSrv) {
            $retriedAudioSrv = $true
            Write-Host "  设备 $hwId 暂时被占用 (devcon=1)，尝试刷新 AudioSrv 释放句柄并重试移除..." -ForegroundColor Yellow
            try { Restart-Service -Name 'AudioSrv' -Force -ErrorAction SilentlyContinue } catch { }
            Start-Sleep -Milliseconds 900
            $rr = Invoke-NativeCapture -Exe $devcon -ArgList @('remove', $hwId)
            $rc = $rr.Code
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
    $dr = Invoke-NativeCapture -Exe $devcon -ArgList @('install', $infPath, 'ROOT\BaiZeWdmDriver')
    if ($dr.Code -eq 1) {
        Write-Host '  [注意] devcon 返回 1：设备已写入，但旧驱动仍被占用，需要重启电脑完成更新。' -ForegroundColor Yellow
        return 2
    }
    if ($dr.Code -ne 0) { throw "devcon 创建设备失败 (exit $($dr.Code))" }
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

function Test-LocalAdminAccount([string]$User) {
    try {
        $sid = (New-Object System.Security.Principal.NTAccount($User)).Translate(
            [System.Security.Principal.SecurityIdentifier]).Value
        if ($sid -eq 'S-1-5-18') { return $true }
        $members = @(Get-LocalGroupMember -SID 'S-1-5-32-544' -ErrorAction Stop)
        foreach ($m in $members) {
            if ($m.SID.Value -eq $sid) { return $true }
        }
        return $false
    } catch { return $false }
}

function Get-InteractiveTaskUser {
    $u = $null
    try {
        $mySession = (Get-Process -Id $PID).SessionId
        $all = @(Get-Process -Name explorer -ErrorAction SilentlyContinue |
                 Where-Object { $_.SessionId -ne 0 } | Sort-Object SessionId)
        # R-7: prefer the explorer in our own session (the active interactive
        # session); fall back to the smallest non-0 session.
        $explorers = @($all | Where-Object { $_.SessionId -eq $mySession })
        if ($explorers.Count -eq 0) { $explorers = $all }
        foreach ($ep in $explorers) {
            $ow = Get-CimInstance Win32_Process -Filter ("ProcessId=" + $ep.Id) -ErrorAction SilentlyContinue |
                  Invoke-CimMethod -MethodName GetOwner -ErrorAction SilentlyContinue
            if ($ow -and $ow.User) {
                if ($ow.Domain) { $u = "{0}\{1}" -f $ow.Domain, $ow.User } else { $u = [string]$ow.User }
                if ($u) { break }
            }
        }
    } catch { }
    if (-not $u) {
        try { $u = (Get-CimInstance Win32_ComputerSystem -ErrorAction Stop).UserName } catch { }
    }
    if (-not $u) { $u = if ($env:USERDOMAIN) { "$env:USERDOMAIN\$env:USERNAME" } else { $env:USERNAME } }
    return $u
}

function Register-PostRebootFormat {
    Write-Step ("登记重启后自动应用默认格式 ({0}bit / {1}Hz)" -f $Bits, $Rate)
    if (-not (Test-Path $formatPs)) { return }
    $psExe = Join-Path $sysDir 'WindowsPowerShell\v1.0\powershell.exe'
    $argLine = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "{0}" -Rate {1} -Bits {2} -Only All -WaitForEndpoints 25 -NoPause -DeleteTask BaiZeSetDefaultFormat' -f $formatPs, $Rate, $Bits
    $cmd = "`"$psExe`" $argLine"
    $registered = $false
    try {
        $taskUser = Get-InteractiveTaskUser
        $action    = New-ScheduledTaskAction -Execute $psExe -Argument $argLine
        $trigger   = New-ScheduledTaskTrigger -AtLogOn -User $taskUser
        # R-3: a standard user's "Highest" token is still a filtered standard
        # token; run the one-shot task as SYSTEM when the interactive user is not
        # a local administrator (HKLM/MMDevices and AudioSrv need admin rights).
        if (-not (Test-LocalAdminAccount -User $taskUser)) {
            $principal = New-ScheduledTaskPrincipal -UserId 'NT AUTHORITY\SYSTEM' -LogonType ServiceAccount -RunLevel Highest
            $principalText = "SYSTEM（交互用户 $taskUser 非管理员）"
        } else {
            $principal = New-ScheduledTaskPrincipal -UserId $taskUser -LogonType Interactive -RunLevel Highest
            $principalText = "$taskUser（最高权限）"
        }
        $settings  = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 3) -MultipleInstances IgnoreNew
        Register-ScheduledTask -TaskName 'BaiZeSetDefaultFormat' -Action $action -Trigger $trigger `
                               -Principal $principal -Settings $settings `
                               -Description 'Apply BaiZe endpoint default format once after reboot/logon.' `
                               -Force -ErrorAction Stop | Out-Null
        $registered = $true
        Write-Host "  已注册一次登录计划任务 BaiZeSetDefaultFormat（$principalText）"
    } catch {
        Write-Host ("  [警告] 计划任务注册失败：{0}" -f $_.Exception.Message) -ForegroundColor Yellow
    }
    if (-not $registered) {
        # Fallback: RunOnce (works for administrator logons that get the full token).
        $runOnceKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce'
        if (Test-Path $runOnceKey) {
            Set-ItemProperty -Path $runOnceKey -Name 'BaiZeSetDefaultFormat' -Value $cmd -Type String -ErrorAction SilentlyContinue
            Write-Host '  已回退写入 RunOnce，重启登录后将自动应用默认格式'
        }
    }
}

function Clear-PostRebootFormat {
    Remove-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce' -Name 'BaiZeSetDefaultFormat' -ErrorAction SilentlyContinue
    try {
        if (Get-ScheduledTask -TaskName 'BaiZeSetDefaultFormat' -ErrorAction SilentlyContinue) {
            Unregister-ScheduledTask -TaskName 'BaiZeSetDefaultFormat' -Confirm:$false -ErrorAction SilentlyContinue
        }
    } catch { }
}

function Wait-BaizeEndpoints {
    Write-Step '等待 Windows 音频端点就绪 (最多 15 秒)'
    $deadline = (Get-Date).AddSeconds(15)
    $ifaceKey = '{233164c8-1b2c-4c7d-bc68-b671687a2567},1'
    while ((Get-Date) -lt $deadline) {
        # Match by endpoint interface path (waveplayN / wavemicN), not by name:
        # the user may have renamed the endpoints, and phantom PnP nodes must not
        # be counted.
        $ready = 0
        foreach ($kind in @('Render', 'Capture')) {
            $base = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\$kind"
            if (-not (Test-Path $base)) { continue }
            foreach ($dev in Get-ChildItem $base -ErrorAction SilentlyContinue) {
                $state = 0
                try { $state = [int](Get-ItemProperty -Path $dev.PSPath -Name 'DeviceState' -ErrorAction SilentlyContinue).DeviceState } catch { }
                if ($state -ne 1) { continue }
                $pv = Get-ItemProperty -Path (Join-Path $dev.PSPath 'Properties') -ErrorAction SilentlyContinue
                if ($null -eq $pv) { continue }
                $iface = $null
                foreach ($pr in $pv.PSObject.Properties) {
                    if ($pr.Name -eq $ifaceKey) { $iface = [string]$pr.Value; break }
                }
                if ($iface -match '(?i)wave(play|mic)[1-4]') { $ready++ }
            }
        }
        if ($ready -ge 8) {
            Write-Host ("  已就绪 {0} 个端点" -f $ready)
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
        # P0-10: -PresentOnly is required -- otherwise a phantom node with
        # Status='Unknown' matches 'BaiZe*' and the installer returns exit 2.
        return Get-PnpDevice -FriendlyName 'BaiZe*' -PresentOnly -ErrorAction SilentlyContinue |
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
