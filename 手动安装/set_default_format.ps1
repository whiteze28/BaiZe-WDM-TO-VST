# =============================================================================
# BaiZe 端点默认格式设置  ——  把 Play 1~4 / Mic 1~4 的"默认格式"一次性改成
# 比如 24bit / 48000Hz（安装后 Windows 常常自动挑成 32bit / 192000Hz）。
#
# 原理：Windows 把每个音频端点的默认格式存在
#   HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\<Render|Capture>\
#       <端点 GUID>\Properties
# 的两个值里（都是 WAVEFORMATEXTENSIBLE 二进制）：
#   {f19f064d-082c-4e27-bc73-688e3386f188},0   PKEY_AudioEngine_DeviceFormat
#   {e4870e26-3cc5-4cd2-ba46-ca0a9a70ed04},3   PKEY_AudioEngine_OEMFormat
# 本脚本只改名字里带 "BaiZe" 的端点，其它设备一律不碰。
#
# 用法（.bat 里是菜单；也可直接命令行）：
#   .\set_default_format.ps1 -Rate 48000 -Bits 24
#   .\set_default_format.ps1 -Rate 44100 -Bits 24 -Only Mic
#   .\set_default_format.ps1 -ListOnly
# =============================================================================
[CmdletBinding()]
param(
    # 采样率/位深都可由用户指定：脚本只做"合理性检查 + 驱动支持矩阵提示"，
    # 不阻止用户设置任何值（-Force 可跳过确认）。
    [ValidateRange(8000, 768000)]
    [int]$Rate = 48000,
    [ValidateSet(8, 16, 24, 32)]
    [int]$Bits = 24,
    [ValidateSet('All', 'Play', 'Mic')]
    [string]$Only = 'All',
    [switch]$ListOnly,
    [switch]$NoRestart,
    [switch]$Force,
    [switch]$Reset,         # 删除自定义值，让 Windows 重新按驱动默认挑格式
    [switch]$NoPause,       # 被其它脚本调用时不要停在'按任意键'
    [switch]$DumpAll        # 列出端点键里所有"格式类"属性（排查面板为何仍显示旧值）
)

try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }
$out = @()
function Say([string]$s) { $script:out += $s; Write-Host $s }
function SayOk([string]$s) { $script:out += $s; Write-Host $s -ForegroundColor Green }
function SayWarn([string]$s) { $script:out += $s; Write-Host $s -ForegroundColor Yellow }
function SayErr([string]$s) { $script:out += $s; Write-Host $s -ForegroundColor Red }

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

$ToolVersion = 'v1.2.28'
$PropRoot = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio'
$KeyDeviceFmt = '{f19f064d-082c-4e27-bc73-688e3386f188},0'    # PKEY_AudioEngine_DeviceFormat
$KeyOemFmt    = '{e4870e26-3cc5-4cd2-ba46-ca0a9a70ed04},3'    # PKEY_AudioEngine_OEMFormat
$KeyFriendly  = '{a45c254e-df1c-4efd-8020-67d146a850e0},2'    # PKEY_Device_FriendlyName

# --- 构造 / 解析 WAVEFORMATEXTENSIBLE -----------------------------------
function New-WaveFormatExt([int]$rate, [int]$bits, [int]$ch = 2) {
    $blockAlign = [int]($ch * $bits / 8)
    $avg        = [int]($rate * $blockAlign)
    $b = New-Object byte[] 40
    [BitConverter]::GetBytes([uint16]0xFFFE).CopyTo($b, 0)     # WAVE_FORMAT_EXTENSIBLE
    [BitConverter]::GetBytes([uint16]$ch).CopyTo($b, 2)
    [BitConverter]::GetBytes([uint32]$rate).CopyTo($b, 4)
    [BitConverter]::GetBytes([uint32]$avg).CopyTo($b, 8)
    [BitConverter]::GetBytes([uint16]$blockAlign).CopyTo($b, 12)
    [BitConverter]::GetBytes([uint16]$bits).CopyTo($b, 14)
    [BitConverter]::GetBytes([uint16]22).CopyTo($b, 16)        # cbSize
    [BitConverter]::GetBytes([uint16]$bits).CopyTo($b, 18)     # wValidBitsPerSample
    [BitConverter]::GetBytes([uint32]3).CopyTo($b, 20)         # FL|FR
    # KSDATAFORMAT_SUBTYPE_PCM {00000001-0000-0010-8000-00AA00389B71}
    [byte[]]$sub = 1,0,0,0, 0,0,0x10,0, 0x80,0,0,0xAA,0,0x38,0x9B,0x71
    [Array]::Copy($sub, 0, $b, 24, 16)
    return ,$b
}

function Format-Of([object]$v) {
    if ($null -eq $v) { return $null }
    $b = [byte[]]$v
    if ($b.Length -lt 16) { return $null }
    $tag    = [BitConverter]::ToUInt16($b, 0)
    $ch     = [BitConverter]::ToUInt16($b, 2)
    $rate   = [BitConverter]::ToUInt32($b, 4)
    $bits   = [BitConverter]::ToUInt16($b, 14)
    $sub    = 'PCM'
    if ($tag -eq 0xFFFE -and $b.Length -ge 40) {
        $g = New-Object byte[] 16; [Array]::Copy($b, 24, $g, 0, 16)
        if ($g[0] -ne 1 -or $g[14] -ne 0x9B) { $sub = 'FLOAT/其它' }
    } elseif ($tag -eq 3) { $sub = 'FLOAT' }
    return ('{0}bit / {1}Hz / {2}ch / {3}' -f $bits, $rate, $ch, $sub)
}

# 音频端点的 Properties 键 ACL 很严：连 Administrators 都只有读权限（Windows
# 故意保护），所以直接 Set-ItemProperty 会报 "Requested registry access is
# not allowed"。这里在必要时**取得该键所有权并授予管理员完全控制**后再写。
# 取所有权需要 SeTakeOwnershipPrivilege / SeRestorePrivilege **处于启用状态**；
# .NET 的 RegistryKey 不会自动启用它们，所以先用 AdjustTokenPrivileges 打开。
if (-not ([System.Management.Automation.PSTypeName]'BzPriv').Type) {
    Add-Type -Namespace '' -Name 'BzPriv' -MemberDefinition @"
[StructLayout(LayoutKind.Sequential)]
public struct LUID { public uint LowPart; public int HighPart; }
[StructLayout(LayoutKind.Sequential)]
public struct LUID_AND_ATTRIBUTES { public LUID Luid; public uint Attributes; }
[StructLayout(LayoutKind.Sequential)]
public struct TOKEN_PRIVILEGES { public uint PrivilegeCount; public LUID_AND_ATTRIBUTES Privilege; }
[DllImport("advapi32.dll", SetLastError = true)]
public static extern bool OpenProcessToken(IntPtr ProcessHandle, uint DesiredAccess, out IntPtr TokenHandle);
[DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern bool LookupPrivilegeValue(string lpSystemName, string lpName, out LUID lpLuid);
[DllImport("advapi32.dll", SetLastError = true)]
public static extern bool AdjustTokenPrivileges(IntPtr TokenHandle, bool DisableAllPrivileges,
    ref TOKEN_PRIVILEGES NewState, uint BufferLength, IntPtr PreviousState, IntPtr ReturnLength);
[DllImport("kernel32.dll")] public static extern IntPtr GetCurrentProcess();
[DllImport("kernel32.dll", SetLastError = true)] public static extern bool CloseHandle(IntPtr h);
public static string Enable(string name)
{
    IntPtr tok;
    if (!OpenProcessToken(GetCurrentProcess(), 0x0020 | 0x0008, out tok))
        return "OpenProcessToken err=" + Marshal.GetLastWin32Error();
    try
    {
        LUID luid;
        if (!LookupPrivilegeValue(null, name, out luid))
            return "LookupPrivilegeValue err=" + Marshal.GetLastWin32Error();
        TOKEN_PRIVILEGES tp = new TOKEN_PRIVILEGES();
        tp.PrivilegeCount = 1;
        tp.Privilege.Luid = luid;
        tp.Privilege.Attributes = 0x00000002;
        if (!AdjustTokenPrivileges(tok, false, ref tp, 0, IntPtr.Zero, IntPtr.Zero))
            return "AdjustTokenPrivileges err=" + Marshal.GetLastWin32Error();
        int e = Marshal.GetLastWin32Error();
        return e == 0 ? "ok" : ("err=" + e);
    }
    finally { CloseHandle(tok); }
}
"@
}
$privOw = [BzPriv]::Enable('SeTakeOwnershipPrivilege')
$privRs = [BzPriv]::Enable('SeRestorePrivilege')

function Set-EndpointFormatValue([string]$PsPath, [byte[]]$Blob, [ref]$How) {
    # $PsPath 的真实形式是 "Microsoft.PowerShell.Core\Registry::HKEY_LOCAL_MACHINE\...",
    # 也可能是 "HKLM:\..." —— 必须两种都剥掉, 否则 OpenSubKey 拿到无效路径,
    # 会**返回 $null 而不是抛权限异常**, 看起来像"权限不足"其实是路径错。
    $sub = $PsPath
    $sub = $sub -replace '^Microsoft\.PowerShell\.Core\\Registry::', ''
    $sub = $sub -replace '^HKEY_LOCAL_MACHINE\\', ''
    $sub = $sub -replace '^HKLM:\\', ''
    $reg = [Microsoft.Win32.Registry]::LocalMachine

    # ---- 1) 直接写（大多数机器上提权后就能写） ----
    try {
        $k = $reg.OpenSubKey($sub, $true)
        if ($k) {
            $k.SetValue($KeyDeviceFmt, $Blob, [Microsoft.Win32.RegistryValueKind]::Binary)
            $k.SetValue($KeyOemFmt,    $Blob, [Microsoft.Win32.RegistryValueKind]::Binary)
            $k.Close()
            $How.Value = 'direct'
            return $true
        }
    } catch { }

    # ---- 2) 取所有权前备份原 Owner 与 DACL（finally 中还原） ----
    $admins = New-Object System.Security.Principal.NTAccount('BUILTIN\Administrators')
    $origOwner = $null
    $origDaclSddl = $null
    try {
        $kRead = $reg.OpenSubKey($sub, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadSubTree,
                                 [System.Security.AccessControl.RegistryRights]::ReadPermissions)
        if ($kRead) {
            try {
                $origSec = $kRead.GetAccessControl(
                    [System.Security.AccessControl.AccessControlSections]::Owner -bor
                    [System.Security.AccessControl.AccessControlSections]::Access)
                $origOwner = $origSec.GetOwner([System.Security.Principal.SecurityIdentifier])
                $origDaclSddl = $origSec.GetSecurityDescriptorSddlForm(
                    [System.Security.AccessControl.AccessControlSections]::Access)
            } finally {
                $kRead.Close()
            }
        }
    } catch { }

    $ownerModified = $false
    $aclModified = $false
    try {
        try {
            $k = $reg.OpenSubKey($sub, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
                                 [System.Security.AccessControl.RegistryRights]::TakeOwnership)
        } catch {
            $How.Value = ("直写被拒; 取所有权失败(特权 {0}/{1}): {2}" -f $privOw, $privRs, $_.Exception.Message)
            return $false
        }
        if (-not $k) { $How.Value = ("取所有权打不开键 (特权 {0}/{1}, 路径={2})" -f $privOw, $privRs, $sub); return $false }
        try {
            $acl = $k.GetAccessControl([System.Security.AccessControl.AccessControlSections]::None)
            $acl.SetOwner($admins)
            $k.SetAccessControl($acl)
            $ownerModified = $true
        } catch { $How.Value = ("设所有者失败: {0}" -f $_.Exception.Message); return $false }
        finally { $k.Close() }

        # ---- 3) 授予管理员完全控制 ----
        try {
            $k = $reg.OpenSubKey($sub, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
                                 [System.Security.AccessControl.RegistryRights]::ChangePermissions)
            if (-not $k) { $How.Value = "授权: 打不开键"; return $false }
            try {
                $acl = $k.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Access)
                $rule = New-Object System.Security.AccessControl.RegistryAccessRule(
                            $admins, [System.Security.AccessControl.RegistryRights]::FullControl,
                            [System.Security.AccessControl.AccessControlType]::Allow)
                $acl.SetAccessRule($rule)
                $k.SetAccessControl($acl)
                $aclModified = $true
            } finally { $k.Close() }
        } catch { $How.Value = ("授权失败: {0}" -f $_.Exception.Message); return $false }

        # ---- 4) 再写 ----
        try { $k = $reg.OpenSubKey($sub, $true) } catch { $How.Value = ("授权后仍打不开: {0}" -f $_.Exception.Message); return $false }
        if (-not $k) { $How.Value = "授权后仍打不开键"; return $false }
        try {
            $k.SetValue($KeyDeviceFmt, $Blob, [Microsoft.Win32.RegistryValueKind]::Binary)
            $k.SetValue($KeyOemFmt,    $Blob, [Microsoft.Win32.RegistryValueKind]::Binary)
        } finally { $k.Close() }

        $How.Value = 'owner_restored'
        return $true
    } finally {
        # 先在 Administrators 仍持权期间还原 DACL，再借助 SeRestorePrivilege 还原原 Owner
        if ($aclModified -and $origDaclSddl) {
            try {
                $kPerm = $reg.OpenSubKey($sub, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
                                         [System.Security.AccessControl.RegistryRights]::ChangePermissions)
                if ($kPerm) {
                    try {
                        $restoreDacl = New-Object System.Security.AccessControl.RegistrySecurity
                        $restoreDacl.SetSecurityDescriptorSddlForm(
                            $origDaclSddl, [System.Security.AccessControl.AccessControlSections]::Access)
                        $kPerm.SetAccessControl($restoreDacl)
                    } finally { $kPerm.Close() }
                }
            } catch {
                $How.Value = ("owner_restore_warn: 还原 DACL 失败: {0}" -f $_.Exception.Message)
            }
        }
        if ($ownerModified -and $origOwner) {
            try {
                $kOwn = $reg.OpenSubKey($sub, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree,
                                        [System.Security.AccessControl.RegistryRights]::TakeOwnership)
                if ($kOwn) {
                    try {
                        $restoreOwn = New-Object System.Security.AccessControl.RegistrySecurity
                        $restoreOwn.SetOwner($origOwner)
                        $kOwn.SetAccessControl($restoreOwn)
                    } finally { $kOwn.Close() }
                }
            } catch {
                $How.Value = ("owner_restore_warn: 还原所有者失败: {0}" -f $_.Exception.Message)
            }
        }
    }
}

function Get-BaiZeEndpoints {
    $list = @()
    foreach ($flow in @(@{Dir='Render'; Kind='Play'}, @{Dir='Capture'; Kind='Mic'})) {
        $root = Join-Path $PropRoot $flow.Dir
        if (-not (Test-Path $root)) { continue }
        foreach ($ep in Get-ChildItem $root -ErrorAction SilentlyContinue) {
            $pk = Join-Path $ep.PSPath 'Properties'
            if (-not (Test-Path $pk)) { continue }
            $props = Get-ItemProperty -Path $pk -ErrorAction SilentlyContinue
            if ($null -eq $props) { continue }
            $name = $null
            foreach ($n in $props.PSObject.Properties.Name) {
                if ($n -eq $KeyFriendly) { $name = [string]$props.$n; break }
            }
            if (-not $name) { continue }
            if ($name -notmatch 'BaiZe') { continue }
            # DeviceState: 1=正常  2=被禁用  4=不存在  8=拔出（后两者是"幽灵端点"）
            $state = 0
            try { $state = [int](Get-ItemProperty -Path $ep.PSPath -Name 'DeviceState' -ErrorAction SilentlyContinue).DeviceState } catch { }
            $list += [pscustomobject]@{
                Kind     = $flow.Kind
                Dir      = $flow.Dir
                Guid     = $ep.PSChildName
                Name     = $name
                PropPath = $pk
                Current  = Format-Of $props.$KeyDeviceFmt
                Oem      = Format-Of $props.$KeyOemFmt
                State    = $state
            }
        }
    }
    return $list
}

# --- 主流程 -------------------------------------------------------------
Say "=================================================================="
Say " 工具版本 $ToolVersion  <-- 看不到这行就是旧副本"

Say " BaiZe 端点默认格式设置    $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
Say " 机器: $env:COMPUTERNAME   用户: $env:USERNAME"
Say "=================================================================="
Say ""

$eps = Get-BaiZeEndpoints
if (-not $eps -or $eps.Count -eq 0) {
    SayErr "没有找到任何 BaiZe 音频端点。"
    SayErr "请先确认驱动已安装（设备管理器里应有 BaiZe Play 1~4 / BaiZe Mic 1~4），"
    SayErr "或先在声音设置里把设备插上/启用一次，然后再运行本工具。"
    $txt = $out -join "`r`n"
    try { [System.IO.File]::WriteAllText((Join-Path ([Environment]::GetFolderPath('Desktop')) 'BaiZe默认格式报告.txt'), $txt, (New-Object System.Text.UTF8Encoding($true))) } catch { }
    if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) { Write-Host ""; Write-Host "按任意键退出..." -ForegroundColor Yellow; try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { } }
    exit 2
}

Say ("找到 {0} 个 BaiZe 端点：" -f $eps.Count)
foreach ($e in $eps) {
    $stTxt = switch ($e.State) { 1 { '正常' } 2 { '已禁用' } 4 { '不存在(幽灵)' } 8 { '已拔出(幽灵)' } default { "0x{0:X}" -f $e.State } }
    Say ("   [{0}] {1}" -f $e.Kind, $e.Name)
    Say ("        当前: {0}" -f $(if ($e.Current) { $e.Current } else { '(未设置)' }))
    if ($e.Oem) { Say ("        OEM : {0}" -f $e.Oem) }
    Say ("        状态: {0}    GUID: {1}" -f $stTxt, $e.Guid)
    if ($DumpAll) {
        $all = Get-ItemProperty -Path $e.PropPath -ErrorAction SilentlyContinue
        foreach ($vn in $all.PSObject.Properties.Name) {
            if ($vn -like 'PS*') { continue }
            $vv = $all.$vn
            if ($vv -is [byte[]] -and $vv.Length -ge 16) {
                $f = Format-Of $vv
                if ($f) { Say ("        属性 {0}  =  {1}" -f $vn, $f) }
            }
        }
    }
}

if ($ListOnly) {
    Say ""
    Say "（-ListOnly：只查看，没有修改任何东西）"
} else {
    # ---- 先走官方 COM 通道（音频服务只认这条；注册表写法会被它忽略）----
    $comPath = Join-Path $PSScriptRoot 'set_default_format_com.ps1'
    if (Test-Path $comPath) {
        Say ''
        Say '>>> [1/2] 官方 COM 通道（IPropertyStore）—— 服务只接受这条'
        & $comPath -Rate $Rate -Bits $Bits -Only $Only -NoPause
        if ($LASTEXITCODE -eq 0) {
            Say ''
            Say '>>> COM 通道已成功（注册表备份通道不再需要）。'
            $txtC = $out -join "`r`n"
            try { [System.IO.File]::WriteAllText((Join-Path ([Environment]::GetFolderPath('Desktop')) 'BaiZe默认格式报告.txt'), $txtC, (New-Object System.Text.UTF8Encoding($true))) } catch { }
            if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) { Write-Host ''; Write-Host '按任意键关闭...' -ForegroundColor Yellow; try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { } }
            exit 0
        }
        Say '>>> COM 通道未成功，继续走 [2/2] 注册表备份通道'
    }

    if (-not $isAdmin) {
        SayErr "要修改格式需要管理员权限。请用「设置默认格式.bat」运行（它会自动提权），"
        SayErr "或右键 PowerShell「以管理员身份运行」后执行本脚本。"
        $txt = $out -join "`r`n"
        try { [System.IO.File]::WriteAllText((Join-Path ([Environment]::GetFolderPath('Desktop')) 'BaiZe默认格式报告.txt'), $txt, (New-Object System.Text.UTF8Encoding($true))) } catch { }
        if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) { Write-Host ""; Write-Host "按任意键退出..." -ForegroundColor Yellow; try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { } }
        exit 1
    }
    $targets = $eps | Where-Object { $Only -eq 'All' -or $_.Kind -eq $Only }

    # ---- 恢复默认：删掉两个自定义值，让 Windows 按驱动第一项(48k/24)重新挑 ----
    if ($Reset) {
        Say ""
        Say "恢复默认：删除自定义的默认格式值（Windows 会重新按驱动默认挑，通常是 48k/24bit）"
        $rc = 0
        foreach ($t in $targets) {
            try {
                Remove-ItemProperty -Path $t.PropPath -Name $KeyDeviceFmt -ErrorAction SilentlyContinue
                Remove-ItemProperty -Path $t.PropPath -Name $KeyOemFmt    -ErrorAction SilentlyContinue
                SayOk ("   [OK] {0} 已清除自定义格式" -f $t.Name); $rc++
            } catch { SayErr ("   [失败] {0}: {1}" -f $t.Name, $_.Exception.Message) }
        }
        Say ""
        Say ("已处理 {0} 个端点，请重启一次电脑（或重跑本工具看一次当前格式）生效。" -f $rc)
        $txt0 = $out -join "`r`n"
        try { [System.IO.File]::WriteAllText((Join-Path ([Environment]::GetFolderPath('Desktop')) 'BaiZe默认格式报告.txt'), $txt0, (New-Object System.Text.UTF8Encoding($true))) } catch { }
        if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) { Write-Host ""; Write-Host "按任意键关闭..." -ForegroundColor Yellow; try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { } }
        exit 0
    }

    # ---- 驱动端点支持矩阵检查（只是提示，不阻止；-Force 跳过询问） ----
    $supportedRates = @(44100, 48000, 88200, 96000, 176400, 192000)
    $warn = @()
    if ($supportedRates -notcontains $Rate) { $warn += ("采样率 {0}Hz 不在驱动端点的支持列表（44100/48000/88200/96000/176400/192000）里，Windows 可能拒绝或没有声音" -f $Rate) }
    if ($Bits -eq 8) { $warn += "8bit 极少使用，很多软件不接受" }
    if ($Bits -eq 32) { $warn += "32bit 这里指 32-bit PCM（不是 32-bit float）" }
    if ($warn.Count -gt 0) {
        Say ""
        foreach ($w in $warn) { SayWarn ("   注意: " + $w) }
        if (-not $Force) {
            $ans = Read-Host "   仍要按这个格式设置吗？(y/N)"
            if ($ans -notmatch '^[yY]') { Say "已取消，没有改动任何东西。"; $txt1 = $out -join "`r`n"; try { [System.IO.File]::WriteAllText((Join-Path ([Environment]::GetFolderPath('Desktop')) 'BaiZe默认格式报告.txt'), $txt1, (New-Object System.Text.UTF8Encoding($true))) } catch { }; if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) { Write-Host ""; Write-Host "按任意键关闭..." -ForegroundColor Yellow; try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { } }; exit 0 }
        }
    }
    if (-not $targets -or @($targets).Count -eq 0) { SayWarn "按 -Only $Only 过滤后没有可设置的端点。"; }
    else {
        Say ""
        Say ("目标格式: {0}bit / {1}Hz / 2ch" -f $Bits, $Rate)
        Say "驱动端点支持: Play 与 Mic 均支持 44100 / 48000 / 88200 / 96000 / 176400 / 192000 Hz；24/32 bit PCM，2ch"
        Say ""
        $okCount = 0
        foreach ($t in $targets) {
            try {
                $how = ''
                $blob = New-WaveFormatExt -rate $Rate -bits $Bits -ch 2
                if (Set-EndpointFormatValue -PsPath $t.PropPath -Blob $blob -How ([ref]$how)) {
                    $now = Format-Of (Get-ItemProperty -Path $t.PropPath -Name $KeyDeviceFmt).$KeyDeviceFmt
                    if ($how -eq 'owner_restored') {
                        SayOk ("   [OK] {0}  ->  {1}   (临时提权写入并已还原原 ACL/所有者)" -f $t.Name, $now)
                    } elseif ($how -like 'owner_restore_warn:*') {
                        SayWarn ("   [OK] {0}  ->  {1}   ({2})" -f $t.Name, $now, $how)
                    } elseif ($how -eq 'owner') {
                        SayOk ("   [OK] {0}  ->  {1}   (该端点键权限已授予管理员)" -f $t.Name, $now)
                    } else {
                        SayOk ("   [OK] {0}  ->  {1}" -f $t.Name, $now)
                    }
                    $okCount++
                } else {
                    SayErr ("   [失败] {0}: {1}" -f $t.Name, $how)
                }
            } catch {
                SayErr ("   [失败] {0}: {1}" -f $t.Name, $_.Exception.Message)
            }
        }
        Say ""
        Say ("已设置 {0} / {1} 个端点。" -f $okCount, @($targets).Count)

        if ($okCount -gt 0 -and -not $NoRestart) {
            Say ""
            Say "正在重启音频服务让新格式生效（屏幕可能闪一下声音设备）..."
            # 「声音」面板显示的是 **Audiosrv 的缓存**，只重启 AudioEndpointBuilder
            # 不够（会看到改了注册表但面板仍旧值）。按依赖顺序两个都重启：
            #   停: Audiosrv -> AudioEndpointBuilder     起: AudioEndpointBuilder -> Audiosrv
            $restarted = $false
            try {
                Stop-Service -Name 'Audiosrv' -Force -ErrorAction Stop
                Start-Sleep -Milliseconds 500
                Stop-Service -Name 'AudioEndpointBuilder' -Force -ErrorAction Stop
                Start-Sleep -Milliseconds 800
                Start-Service -Name 'AudioEndpointBuilder' -ErrorAction Stop
                Start-Sleep -Milliseconds 800
                Start-Service -Name 'Audiosrv' -ErrorAction Stop
                Start-Sleep -Milliseconds 500
                SayOk "   音频服务已按依赖顺序重启（Audiosrv + AudioEndpointBuilder）✓"
                $restarted = $true
            } catch {
                SayWarn ("   自动重启服务失败（{0}）。" -f $_.Exception.Message)
            }
            if (-not $restarted) {
                SayWarn "   ⚠ 请手动重启一次电脑 —— 「声音」面板里的默认格式是音频服务缓存的，重启后才会显示新值。"
            } else {
                Say "   提示：如果「声音」面板仍显示旧值，注销/重启一次即可（面板读的是服务缓存）。"
            }
        }
        Say ""
        Say "提示："
        Say "  * 如果某个正在运行的软件里仍显示旧格式，把该软件关掉重开一次；"
        Say "  * 想改回其它格式，重跑本工具选另一项即可；"
        Say "  * 只改名字含 BaiZe 的端点，其它声卡不受影响。"
    }
}

Say ""
Say "================== 结束 =================="
$txt = $out -join "`r`n"
try {
    $rp = Join-Path ([Environment]::GetFolderPath('Desktop')) 'BaiZe默认格式报告.txt'
    [System.IO.File]::WriteAllText($rp, $txt, (New-Object System.Text.UTF8Encoding($true)))
    Write-Host ""
    Write-Host "已保存报告到桌面: $rp" -ForegroundColor Green
} catch { }
if (-not $NoPause -and $Host.Name -eq 'ConsoleHost' -and -not [Console]::IsInputRedirected) {
    Write-Host ""
    Write-Host "按任意键关闭..." -ForegroundColor Yellow
    try { $null = $Host.UI.RawUI.ReadKey('NoEcho,IncludeKeyDown') } catch { }
}
exit 0
