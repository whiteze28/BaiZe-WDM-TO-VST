//------------------------------------------------------------------------------
// BaiZeBackend.cpp - Windows audio endpoint, DeviceTopology, PnP & IPC probe
//
// Reuses the proven CoreAudio property-store write mechanism from
// endpoint-renamer/main.cpp and set_default_format_com.ps1, plus non-intrusive
// read-only mapping of VD_SHARED_RING (../wdm-vst3-juce/vd_ipc.h).
//------------------------------------------------------------------------------
#include "BaiZeBackend.h"
#include "BzTheme.h"

#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <devicetopology.h>
#include <propsys.h>
#include <propvarutil.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "../wdm-vst3-juce/vd_ipc.h"

namespace
{
const PROPERTYKEY kPkEndpointInterfacePath =
    { { 0x233164c8, 0x1b2c, 0x4c7d, { 0xbc, 0x68, 0xb6, 0x71, 0x68, 0x7a, 0x25, 0x67 } }, 1 };

const PROPERTYKEY kPkDeviceDesc =
    { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 2 };

const PROPERTYKEY kPkFriendlyName =
    { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };

const PROPERTYKEY kPkDeviceFormat =
    { { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x8e, 0x33, 0x86, 0xf1, 0x88 } }, 0 };

const PROPERTYKEY kPkOemFormat =
    { { 0xe4870e26, 0x3cc5, 0x4cd2, { 0xba, 0x46, 0xca, 0x0a, 0x9a, 0x70, 0xed, 0x04 } }, 3 };

// CPolicyConfigClient {870af99c-171d-4f9e-af0d-e63df40c2bc9} & IPolicyConfig
const GUID kClsidPolicyConfigClient =
    { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };

const GUID kIidPolicyConfig =
    { 0xf8679f50, 0x850a, 0x41cf, { 0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8 } };

struct IPolicyConfig : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
};

// GUID_DEVCLASS_MEDIA {4d36e96c-e325-11ce-bfc1-08002be10318}
const GUID kDevClassMedia =
    { 0x4d36e96c, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

struct ScopedCoInit
{
    HRESULT hr = E_FAIL;
    ScopedCoInit() { hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); }
    ~ScopedCoInit()
    {
        if (hr == S_OK || hr == S_FALSE)
            CoUninitialize();
    }
};

template <typename T>
struct ComPtr
{
    T* ptr = nullptr;
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void reset(T* p = nullptr)
    {
        if (ptr)
            ptr->Release();
        ptr = p;
    }
    T** put() { reset(); return &ptr; }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

juce::String fromWide(const std::wstring& ws)
{
    return juce::String(ws.c_str());
}

std::wstring toWide(const juce::String& s)
{
    return s.toWideCharPointer();
}

std::wstring lowerWide(std::wstring s)
{
    for (auto& ch : s)
    {
        if (ch >= L'A' && ch <= L'Z')
            ch += L'a' - L'A';
    }
    return s;
}

bool isProcessElevated()
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return false;
    TOKEN_ELEVATION elev {};
    DWORD len = 0;
    const BOOL ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &len);
    CloseHandle(tok);
    return ok && elev.TokenIsElevated != 0;
}

std::wstring readRegString(HKEY root, const wchar_t* subKey, const wchar_t* valueName)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
        return {};

    DWORD type = 0;
    DWORD bytes = 0;
    std::wstring result;
    if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t))
    {
        std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 1, L'\0');
        if (RegQueryValueExW(key, valueName, nullptr, &type,
                             reinterpret_cast<BYTE*>(buf.data()), &bytes) == ERROR_SUCCESS)
        {
            result.assign(buf.data());
            // P1-3.3: expand REG_EXPAND_SZ (%SystemRoot% etc.).
            if (type == REG_EXPAND_SZ && !result.empty())
            {
                const DWORD need = ExpandEnvironmentStringsW(result.c_str(), nullptr, 0);
                if (need > 0)
                {
                    std::vector<wchar_t> expanded(need, L'\0');
                    if (ExpandEnvironmentStringsW(result.c_str(), expanded.data(), need) > 0)
                        result.assign(expanded.data());
                }
            }
        }
    }
    RegCloseKey(key);
    return result;
}

juce::String readSysFileVersion(const wchar_t* path)
{
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &dummy);
    if (size == 0)
        return {};

    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path, 0, size, buf.data()))
        return {};

    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiLen = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) || !ffi)
        return {};

    return juce::String::formatted("%u.%u.%u.%u",
                                   (unsigned)HIWORD(ffi->dwFileVersionMS),
                                   (unsigned)LOWORD(ffi->dwFileVersionMS),
                                   (unsigned)HIWORD(ffi->dwFileVersionLS),
                                   (unsigned)LOWORD(ffi->dwFileVersionLS));
}

juce::String readVst3Version(const juce::File& bundleDir)
{
    const juce::File modJson = bundleDir.getChildFile("Contents")
                                        .getChildFile("Resources")
                                        .getChildFile("moduleinfo.json");
    if (modJson.existsAsFile())
    {
        const auto parsed = juce::JSON::parse(modJson);
        if (auto* obj = parsed.getDynamicObject())
        {
            const auto v = obj->getProperty("Version").toString();
            if (v.isNotEmpty())
                return v;
        }
    }

    const juce::File bin = bundleDir.getChildFile("Contents")
                                    .getChildFile("x86_64-win")
                                    .getChildFile(bundleDir.getFileName());
    if (bin.existsAsFile())
        return readSysFileVersion(bin.getFullPathName().toWideCharPointer());

    return {};
}

std::wstring readPropString(IPropertyStore* ps, const PROPERTYKEY& pk)
{
    if (!ps)
        return {};
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::wstring out;
    if (SUCCEEDED(ps->GetValue(pk, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal)
        out = pv.pwszVal;
    PropVariantClear(&pv);
    return out;
}

int effectiveWaveFormatBits(const WAVEFORMATEX* wf)
{
    if (!wf)
        return 0;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wf->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
    {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (ext->Samples.wValidBitsPerSample > 0 &&
            ext->Samples.wValidBitsPerSample <= wf->wBitsPerSample)
            return (int)ext->Samples.wValidBitsPerSample;
    }
    return (int)wf->wBitsPerSample;
}

void readDeviceFormat(IPropertyStore* ps, int& outRate, int& outBits, int& outCh)
{
    outRate = 0;
    outBits = 0;
    outCh   = 0;
    if (!ps)
        return;

    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(ps->GetValue(kPkDeviceFormat, &pv)) && pv.vt == VT_BLOB &&
        pv.blob.pBlobData != nullptr && pv.blob.cbSize >= sizeof(WAVEFORMATEX))
    {
        const auto* wf = reinterpret_cast<const WAVEFORMATEX*>(pv.blob.pBlobData);
        outCh   = (int)wf->nChannels;
        outRate = (int)wf->nSamplesPerSec;
        outBits = effectiveWaveFormatBits(wf);
    }
    PropVariantClear(&pv);
}

std::wstring extractEndpointRef(IPropertyStore* ps)
{
    const std::wstring path = readPropString(ps, kPkEndpointInterfacePath);
    if (path.empty())
        return {};
    const size_t slash = path.find_last_of(L'\\');
    std::wstring ref = (slash != std::wstring::npos) ? path.substr(slash + 1) : path;
    const size_t hash = ref.find(L'#');
    if (hash != std::wstring::npos)
        ref.resize(hash);
    return lowerWide(ref);
}

int slotIndexForRef(const std::wstring& ref)
{
    if (ref == L"waveplay1") return 0;
    if (ref == L"waveplay2") return 1;
    if (ref == L"waveplay3") return 2;
    if (ref == L"waveplay4") return 3;
    if (ref == L"wavemic1")  return 4;
    if (ref == L"wavemic2")  return 5;
    if (ref == L"wavemic3")  return 6;
    if (ref == L"wavemic4")  return 7;
    return -1;
}

juce::String probeBridgeConnectorName(IMMDevice* dev)
{
    if (!dev)
        return {};
    ComPtr<IDeviceTopology> topo;
    if (FAILED(dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(topo.put()))) || !topo)
        return {};

    ComPtr<IConnector> epConn;
    if (FAILED(topo->GetConnector(0, epConn.put())) || !epConn)
        return {};

    ComPtr<IConnector> drvConn;
    if (FAILED(epConn->GetConnectedTo(drvConn.put())) || !drvConn)
        return {};

    ComPtr<IPart> part;
    if (FAILED(drvConn->QueryInterface(__uuidof(IPart),
                                       reinterpret_cast<void**>(part.put()))) || !part)
        return {};

    LPWSTR rawName = nullptr;
    if (FAILED(part->GetName(&rawName)) || !rawName)
        return {};
    juce::String out(rawName);
    CoTaskMemFree(rawName);
    return out;
}

void probeIpcRing(int slot, ChannelStatus& ch, uint64_t& lastWritePos)
{
    const bool isMic = (slot >= 4);
    const int cable = (slot % 4) + 1;
    const std::wstring leaf = (isMic ? L"BaiZeMic" : L"BaiZeRing") + std::to_wstring(cable);
    const std::wstring candidates[] = {
        L"Local\\" + leaf,
        L"Global\\" + leaf,
        leaf
    };

    HANDLE hMap = nullptr;
    for (const auto& name : candidates)
    {
        hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
        if (hMap != nullptr)
            break;
    }
    if (!hMap)
        return;

    const void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(VD_SHARED_RING));
    if (view != nullptr)
    {
        const auto* ring = reinterpret_cast<const volatile VD_SHARED_RING*>(view);
        if (ring->Magic == VD_SHARED_MAGIC &&
            (ring->Version & 0xFFFFu) >= VD_SHARED_VERSION_BASE)
        {
            for (int attempt = 0; attempt < 8; ++attempt)
            {
                const ULONG s1 = ring->FormatSerial;
                if ((s1 & 1u) != 0)
                {
                    SwitchToThread();
                    continue;
                }
                MemoryBarrier();
                const ULONG sr = ring->SampleRate;
                const ULONG bits = ring->BitsPerSample;
                const ULONG flags = ring->Flags;
                const LONGLONG wp = ring->WritePos;
                const LONGLONG rp = ring->ReadPos;
                MemoryBarrier();
                if (s1 == ring->FormatSerial)
                {
                    ch.ipcMapped     = true;
                    ch.ipcActive     = (flags & VD_IPC_DIR_MASK) != 0;
                    ch.ipcSampleRate = (int)sr;
                    ch.ipcBits       = (int)bits;
                    ch.ipcWritePos   = (wp > 0) ? (uint64_t)wp : 0;
                    ch.ipcReadPos    = (rp > 0) ? (uint64_t)rp : 0;
                    if (ch.ipcMapped && ch.ipcWritePos > lastWritePos && lastWritePos > 0)
                        ch.ipcStreaming = true;
                    lastWritePos = ch.ipcWritePos;
                    break;
                }
            }
        }
        UnmapViewOfFile(view);
    }
    CloseHandle(hMap);
}

void probePnpDriver(DriverOverview& ov)
{
    HDEVINFO devs = SetupDiGetClassDevsW(&kDevClassMedia, nullptr, nullptr, DIGCF_PRESENT);
    if (devs == INVALID_HANDLE_VALUE)
        return;

    SP_DEVINFO_DATA did {};
    did.cbSize = sizeof(did);
    for (DWORD idx = 0; SetupDiEnumDeviceInfo(devs, idx, &did); ++idx)
    {
        wchar_t hwIds[512] {};
        DWORD regType = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(devs, &did, SPDRP_HARDWAREID, &regType,
                                               reinterpret_cast<BYTE*>(hwIds),
                                               sizeof(hwIds), nullptr))
            continue;

        bool matched = false;
        for (const wchar_t* p = hwIds; *p != L'\0'; p += wcslen(p) + 1)
        {
            const std::wstring lp = lowerWide(p);
            if (lp == L"root\\baizewdmdriver" || lp == L"root\\virtualaudiodriver")
            {
                matched = true;
                break;
            }
        }
        if (!matched)
            continue;

        ov.deviceInstalled = true;

        wchar_t instId[256] {};
        if (SetupDiGetDeviceInstanceIdW(devs, &did, instId, 256, nullptr))
            ov.pnpInstanceId = instId;

        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, did.DevInst, 0) == CR_SUCCESS)
        {
            ov.problemCode   = (uint32_t)problem;
            ov.deviceHealthy = (problem == 0);
            if (problem == 0)
                ov.pnpStatusText = "OK";
            else
                ov.pnpStatusText = juce::String::formatted("Code %u", (unsigned)problem);
        }

        HKEY drvKey = SetupDiOpenDevRegKey(devs, &did, DICS_FLAG_GLOBAL, 0,
                                           DIREG_DRV, KEY_READ);
        if (drvKey != INVALID_HANDLE_VALUE)
        {
            auto qStr = [drvKey](const wchar_t* val) -> std::wstring {
                DWORD t = 0, sz = 0;
                if (RegQueryValueExW(drvKey, val, nullptr, &t, nullptr, &sz) == ERROR_SUCCESS &&
                    t == REG_SZ && sz >= sizeof(wchar_t))
                {
                    std::vector<wchar_t> b(sz / sizeof(wchar_t) + 1, L'\0');
                    if (RegQueryValueExW(drvKey, val, nullptr, &t,
                                         reinterpret_cast<BYTE*>(b.data()), &sz) == ERROR_SUCCESS)
                        return std::wstring(b.data());
                }
                return {};
            };
            const std::wstring dDate = qStr(L"DriverDate");
            const std::wstring dVer  = qStr(L"DriverVersion");
            if (!dVer.empty())
                ov.infDriverVer = dDate.empty() ? fromWide(dVer)
                                                : (fromWide(dDate) + "  " + fromWide(dVer));
            RegCloseKey(drvKey);
        }
        break;
    }
    SetupDiDestroyDeviceInfoList(devs);
}

std::vector<BYTE> makePcmExtensibleBlob(int sampleRate, int bitsPerSample)
{
    constexpr WORD kChannels = 2;
    const WORD blockAlign = (WORD)(kChannels * bitsPerSample / 8);
    const DWORD avgBytes  = (DWORD)sampleRate * blockAlign;

    WAVEFORMATEXTENSIBLE wfx {};
    wfx.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels       = kChannels;
    wfx.Format.nSamplesPerSec  = (DWORD)sampleRate;
    wfx.Format.nAvgBytesPerSec = avgBytes;
    wfx.Format.nBlockAlign     = blockAlign;
    wfx.Format.wBitsPerSample  = (WORD)bitsPerSample;
    wfx.Format.cbSize          = 22;
    wfx.Samples.wValidBitsPerSample = (WORD)bitsPerSample;
    wfx.dwChannelMask          = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wfx.SubFormat              = { 0x00000001, 0x0000, 0x0010,
                                   { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

    std::vector<BYTE> blob(sizeof(WAVEFORMATEXTENSIBLE));
    std::memcpy(blob.data(), &wfx, sizeof(wfx));
    return blob;
}

juce::File getConfigFile()
{
    const auto appData = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory);
    return appData.getChildFile("BaiZeAudio").getChildFile("control_config.json");
}

// build 57 (OPT-6): GUID_DEVINTERFACE_AUDIO_RENDER / CAPTURE (same values as
// mmdeviceapi.h).  Local constants keep the control executable free of any
// extra uuid.lib symbol dependency.
const GUID kDevInterfaceAudioRender =
    { 0xe6327cad, 0xdcec, 0x4949, { 0xae, 0x8a, 0x99, 0x1e, 0x97, 0x6a, 0x79, 0xd2 } };
const GUID kDevInterfaceAudioCapture =
    { 0x2eef81be, 0x33fa, 0x4800, { 0x96, 0x70, 0x1c, 0xd4, 0x74, 0x97, 0x2c, 0x3f } };

DWORD CALLBACK baizeDeviceNotifyCallback(
    HCMNOTIFICATION,
    PVOID context,
    CM_NOTIFY_ACTION action,
    PCM_NOTIFY_EVENT_DATA,
    DWORD)
{
    if (context != nullptr &&
        (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL ||
         action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL))
    {
        static_cast<BaiZeBackend*>(context)->markDevicesDirty();
    }
    return ERROR_SUCCESS;
}

} // namespace

BaiZeBackend::BaiZeBackend() = default;

BaiZeBackend::~BaiZeBackend()
{
    if (mNotifyRender != nullptr)
        CM_Unregister_Notification(static_cast<HCMNOTIFICATION>(mNotifyRender));
    if (mNotifyCapture != nullptr)
        CM_Unregister_Notification(static_cast<HCMNOTIFICATION>(mNotifyCapture));
}

void BaiZeBackend::ensureDeviceNotifications()
{
    if (mNotifyInitialised)
        return;
    mNotifyInitialised = true;

    auto reg = [this](const GUID& guid, void*& outHandle)
    {
        CM_NOTIFY_FILTER filter {};
        filter.cbSize = sizeof(filter);
        filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
        filter.u.DeviceInterface.ClassGuid = guid;
        HCMNOTIFICATION handle = nullptr;
        if (CM_Register_Notification(&filter, this, &baizeDeviceNotifyCallback,
                                     &handle) == CR_SUCCESS)
            outHandle = handle;
    };
    reg(kDevInterfaceAudioRender, mNotifyRender);
    reg(kDevInterfaceAudioCapture, mNotifyCapture);
}

std::array<juce::String, 8> BaiZeBackend::defaultNames()
{
    return {
        "BaiZe Play 1", "BaiZe Play 2", "BaiZe Play 3", "BaiZe Play 4",
        "BaiZe Mic 1",  "BaiZe Mic 2",  "BaiZe Mic 3",  "BaiZe Mic 4"
    };
}

SystemSnapshot BaiZeBackend::probeSystem(bool fullRefresh)
{
    SystemSnapshot snap;

    ensureDeviceNotifications();

    const auto defs = defaultNames();
    // build 57 (OPT-6): static file/PnP/topology data is refreshed only on
    // startup, an explicit refresh, an action, or a real endpoint arrival /
    // removal notification -- not on the old 10-second timer.
    const bool deviceChanged = mDevicesDirty.exchange(false, std::memory_order_acq_rel);
    const bool doFull = (fullRefresh || !mHasCachedStatic || deviceChanged);

    if (!doFull)
    {
        snap.driver = mCachedOverview;
        snap.channels = mCachedStaticChannels;
        snap.activeEndpoints = mCachedActiveEndpoints;
        for (int i = 0; i < 8; ++i)
        {
            auto& ch = snap.channels[(size_t)i];
            ch.ipcMapped = false;
            ch.ipcActive = false;
            ch.ipcStreaming = false;
            ch.ipcSampleRate = 0;
            ch.ipcBits = 0;
            ch.ipcWritePos = 0;
            ch.ipcReadPos = 0;
        }
    }
    else
    {
        for (int i = 0; i < 8; ++i)
        {
            auto& ch = snap.channels[(size_t)i];
            ch.cableIndex  = (i % 4) + 1;
            ch.isCapture   = (i >= 4);
            ch.defaultName = defs[(size_t)i];
            ch.refString   = (ch.isCapture ? "wavemic" : "waveplay") + juce::String(ch.cableIndex);
            ch.stateLabel  = BzUi::C("\xe6\x9c\xaa\xe6\xa3\x80\xe6\xb5\x8b\xe5\x88\xb0"); // "未检测到"
        }
        probePnpDriver(snap.driver);
    }

    // Lightweight metadata always refreshed
    snap.driver.elevated       = isProcessElevated();
    snap.driver.controlVersion = BAIZE_CONTROL_VERSION;
    snap.driver.driverBuild.clear();
    snap.driver.ipcLayout.clear();

    const std::wstring ipcStatus = readRegString(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Services\\BaiZeWdmDriver\\Parameters",
        L"IpcStatus");
    snap.driver.ipcStatusRaw = fromWide(ipcStatus);

    if (!ipcStatus.empty())
    {
        const juce::String s = snap.driver.ipcStatusRaw;
        const int bPos = s.indexOf("build=");
        if (bPos >= 0)
        {
            const int end = s.indexOfChar(bPos, ' ');
            snap.driver.driverBuild = (end > bPos) ? s.substring(bPos + 6, end)
                                                 : s.substring(bPos + 6);
        }
        const int lPos = s.indexOf("ipclayout=");
        if (lPos >= 0)
        {
            const int end = s.indexOfChar(lPos, ' ');
            snap.driver.ipcLayout = (end > lPos) ? s.substring(lPos + 10, end)
                                                 : s.substring(lPos + 10);
        }
    }

    // build 57 (OPT-6): the driver's IpcStatus carries a mapped=0x........
    // bitmask.  Skip OpenFileMapping/MapViewOfFile attempts for slots with no
    // mapped IPC bridge (idle control used to do up to 24 failed lookups/s).
    // If the field is absent (older driver / registry read failure) fall back
    // to probing every slot like before.
    uint32_t mappedMask = 0;
    bool mappedMaskValid = false;
    {
        const size_t mPos = ipcStatus.find(L"mapped=0x");
        if (mPos != std::wstring::npos)
        {
            const wchar_t* begin = ipcStatus.c_str() + mPos + 9;
            wchar_t* endPtr = nullptr;
            const unsigned long value = wcstoul(begin, &endPtr, 16);
            if (endPtr != nullptr && endPtr != begin)
            {
                mappedMask = (uint32_t)value;
                mappedMaskValid = true;
            }
        }
    }

    if (doFull)
    {
        ScopedCoInit co;

        std::wstring imgPath = readRegString(
            HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Services\\BaiZeWdmDriver",
            L"ImagePath");
        if (!imgPath.empty())
        {
            // P1-3.3: strip the native NT path prefix (\??\) first.
            if (imgPath.rfind(L"\\??\\", 0) == 0)
                imgPath = imgPath.substr(4);
            if (imgPath.rfind(L"\\SystemRoot\\", 0) == 0)
            {
                wchar_t winDir[MAX_PATH] {};
                if (GetWindowsDirectoryW(winDir, MAX_PATH) > 0)
                    imgPath = std::wstring(winDir) + imgPath.substr(11);
            }
            snap.driver.sysFileVersion = readSysFileVersion(imgPath.c_str());
        }
        if (snap.driver.sysFileVersion.isEmpty())
        {
            wchar_t sysPath[MAX_PATH] {};
            if (GetSystemDirectoryW(sysPath, MAX_PATH) > 0)
            {
                const std::wstring driverSys = std::wstring(sysPath) + L"\\drivers\\BaiZeWdmDriver.sys";
                snap.driver.sysFileVersion = readSysFileVersion(driverSys.c_str());
            }
        }

        wchar_t progFiles[MAX_PATH] {};
        if (GetEnvironmentVariableW(L"CommonProgramW6432", progFiles, MAX_PATH) == 0)
            GetEnvironmentVariableW(L"CommonProgramFiles", progFiles, MAX_PATH);
        if (progFiles[0] != L'\0')
        {
            const juce::File vstDir = juce::File(fromWide(progFiles))
                                          .getChildFile("VST3")
                                          .getChildFile("BaiZeAudio");
            snap.driver.wdmToVstVersion = readVst3Version(vstDir.getChildFile("WDM-TO-VST.vst3"));
            snap.driver.vstToWdmVersion = readVst3Version(vstDir.getChildFile("VST-TO-WDM.vst3"));
        }

        // Enumerate endpoints
        ComPtr<IPolicyConfig> policy;
        CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
                         kIidPolicyConfig, reinterpret_cast<void**>(policy.put()));

        ComPtr<IMMDeviceEnumerator> en;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       __uuidof(IMMDeviceEnumerator),
                                       reinterpret_cast<void**>(en.put()))) && en)
        {
            const EDataFlow flows[2] = { eRender, eCapture };
            for (EDataFlow flow : flows)
            {
                ComPtr<IMMDeviceCollection> col;
                if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATEMASK_ALL, col.put())) || !col)
                    continue;
                // P1-3.3: EnumAudioEndpoints(DEVICE_STATEMASK_ALL) also returns
                // DEVICE_STATE_NOTPRESENT ghost endpoints; skip them once a real
                // endpoint for that slot has been seen so ghosts cannot overwrite
                // the live endpoint's state/name/format.
                bool slotHasReal[8] = {};
                UINT count = 0;
                col->GetCount(&count);
                for (UINT i = 0; i < count; ++i)
                {
                    ComPtr<IMMDevice> dev;
                    if (FAILED(col->Item(i, dev.put())) || !dev)
                        continue;
                    ComPtr<IPropertyStore> ps;
                    if (FAILED(dev->OpenPropertyStore(STGM_READ, ps.put())) || !ps)
                        continue;

                    const std::wstring ref = extractEndpointRef(ps.ptr);
                    const int slot = slotIndexForRef(ref);
                    if (slot < 0 || slot >= 8)
                        continue;

                    DWORD st = 0;
                    dev->GetState(&st);
                    if (st == DEVICE_STATE_NOTPRESENT && slotHasReal[slot])
                        continue;
                    if (st != DEVICE_STATE_NOTPRESENT)
                        slotHasReal[slot] = true;

                    auto& ch = snap.channels[(size_t)slot];
                    ch.present = true;
                    ch.enabled = (st == DEVICE_STATE_ACTIVE);
                    if (st == DEVICE_STATE_ACTIVE)
                    {
                        ch.stateLabel = BzUi::C("\xe5\x90\xaf\xe7\x94\xa8"); // "启用"
                        ++snap.activeEndpoints;
                    }
                    else if (st == DEVICE_STATE_DISABLED)
                    {
                        ch.stateLabel = BzUi::C("\xe5\xb7\xb2\xe5\x81\x9c\xe7\x94\xa8"); // "已停用"
                    }
                    else if (st == DEVICE_STATE_UNPLUGGED)
                    {
                        ch.stateLabel = BzUi::C("\xe6\x9c\xaa\xe6\x8f\x92\xe5\x85\xa5"); // "未插入"
                    }
                    else
                    {
                        ch.stateLabel = BzUi::C("\xe7\xa6\xbb\xe7\xba\xbf"); // "离线"
                    }

                    LPWSTR rawId = nullptr;
                    if (SUCCEEDED(dev->GetId(&rawId)) && rawId)
                    {
                        ch.endpointId = rawId;
                        CoTaskMemFree(rawId);
                    }

                    std::wstring desc = readPropString(ps.ptr, kPkDeviceDesc);
                    if (desc.empty())
                        desc = readPropString(ps.ptr, kPkFriendlyName);
                    ch.displayName = fromWide(desc);

                    readDeviceFormat(ps.ptr, ch.sampleRate, ch.bitsPerSample, ch.channels);
                    if (policy && ch.endpointId.isNotEmpty())
                    {
                        WAVEFORMATEX* wf = nullptr;
                        if (SUCCEEDED(policy->GetDeviceFormat(ch.endpointId.toWideCharPointer(), 0, &wf)) && wf)
                        {
                            ch.sampleRate    = (int)wf->nSamplesPerSec;
                            ch.bitsPerSample = effectiveWaveFormatBits(wf);
                            ch.channels      = (int)wf->nChannels;
                            CoTaskMemFree(wf);
                        }
                    }

                    if (ch.enabled)
                        ch.bridgeName = probeBridgeConnectorName(dev.ptr);
                }
            }
        }

        mCachedOverview        = snap.driver;
        mCachedStaticChannels  = snap.channels;
        mCachedActiveEndpoints = snap.activeEndpoints;
        mHasCachedStatic       = true;
    }

    for (int i = 0; i < 8; ++i)
    {
        if (!mappedMaskValid || (mappedMask & (1u << i)) != 0)
            probeIpcRing(i, snap.channels[(size_t)i], mLastWritePos[(size_t)i]);
        // P1-3.3: reset the streaming cursor baseline when the slot has no
        // mapping, otherwise a reconnect compares against a stale WritePos.
        if (!snap.channels[(size_t)i].ipcMapped)
            mLastWritePos[(size_t)i] = 0;
        if (snap.channels[(size_t)i].ipcStreaming)
            ++snap.streamingCount;
    }

    return snap;
}

ActionResult BaiZeBackend::renameEndpoints(const std::array<juce::String, 8>& targetNames)
{
    ScopedCoInit co;
    ActionResult res;

    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(en.put()))) || !en)
    {
        res.message = BzUi::C("\xe6\x97\xa0\xe6\xb3\x95\xe5\x88\x9d\xe5\xa7\x8b\xe5\x8c\x96\x20\x43\x6f\x72\x65\x41\x75\x64\x69\x6f\x20\xe6\x9e\x9a\xe4\xb8\xbe\xe5\x99\xa8");
        return res;
    }

    bool anyDenied = false;
    int updated = 0;
    const EDataFlow flows[2] = { eRender, eCapture };
    for (EDataFlow flow : flows)
    {
        ComPtr<IMMDeviceCollection> col;
        if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATEMASK_ALL, col.put())) || !col)
            continue;
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count; ++i)
        {
            ComPtr<IMMDevice> dev;
            if (FAILED(col->Item(i, dev.put())) || !dev)
                continue;

            ComPtr<IPropertyStore> ro;
            if (FAILED(dev->OpenPropertyStore(STGM_READ, ro.put())) || !ro)
                continue;

            const int slot = slotIndexForRef(extractEndpointRef(ro.ptr));
            if (slot < 0 || slot >= 8)
                continue;

            const juce::String target = targetNames[(size_t)slot].trim();
            if (target.isEmpty())
                continue;

            const std::wstring curDesc = readPropString(ro.ptr, kPkDeviceDesc);
            const std::wstring wTarget = toWide(target);
            if (curDesc == wTarget)
                continue;

            ComPtr<IPropertyStore> rw;
            const HRESULT hrOpen = dev->OpenPropertyStore(STGM_READWRITE, rw.put());
            if (hrOpen == E_ACCESSDENIED || !rw)
            {
                anyDenied = true;
                continue;
            }

            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(InitPropVariantFromString(wTarget.c_str(), &pv)))
            {
                const HRESULT hrD = rw->SetValue(kPkDeviceDesc, pv);
                rw->SetValue(kPkFriendlyName, pv); // best-effort
                const HRESULT hrC = rw->Commit();
                if (SUCCEEDED(hrD) && SUCCEEDED(hrC))
                    ++updated;
                else if (hrD == E_ACCESSDENIED || hrC == E_ACCESSDENIED)
                    anyDenied = true;
            }
            PropVariantClear(&pv);
        }
    }

    if (anyDenied && updated == 0)
    {
        res.needsElevation = true;
        // "Writing endpoint names requires Administrator privileges — click Elevate at top-right"
        res.message = BzUi::C("\xe6\x94\xb9\xe5\x90\x8d\xe9\x9c\x80\xe8\xa6\x81\xe7\xae\xa1\xe7\x90\x86\xe5\x91\x98\xe6\x9d\x83\xe9\x99\x90\xef\xbc\x8c\xe8\xaf\xb7\xe7\x82\xb9\xe5\x87\xbb\xe5\x8f\xb3\xe4\xb8\x8a\xe8\xa7\x92\xe3\x80\x8c\xe4\xbb\xa5\xe7\xae\xa1\xe7\x90\x86\xe5\x91\x98\xe9\x87\x8d\xe5\x90\xaf\xe3\x80\x8d");
        return res;
    }

    res.ok = true;
    res.changedCount = updated;
    if (updated > 0)
        res.message = BzUi::C("\xe5\xb7\xb2\xe6\x9b\xb4\xe6\x96\xb0\xe7\xab\xaf\xe7\x82\xb9\xe5\x90\x8d\xe7\xa7\xb0")
                      + " (" + juce::String(updated) + ")";
    else
        res.message = BzUi::C("\xe6\x89\x80\xe6\x9c\x89\xe7\xab\xaf\xe7\x82\xb9\xe5\x90\x8d\xe7\xa7\xb0\xe5\xb7\xb2\xe6\x98\xaf\xe7\x9b\xae\xe6\xa0\x87\xe5\x80\xbc"); // "所有端点名称已是目标值"
    return res;
}

ActionResult BaiZeBackend::setAllDefaultFormat(int sampleRate, int bitsPerSample)
{
    ScopedCoInit co;
    ActionResult res;

    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(en.put()))) || !en)
    {
        res.message = BzUi::C("\xe6\x97\xa0\xe6\xb3\x95\xe5\x88\x9d\xe5\xa7\x8b\xe5\x8c\x96\x20\x43\x6f\x72\x65\x41\x75\x64\x69\x6f\x20\xe6\x9e\x9a\xe4\xb8\xbe\xe5\x99\xa8");
        return res;
    }

    ComPtr<IPolicyConfig> policy;
    CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
                     kIidPolicyConfig, reinterpret_cast<void**>(policy.put()));

    bool anyDenied = false;
    int updated = 0;
    const std::vector<BYTE> blob = makePcmExtensibleBlob(sampleRate, bitsPerSample);
    const EDataFlow flows[2] = { eRender, eCapture };
    for (EDataFlow flow : flows)
    {

        ComPtr<IMMDeviceCollection> col;
        if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, col.put())) || !col)
            continue;
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count; ++i)
        {
            ComPtr<IMMDevice> dev;
            if (FAILED(col->Item(i, dev.put())) || !dev)
                continue;
            ComPtr<IPropertyStore> ro;
            if (FAILED(dev->OpenPropertyStore(STGM_READ, ro.put())) || !ro)
                continue;
            const int slot = slotIndexForRef(extractEndpointRef(ro.ptr));
            if (slot < 0)
                continue;

            bool endpointOk = false;
            LPWSTR rawId = nullptr;
            if (policy && SUCCEEDED(dev->GetId(&rawId)) && rawId)
            {
                auto* wf = reinterpret_cast<WAVEFORMATEX*>(const_cast<BYTE*>(blob.data()));
                if (SUCCEEDED(policy->SetDeviceFormat(rawId, wf, nullptr)))
                    endpointOk = true;
                CoTaskMemFree(rawId);
            }

            ComPtr<IPropertyStore> rw;
            const HRESULT hrOpen = dev->OpenPropertyStore(STGM_READWRITE, rw.put());
            if (SUCCEEDED(hrOpen) && rw)
            {
                BYTE* coMem = reinterpret_cast<BYTE*>(CoTaskMemAlloc(blob.size()));
                if (coMem)
                {
                    std::memcpy(coMem, blob.data(), blob.size());
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    pv.vt = VT_BLOB;
                    pv.blob.cbSize = (ULONG)blob.size();
                    pv.blob.pBlobData = coMem;

                    const HRESULT hr1 = rw->SetValue(kPkDeviceFormat, pv);
                    const HRESULT hr2 = rw->SetValue(kPkOemFormat, pv);
                    const HRESULT hr3 = rw->Commit();
                    PropVariantClear(&pv);
                    if (SUCCEEDED(hr1) && SUCCEEDED(hr2) && SUCCEEDED(hr3))
                        endpointOk = true;
                }
            }
            else if (!endpointOk && hrOpen == E_ACCESSDENIED)
            {
                anyDenied = true;
            }

            if (endpointOk)
            {
                ++updated;
                // Nudge AudioSrv to open the kernel WaveRT pin at the newly
                // configured DeviceFormat immediately so the IPC mirror ring
                // header leaves any stale 192 kHz / 32-bit probe format.
                ComPtr<IAudioClient> client;
                if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                            reinterpret_cast<void**>(client.put()))) && client)
                {
                    WAVEFORMATEX* mix = nullptr;
                    if (SUCCEEDED(client->GetMixFormat(&mix)) && mix)
                    {
                        if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0,
                                                         200000, 0, mix, nullptr)))
                        {
                            client->Start();
                            client->Stop();
                        }
                        CoTaskMemFree(mix);
                    }
                }
            }
        }
    }

    if (anyDenied && updated == 0)
    {
        res.needsElevation = true;
        res.message = BzUi::C("\xe4\xbf\xae\xe6\x94\xb9\xe9\xbb\x98\xe8\xae\xa4\xe6\xa0\xbc\xe5\xbc\x8f\xe9\x9c\x80\xe8\xa6\x81\xe7\xae\xa1\xe7\x90\x86\xe5\x91\x98\xe6\x9d\x83\xe9\x99\x90");
        return res;
    }

    res.ok = (updated > 0);
    res.changedCount = updated;
    res.message = BzUi::C("\xe5\xb7\xb2\xe8\xae\xbe\xe7\xbd\xae\xe9\xbb\x98\xe8\xae\xa4\xe6\xa0\xbc\xe5\xbc\x8f")
                  + " (" + juce::String(updated) + ", "
                  + juce::String(bitsPerSample) + "b/" + juce::String(sampleRate) + "Hz)";
    return res;
}

bool BaiZeBackend::openSoundControlPanel() const
{
    const auto r = ShellExecuteW(nullptr, L"open", L"control.exe", L"mmsys.cpl",
                                 nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(r) > 32;
}

bool BaiZeBackend::relaunchElevated() const
{
    wchar_t exePath[MAX_PATH] {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
        return false;

    const auto r = ShellExecuteW(nullptr, L"runas", exePath, nullptr,
                                 nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(r) > 32;
}

std::vector<TempLogItem> BaiZeBackend::listTemporaryLogs() const
{
    std::vector<TempLogItem> out;
    const juce::File tempDir = juce::File::getSpecialLocation(juce::File::tempDirectory);
    juce::Array<juce::File> children;
    tempDir.findChildFiles(children, juce::File::findFilesAndDirectories, false);

    for (const auto& f : children)
    {
        const juce::String lower = f.getFileName().toLowerCase();
        TempLogItem item;
        item.file = f;
        item.name = f.getFileName();

        if (f.isDirectory())
        {
            if (lower != "baizeupdates")
                continue;
            item.isDirectory = true;
            item.modified = f.getLastModificationTime();

            juce::Array<juce::File> kids;
            f.findChildFiles(kids, juce::File::findFiles, true);
            for (const auto& k : kids)
            {
                item.sizeBytes += k.getSize();
                const juce::Time mt = k.getLastModificationTime();
                if (mt > item.modified)
                    item.modified = mt;
            }
        }
        else
        {
            const bool isWdmLog = lower.startsWith("wdm_vst3_diag") &&
                                  lower.endsWith(".log");
            const bool isBaizeLog = lower.startsWith("baize_") &&
                                    lower.endsWith(".log");
            const bool isReport = (lower == "baize_control_diag.txt") ||
                                  (lower == "baize_selftest.txt");
            if (!isWdmLog && !isBaizeLog && !isReport)
                continue;
            item.sizeBytes = f.getSize();
            item.modified = f.getLastModificationTime();
        }

        out.push_back(std::move(item));
    }

    std::sort(out.begin(), out.end(), [](const TempLogItem& a, const TempLogItem& b) {
        if (a.sizeBytes != b.sizeBytes)
            return a.sizeBytes > b.sizeBytes;
        return a.name.compareIgnoreCase(b.name) < 0;
    });
    return out;
}

// P1-3.3: delete a file/directory tree without ever following a reparse
// point (symlink/junction); a reparse point causes the delete to fail safely.
static bool safeDeleteTreeNoReparse(const std::wstring& path)
{
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES)
        return true;
    if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return false;
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
    {
        WIN32_FIND_DATAW fd = {};
        HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            bool ok = true;
            do
            {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                    continue;
                if (!safeDeleteTreeNoReparse(path + L"\\" + fd.cFileName))
                {
                    ok = false;
                    break;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            if (!ok)
                return false;
        }
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        return RemoveDirectoryW(path.c_str()) != 0;
    }
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    return DeleteFileW(path.c_str()) != 0;
}

bool BaiZeBackend::deleteTemporaryLogs(const std::vector<juce::File>& files,
                                       int& outRemoved, int& outFailed) const
{
    outRemoved = 0;
    outFailed = 0;

    juce::String root = juce::File::getSpecialLocation(juce::File::tempDirectory)
                            .getFullPathName()
                            .replaceCharacter('/', '\\');
    while (root.endsWithChar('\\'))
        root = root.dropLastCharacters(1);
    const juce::String prefix = (root + "\\").toLowerCase();

    for (const auto& file : files)
    {
        const juce::String full = file.getFullPathName().replaceCharacter('/', '\\');
        if (!full.toLowerCase().startsWith(prefix) ||
            full.length() <= prefix.length())
        {
            ++outFailed;
            continue;
        }

        bool ok = false;
        for (int attempt = 0; attempt < 4 && !ok; ++attempt)
        {
            if (!file.exists())
                ok = true;
            else
                ok = safeDeleteTreeNoReparse(full.toWideCharPointer());
            if (!ok)
                juce::Thread::sleep(40);
        }
        if (ok)
            ++outRemoved;
        else
            ++outFailed;
    }
    return outFailed == 0;
}

juce::String BaiZeBackend::exportDiagnosticsReport(const SystemSnapshot& snap) const
{
    const auto tmp = juce::File::getSpecialLocation(juce::File::tempDirectory)
                         .getChildFile("baize_control_diag.txt");
    juce::String txt;
    txt << "=== BaiZe Control Diagnostics ("
        << juce::Time::getCurrentTime().toString(true, true) << ") ===\r\n";
    txt << "Control Version : " << snap.driver.controlVersion << "\r\n";
    txt << "Elevated        : " << (snap.driver.elevated ? "Yes" : "No") << "\r\n";
    txt << "PnP Device      : " << (snap.driver.deviceInstalled ? snap.driver.pnpInstanceId : "Not Installed")
        << " (" << snap.driver.pnpStatusText << ")\r\n";
    txt << "DriverVer       : " << snap.driver.infDriverVer << "\r\n";
    txt << "Sys Version     : " << snap.driver.sysFileVersion << "\r\n";
    txt << "Driver Build    : " << snap.driver.driverBuild << " (ipclayout=" << snap.driver.ipcLayout << ")\r\n";
    txt << "IpcStatus       : " << snap.driver.ipcStatusRaw << "\r\n";
    txt << "WDM-TO-VST.vst3 : " << snap.driver.wdmToVstVersion << "\r\n";
    txt << "VST-TO-WDM.vst3 : " << snap.driver.vstToWdmVersion << "\r\n\r\n";

    txt << "--- Endpoints (8) ---\r\n";
    for (const auto& ch : snap.channels)
    {
        txt << "[" << ch.refString << "] "
            << (ch.present ? ch.stateLabel : juce::String("Missing"))
            << " | Outer=\"" << ch.displayName << "\""
            << " | Bridge=\"" << ch.bridgeName << "\""
            << " | Fmt=" << ch.bitsPerSample << "b/" << ch.sampleRate << "Hz/" << ch.channels << "ch"
            << " | IPC=" << (ch.ipcMapped ? (ch.ipcStreaming ? "STREAMING" : (ch.ipcActive ? "ACTIVE" : "MAPPED")) : "OFF")
            << " (W=" << juce::String((juce::int64)ch.ipcWritePos)
            << " R=" << juce::String((juce::int64)ch.ipcReadPos) << ")\r\n";
    }

    tmp.replaceWithText(txt);
    ShellExecuteW(nullptr, L"open", tmp.getFullPathName().toWideCharPointer(),
                  nullptr, nullptr, SW_SHOWNORMAL);
    return tmp.getFullPathName();
}

ControlConfig BaiZeBackend::loadConfig() const
{
    ControlConfig cfg;
    const juce::File f = getConfigFile();
    if (!f.existsAsFile())
        return cfg;

    const auto parsed = juce::JSON::parse(f);
    if (auto* obj = parsed.getDynamicObject())
    {
        cfg.updateManifestUrl = obj->getProperty("updateManifestUrl").toString();
    }
    return cfg;
}

bool BaiZeBackend::saveConfig(const ControlConfig& cfg) const
{
    const juce::File f = getConfigFile();
    f.getParentDirectory().createDirectory();

    auto* root = new juce::DynamicObject();
    root->setProperty("updateManifestUrl", cfg.updateManifestUrl);

    return f.replaceWithText(juce::JSON::toString(juce::var(root), false));
}
