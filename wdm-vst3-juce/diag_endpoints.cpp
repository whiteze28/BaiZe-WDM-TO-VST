// Diagnostic: enumerate endpoints and dump FriendlyName / Association GUID /
// FormFactor using the exact same reading logic as the plugin (wdm_audio.cpp).
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <initguid.h>
#include <functiondiscoverykeys_devpkey.h>
#include <objbase.h>
#include <setupapi.h>
#include <devpkey.h>
#include <cstdio>
#include <string>
#include <cwchar>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "setupapi.lib")

static GUID endpointAssociation(IMMDevice* dev)
{
    static const PROPERTYKEY kAssoc =
        { { 0x1da5d803, 0xd492, 0x4edd,
            { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 2 };
    GUID out = GUID_NULL;
    IPropertyStore* props = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props)))
        return out;
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(props->GetValue(kAssoc, &var)))
    {
        if (var.vt == VT_CLSID && var.puuid)
            out = *var.puuid;
        else if (var.vt == VT_LPWSTR && var.pwszVal)
        {
            std::wstring s(var.pwszVal);
            const size_t a = s.find_first_not_of(L" \t{");
            const size_t b = s.find_last_not_of(L" \t}");
            if (a != std::wstring::npos && b != std::wstring::npos && b >= a)
            {
                GUID g = GUID_NULL;
                const std::wstring core = L"{" + s.substr(a, b - a + 1) + L"}";
                if (SUCCEEDED(IIDFromString(core.c_str(), &g)))
                    out = g;
            }
        }
    }
    PropVariantClear(&var);
    props->Release();
    return out;
}

static int endpointFormFactor(IMMDevice* dev)
{
    static const PROPERTYKEY kFF =
        { { 0x1da5d803, 0xd492, 0x4edd,
            { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 0 };
    int ff = -1;
    IPropertyStore* props = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props)))
        return ff;
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(props->GetValue(kFF, &var)) && var.vt == VT_UI4)
        ff = (int)var.ulVal;
    PropVariantClear(&var);
    props->Release();
    return ff;
}

static std::wstring endpointFriendlyName(IMMDevice* dev)
{
    std::wstring name;
    IPropertyStore* props = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)))
    {
        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) &&
            var.vt == VT_LPWSTR)
            name = var.pwszVal;
        PropVariantClear(&var);
        props->Release();
    }
    return name;
}

static FILE* gLog = nullptr;
static void out(const wchar_t* fmt, ...)
{
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vswprintf_s(buf, 1024, fmt, ap);
    va_end(ap);
    wprintf(L"%s", buf);
    if (gLog)
        fwprintf(gLog, L"%s", buf);
}

static void dump(EDataFlow flow, const wchar_t* tag)
{
    IMMDeviceEnumerator* e = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&e))))
        return;
    IMMDeviceCollection* c = nullptr;
    if (FAILED(e->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &c)))
    {
        e->Release();
        return;
    }
    UINT n = 0;
    c->GetCount(&n);
    out(L"=== %ls (%u) ===\n", tag, n);
    for (UINT i = 0; i < n; ++i)
    {
        IMMDevice* d = nullptr;
        if (FAILED(c->Item(i, &d)))
            continue;
        GUID a = endpointAssociation(d);
        int ff = endpointFormFactor(d);
        wchar_t as[64] = {};
        if (!IsEqualGUID(a, GUID_NULL))
            StringFromGUID2(a, as, 64);
        else
            wcscpy_s(as, 64, L"(none)");
        const wchar_t* ffn =
            ff == 1 ? L"Speakers(1)" : ff == 4 ? L"Microphone(4)" :
            ff == 14 ? L"Other(14)" : L"?";
        std::wstring nm = endpointFriendlyName(d);
        LPWSTR id = nullptr;
        if (SUCCEEDED(d->GetId(&id)))
        {
            out(L"  [%u] assoc=%s ff=%s name=\"%s\" id=%s\n", i, as, ffn, nm.c_str(), id);
            CoTaskMemFree(id);
        }
        else
        {
            out(L"  [%u] assoc=%s ff=%s name=\"%s\"\n", i, as, ffn, nm.c_str());
        }

        // Dump the full property store (looking for a link to the device interface).
        IPropertyStore* ps = nullptr;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)))
        {
            DWORD pc = 0;
            ps->GetCount(&pc);
            for (DWORD k = 0; k < pc; ++k)
            {
                PROPERTYKEY key;
                PROPVARIANT v;
                PropVariantInit(&v);
                if (FAILED(ps->GetAt(k, &key)) || FAILED(ps->GetValue(key, &v)))
                    continue;
                wchar_t kb[96];
                swprintf_s(kb, _countof(kb),
                    L"{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x},%lu",
                    key.fmtid.Data1, key.fmtid.Data2, key.fmtid.Data3,
                    key.fmtid.Data4[0], key.fmtid.Data4[1], key.fmtid.Data4[2], key.fmtid.Data4[3],
                    key.fmtid.Data4[4], key.fmtid.Data4[5], key.fmtid.Data4[6], key.fmtid.Data4[7],
                    (unsigned long)key.pid);
                if (v.vt == VT_LPWSTR)
                    out(L"      %s = \"%s\"\n", kb, v.pwszVal);
                else if (v.vt == VT_UI4)
                    out(L"      %s = %lu\n", kb, v.ulVal);
                else if (v.vt == VT_CLSID && v.puuid)
                {
                    wchar_t gs[64] = {};
                    StringFromGUID2(*v.puuid, gs, 64);
                    out(L"      %s = %s\n", kb, gs);
                }
                else
                    out(L"      %s = (vt=%d)\n", kb, v.vt);
                PropVariantClear(&v);
            }
            ps->Release();
        }
        d->Release();
    }
    c->Release();
    e->Release();
}

// Enumerate the KSCATEGORY_AUDIO device interfaces and print their symbolic
// link (the interface reference string is embedded in it) + friendly name.
static void dumpInterfaces()
{
    out(L"=== KSCATEGORY_AUDIO device interfaces ===\n");
    HDEVINFO devInfo = SetupDiGetClassDevsW(&KSCATEGORY_AUDIO, NULL, NULL,
                                            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE)
    {
        out(L"  (SetupDiGetClassDevs failed)\n");
        return;
    }
    for (DWORD i = 0;; ++i)
    {
        SP_DEVICE_INTERFACE_DATA ifData = {};
        ifData.cbSize = sizeof(ifData);
        if (!SetupDiEnumDeviceInterfaces(devInfo, NULL, &KSCATEGORY_AUDIO, i, &ifData))
            break;

        DWORD req = 0;
        SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, NULL, 0, &req, NULL);
        // Always allocate at least sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W):
        // cbSize is written into the buffer and must not overflow a 1-byte fallback.
        const size_t allocSize = (req > sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W))
                                     ? static_cast<size_t>(req)
                                     : sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(
            new BYTE[allocSize]);
        ZeroMemory(detail, allocSize);
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        std::wstring path;
        if (SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, req, &req, NULL))
            path = detail->DevicePath;
        delete[] reinterpret_cast<BYTE*>(detail);

        std::wstring name;
        {
            wchar_t buf[512] = {};
            DWORD type = 0, size = 0;
            if (SetupDiGetDeviceInterfacePropertyW(devInfo, &ifData,
                    &DEVPKEY_DeviceInterface_FriendlyName, &type,
                    reinterpret_cast<PBYTE>(buf), sizeof(buf), &size, 0) &&
                type == DEVPROP_TYPE_STRING)
                name = buf;
        }
        out(L"  [%u] name=\"%s\" path=%s\n", i, name.c_str(), path.c_str());
    }
    SetupDiDestroyDeviceInfoList(devInfo);
}

int wmain()
{
    _wfopen_s(&gLog, L"diag_output.txt", L"w, ccs=UTF-16LE");
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comCounted = (hrCom == S_OK || hrCom == S_FALSE);
    dump(eRender, L"RENDER (playback)");
    dump(eCapture, L"CAPTURE (record)");
    dumpInterfaces();
    if (comCounted)
        CoUninitialize();
    // P1-2.4: emit the final line BEFORE closing gLog (out() writes to gLog),
    // then clear the pointer so no later use can touch a closed FILE*.
    out(L"\nDone. 结果也写入了同目录的 diag_output.txt\n按回车退出...");
    if (gLog)
    {
        fclose(gLog);
        gLog = nullptr;
    }
    getchar();
    return 0;
}
