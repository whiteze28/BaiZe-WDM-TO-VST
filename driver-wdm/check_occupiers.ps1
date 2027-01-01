#==============================================================================
# check_occupiers.ps1 - Detect & optionally close processes holding BaiZe WDM
# audio endpoints or VST3 / BaiZeControl binaries.
#
# Uses Windows Core Audio IAudioSessionManager2 (all active/inactive sessions
# on BaiZe Play/Mic endpoints) + Restart Manager (RmGetList on .vst3 / .exe)
# + fallback process checks (BaiZeControl, mmsys.cpl, DAW hosts).
#==============================================================================
param(
    [ValidateSet('Detect', 'Close')]
    [string]$Mode = 'Detect',
    [switch]$IncludeVst3,
    [string]$OutFile = '',
    [int]$IgnorePid = 0,
    [string]$AppDir = ''
)

$ErrorActionPreference = 'Continue'

$cs = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class BzOccupierProbe
{
    [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")]
    class MMDeviceEnumerator { }

    [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceEnumerator {
        [PreserveSig] int EnumAudioEndpoints(int dataFlow, uint dwStateMask, out IMMDeviceCollection ppDevices);
    }

    [ComImport, Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceCollection {
        [PreserveSig] int GetCount(out uint pcDevices);
        [PreserveSig] int Item(uint nDevice, out IMMDevice ppDevice);
    }

    [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDevice {
        [PreserveSig] int Activate(ref Guid iid, uint dwClsCtx, IntPtr pActivationParams, [MarshalAs(UnmanagedType.IUnknown)] out object ppInterface);
        [PreserveSig] int OpenPropertyStore(uint stgmAccess, out IPropertyStore ppProperties);
        [PreserveSig] int GetId([MarshalAs(UnmanagedType.LPWStr)] out string ppstrId);
        [PreserveSig] int GetState(out uint pdwState);
    }

    [ComImport, Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCf99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPropertyStore {
        [PreserveSig] int GetCount(out uint cProps);
        [PreserveSig] int GetAt(uint iProp, out PROPERTYKEY pkey);
        [PreserveSig] int GetValue(ref PROPERTYKEY key, out PROPVARIANT pv);
        [PreserveSig] int SetValue(ref PROPERTYKEY key, ref PROPVARIANT pv);
        [PreserveSig] int Commit();
    }

    [ComImport, Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionManager2 {
        [PreserveSig] int GetAudioSessionControl(IntPtr AudioSessionGuid, uint StreamFlags, out IntPtr SessionControl);
        [PreserveSig] int GetSimpleAudioVolume(IntPtr AudioSessionGuid, uint StreamFlags, out IntPtr AudioVolume);
        [PreserveSig] int GetSessionEnumerator(out IAudioSessionEnumerator SessionEnum);
    }

    [ComImport, Guid("E2F5BB11-0570-40CA-ACDD-3AA01277DEE8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionEnumerator {
        [PreserveSig] int GetCount(out int SessionCount);
        [PreserveSig] int GetSession(int SessionCount, out IAudioSessionControl Session);
    }

    [ComImport, Guid("F4B1A599-7266-4319-A8CA-E70ACB11E8CD"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionControl {
        [PreserveSig] int GetState(out int pRetVal);
        [PreserveSig] int GetDisplayName([MarshalAs(UnmanagedType.LPWStr)] out string pRetVal);
        [PreserveSig] int SetDisplayName([MarshalAs(UnmanagedType.LPWStr)] string Value, ref Guid EventContext);
        [PreserveSig] int GetIconPath([MarshalAs(UnmanagedType.LPWStr)] out string pRetVal);
        [PreserveSig] int SetIconPath([MarshalAs(UnmanagedType.LPWStr)] string Value, ref Guid EventContext);
        [PreserveSig] int GetGroupingParam(out Guid pRetVal);
        [PreserveSig] int SetGroupingParam(ref Guid Override, ref Guid EventContext);
        [PreserveSig] int RegisterAudioSessionNotification(IntPtr NewNotifications);
        [PreserveSig] int UnregisterAudioSessionNotification(IntPtr NewNotifications);
    }

    [ComImport, Guid("BFB7FF88-7239-4FC9-8FA2-07C950BE9C6D"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioSessionControl2 {
        [PreserveSig] int GetState(out int pRetVal);
        [PreserveSig] int GetDisplayName([MarshalAs(UnmanagedType.LPWStr)] out string pRetVal);
        [PreserveSig] int SetDisplayName([MarshalAs(UnmanagedType.LPWStr)] string Value, ref Guid EventContext);
        [PreserveSig] int GetIconPath([MarshalAs(UnmanagedType.LPWStr)] out string pRetVal);
        [PreserveSig] int SetIconPath([MarshalAs(UnmanagedType.LPWStr)] string Value, ref Guid EventContext);
        [PreserveSig] int GetGroupingParam(out Guid pRetVal);
        [PreserveSig] int SetGroupingParam(ref Guid Override, ref Guid EventContext);
        [PreserveSig] int RegisterAudioSessionNotification(IntPtr NewNotifications);
        [PreserveSig] int UnregisterAudioSessionNotification(IntPtr NewNotifications);
        [PreserveSig] int GetSessionIdentifier([MarshalAs(UnmanagedType.LPWStr)] out string pRetVal);
        [PreserveSig] int GetSessionInstanceIdentifier([MarshalAs(UnmanagedType.LPWStr)] out string pRetVal);
        [PreserveSig] int GetProcessId(out uint pRetVal);
        [PreserveSig] int IsSystemSoundsSession();
        [PreserveSig] int SetDuckingPreference(bool optOut);
    }

    [StructLayout(LayoutKind.Sequential, Pack = 4)]
    struct PROPERTYKEY { public Guid fmtid; public int pid; }

    [StructLayout(LayoutKind.Explicit)]
    struct PROPVARIANT {
        [FieldOffset(0)] public ushort vt;
        [FieldOffset(8)] public IntPtr p;
    }

    [DllImport("ole32.dll")]
    static extern int PropVariantClear(ref PROPVARIANT pv);

    [StructLayout(LayoutKind.Sequential)]
    struct RM_UNIQUE_PROCESS {
        public uint dwProcessId;
        public System.Runtime.InteropServices.ComTypes.FILETIME ProcessStartTime;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct RM_PROCESS_INFO {
        public RM_UNIQUE_PROCESS Process;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)]
        public string strAppName;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)]
        public string strServiceShortName;
        public int ApplicationType;
        public uint AppStatus;
        public uint TSSessionId;
        [MarshalAs(UnmanagedType.Bool)]
        public bool bRestartable;
    }

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    static extern int RmStartSession(out uint pSessionHandle, int dwSessionFlags, string strSessionKey);

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    static extern int RmRegisterResources(uint pSessionHandle, uint nFiles, string[] rgsFileNames,
        uint nApplications, [In] RM_UNIQUE_PROCESS[] rgApplications, uint nServices, string[] rgsServiceNames);

    [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
    static extern int RmGetList(uint dwSessionHandle, out uint pnProcInfoNeeded, ref uint pnProcInfo,
        [In, Out] RM_PROCESS_INFO[] rgAffectedApps, ref uint lpdwRebootReasons);

    [DllImport("rstrtmgr.dll")]
    static extern int RmEndSession(uint pSessionHandle);

    static readonly PROPERTYKEY PK_Desc = new PROPERTYKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 2 };
    static readonly PROPERTYKEY PK_FN   = new PROPERTYKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 14 };
    static readonly PROPERTYKEY PK_If   = new PROPERTYKEY { fmtid = new Guid("233164c8-1b2c-4c7d-bc68-b671687a2567"), pid = 1 };

    static string GetStr(IPropertyStore st, PROPERTYKEY k) {
        PROPVARIANT v;
        if (st.GetValue(ref k, out v) != 0) return "";
        try { return v.p == IntPtr.Zero ? "" : (Marshal.PtrToStringUni(v.p) ?? ""); }
        finally { PropVariantClear(ref v); }
    }

    static bool IsBaiZeEndpoint(IPropertyStore st, out string label) {
        label = GetStr(st, PK_Desc);
        if (string.IsNullOrEmpty(label)) label = GetStr(st, PK_FN);
        string ifp = GetStr(st, PK_If).ToLowerInvariant();
        if (ifp.Contains("\\waveplay") || ifp.Contains("\\wavemic") ||
            ifp.Contains("baizewdmdriver") || ifp.Contains("virtualaudiodriver"))
            return true;
        return label.IndexOf("BaiZe", StringComparison.OrdinalIgnoreCase) >= 0;
    }

    public static string[] FindEndpointSessionUsers() {
        var hits = new List<string>();
        try {
            var en = (IMMDeviceEnumerator)(new MMDeviceEnumerator());
            Guid iidMgr2 = new Guid("77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F");
            for (int flow = 0; flow <= 1; flow++) {
                IMMDeviceCollection col;
                if (en.EnumAudioEndpoints(flow, 1, out col) != 0 || col == null) continue;
                uint n = 0;
                col.GetCount(out n);
                for (uint i = 0; i < n; i++) {
                    IMMDevice dev;
                    if (col.Item(i, out dev) != 0 || dev == null) continue;
                    IPropertyStore ro;
                    if (dev.OpenPropertyStore(0, out ro) != 0 || ro == null) continue;
                    string label;
                    if (!IsBaiZeEndpoint(ro, out label)) continue;

                    object mgrObj;
                    if (dev.Activate(ref iidMgr2, 23, IntPtr.Zero, out mgrObj) != 0 || mgrObj == null) continue;
                    var mgr2 = mgrObj as IAudioSessionManager2;
                    if (mgr2 == null) continue;
                    IAudioSessionEnumerator se;
                    if (mgr2.GetSessionEnumerator(out se) != 0 || se == null) continue;
                    int sc = 0;
                    se.GetCount(out sc);
                    for (int s = 0; s < sc; s++) {
                        IAudioSessionControl ctrl;
                        if (se.GetSession(s, out ctrl) != 0 || ctrl == null) continue;
                        var ctrl2 = ctrl as IAudioSessionControl2;
                        if (ctrl2 == null) continue;
                        int state = 0;
                        if (ctrl2.GetState(out state) == 0 && state == 2) continue; // Expired
                        if (ctrl2.IsSystemSoundsSession() == 0) continue;
                        uint pid = 0;
                        if (ctrl2.GetProcessId(out pid) == 0 && pid != 0) {
                            hits.Add(pid + "|占用音频通道 (" + (string.IsNullOrEmpty(label) ? "BaiZe" : label) + ")");
                        }
                    }
                }
            }
        } catch { }
        return hits.ToArray();
    }

    public static string[] FindFileLockers(string[] paths) {
        var hits = new List<string>();
        if (paths == null || paths.Length == 0) return hits.ToArray();
        uint handle = 0;
        if (RmStartSession(out handle, 0, Guid.NewGuid().ToString("N")) != 0)
            return hits.ToArray();
        try {
            if (RmRegisterResources(handle, (uint)paths.Length, paths, 0, null, 0, null) != 0)
                return hits.ToArray();
            uint needed = 0, count = 0, reasons = 0;
            int rc = RmGetList(handle, out needed, ref count, null, ref reasons);
            if (rc == 234 && needed > 0) { // ERROR_MORE_DATA
                var infos = new RM_PROCESS_INFO[needed];
                count = needed;
                if (RmGetList(handle, out needed, ref count, infos, ref reasons) == 0) {
                    for (uint i = 0; i < count; i++) {
                        if (infos[i].Process.dwProcessId != 0)
                            hits.Add(infos[i].Process.dwProcessId + "|锁定文件 (" + infos[i].strAppName + ")");
                    }
                }
            }
        } catch { }
        finally { RmEndSession(handle); }
        return hits.ToArray();
    }
}
'@

try {
    Add-Type -TypeDefinition $cs -Language CSharp -ErrorAction Stop
} catch {
    # COM/Rm interop compilation failed -> degrade cleanly to empty list
    if ($OutFile) { Remove-Item $OutFile -Force -ErrorAction SilentlyContinue }
    exit 0
}

# Build safe exclude PID set (ourselves + parent chain + critical OS processes)
$skipNames = @(
    'idle', 'system', 'registry', 'smss', 'csrss', 'wininit', 'services', 'lsass',
    'svchost', 'winlogon', 'dwm', 'explorer', 'audiodg', 'fontdrvhost', 'sihost'
)
$skipPids = New-Object 'System.Collections.Generic.HashSet[int]'
[void]$skipPids.Add($PID)
if ($IgnorePid -gt 0) { [void]$skipPids.Add($IgnorePid) }
try {
    $ancPid = $PID
    for ($depth = 0; $depth -lt 8; $depth++) {
        $wp = Get-CimInstance Win32_Process -Filter ("ProcessId=" + $ancPid) -ErrorAction SilentlyContinue
        if (-not $wp -or -not $wp.ParentProcessId) { break }
        $ppid = [int]$wp.ParentProcessId
        if ($ppid -le 4 -or -not $skipPids.Add($ppid)) { break }
        $ancPid = $ppid
    }
} catch { }

$found = @{} # [int]pid -> @{ Name = ...; Reasons = [List[string]] }
function Add-Occupier([int]$procId, [string]$reason) {
    if ($skipPids.Contains($procId)) { return }
    $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
    if (-not $p) { return }
    $pname = $p.ProcessName
    if ($skipNames -contains $pname.ToLowerInvariant()) { return }
    if (-not $found.ContainsKey($procId)) {
        $found[$procId] = @{
            Name = $pname + '.exe'
            Reasons = New-Object 'System.Collections.Generic.List[string]'
        }
    }
    if (-not $found[$procId].Reasons.Contains($reason)) {
        [void]$found[$procId].Reasons.Add($reason)
    }
}

# 1. Exact Core Audio session probe on all BaiZe endpoints
foreach ($row in [BzOccupierProbe]::FindEndpointSessionUsers()) {
    $parts = $row -split '\|', 2
    if ($parts.Length -eq 2) { Add-Occupier ([int]$parts[0]) $parts[1] }
}

# 2. Restart Manager file-lock probe on VST3 & BaiZeControl binaries
$commonCf = [Environment]::GetEnvironmentVariable('CommonProgramW6432')
if (-not $commonCf) { $commonCf = [Environment]::GetFolderPath('CommonProgramFiles') }
$lockPaths = New-Object 'System.Collections.Generic.List[string]'
if ($IncludeVst3 -and $commonCf) {
    foreach ($rp in @(
        (Join-Path $commonCf 'VST3\BaiZeAudio\WDM-TO-VST.vst3\Contents\x86_64-win\WDM-TO-VST.vst3'),
        (Join-Path $commonCf 'VST3\BaiZeAudio\VST-TO-WDM.vst3\Contents\x86_64-win\VST-TO-WDM.vst3'),
        (Join-Path $commonCf 'VST3\WDM-TO-VST.vst3\Contents\x86_64-win\WDM-TO-VST.vst3'),
        (Join-Path $commonCf 'VST3\VST-TO-WDM.vst3\Contents\x86_64-win\VST-TO-WDM.vst3')
    )) {
        if (Test-Path $rp) { [void]$lockPaths.Add($rp) }
    }
}
$pf = [Environment]::GetEnvironmentVariable('ProgramW6432')
if (-not $pf) { $pf = [Environment]::GetFolderPath('ProgramFiles') }
if ($AppDir) {
    $ctrlExe = Join-Path $AppDir 'BaiZeControl.exe'
    if (Test-Path $ctrlExe) { [void]$lockPaths.Add($ctrlExe) }
}
if ($pf) {
    $ctrlExe = Join-Path $pf 'BaiZe Audio\WDM Driver\BaiZeControl.exe'
    if (Test-Path $ctrlExe) { [void]$lockPaths.Add($ctrlExe) }
}
if ($lockPaths.Count -gt 0) {
    foreach ($row in [BzOccupierProbe]::FindFileLockers($lockPaths.ToArray())) {
        $parts = $row -split '\|', 2
        if ($parts.Length -eq 2) { Add-Occupier ([int]$parts[0]) '占用 VST3 插件或控制端' }
    }
}

# 3. Auxiliary checks: BaiZeControl, Sound Control Panel (mmsys.cpl), idle DAWs if IncludeVst3
Get-Process -Name 'BaiZeControl' -ErrorAction SilentlyContinue | ForEach-Object {
    Add-Occupier $_.Id '白泽控制台'
}
try {
    Get-CimInstance Win32_Process -Filter "Name='rundll32.exe'" -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_.CommandLine -and $_.CommandLine -match 'mmsys\.cpl') {
            Add-Occupier ([int]$_.ProcessId) 'Windows 声音控制面板'
        }
    }
} catch { }

# P0-10: do NOT kill DAW/live-host processes merely by process name.  The
# Restart Manager probe above already lists only processes that actually hold a
# BaiZe VST3/control binary open, and the Core Audio session probe lists only
# processes using a BaiZe endpoint.  Killing an unrelated Studio One/OBS window
# would lose unsaved projects.

if ($Mode -eq 'Detect') {
    if ($found.Count -eq 0) {
        if ($OutFile) { Remove-Item $OutFile -Force -ErrorAction SilentlyContinue }
        exit 0
    }
    $lines = New-Object 'System.Collections.Generic.List[string]'
    foreach ($k in ($found.Keys | Sort-Object)) {
        $entry = $found[$k]
        $rs = ($entry.Reasons -join '；')
        [void]$lines.Add("  • $($entry.Name) (PID $k) — $rs")
    }
    if ($OutFile) {
        [System.IO.File]::WriteAllText($OutFile, ($lines -join "`r`n"), (New-Object System.Text.UTF8Encoding($true)))
    } else {
        $lines | ForEach-Object { Write-Host $_ }
    }
    exit 0
}

# Mode = Close
if ($found.Count -eq 0) {
    exit 0
}

# 1) Ask GUI apps gracefully first so apps that support prompt-free quit close cleanly
$toForce = New-Object 'System.Collections.Generic.List[int]'
foreach ($k in $found.Keys) {
    $p = Get-Process -Id $k -ErrorAction SilentlyContinue
    if (-not $p) { continue }
    if ($p.ProcessName -ieq 'BaiZeControl') {
        [void]$toForce.Add($k)
        continue
    }
    if ($p.MainWindowHandle -ne [IntPtr]::Zero) {
        try { [void]$p.CloseMainWindow() } catch { }
    }
    [void]$toForce.Add($k)
}

$deadline = (Get-Date).AddMilliseconds(2000)
while ((Get-Date) -lt $deadline) {
    $still = @($toForce | Where-Object { Get-Process -Id $_ -ErrorAction SilentlyContinue })
    if ($still.Count -eq 0) { break }
    Start-Sleep -Milliseconds 150
}

# 2) Force-terminate remaining stubborn processes
foreach ($k in $toForce) {
    if (Get-Process -Id $k -ErrorAction SilentlyContinue) {
        Stop-Process -Id $k -Force -ErrorAction SilentlyContinue
    }
}
Start-Sleep -Milliseconds 500
exit 0
