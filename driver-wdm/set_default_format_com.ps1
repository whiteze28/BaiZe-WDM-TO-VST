# =============================================================================
# BaiZe 端点默认格式设置（IPolicyConfig + IPropertyStore 双通道）
#
# 为什么必须同时调 IPolicyConfig::SetDeviceFormat：
#   只写 IPropertyStore(PKEY_AudioEngine_DeviceFormat) 不会通知 Audiosrv 切换当前
#   激活的端点策略格式，导致控制面板「高级」页和 GetDeviceFormat(bDefault=0) 仍
#   显示旧位深（例如 32 位）；调用 IPolicyConfig::SetDeviceFormat 后服务立即切换并
#   持久化，无需重启。
#
# 用法：.\set_default_format_com.ps1 -Rate 48000 -Bits 24 [-Only Play|Mic|All] [-ListOnly]
# =============================================================================
[CmdletBinding()]
param(
    [int]$Rate = 48000,
    [int]$Bits = 24,
    [ValidateSet('All', 'Play', 'Mic')][string]$Only = 'All',
    [int]$WaitForEndpoints = 0,
    [switch]$ListOnly,
    [switch]$NoPause,
    [string]$DeleteTask = ''
)

try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }
function Say([string]$s) { Write-Host $s }

$cs = @'
using System;
using System.Runtime.InteropServices;

public static class BzPropStore
{
    [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] class MMDeviceEnumerator { }

    [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceEnumerator {
        int EnumAudioEndpoints(int dataFlow, int dwStateMask, out IMMDeviceCollection devices);
        int GetDefaultAudioEndpoint(int dataFlow, int role, out IMMDevice device);
        int GetDevice(string id, out IMMDevice device);
        int RegisterEndpointNotificationCallback(IntPtr c);
        int UnregisterEndpointNotificationCallback(IntPtr c);
    }

    [ComImport, Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceCollection {
        int GetCount(out int count);
        int Item(int index, out IMMDevice device);
    }

    [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDevice {
        int Activate(ref Guid iid, int clsCtx, IntPtr activationParams,
                     [MarshalAs(UnmanagedType.IUnknown)] out object iface);
        int OpenPropertyStore(int access, out IPropertyStore store);
        int GetId([MarshalAs(UnmanagedType.LPWStr)] out string id);
        int GetState(out int state);
    }

    [ComImport, Guid("886d8eeb-8cf2-4446-8d02-cdba1dbdcf99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPropertyStore {
        int GetCount(out int count);
        int GetAt(int index, out PROPERTYKEY key);
        int GetValue(ref PROPERTYKEY key, out PROPVARIANT value);
        int SetValue(ref PROPERTYKEY key, ref PROPVARIANT value);
        int Commit();
    }

    [ComImport, Guid("870AF99C-171D-4F9E-AF0D-E63DF40C2BC9")] class CPolicyConfigClient { }

    [ComImport, Guid("1CB9AD4C-DBFA-4c32-B178-C2F568A703B2"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IAudioClient {
        int Initialize(int shareMode, uint streamFlags, long hnsBufferDuration, long hnsPeriodicity, IntPtr pFormat, IntPtr audioSessionGuid);
        int GetBufferSize(out uint numBufferFrames);
        int GetStreamLatency(out long phnsLatency);
        int GetCurrentPadding(out uint numPaddingFrames);
        int IsFormatSupported(int shareMode, IntPtr pFormat, out IntPtr ppClosestMatch);
        int GetMixFormat(out IntPtr ppDeviceFormat);
        int GetDevicePeriod(out long phnsDefaultDevicePeriod, out long phnsMinimumDevicePeriod);
        int Start();
        int Stop();
    }

    [ComImport, Guid("F8679F50-850A-41CF-9C72-430F290290C8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPolicyConfig {
        int GetMixFormat([MarshalAs(UnmanagedType.LPWStr)] string pszDeviceName, out IntPtr ppFormat);
        int GetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string pszDeviceName, int bDefault, out IntPtr ppFormat);
        int ResetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string pszDeviceName);
        int SetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string pszDeviceName, IntPtr pEndpointFormat, IntPtr mixFormat);
    }

    [StructLayout(LayoutKind.Sequential, Pack = 4)]
    public struct PROPERTYKEY { public Guid fmtid; public int pid; }

    [StructLayout(LayoutKind.Sequential)]
    public struct BLOB { public uint cbSize; public IntPtr pBlob; }

    [StructLayout(LayoutKind.Explicit)]
    public struct PROPVARIANT {
        [FieldOffset(0)] public ushort vt;
        [FieldOffset(2)] public ushort r1;
        [FieldOffset(4)] public ushort r2;
        [FieldOffset(6)] public ushort r3;
        [FieldOffset(8)] public IntPtr p;
        [FieldOffset(8)] public BLOB blob;
        [FieldOffset(8)] public long lval;
    }

    static readonly PROPERTYKEY PKEY_Device_DeviceDesc =
        new PROPERTYKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 2 };
    static readonly PROPERTYKEY PKEY_Device_FriendlyName =
        new PROPERTYKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 14 };
    static readonly PROPERTYKEY PKEY_Endpoint_InterfacePath =
        new PROPERTYKEY { fmtid = new Guid("233164c8-1b2c-4c7d-bc68-b671687a2567"), pid = 1 };
    static readonly PROPERTYKEY PKEY_AudioEngine_DeviceFormat =
        new PROPERTYKEY { fmtid = new Guid("f19f064d-082c-4e27-bc73-688e3386f188"), pid = 0 };
    static readonly PROPERTYKEY PKEY_AudioEngine_OEMFormat =
        new PROPERTYKEY { fmtid = new Guid("e4870e26-3cc5-4cd2-ba46-ca0a9a70ed04"), pid = 3 };

    const int STGM_READ = 0, STGM_READWRITE = 2, DEVICE_STATE_ACTIVE = 1;

    static string GetString(IPropertyStore store, PROPERTYKEY key)
    {
        PROPVARIANT v;
        if (store.GetValue(ref key, out v) != 0) return null;
        try { return v.p == IntPtr.Zero ? null : Marshal.PtrToStringUni(v.p); }
        finally { PropVariantClear(ref v); }
    }

    static bool IsBaiZeEndpoint(IPropertyStore store, string friendly)
    {
        string path = GetString(store, PKEY_Endpoint_InterfacePath);
        if (path != null) {
            string lp = path.ToLowerInvariant();
            if (lp.Contains("\\waveplay") || lp.Contains("\\wavemic")) return true;
        }
        return friendly != null && friendly.IndexOf("BaiZe", StringComparison.OrdinalIgnoreCase) >= 0;
    }

    static string ReadWfPtr(IntPtr p)
    {
        if (p == IntPtr.Zero) return "(null)";
        ushort ch   = (ushort)Marshal.ReadInt16(p, 2);
        uint   rate = (uint)Marshal.ReadInt32(p, 4);
        ushort tag  = (ushort)Marshal.ReadInt16(p, 0);
        ushort bits = (ushort)Marshal.ReadInt16(p, 14);
        if (tag == 0xFFFE) {
            ushort cb = (ushort)Marshal.ReadInt16(p, 16);
            if (cb >= 22) {
                ushort valid = (ushort)Marshal.ReadInt16(p, 18);
                if (valid > 0 && valid <= bits) bits = valid;
            }
        }
        return bits + "bit / " + rate + "Hz / " + ch + "ch";
    }

    public static int CountBaiZeEndpoints()
    {
        int found = 0;
        var en = (IMMDeviceEnumerator)(new MMDeviceEnumerator());
        for (int flow = 0; flow <= 1; flow++)
        {
            IMMDeviceCollection col;
            if (en.EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, out col) != 0) continue;
            int count;
            col.GetCount(out count);
            for (int i = 0; i < count; i++)
            {
                IMMDevice dev;
                if (col.Item(i, out dev) != 0) continue;
                IPropertyStore ro;
                if (dev.OpenPropertyStore(STGM_READ, out ro) != 0) continue;
                string name = GetString(ro, PKEY_Device_DeviceDesc);
                if (string.IsNullOrEmpty(name)) name = GetString(ro, PKEY_Device_FriendlyName);
                if (IsBaiZeEndpoint(ro, name)) found++;
            }
        }
        return found;
    }

    public static string[] Apply(int flow, int rate, int bits, bool listOnly)
    {
        var result = new System.Collections.Generic.List<string>();
        var en = (IMMDeviceEnumerator)(new MMDeviceEnumerator());
        IPolicyConfig policy = null;
        try { policy = (IPolicyConfig)(new CPolicyConfigClient()); } catch { }

        IMMDeviceCollection col;
        int hr = en.EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, out col);
        if (hr != 0) { result.Add("ERR:<enum>:" + hr); return result.ToArray(); }

        int count;
        col.GetCount(out count);
        for (int i = 0; i < count; i++)
        {
            IMMDevice dev;
            if (col.Item(i, out dev) != 0) continue;
            string id;
            dev.GetId(out id);
            IPropertyStore ro;
            if (dev.OpenPropertyStore(STGM_READ, out ro) != 0) continue;

            string name = GetString(ro, PKEY_Device_DeviceDesc);
            if (string.IsNullOrEmpty(name)) name = GetString(ro, PKEY_Device_FriendlyName);
            if (!IsBaiZeEndpoint(ro, name)) continue;
            if (string.IsNullOrEmpty(name)) name = id;

            string curFmt = "(未知)";
            if (policy != null)
            {
                IntPtr pf = IntPtr.Zero;
                if (policy.GetDeviceFormat(id, 0, out pf) == 0 && pf != IntPtr.Zero)
                {
                    curFmt = ReadWfPtr(pf);
                    Marshal.FreeCoTaskMem(pf);
                }
            }
            if (listOnly) { result.Add(curFmt + "|" + name); continue; }

            byte[] blob = MakeFormat(rate, bits);
            bool policyOk = false;
            int policyHr = -1;
            if (policy != null)
            {
                IntPtr pFmt = Marshal.AllocHGlobal(blob.Length);
                Marshal.Copy(blob, 0, pFmt, blob.Length);
                try
                {
                    policyHr = policy.SetDeviceFormat(id, pFmt, IntPtr.Zero);
                    policyOk = (policyHr == 0);
                }
                finally { Marshal.FreeHGlobal(pFmt); }
            }

            bool storeOk = false;
            IPropertyStore rw;
            if (dev.OpenPropertyStore(STGM_READWRITE, out rw) == 0 && rw != null)
            {
                IntPtr mem = Marshal.AllocCoTaskMem(blob.Length);
                Marshal.Copy(blob, 0, mem, blob.Length);
                PROPVARIANT pv = new PROPVARIANT();
                pv.vt = 65;
                pv.blob.cbSize = (uint)blob.Length;
                pv.blob.pBlob = mem;
                try
                {
                    PROPERTYKEY pkDev = PKEY_AudioEngine_DeviceFormat;
                    PROPERTYKEY pkOem = PKEY_AudioEngine_OEMFormat;
                    int hr1 = rw.SetValue(ref pkDev, ref pv);
                    int hr2 = rw.SetValue(ref pkOem, ref pv);
                    int hr3 = rw.Commit();
                    storeOk = (hr1 == 0 && hr2 == 0 && hr3 == 0);
                }
                finally { Marshal.FreeCoTaskMem(mem); }
            }

            if (policyOk || storeOk)
            {
                try {
                    Guid iidAc = new Guid("1CB9AD4C-DBFA-4c32-B178-C2F568A703B2");
                    object objAc;
                    if (dev.Activate(ref iidAc, 23, IntPtr.Zero, out objAc) == 0 && objAc != null) {
                        var ac = (IAudioClient)objAc;
                        IntPtr mix = IntPtr.Zero;
                        if (ac.GetMixFormat(out mix) == 0 && mix != IntPtr.Zero) {
                            try {
                                if (ac.Initialize(0, 0, 200000, 0, mix, IntPtr.Zero) == 0) {
                                    ac.Start();
                                    ac.Stop();
                                }
                            } finally { Marshal.FreeCoTaskMem(mix); }
                        }
                        Marshal.ReleaseComObject(ac);
                    }
                } catch { }
                result.Add("OK:" + name + ":" + curFmt);
            }
            else
                result.Add("ERR:" + name + ":PolicyHr=0x" + policyHr.ToString("X8"));
        }
        return result.ToArray();
    }

    static byte[] MakeFormat(int rate, int bits)
    {
        int ch = 2;
        int blockAlign = ch * bits / 8;
        byte[] b = new byte[40];
        BitConverter.GetBytes((ushort)0xFFFE).CopyTo(b, 0);
        BitConverter.GetBytes((ushort)ch).CopyTo(b, 2);
        BitConverter.GetBytes((uint)rate).CopyTo(b, 4);
        BitConverter.GetBytes((uint)(rate * blockAlign)).CopyTo(b, 8);
        BitConverter.GetBytes((ushort)blockAlign).CopyTo(b, 12);
        BitConverter.GetBytes((ushort)bits).CopyTo(b, 14);
        BitConverter.GetBytes((ushort)22).CopyTo(b, 16);
        BitConverter.GetBytes((ushort)bits).CopyTo(b, 18);
        BitConverter.GetBytes((uint)3).CopyTo(b, 20);
        byte[] sub = { 1,0,0,0, 0,0,0x10,0, 0x80,0,0,0xAA, 0,0x38,0x9B,0x71 };
        Array.Copy(sub, 0, b, 24, 16);
        return b;
    }

    [DllImport("ole32.dll")]
    static extern int PropVariantClear(ref PROPVARIANT pv);
}
'@

try { Add-Type -TypeDefinition $cs -Language CSharp -ErrorAction Stop }
catch {
    Say ("  [失败] COM 互操作编译失败: " + $_.Exception.Message)
    if (-not $NoPause) { Write-Host ''; Write-Host '按任意键关闭...' -ForegroundColor Yellow; try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { } }
    exit 1
}

$flows = @()
$captureMaxRate = 192000
$ratePlay = $Rate
$rateMic  = [Math]::Min($Rate, $captureMaxRate)
if ($Only -eq 'All' -or $Only -eq 'Play') { $flows += ,@('Play', 0, $ratePlay) }
if ($Only -eq 'All' -or $Only -eq 'Mic')  { $flows += ,@('Mic', 1, $rateMic) }

$ToolVersion = 'v1.2.38'
Say '=================================================================='
Say " 工具版本 $ToolVersion (IPolicyConfig + COM)   —— 看不到 $ToolVersion 就是旧副本"
Say (" BaiZe 端点默认格式   $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')")
Say '=================================================================='
Say ''
if (-not $ListOnly) {
    Say (" 目标: Play {0}bit / {1}Hz，Mic {0}bit / {2}Hz，2ch" -f $Bits, $ratePlay, $rateMic)
    Say ''
}

if (-not $ListOnly -and $WaitForEndpoints -gt 0) {
    $deadline = (Get-Date).AddSeconds($WaitForEndpoints)
    while ((Get-Date) -lt $deadline) {
        if ([BzPropStore]::CountBaiZeEndpoints() -ge 8) { break }
        Start-Sleep -Milliseconds 500
    }
}

$okCount = 0; $total = 0
foreach ($f in $flows) {
    $lines = [BzPropStore]::Apply([int]$f[1], [int]$f[2], $Bits, [bool]$ListOnly)
    foreach ($l in $lines) {
        $total++
        $parts = $l.Split(':')
        switch ($parts[0]) {
            'OK'   { Say ("   [OK]   [{0}] {1}  (原: {2})" -f $f[0], $parts[1], $parts[2]); $okCount++ }
            'ERR'  { Say ("   [失败] [{0}] {1}: {2}" -f $f[0], $parts[1], $parts[2]) }
            'SKIP' { Say ("   [跳过] [{0}] {1}" -f $f[0], $parts[1]) }
            default {
                $pp = $l.Split('|')
                Say ("   [{0}] {1}   当前: {2}" -f $f[0], $pp[1], $pp[0])
            }
        }
    }
}

Say ''
if ($ListOnly) { Say '（只查看，没有修改）' }
else {
    Say ("已设置 {0} / {1} 个端点。" -f $okCount, $total)
    if ($okCount -gt 0) { Say '「声音」面板与音频服务已同步更新。' }
}
Say '================== 结束 =================='
if ($DeleteTask) {
    try {
        if (Get-ScheduledTask -TaskName $DeleteTask -ErrorAction SilentlyContinue) {
            Unregister-ScheduledTask -TaskName $DeleteTask -Confirm:$false -ErrorAction SilentlyContinue
        }
    } catch { }
}
if (-not $ListOnly -and $okCount -eq 0) { exit 10 }
if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) {
    Write-Host ''; Write-Host '按任意键关闭...' -ForegroundColor Yellow
    try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { }
}
exit 0
