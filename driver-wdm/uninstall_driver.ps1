#==============================================================================
# uninstall_driver.ps1 - remove the BaiZe WDM virtual-audio driver.
#
# Called by the Inno Setup uninstaller (BEFORE {app} files are deleted, i.e. at
# the usUninstall step) so devcon.exe is still available.
#==============================================================================
param(
    [string]$AppDir
)

$ErrorActionPreference = 'Continue'
$logFile = Join-Path $env:TEMP 'baize_setup_uninstall.log'
try { Start-Transcript -Path $logFile -Force | Out-Null } catch { }

$failCount = 0
$needsReboot = $false
$sysDir  = if ([IntPtr]::Size -eq 4 -and (Test-Path "$env:WINDIR\Sysnative")) { "$env:WINDIR\Sysnative" } else { "$env:WINDIR\System32" }
$pnputil = Join-Path $sysDir 'pnputil.exe'
$devcon  = Join-Path $AppDir 'tools\devcon.exe'

$retriedAudioSrv = $false
foreach ($hwId in @('ROOT\BaiZeWdmDriver', 'ROOT\VirtualAudioDriver')) {
    if (Test-Path $devcon) {
        Write-Host ("移除设备 {0} ..." -f $hwId)
        & $devcon remove $hwId 2>&1 | Out-Null
        $rc = $LASTEXITCODE
        if ($rc -eq 1 -and -not $retriedAudioSrv) {
            $retriedAudioSrv = $true
            Write-Host ("  devcon remove {0} 返回 1，尝试刷新 AudioSrv 释放句柄后重试..." -f $hwId)
            try { Restart-Service -Name 'AudioSrv' -Force -ErrorAction SilentlyContinue } catch { }
            Start-Sleep -Milliseconds 900
            & $devcon remove $hwId 2>&1 | Out-Null
            $rc = $LASTEXITCODE
        }
        if ($rc -eq 1) {
            Write-Host ("  devcon remove {0} 返回 1：需要重启完成设备移除。" -f $hwId)
            $needsReboot = $true
        } elseif ($rc -notin @(0, 2)) {
            Write-Host ("  devcon remove {0} 返回异常退出码 {1}" -f $hwId, $rc)
            $failCount++
        }
    } else {
        Write-Host ("未找到 devcon.exe，尝试用 pnputil 移除设备 {0} ..." -f $hwId)
        & $pnputil /remove-device /deviceid $hwId 2>&1 | Out-Null
        if ($LASTEXITCODE -eq 3010) {
            $needsReboot = $true
        }
    }
}

# Delete the driver package from DriverStore (locale-independent match).
$lines = @(& $pnputil /enum-drivers | ForEach-Object { ([string]$_).Trim() })
for ($i = 1; $i -lt $lines.Count; $i++) {
    $cur  = ($lines[$i]   -split ':', 2)[1]
    $prev = ($lines[$i-1] -split ':', 2)[1]
    if (-not $cur -or -not $prev) { continue }
    if ($cur.Trim() -match '(?i)^(baizewdmdriver|virtualaudiodriver)\.inf$' -and $prev.Trim() -match '^oem\d+\.inf$') {
        $oem = $prev.Trim()
        Write-Host "删除驱动包 $oem ..."
        & $pnputil /delete-driver $oem /uninstall /force 2>&1 | Out-Null
        $rc = $LASTEXITCODE
        if ($rc -eq 3010) {
            Write-Host "  $oem 已卸载，需要重启计算机完成清理 (3010)。"
            $needsReboot = $true
        } elseif ($rc -ne 0) {
            Write-Host "  删除 $oem 失败 (exit $rc)"
            $failCount++
        }
    }
}

Remove-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce' -Name 'BaiZeSetDefaultFormat' -ErrorAction SilentlyContinue
try {
    if (Get-ScheduledTask -TaskName 'BaiZeSetDefaultFormat' -ErrorAction SilentlyContinue) {
        Unregister-ScheduledTask -TaskName 'BaiZeSetDefaultFormat' -Confirm:$false -ErrorAction SilentlyContinue
    }
} catch { }

# Clean up endpoint renamer task, Startup legacy copy, and ProgramData copies.
$t = Get-ScheduledTask -TaskName 'BaiZeEndpointRenamer' -ErrorAction SilentlyContinue
if ($t) {
    Unregister-ScheduledTask -TaskName 'BaiZeEndpointRenamer' -Confirm:$false -ErrorAction SilentlyContinue
    if (Get-ScheduledTask -TaskName 'BaiZeEndpointRenamer' -ErrorAction SilentlyContinue) { $failCount++ }
}
$startupExe = Join-Path ([Environment]::GetFolderPath('Startup')) 'BaiZeEndpointRenamer.exe'
if (Test-Path $startupExe) { Remove-Item $startupExe -Force -ErrorAction SilentlyContinue }
foreach ($pd in @((Join-Path $env:ProgramData 'BaiZeAudio'), (Join-Path $env:ProgramData 'BaiZeWDM'))) {
    if (Test-Path $pd) {
        Remove-Item $pd -Recurse -Force -ErrorAction SilentlyContinue
        if (Test-Path $pd) { $failCount++ }
    }
}

Start-Sleep -Milliseconds 800
$rem = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
         Where-Object { $_.FriendlyName -match 'BaiZe|VirtualAudioDriver|BaiZeWdmDriver' -or $_.InstanceId -like 'ROOT\BAIZEWDMDRIVER*' -or $_.InstanceId -like 'ROOT\VIRTUALAUDIODRIVER*' })
if ($rem.Count -gt 0 -and -not $needsReboot) {
    Write-Host ("仍有 {0} 个设备存在（未返回重启标志）" -f $rem.Count)
    $failCount++
}

if ($failCount -gt 0) {
    Write-Host "卸载未完全成功 ($failCount 项失败)。"
    try { Stop-Transcript | Out-Null } catch { }
    exit 1
}
if ($needsReboot) {
    Write-Host '卸载完成，需要重启计算机使驱动清理彻底生效。'
    try { Stop-Transcript | Out-Null } catch { }
    exit 2
}
Write-Host '卸载完成。'
try { Stop-Transcript | Out-Null } catch { }
exit 0
