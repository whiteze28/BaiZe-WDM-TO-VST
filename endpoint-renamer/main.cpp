//------------------------------------------------------------------------------
// BaiZeEndpointRenamer
//
// Standalone endpoint-name tool for the BaiZe WDM-TO-VST virtual audio driver.
//
// Why it exists:
//   Windows stores each Sound-panel endpoint's display name in a per-endpoint
//   property store under HKLM\...\MMDevices\Audio\<flow>\{guid}\Properties.
//   The driver's INF cannot set these names reliably (they show up as the
//   generic "扬声器"/"麦克风阵列"), and AudioEndpointBuilder *rebuilds* the
//   store from the driver topology on every reboot, wiping manual renames.
//
//   The one reliable write is the same one the Sound panel's F2 rename does:
//   writing PKEY_Device_FriendlyName straight into that registry key.  It
//   succeeds without elevation (the MMDevices store is user-writable) but is
//   transient -- so this tool is meant to be registered as a "At log on"
//   scheduled task that re-applies the names shortly after every boot.
//
// Pure Win32, no JUCE dependency.  Log: %TEMP%\baize_renamer.log (ASCII only).
//------------------------------------------------------------------------------
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <winsvc.h>

#include <mmdeviceapi.h>
#include <propsys.h>
#include <propkey.h>
#include <propvarutil.h>
#include <aclapi.h>

#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "advapi32.lib")

//------------------------------------------------------------------------------
// Tiny append-only logger to %TEMP%\baize_renamer.log.
// Raw Win32 file I/O on purpose: no CRT buffering/ccs-mode quirks to get in
// the way of a logon-task run.  Content is ASCII only.
//------------------------------------------------------------------------------
static std::wstring g_logPath;   // empty -> %TEMP%\baize_renamer.log

static void logMsg(const char* fmt, ...)
{
    std::wstring path = g_logPath;
    if (path.empty())
    {
        wchar_t tmp[MAX_PATH];
        if (GetTempPathW(MAX_PATH, tmp) == 0)
            return;
        path = std::wstring(tmp) + L"baize_renamer.log";
    }
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    DWORD n = 0;
    WriteFile(h, buf, (DWORD)strlen(buf), &n, nullptr);
    WriteFile(h, "\r\n", 2, &n, nullptr);
    CloseHandle(h);
}

//------------------------------------------------------------------------------
// Property keys
//------------------------------------------------------------------------------
// Endpoint property that stores its device-interface path (embeds the driver's
// reference string, e.g. "...\wavespeakera").
static const PROPERTYKEY kEndpointInterfacePath =
    { {0x233164c8, 0x1b2c, 0x4c7d, {0xbc, 0x68, 0xb6, 0x71, 0x68, 0x7a, 0x25, 0x67}}, 1 };

// PKEY_Device_FriendlyName -- the name shown in the Sound control panel.
static const PROPERTYKEY kFriendlyName =
    { {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14 };

// PKEY_Device_DeviceDesc (,2) -- the name the Sound control panel displays.
static const PROPERTYKEY kDeviceDesc =
    { {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 2 };

// The registry value name is "<GUID>,<PID>" for both keys.
static const wchar_t* kVnInterfacePath = L"{233164c8-1b2c-4c7d-bc68-b671687a2567},1";
static const wchar_t* kVnDeviceDesc    = L"{A45C254E-DF1C-4EFD-8020-67D146A850E0},2";
static const wchar_t* kVnFriendlyName  = L"{A45C254E-DF1C-4EFD-8020-67D146A850E0},14";

//------------------------------------------------------------------------------
// The driver's reference string embedded in the endpoint's interface path
// (last path segment up to '#').  Windows lowercases the KS interface names.
//------------------------------------------------------------------------------
static std::wstring endpointReferenceString(IMMDevice* dev)
{
    IPropertyStore* ps = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps)))
        return {};
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring path;
    if (SUCCEEDED(ps->GetValue(kEndpointInterfacePath, &v)) &&
        v.vt == VT_LPWSTR && v.pwszVal)
        path = v.pwszVal;
    PropVariantClear(&v);
    ps->Release();

    const size_t slash = path.find_last_of(L'\\');
    std::wstring ref = (slash != std::wstring::npos) ? path.substr(slash + 1) : path;
    const size_t hash = ref.find(L'#');
    if (hash != std::wstring::npos)
        ref = ref.substr(0, hash);
    return ref;
}

//------------------------------------------------------------------------------
// Reference string -> clean display name (must match the driver INF mapping).
//------------------------------------------------------------------------------
static std::wstring lowerW(std::wstring s)
{
    for (auto& ch : s)
        if (ch >= L'A' && ch <= L'Z')
            ch += L'a' - L'A';
    return s;
}

static std::wstring desiredNameForReference(const std::wstring& ref)
{
    const std::wstring r = lowerW(ref);   // case-insensitive (runtime refs are lowercase)
    if (r == L"waveplay1")  return L"BaiZe Play 1";
    if (r == L"waveplay2")  return L"BaiZe Play 2";
    if (r == L"waveplay3")  return L"BaiZe Play 3";
    if (r == L"waveplay4")  return L"BaiZe Play 4";
    if (r == L"wavemic1")   return L"BaiZe Mic 1";
    if (r == L"wavemic2")   return L"BaiZe Mic 2";
    if (r == L"wavemic3")   return L"BaiZe Mic 3";
    if (r == L"wavemic4")   return L"BaiZe Mic 4";
    return {};
}

static std::wstring endpointFriendlyName(IMMDevice* dev)
{
    IPropertyStore* ps = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps)))
        return {};
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring name;
    if (SUCCEEDED(ps->GetValue(kFriendlyName, &v)) &&
        v.vt == VT_LPWSTR && v.pwszVal)
        name = v.pwszVal;
    PropVariantClear(&v);
    ps->Release();
    return name;
}

//------------------------------------------------------------------------------
// RAII COM init guard: only uninitialize when THIS call actually incremented
// the thread's COM init count (S_OK / S_FALSE), and only on the same thread.
// RPC_E_CHANGED_MODE means the host already owns the apartment: usable, but
// must not be balanced with CoUninitialize().
//------------------------------------------------------------------------------
class ScopedCom
{
public:
    ScopedCom()
    {
        mHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        mCounted = (mHr == S_OK || mHr == S_FALSE);
        mUsable = (mCounted || mHr == RPC_E_CHANGED_MODE);
        if (mCounted)
            mThreadId = GetCurrentThreadId();
    }
    ~ScopedCom()
    {
        if (mCounted && mThreadId == GetCurrentThreadId())
            CoUninitialize();
    }
    ScopedCom(const ScopedCom&) = delete;
    ScopedCom& operator=(const ScopedCom&) = delete;

    bool usable() const { return mUsable; }
    HRESULT result() const { return mHr; }

private:
    HRESULT mHr = E_FAIL;
    bool mCounted = false;
    bool mUsable = false;
    DWORD mThreadId = 0;
};

//------------------------------------------------------------------------------
// Ownership takeover for ACL-protected MMDevices keys (the RME rename-script
// approach).  Requires an elevated process (Administrators hold these
// privileges); harmless no-op otherwise.
//------------------------------------------------------------------------------
static bool enablePrivilege(const wchar_t* name)
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return false;
    LUID luid;
    if (!LookupPrivilegeValueW(nullptr, name, &luid))
    {
        CloseHandle(tok);
        return false;
    }
    TOKEN_PRIVILEGES tp;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    const BOOL ok = AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(tok);
    return ok && err == ERROR_SUCCESS;
}

static bool currentUserSid(PSID& outSid)   // caller frees with free()
{
    outSid = nullptr;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return false;
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    if (len == 0)
    {
        CloseHandle(tok);
        return false;
    }
    std::vector<BYTE> buf(len);
    if (!GetTokenInformation(tok, TokenUser, buf.data(), len, &len))
    {
        CloseHandle(tok);
        return false;
    }
    CloseHandle(tok);
    const TOKEN_USER* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    const DWORD sidLen = GetLengthSid(tu->User.Sid);
    outSid = malloc(sidLen);
    if (!outSid)
        return false;
    CopySid(sidLen, outSid, tu->User.Sid);
    return true;
}

// Original security descriptor/owner/DACL saved before a temporary takeover so
// it can be restored after the registry write (mirrors set_default_format.ps1).
struct RegSecurityBackup
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    bool ownerChanged = false;
    bool daclChanged = false;

    RegSecurityBackup() = default;
    RegSecurityBackup(const RegSecurityBackup&) = delete;
    RegSecurityBackup& operator=(const RegSecurityBackup&) = delete;
    ~RegSecurityBackup()
    {
        if (sd)
            LocalFree(sd);
    }
};

// P1-3.1: GetNamedSecurityInfoW / SetNamedSecurityInfoW with SE_REGISTRY_KEY
// require the "MACHINE\\" object-name prefix; a bare "SOFTWARE\\..." path fails.
static std::wstring machineRegistryPath(const std::wstring& path)
{
    return L"MACHINE\\" + path;
}

// Take ownership of the endpoint's Properties key and grant the current user
// FullControl.  The original owner/DACL are captured in backup for restore.
// Two steps: take ownership first, then (now that we own the key) grant DACL;
// never request WRITE_OWNER|WRITE_DAC in a single open handle.
static LONG takeOwnershipAndGrant(const std::wstring& path, RegSecurityBackup& backup)
{
    enablePrivilege(SE_TAKE_OWNERSHIP_NAME);
    enablePrivilege(SE_RESTORE_NAME);
    enablePrivilege(SE_BACKUP_NAME);

    PSID sid = nullptr;
    if (!currentUserSid(sid))
        return ERROR_ACCESS_DENIED;

    const std::wstring secPath = machineRegistryPath(path);
    wchar_t* pPath = _wcsdup(secPath.c_str());
    if (!pPath)
    {
        free(sid);
        return ERROR_NOT_ENOUGH_MEMORY;
    }

    const LONG br = (LONG)GetNamedSecurityInfoW(
        pPath, SE_REGISTRY_KEY,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &backup.owner, nullptr, &backup.dacl, nullptr, &backup.sd);
    if (br != ERROR_SUCCESS || !backup.sd)
    {
        logMsg("    read original security failed lr=%ld", br);
        free(pPath);
        free(sid);
        return br != ERROR_SUCCESS ? br : ERROR_ACCESS_DENIED;
    }

    // Step 1: owner = current user.
    LONG lr = (LONG)SetNamedSecurityInfoW(pPath, SE_REGISTRY_KEY,
                                          OWNER_SECURITY_INFORMATION,
                                          sid, nullptr, nullptr, nullptr);
    logMsg("    take ownership lr=%ld", lr);
    if (lr == ERROR_SUCCESS)
        backup.ownerChanged = true;

    // Step 2: grant current user FullControl on the DACL.
    LONG result = lr;
    if (lr == ERROR_SUCCESS)
    {
        EXPLICIT_ACCESS ea = {};
        ea.grfAccessPermissions = KEY_ALL_ACCESS;
        ea.grfAccessMode = GRANT_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);

        PACL newDacl = nullptr;
        const DWORD aclRc = SetEntriesInAclW(1, &ea, backup.dacl, &newDacl);
        if (aclRc == ERROR_SUCCESS)
        {
            result = (LONG)SetNamedSecurityInfoW(pPath, SE_REGISTRY_KEY,
                                                 DACL_SECURITY_INFORMATION,
                                                 nullptr, nullptr, newDacl, nullptr);
            logMsg("    grant full control lr=%ld", result);
            if (result == ERROR_SUCCESS)
                backup.daclChanged = true;
            if (newDacl)
                LocalFree(newDacl);
        }
        else
        {
            result = (LONG)aclRc;
            logMsg("    SetEntriesInAcl failed lr=%ld", result);
        }
    }
    free(pPath);
    free(sid);
    return result;
}

// Restore the original DACL first (while we still own the key), then the
// original owner (SeRestorePrivilege is enabled).
static void restoreRegistrySecurity(const std::wstring& path, RegSecurityBackup& backup)
{
    if (!backup.sd)
        return;
    const std::wstring secPath = machineRegistryPath(path);
    wchar_t* pPath = _wcsdup(secPath.c_str());
    if (!pPath)
        return;
    if (backup.daclChanged && backup.dacl)
    {
        const LONG lr = (LONG)SetNamedSecurityInfoW(pPath, SE_REGISTRY_KEY,
                                                    DACL_SECURITY_INFORMATION,
                                                    nullptr, nullptr, backup.dacl, nullptr);
        logMsg("    restore DACL lr=%ld", lr);
    }
    if (backup.ownerChanged && backup.owner)
    {
        const LONG lr = (LONG)SetNamedSecurityInfoW(pPath, SE_REGISTRY_KEY,
                                                    OWNER_SECURITY_INFORMATION,
                                                    backup.owner, nullptr, nullptr, nullptr);
        logMsg("    restore owner lr=%ld", lr);
    }
    free(pPath);
    LocalFree(backup.sd);
    backup.sd = nullptr;
    backup.owner = nullptr;
    backup.dacl = nullptr;
}

static LONG writePropValueOnce(const std::wstring& path, const wchar_t* valueName,
                               const std::wstring& value)
{
    HKEY key = nullptr;
    LONG lr = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_SET_VALUE, &key);
    if (lr != ERROR_SUCCESS)
        return lr;
    lr = RegSetValueExW(key, valueName, 0, REG_SZ,
                        reinterpret_cast<const BYTE*>(value.c_str()),
                        (DWORD)((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return lr;
}

// Raw registry write of a string value into an endpoint's Properties key.
// On access-denied, tries taking ownership (needs elevation) and retries.
static LONG writePropValue(const std::wstring& path, const wchar_t* valueName,
                           const std::wstring& value)
{
    LONG lr = writePropValueOnce(path, valueName, value);
    if (lr == ERROR_ACCESS_DENIED)
    {
        logMsg("    access denied (lr=5) -> taking ownership and retrying");
        RegSecurityBackup backup;
        takeOwnershipAndGrant(path, backup);
        lr = writePropValueOnce(path, valueName, value);
        restoreRegistrySecurity(path, backup);
    }
    return lr;
}

static std::wstring endpointProp(IMMDevice* dev, const PROPERTYKEY& pk)
{
    IPropertyStore* ps = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps)))
        return {};
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring out;
    if (SUCCEEDED(ps->GetValue(pk, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
        out = v.pwszVal;
    PropVariantClear(&v);
    ps->Release();
    return out;
}

// Write the display name through the endpoint's own property store
// (IMMDevice::OpenPropertyStore(STGM_READWRITE) + SetValue + Commit).
//
// This is the ONLY write that actually lands: the store is brokered by the
// audio service (Audiosrv / AudioEndpointBuilder), which owns the MMDevices
// keys.  Writing the same values straight into the registry fails with
// ERROR_ACCESS_DENIED for standard users *and* for elevated administrators,
// because the DACL on the Properties key grants SetValue only to those two
// service SIDs (verified 2026-12-07 on Windows 11: reg.exe add -> denied,
// property store -> 8/8 renamed).  Elevation is still required for
// OpenPropertyStore(STGM_READWRITE) itself.
//
// PKEY_Device_DeviceDesc (,2) is what the Sound panel shows.  Windows refuses
// SetValue for PKEY_Device_FriendlyName (,14) from a non-service caller
// (E_ACCESSDENIED) but still commits ,2, so a failure on ,14 is not fatal.
static HRESULT writeNameViaStore(IMMDevice* dev, const std::wstring& name)
{
    IPropertyStore* wr = nullptr;
    HRESULT hr = dev->OpenPropertyStore(STGM_READWRITE, &wr);
    if (FAILED(hr))
        return hr;   // E_ACCESSDENIED when not elevated

    PROPVARIANT pv;
    PropVariantInit(&pv);
    HRESULT hrInit = InitPropVariantFromString(name.c_str(), &pv);
    if (SUCCEEDED(hrInit))
    {
        const HRESULT hrDesc = wr->SetValue(kDeviceDesc, pv);
        wr->SetValue(kFriendlyName, pv);          // best effort, see above
        const HRESULT hrCommit = wr->Commit();
        if (SUCCEEDED(hrDesc) && SUCCEEDED(hrCommit))
            hr = S_OK;
        else
            hr = FAILED(hrDesc) ? hrDesc : hrCommit;
        logMsg("    store write: desc=0x%08x commit=0x%08x -> 0x%08x",
               (unsigned)hrDesc, (unsigned)hrCommit, (unsigned)hr);
    }
    else
    {
        hr = hrInit;
    }
    PropVariantClear(&pv);
    wr->Release();
    return hr;
}

// (kDeviceDesc is declared with the other property keys at the top of the file.)


//------------------------------------------------------------------------------
// User-rename protection (2026-12-07).
//
// The Sound panel lets the user rename any endpoint ("F2" / 属性 -> 重命名), and
// Windows stores that string in the endpoint property store.  This tool runs as
// a logon task, so without a guard it would overwrite the user's own name with
// "BaiZe Play N" on every boot.
//
// Policy: rename when the current name is
//   - empty, or
//   - generic (a stock Windows/driver caption such as 扬声器 / 麦克风阵列, with or
//     without the " (BaiZe WDM-TO-VST)" suffix), or
//   - one of OUR names (so a wrong cable number still gets corrected),
// otherwise treat it as a deliberate user rename and leave it alone.
// Escape hatch: create %ProgramData%\BaiZeAudio\force-rename.flag to ignore the
// guard and force the BaiZe names back.
//------------------------------------------------------------------------------
static std::wstring baseName(const std::wstring& s)
{
    std::wstring b = s;
    size_t p = b.find(L" (");
    if (p != std::wstring::npos)
        b.resize(p);
    p = b.find(L"\uff08");           // full-width "("
    if (p != std::wstring::npos)
        b.resize(p);
    size_t st = 0;
    while (st < b.size() && (b[st] == L' ' || b[st] == L'\t'))
        ++st;
    b.erase(0, st);
    while (!b.empty() && (b.back() == L' ' || b.back() == L'\t'))
        b.pop_back();
    return b;
}

static bool startsWith(const std::wstring& s, const wchar_t* p)
{
    const size_t n = wcslen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}

// Exact default "BaiZe Play [1-4]" / "BaiZe Mic [1-4]" only (already lowercased),
// so user names like "BaiZe Play 1 - Netease" are preserved.
static bool isOurNameBase(const std::wstring& b)
{
    if (b.size() == 12 && startsWith(b, L"baize play ") && b[11] >= L'1' && b[11] <= L'4')
        return true;
    if (b.size() == 11 && startsWith(b, L"baize mic ") && b[10] >= L'1' && b[10] <= L'4')
        return true;
    return false;
}

// Stock captions Windows / the driver produce before anybody renames anything.
static bool isGenericBase(const std::wstring& b)
{
    if (b.find(L"baize wdm driver") != std::wstring::npos ||
        b.find(L"baize wdm-to-vst") != std::wstring::npos)
        return true;                 // "扬声器 (BaiZe WDM Driver)" style
    static const wchar_t* kGeneric[] = {
        L"\u626c\u58f0\u5668",                       // 扬声器
        L"\u9ea6\u514b\u98ce",                       // 麦克风
        L"\u9ea6\u514b\u98ce\u9635\u5217",           // 麦克风阵列
        L"\u8033\u673a",                             // 耳机
        L"\u5934\u6234\u5f0f\u8033\u673a",           // 头戴式耳机
        L"\u7ebf\u8def\u8f93\u5165",                 // 线路输入
        L"\u6570\u5b57\u8f93\u51fa",                 // 数字输出
        L"\u7acb\u4f53\u58f0\u6df7\u97f3",           // 立体声混音
        L"speakers", L"speaker", L"microphone", L"microphone array",
        L"headphones", L"headset", L"line in", L"line out",
        L"stereo mix", L"digital output", L"digital audio", L"what u hear",
    };
    for (const wchar_t* g : kGeneric)
        if (b == g)
            return true;
    return false;
}

static bool forceRenameRequested()
{
    wchar_t pd[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return false;
    const std::wstring p = std::wstring(pd) + L"\\BaiZeAudio\\force-rename.flag";
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// P1-3.2: stock suffixes that Windows/drivers append to a generic caption.
// Only these may be stripped before isGenericBase(); a user suffix such as
// "(网易云)" must protect the whole name from being overwritten.
static bool isStockSuffix(const std::wstring& suffixLower)
{
    static const wchar_t* kStock[] = {
        L"baize wdm driver", L"baize wdm-to-vst", L"high definition audio",
        L"realtek", L"usb audio", L"conexant", L"display audio",
        L"bluetooth", L"hands-free", L"amd", L"nvidia", L"intel",
    };
    for (const wchar_t* t : kStock)
        if (suffixLower.find(t) != std::wstring::npos)
            return true;
    const size_t p = suffixLower.find(L'(');
    if (p != std::wstring::npos && p + 2 < suffixLower.size())
    {
        const wchar_t c = suffixLower[p + 1];
        if (c >= L'1' && c <= L'9' && suffixLower[p + 2] == L'-')
            return true;             // "(2- ...)" style stock suffix
    }
    return false;
}

static std::wstring trimLower(const std::wstring& s)
{
    std::wstring b = lowerW(s);
    size_t st = 0;
    while (st < b.size() && (b[st] == L' ' || b[st] == L'\t'))
        ++st;
    b.erase(0, st);
    while (!b.empty() && (b.back() == L' ' || b.back() == L'\t'))
        b.pop_back();
    return b;
}

static bool shouldRename(const std::wstring& cur2, const std::wstring& cur14,
                         const std::wstring& target)
{
    const std::wstring cur = cur2.empty() ? cur14 : cur2;
    if (cur.empty())
        return true;
    const std::wstring raw = trimLower(cur);
    if (raw.empty())
        return true;
    if (isOurNameBase(raw))
        return true;
    if (isGenericBase(raw))
        return true;
    // Only strip a trailing "(...)" / "（...）" when the prefix is a generic
    // caption AND the suffix is a known stock suffix; otherwise keep it.
    size_t cut = raw.find(L" (");
    const size_t full = raw.find(L"\uff08");
    if (full != std::wstring::npos && (cut == std::wstring::npos || full < cut))
        cut = full;
    if (cut != std::wstring::npos)
    {
        std::wstring prefix = raw.substr(0, cut);
        while (!prefix.empty() && (prefix.back() == L' ' || prefix.back() == L'\t'))
            prefix.pop_back();
        const std::wstring suffix = raw.substr(cut);
        if (isGenericBase(prefix) && isStockSuffix(suffix))
            return true;
    }
    (void)target;
    return false;                    // user-defined name -> keep
}

//------------------------------------------------------------------------------
// Write the clean name to one endpoint.  Returns true if (re)written.
// The Sound panel reads PKEY_Device_DeviceDesc (,2), NOT PKEY_Device_FriendlyName
// (,14); the RME official rename script targets ,2 as well.  Write both so
// whichever the panel/app prefers is covered.
//------------------------------------------------------------------------------
static bool renameEndpoint(IMMDevice* dev, EDataFlow flow)
{
    const std::wstring ref = endpointReferenceString(dev);
    const std::wstring target = desiredNameForReference(ref);
    if (target.empty())
        return false;

    const std::wstring cur2 = endpointProp(dev, kDeviceDesc);
    const std::wstring cur14 = endpointFriendlyName(dev);
    const std::wstring targetLower = lowerW(target);
    if (lowerW(baseName(cur2)) == targetLower ||
        lowerW(baseName(cur14)) == targetLower)
    {
        logMsg("  already named \"%ls\" -> skip", target.c_str());
        return false;
    }

    // Respect a deliberate user rename (Sound panel F2).  Without this the logon
    // task would wipe e.g. "网易云的伴奏通道" back to "BaiZe Play 3" on every boot.
    if (!forceRenameRequested() && !shouldRename(cur2, cur14, target))
    {
        logMsg("  keep user name \"%ls\" (ref=%ls)",
               (cur2.empty() ? cur14 : cur2).c_str(), ref.c_str());
        return false;
    }

    LPWSTR devId = nullptr;
    if (FAILED(dev->GetId(&devId)))
        return false;
    std::wstring sid = devId;
    CoTaskMemFree(devId);

    const size_t ob = sid.find_last_of(L'{');
    const size_t cb = sid.find_last_of(L'}');
    if (ob == std::wstring::npos || cb == std::wstring::npos || cb <= ob)
        return false;
    const std::wstring guid = sid.substr(ob + 1, cb - ob - 1);
    const std::wstring flowName = (flow == eCapture) ? L"Capture" : L"Render";
    const std::wstring path = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\"
                              + flowName + L"\\{" + guid + L"}\\Properties";

    // 1) Preferred: the endpoint property store (the path the Sound panel's F2
    //    rename uses).  Works when elevated; see writeNameViaStore().
    const HRESULT hrStore = writeNameViaStore(dev, target);
    if (SUCCEEDED(hrStore))
    {
        logMsg("  %ls -> \"%ls\" (property store)", ref.c_str(), target.c_str());
        return true;
    }

    // 2) Fallback: raw registry write with ownership takeover (only works if
    //    the Properties key DACL actually grants us SetValue).
    logMsg("  %ls -> \"%ls\" : store failed 0x%08x, trying registry",
           ref.c_str(), target.c_str(), (unsigned)hrStore);
    const LONG lr2 = writePropValue(path, kVnDeviceDesc, target);
    const LONG lr14 = writePropValue(path, kVnFriendlyName, target);

    logMsg("  registry write: desc2 lr=%ld, fn14 lr=%ld", lr2, lr14);
    return (lr2 == ERROR_SUCCESS || lr14 == ERROR_SUCCESS);
}

//------------------------------------------------------------------------------
// Entry point: enumerate our render + capture endpoints and rename them.
//   --dump  : don't rename, just print each endpoint's property-store
//             DeviceDesc (,2) and FriendlyName (,14) to the log (debugging).
//------------------------------------------------------------------------------
//------------------------------------------------------------------------------
// --selftest: exercise the user-rename policy without touching the registry.
// Writes %TEMP%\baize_selftest.txt and returns the number of failures.
//------------------------------------------------------------------------------
static int runSelfTest()
{
    struct Case { const wchar_t* cur; bool expect; const char* what; };
    static const Case cases[] = {
        { L"",                                             true,  "empty" },
        { L"\u626c\u58f0\u5668 (BaiZe WDM Driver)",       true,  "speaker+new driver suffix" },
        { L"\u626c\u58f0\u5668 (BaiZe WDM-TO-VST)",       true,  "speaker+driver suffix" },
        { L"\u626c\u58f0\u5668",                         true,  "speaker" },
        { L"\u9ea6\u514b\u98ce\u9635\u5217 (2- BaiZe WDM Driver)", true, "mic array+index+new driver" },
        { L"\u9ea6\u514b\u98ce\u9635\u5217 (2- BaiZe WDM-TO-VST)", true, "mic array+index+driver" },
        { L"Speakers (BaiZe WDM Driver)",                  true,  "Speakers+new driver suffix" },
        { L"Speakers (BaiZe WDM-TO-VST)",                  true,  "Speakers+driver suffix" },
        { L"Microphone",                                   true,  "Microphone" },
        { L"BaiZe Play 2",                                 true,  "our name, wrong number" },
        { L"BaiZe Mic 3",                                  true,  "our name" },
        { L"BaiZe Play 4",                                 true,  "our name, correct" },
        { L"\u7f51\u6613\u4e91\u7684\u4f34\u594f\u901a\u9053",  false, "user rename (netease)" },
        { L"Reaper \u4e3b\u8f93\u51fa",                   false, "user rename (daw)" },
        { L"\u6b4c\u66f2\u8f93\u51fa",                   false, "user rename (song)" },
        { L"BaiZe Play 1 - Netease",                       false, "user rename (suffix on play)" },
        { L"BaiZe Mic 2 \u4e3b\u9ea6",                     false, "user rename (suffix on mic)" },
        { L"\u626c\u58f0\u5668 (\u7f51\u6613\u4e91)",     false, "user rename (generic + custom paren suffix)" },
        { L"Speakers (Netease)",                           false, "user rename (english custom paren suffix)" },
    };
    wchar_t tmp[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmp) != 0)
        g_logPath = std::wstring(tmp) + L"baize_selftest.txt";
    else
        g_logPath = L".\\baize_selftest.txt";

    logMsg("==== selftest %s ====", "start");
    int fail = 0;
    for (const Case& c : cases)
    {
        const bool got = shouldRename(c.cur, L"", L"BaiZe Play 1");
        const bool ok = (got == c.expect);
        if (!ok)
            ++fail;
        logMsg("%s  %-34s got=%d expect=%d  [%ls]",
               ok ? "PASS" : "FAIL", c.what, (int)got, (int)c.expect, c.cur);
    }
    logMsg("==== selftest done: %d case(s), %d failure(s) ====", (int)(sizeof(cases) / sizeof(cases[0])), fail);
    return fail;
}

int APIENTRY wWinMain(HINSTANCE, HINSTANCE, LPWSTR lpCmdLine, int)
{
    if (lpCmdLine && wcsstr(lpCmdLine, L"--selftest") != nullptr)
        return runSelfTest();
    const bool dump = (lpCmdLine && wcsstr(lpCmdLine, L"--dump") != nullptr);
    logMsg("==== BaiZeEndpointRenamer %s ====", dump ? "dump" : "start");

    // P2.5: if the driver service is absent/not running there is nothing this
    // tool can rename; exit early instead of waiting 30 x 2 s at boot.
    {
        bool serviceReady = false;
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (scm != nullptr)
        {
            const wchar_t* svcNames[] = { L"BaiZeWdmDriver", L"VirtualAudioDriver" };
            SC_HANDLE svc = nullptr;
            for (const wchar_t* sn : svcNames)
            {
                svc = OpenServiceW(scm, sn, SERVICE_QUERY_STATUS);
                if (svc != nullptr)
                    break;
            }
            if (svc != nullptr)
            {
                for (int i = 0; i < 6; ++i)
                {
                    SERVICE_STATUS st = {};
                    if (QueryServiceStatus(svc, &st) &&
                        st.dwCurrentState == SERVICE_RUNNING)
                    {
                        serviceReady = true;
                        break;
                    }
                    if (i < 5)
                        Sleep(1000);
                }
                CloseServiceHandle(svc);
            }
            CloseServiceHandle(scm);
        }
        if (!serviceReady)
        {
            logMsg("BaiZeWdmDriver service not installed/running -- nothing to rename");
            return 0;
        }
    }

    ScopedCom com;
    if (!com.usable())
    {
        logMsg("CoInitializeEx failed hr=0x%08x", (unsigned)com.result());
        return 1;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr))
    {
        logMsg("no MMDeviceEnumerator hr=0x%08x", (unsigned)hr);
        return 1;
    }

    int renamed = 0;
    // AudioEndpointBuilder publishes the endpoints asynchronously: right after
    // an install, and when the logon task races the audio service, none of the
    // BaiZe endpoints exist yet.  Keep polling for up to ~60 s so the task
    // never silently gives up on a cold boot (this is what made the shipped
    // tool report "renamed 0" on a fresh install).
    int seen = 0;
    for (int attempt = 0; attempt < 30; ++attempt)
    {
        seen = 0;
        for (int flow = 0; flow < 2; ++flow)
        {
            const EDataFlow f = (flow == 0) ? eRender : eCapture;
            IMMDeviceCollection* col = nullptr;
            if (FAILED(enumerator->EnumAudioEndpoints(f, DEVICE_STATE_ACTIVE | DEVICE_STATE_DISABLED, &col)))
                continue;
            UINT n = 0;
            col->GetCount(&n);
            logMsg("%s: %u active/disabled endpoint(s)", flow == 0 ? "Render" : "Capture", n);
            for (UINT i = 0; i < n; ++i)
            {
                IMMDevice* dev = nullptr;
                if (SUCCEEDED(col->Item(i, &dev)))
                {
                    const std::wstring ref = endpointReferenceString(dev);
                    if (!desiredNameForReference(ref).empty())
                        ++seen;
                    if (dump)
                    {
                        logMsg("  [%u] ref=%ls  DESC2=\"%ls\"  FN14=\"%ls\"",
                               i, ref.c_str(),
                               endpointProp(dev, kDeviceDesc).c_str(),
                               endpointFriendlyName(dev).c_str());
                    }
                    else
                    {
                        logMsg("  [%u] ref=%ls", i, ref.c_str());
                        if (renameEndpoint(dev, f))
                            ++renamed;
                    }
                    dev->Release();
                }
            }
            col->Release();
        }

        if (seen >= 8 || dump)
            break;
        logMsg("pass %d: only %d/8 BaiZe endpoints visible, retrying in 2 s",
               attempt + 1, seen);
        Sleep(2000);
    }

    enumerator->Release();

    logMsg("renamed %d endpoint(s) -- done", renamed);
    return 0;
}
