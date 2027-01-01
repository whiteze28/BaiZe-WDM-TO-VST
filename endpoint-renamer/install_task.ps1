#------------------------------------------------------------------------------
# Install BaiZeEndpointRenamer as an ELEVATED "at logon" scheduled task and
# apply the endpoint names right now.
#
# Why elevation is required: the display name has to be written through the
# endpoint property store (IMMDevice::OpenPropertyStore(STGM_READWRITE) +
# SetValue + Commit), which is brokered by the audio service.  Writing the same
# values straight into HKLM\...\MMDevices\Audio\<flow>\{guid}\Properties is
# denied for standard users AND for elevated administrators (the DACL grants
# SetValue only to the Audiosrv / AudioEndpointBuilder service SIDs).
#
# What gets installed:
#   %ProgramData%\BaiZeAudio\BaizeEndpointRenamer.exe   stable copy the task runs
#   Scheduled task "BaiZeEndpointRenamer"                AtLogOn, RunLevel Highest
#   Log: %TEMP%\baize_renamer.log
#------------------------------------------------------------------------------
param(
    [switch]$NoApply
)

$ErrorActionPreference = "Stop"

# --- 1) Locate the exe (cmake Release output, or one shipped next to this file)
$candidates = @(
    (Join-Path $PSScriptRoot "build\Release\BaiZeEndpointRenamer.exe"),
    (Join-Path $PSScriptRoot "BaiZeEndpointRenamer.exe")
)
$src = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $src) {
    Write-Error "BaiZeEndpointRenamer.exe not found. Build it first:  cmake -S endpoint-renamer -B endpoint-renamer\build -A x64  ;  cmake --build endpoint-renamer\build --config Release"
    exit 1
}
$src = (Resolve-Path $src).Path
Write-Host "Source: $src"

# --- 2) Stable copy under ProgramData (survives deleting the package folder) --
$dir = Join-Path $env:ProgramData "BaiZeAudio"
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
$exe = Join-Path $dir "BaizeEndpointRenamer.exe"
Copy-Item -Force $src $exe
Write-Host "Installed: $exe"

# --- 3) Drop the legacy Startup-folder copy (it runs UNELEVATED and therefore
#        can no longer rename anything; the scheduled task replaces it) -------
$startup = [Environment]::GetFolderPath("Startup")
$legacy = Join-Path $startup "BaiZeEndpointRenamer.exe"
if (Test-Path $legacy) {
    Remove-Item -Force $legacy -ErrorAction SilentlyContinue
    Write-Host "Removed legacy Startup copy: $legacy"
}

# --- 4) Scheduled task (needs admin) ----------------------------------------
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host ""
    Write-Host "WARNING: this script is NOT elevated."
    Write-Host "  * the scheduled task is not registered"
    Write-Host "  * the names will not be written (the property store needs admin)"
    Write-Host "  Re-run install_task.bat with 'Run as administrator'."
} else {
    # The interactive logon user may differ from this elevated process when a
    # standard user supplied another administrator's UAC credentials.  Resolve
    # the interactive session user from explorer.exe's process owner first
    # (works for RDP/console/fast-user-switch sessions); fall back to
    # Win32_ComputerSystem.UserName (console only) and then the current user.
    $taskUser = $null
    try {
        $mySession = (Get-Process -Id $PID).SessionId
        $all = @(Get-Process -Name explorer -ErrorAction SilentlyContinue |
                 Where-Object { $_.SessionId -ne 0 } | Sort-Object SessionId)
        # R-7: prefer the explorer in OUR session (the active interactive session
        # when launched via UAC) over a stale/smaller-numbered RDP session.
        $explorers = @($all | Where-Object { $_.SessionId -eq $mySession })
        if ($explorers.Count -eq 0) { $explorers = $all }
        foreach ($ep in $explorers) {
            $ow = Get-CimInstance Win32_Process -Filter ("ProcessId=" + $ep.Id) -ErrorAction SilentlyContinue |
                  Invoke-CimMethod -MethodName GetOwner -ErrorAction SilentlyContinue
            if ($ow -and $ow.User) {
                if ($ow.Domain) { $taskUser = "{0}\{1}" -f $ow.Domain, $ow.User }
                else { $taskUser = [string]$ow.User }
                if ($taskUser) { break }
            }
        }
    } catch { }
    if (-not $taskUser) {
        try {
            $csUser = (Get-CimInstance -ClassName Win32_ComputerSystem -ErrorAction Stop).UserName
            if ($csUser) { $taskUser = [string]$csUser }
        } catch { }
    }
    if (-not $taskUser) {
        if ($env:USERDOMAIN) { $taskUser = "{0}\{1}" -f $env:USERDOMAIN, $env:USERNAME }
        else { $taskUser = $env:USERNAME }
    }
    Write-Host "Scheduled task user: $taskUser"
    try {
        $action    = New-ScheduledTaskAction -Execute $exe
        $trigger   = New-ScheduledTaskTrigger -AtLogOn -User $taskUser
        $principal = New-ScheduledTaskPrincipal -UserId $taskUser -LogonType Interactive -RunLevel Highest
        $settings  = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 3) -MultipleInstances IgnoreNew
        Register-ScheduledTask -TaskName "BaiZeEndpointRenamer" `
                               -Action $action -Trigger $trigger -Principal $principal `
                               -Settings $settings `
                               -Description "Re-apply BaiZe WDM virtual-audio endpoint names after each boot." `
                               -Force | Out-Null
        Write-Host "Scheduled task 'BaiZeEndpointRenamer' registered for $taskUser (AtLogOn, RunLevel Highest)."
    } catch {
        Write-Host "Scheduled task registration failed: $($_.Exception.Message)"
    }
}

# --- 5) Apply now, so no reboot is needed for the first fix -----------------
if (-not $isAdmin) {
    Write-Host "Skipped immediate rename (not elevated); task was not registered."
} elseif (-not $NoApply) {
    Write-Host "Applying names now..."
    & $exe
    Write-Host "Done. Log: $env:TEMP\baize_renamer.log"
} else {
    Write-Host "Skipped immediate rename (-NoApply); logon task will apply after reboot."
}
