//------------------------------------------------------------------------------
// wdm_audio.cpp - dual-mode (WASAPI exclusive / WDM-KS) bridge implementation
//------------------------------------------------------------------------------
#include "wdm_audio.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <setupapi.h>
#include <initguid.h>   // must precede the devpkey headers so the PROPERTYKEYs get defined
#include <functiondiscoverykeys_devpkey.h>
#include <devpkey.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmsystem.h>   // timeBeginPeriod/timeEndPeriod (1 ms timer for Sleep)
#include <avrt.h>       // build 35: MMCSS "Pro Audio" for the worker threads

// build 35 (1.2.13): supplied by CMake (project version).  Kept defined for any
// out-of-tree build so the log line never depends on the build system.
#ifndef WDM_PLUGIN_VERSION
#define WDM_PLUGIN_VERSION "dev"
#endif

// NT_SUCCESS lives in kernel headers; user mode just needs the sign test.
#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((LONG)(Status)) >= 0)
#endif
#include <cmath>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <map>
#include <mutex>
#include <new>          // std::nothrow / std::bad_alloc (H4 worker fallback)
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "winmm.lib")    // timeBeginPeriod/timeEndPeriod

// L8: min()/max() are inline vdMin()/vdMax() in the header now -- the macros
// that used to be defined here (before <map>/<vector>, and clashing with JUCE's
// #undef) are gone.

//==============================================================================
// Process-wide mirror registry (build 25, hardened in 1.2.9 for M5).
//
// A mirror WE created must outlive the bridge (the driver may attach late, and
// a reconnect must meet the SAME object the driver already mapped), so the
// handles and their ownership flags live here rather than in the bridge.
//
// M5 (1.2.9): this map is process-wide and was accessed without any lock while
// open()/close() ran on different threads (two instances, or the editor's
// device change while another instance closes).  std::map is not thread-safe,
// so a concurrent insert/lookup could corrupt the tree.  Every access is now
// through mirrorRegistry() which takes a dedicated mutex; the mutex is only
// ever taken on the open()/close() paths -- NEVER on the audio thread.
//==============================================================================
struct VdMirrorEntry
{
    HANDLE handle    = nullptr;
    int    refCount  = 0;    // live bridges currently using this mirror
    LONG   direction = VD_IPC_DIR_NONE;   // last direction declared by a user
};

static std::mutex& mirrorRegistryMutex()
{
    static std::mutex m;
    return m;
}

static std::map<std::wstring, VdMirrorEntry>& mirrorRegistry()
{
    static std::map<std::wstring, VdMirrorEntry> owned;
    return owned;
}

namespace
{
    // Ring buffer: 256 KB = 32,768 stereo float32 frames (~170 ms at 192 kHz,
    // ~682 ms at 48 kHz) so high-rate / large-block resampling cannot underrun.
    constexpr size_t kRingBytes = 1u << 18;
    // 1.2.15: 20 ms instead of 30 ms.  This duration is only used when the IPC
    // cable is refused (the loopback/exclusive WASAPI path), i.e. the SLOW path --
    // every millisecond counts there.  Shared mode rounds up to the engine period
    // (10 ms), so 20 ms still leaves two periods of slack on a loaded machine.
    constexpr REFERENCE_TIME kBufferDuration = 200000; // 20 ms WASAPI buffer

    // M1: slack added to the resampling block sizes.
    //
    // Both directions used to add "+8" frames and then handle the whole padded
    // block as if it were real audio:
    //   capture: needIn  = ceil(frameCount * ratio) + 8 frames were READ OUT of the
    //            ring, but juce::LagrangeInterpolator only consumes ~ratio *
    //            frameCount of them (it returns the number it used and we drop that
    //            return value), so every call threw away ~8 frames -- 1.5 % at 512
    //            frames -- and the 25 ms jitter buffer ran dry every second or two
    //            (audible periodic gaps).
    //   render:  needOut = ceil(frameCount / ratio) + 8 frames were WRITTEN into the
    //            ring, so it over-fed the consumer by ~8 frames per block, the ring
    //            periodically overflowed and the oldest samples were dropped
    //            (crackle).
    // The interpolator keeps its 5-point history INTERNALLY (LagrangeInterpolator is
    // GenericInterpolator<LagrangeTraits, 5>), so it needs no lookahead from us and
    // ceil() alone is already sufficient; kResampleMargin is only a hair of slack so
    // the block boundary can never starve it.
    constexpr int kResampleMargin = 2;
    // P1-3 (1.2.12): frames the interpolator did not consume are carried into
    // the next block (kResampleMaxCarry in wdm_audio.h) instead of being
    // silently dropped -- see the two rate-adaptation blocks below.

    // H4 (1.2.9): hard bounds for anything that comes out of the shared header.
    // The header's RingSize must be a power of two, must match the section we
    // actually mapped, and the ring may not be smaller than this (a 4 KB section
    // that a non-admin process could pre-create was the D1-1 attack in the
    // driver; the plugin must not trust such a mapping either).
    constexpr ULONG kMinIpcRingBytes = 1u << 14;    // 16 KB
}

//==============================================================================
// Endpoint property helpers (used by enumeration + pairing).  The driver INF
// sets PKEY_AudioEndpoint_Association (per cable) and PKEY_AudioEndpoint_FormFactor
// (Speakers / Other / Microphone) so the plugins can pair endpoints by role and
// cable WITHOUT relying on the friendly name (the user may rename them).
//==============================================================================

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

static GUID endpointAssociation(IMMDevice* dev)
{
    // PKEY_AudioEndpoint_Association = {1DA5D803-D492-4EDD-8C23-E0C0FFEE7F0E}, 2.
    // Defined manually so the header's DEFINE_PROPERTYKEY initguid ordering
    // does not matter.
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
        {
            out = *var.puuid;
        }
        else if (var.vt == VT_LPWSTR && var.pwszVal)
        {
            // The driver INF writes the association as REG_SZ, which the
            // endpoint property store surfaces as a GUID *string* rather than
            // a VT_CLSID.  Normalize it to "{GUID}" for IIDFromString.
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

// The association GUID written by the driver INF groups the endpoints of one
// cable together (shared per cable).  Its Data1 is the cable family
// (AAAAAAAA = cable A, BBBBBBBB = cable B); the ROLE (Speaker / Out / Mic) is
// told apart by PKEY_AudioEndpoint_FormFactor, which the INF also writes.
static DWORD assocFamily(const GUID& g) { return g.Data1; }

// PKEY_AudioEndpoint_FormFactor = {1DA5D803-D492-4EDD-8C23-E0C0FFEE7F0E}, 0.
// EndpointFormFactor: Speakers=1, Microphone=4, Other=14.  The isolated "Out"
// feed is marked "Other" so it can be told apart from the main Speaker.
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
        ff = static_cast<int>(var.ulVal);
    PropVariantClear(&var);
    props->Release();
    return ff;
}

// Extract the cable number from a device name, wherever it appears:
// "Mic 1" -> 1, "Play 2 (BaiZe WDM-TO-VST)" -> 2, else 0.
static int nameSuffixNumber(const std::wstring& s)
{
    std::wstring lower;
    lower.reserve(s.size());
    for (wchar_t c : s)
        lower.push_back(static_cast<wchar_t>(towlower(c)));

    size_t pos = std::wstring::npos;
    for (const wchar_t* k : { L"play", L"mic", L"speaker", L"out",
                              L"\x64ad\x653e", L"\x9ea6\x514b\x98ce" })
    {
        const size_t p = lower.find(k);
        if (p != std::wstring::npos && (pos == std::wstring::npos || p < pos))
            pos = p;
    }
    if (pos == std::wstring::npos)
        return 0;

    size_t i = pos;
    while (i < lower.size() && (lower[i] < L'0' || lower[i] > L'9'))
        ++i;
    if (i >= lower.size())
        return 0;
    int n = 0;
    while (i < lower.size() && lower[i] >= L'0' && lower[i] <= L'9')
    {
        n = n * 10 + (lower[i] - L'0');
        ++i;
    }
    return n;
}

// Fallback pairing when the driver's endpoint properties aren't available:
// "Mic N" pairs with the render endpoint numbered N (its cable's Play).
static std::wstring nameFallbackPlayForMic(const std::wstring& micName,
                                           const std::vector<std::wstring>& renderNames)
{
    const int n = nameSuffixNumber(micName);
    if (n <= 0)
        return {};
    for (const auto& r : renderNames)
        if (nameSuffixNumber(r) == n)
            return r;
    return {};
}

//------------------------------------------------------------------------------
// Ground-truth pairing via the wave interface reference string.
//
// Every audio endpoint is backed by a KSCATEGORY_AUDIO device interface whose
// symbolic link carries the driver's reference string (e.g. "waveplay1",
// "wavemic1").  That string encodes the cable number INDEPENDENT of any user
// renaming, so pairing by it is always correct.  We build friendly-name <->
// reference-string maps from the wave interfaces, then map Mic N <-> Play N of
// the same cable.
//------------------------------------------------------------------------------
// Lowercase helper: PnP/KS reference strings are compared case-insensitively
// everywhere below.  The driver registers them as "WaveMic3" / "WavePlay3"
// (mixed case, matching the INF's KSNAME_*), while the symbolic-link path may
// come back lowercased -- comparing the raw strings made every reference lookup
// fail, which silently pushed the cable number onto the "digits in the friendly
// name" fallback (that is how "always Mic 3" happened).  Fix 2026-09-29.
static std::wstring vdLower(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s)
        out.push_back(static_cast<wchar_t>(towlower(c)));
    return out;
}
static void buildWaveInterfaceMaps(std::map<std::wstring, std::wstring>& nameToRef,
                                   std::map<std::wstring, std::wstring>& refToName)
{
    HDEVINFO devInfo = SetupDiGetClassDevsW(&KSCATEGORY_AUDIO, NULL, NULL,
                                            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE)
        return;
    for (DWORD i = 0;; ++i)
    {
        SP_DEVICE_INTERFACE_DATA ifData = {};
        ifData.cbSize = sizeof(ifData);
        if (!SetupDiEnumDeviceInterfaces(devInfo, NULL, &KSCATEGORY_AUDIO, i, &ifData))
            break;

        std::wstring path, name;
        {
            DWORD req = 0;
            SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, NULL, 0, &req, NULL);
            if (req)
            {
                auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(
                    new BYTE[req]);
                detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                if (SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, req, &req, NULL))
                    path = detail->DevicePath;
                delete[] reinterpret_cast<BYTE*>(detail);
            }
        }
        {
            wchar_t buf[512] = {};
            DWORD type = 0, size = 0;
            if (SetupDiGetDeviceInterfacePropertyW(devInfo, &ifData,
                    &DEVPKEY_DeviceInterface_FriendlyName, &type,
                    reinterpret_cast<PBYTE>(buf), sizeof(buf), &size, 0) &&
                type == DEVPROP_TYPE_STRING)
                name = buf;
        }

        // Reference string = the last path segment (up to '#').
        std::wstring ref;
        const size_t slash = path.find_last_of(L'\\');
        std::wstring last = (slash != std::wstring::npos) ? path.substr(slash + 1) : path;
        const size_t hash = last.find(L'#');
        if (hash != std::wstring::npos)
            last = last.substr(0, hash);
        ref = vdLower(last);   // case-insensitive from here on (see vdLower)

        // Only the wave interfaces carry the streaming role (wave* = Speaker/Out/Mic).
        if (!name.empty() && ref.compare(0, 4, L"wave") == 0)
        {
            nameToRef[name] = ref;
            refToName[ref] = name;
        }
    }
    SetupDiDestroyDeviceInfoList(devInfo);
}

// Endpoint friendly names may carry a trailing " (BaiZe WDM Driver)" or
// legacy " (BaiZe WDM-TO-VST)" suffix; strip cleanly without relying on it.
// while the interface friendly name is the bare name; tolerate that when
// looking up the interface reference string.

static std::wstring refForEndpointName(const std::map<std::wstring, std::wstring>& nameToRef,
                                       const std::wstring& epName)
{
    auto it = nameToRef.find(epName);
    if (it != nameToRef.end())
        return it->second;
    std::wstring bare = epName;
    const size_t paren = bare.find(L'(');
    if (paren != std::wstring::npos)
        bare = bare.substr(0, paren);
    while (!bare.empty() && (bare.back() == L' ' || bare.back() == L'\t'))
        bare.pop_back();
    it = nameToRef.find(bare);
    if (it != nameToRef.end())
        return it->second;
    return {};
}

//==============================================================================
// Endpoint enumeration (for the editor device picker)
//==============================================================================
// Log which BaiZeWdmDriver.sys (or legacy VirtualAudioDriver.sys) is installed
// (once per process).
//
// IPC failures are nearly always "the wrong/stale driver is loaded", and the
// plugin log has no other way to tell, so log the file's size + timestamp.
// The INF uses ServiceBinary = %13%\BaiZeWdmDriver.sys, i.e. the image lives
// in the DriverStore (NOT in System32\drivers), so search both.
static bool wdmFindDriverImageInRepo(const wchar_t* repoGlob, const wchar_t* sysName, std::wstring& out)
{
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(repoGlob, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    bool found = false;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            std::wstring p = L"C:\\Windows\\System32\\DriverStore\\FileRepository\\";
            p += fd.cFileName;
            p += L"\\";
            p += sysName;
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                out = p;
                found = true;
                break;
            }
        }
    } while (FindNextFileW(h, &fd));

    FindClose(h);
    return found;
}

static bool wdmFindDriverImage(std::wstring& out)
{
    const wchar_t* directs[] = {
        L"C:\\Windows\\System32\\drivers\\BaiZeWdmDriver.sys",
        L"C:\\Windows\\System32\\drivers\\VirtualAudioDriver.sys",
    };
    for (const wchar_t* direct : directs)
    {
        if (GetFileAttributesW(direct) != INVALID_FILE_ATTRIBUTES)
        {
            out = direct;
            return true;
        }
    }

    if (wdmFindDriverImageInRepo(
            L"C:\\Windows\\System32\\DriverStore\\FileRepository\\baizewdmdriver*",
            L"BaiZeWdmDriver.sys", out))
        return true;

    return wdmFindDriverImageInRepo(
        L"C:\\Windows\\System32\\DriverStore\\FileRepository\\virtualaudiodriver*",
        L"VirtualAudioDriver.sys", out);
}

static void wdmLogDriverIdentity()
{
    // L7 (1.2.9): this ran once per process but had a plain `static bool done`
    // with no synchronisation, and it can be reached from two threads at once
    // (two plugin instances opening their first IPC bridge in parallel, or the
    // worker handshake racing the message thread).  It is now guarded, and the
    // log file itself rotates (see wdmLogRotateIfNeeded) so a long session can
    // not grow it without bound.
    static std::mutex idMutex;
    static bool done = false;
    {
        std::lock_guard<std::mutex> lk(idMutex);
        if (done)
            return;
        done = true;
    }

    std::wstring path;
    if (!wdmFindDriverImage(path))
    {
        wdmLog("driver: BaiZeWdmDriver.sys not found (neither DriverStore nor System32\\drivers)");
        return;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
    {
        wdmLog("driver: %ls NOT readable (err %lu)", path.c_str(), GetLastError());
        return;
    }

    const unsigned long long size =
        (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;

    SYSTEMTIME st = {};
    FileTimeToSystemTime(&fad.ftLastWriteTime, &st);
    wdmLog("driver: %ls size=%llu mtime=%04u-%02u-%02u %02u:%02u:%02u",
           path.c_str(), size, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    // L4 (1.2.13): this used to be a hard-coded string that no release ever
    // updated -- 1.2.10, 1.2.11 and 1.2.12 all still logged "build 1.2.9", so the
    // log could not identify the installed binary (the user hit exactly that
    // while checking a VM install).  It now comes from the CMake project version.
    wdmLog("plugin: build %s", WDM_PLUGIN_VERSION);
}

//------------------------------------------------------------------------------
// build 35 (1.2.13): worker thread priority.
//
// The IPC worker threads used to run at plain NORMAL priority and poll with
// Sleep(1).  Under full CPU load -- a busy VM, or this machine compiling in
// parallel -- the scheduler can starve them for longer than the 85 ms ring, the
// ring then underflows and the audio thread emitted a hard step into silence
// (the "two crackles right at the start" the user reported; they vanished the
// moment the machine stopped compiling).  MMCSS's Pro Audio class keeps a thread
// out of the normal scheduler's way; the plain Win32 priorities are the
// fallback when MMCSS is unavailable.  Failing all three is NOT fatal.
//------------------------------------------------------------------------------
namespace
{
struct AudioThreadPriority
{
    HANDLE      mmcss = nullptr;
    const char* obtained = "normal";

    void acquire()
    {
        DWORD taskIndex = 0;
        mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        if (mmcss != nullptr)
        {
            obtained = AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_CRITICAL)
                           ? "ProAudio" : "ProAudio(prio-failed)";
            return;
        }
        if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL))
            obtained = "TimeCritical";
        else if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST))
            obtained = "Highest";
    }

    ~AudioThreadPriority()
    {
        if (mmcss != nullptr)
            AvRevertMmThreadCharacteristics(mmcss);
    }
};

// build 57 (OPT-7): per-worker 1 ms timer-resolution guard.  Previously each
// IPC worker thread held timeBeginPeriod(1) for its entire lifetime, including
// long silent stretches, pinning the whole process/system timer tick at 1 ms
// even while idle.  The worker now releases the request before its 8 ms
// idle sleep and re-acquires it as soon as audio activity resumes; balanced
// enter/leave calls keep the Windows per-process request count exact.
struct ScopedTimerResolution
{
    bool active = false;

    void enter()
    {
        if (active)
            return;
        if (timeBeginPeriod(1) == TIMERR_NOERROR)
            active = true;
    }

    void leave()
    {
        if (!active)
            return;
        timeEndPeriod(1);
        active = false;
    }

    ~ScopedTimerResolution()
    {
        leave();
    }
};

// build 35 (1.2.13) + 1.2.32: replace the zero-filled tail of a short ring read
// with the last real frame, ramped down over ~2 ms, and decay lastFrame to 0
// so subsequent empty blocks never re-emit the same non-zero tail as a buzz.
inline int softFillUnderrun(float* io, size_t haveFloats, size_t wantFloats, int chans,
                            float lastFrame[2], int rampFrames)
{
    if (chans <= 0 || wantFloats <= haveFloats)
        return 0;
    const int gapFrames = static_cast<int>((wantFloats - haveFloats) /
                                           static_cast<size_t>(chans));
    const int ramp = vdMax(1, rampFrames);
    for (int f = 0; f < gapFrames; ++f)
    {
        const float g = (f < ramp) ? (1.0f - static_cast<float>(f) / static_cast<float>(ramp))
                                   : 0.0f;
        for (int ch = 0; ch < chans && ch < 2; ++ch)
            io[haveFloats + static_cast<size_t>(f) * static_cast<size_t>(chans) +
               static_cast<size_t>(ch)] = lastFrame[ch] * g;
    }
    const float tailScale = (gapFrames < ramp)
        ? (1.0f - static_cast<float>(gapFrames) / static_cast<float>(ramp))
        : 0.0f;
    for (int ch = 0; ch < 2; ++ch)
    {
        lastFrame[ch] *= tailScale;
        if (lastFrame[ch] > -1e-6f && lastFrame[ch] < 1e-6f)
            lastFrame[ch] = 0.0f;
    }
    // A partial frame (never expected: everything is block aligned) is zeroed.
    for (size_t i = haveFloats + static_cast<size_t>(gapFrames) * static_cast<size_t>(chans);
         i < wantFloats; ++i)
        io[i] = 0.0f;
    return gapFrames;
}

// 1.2.17: last line of defence before the block reaches the host.  Every path
// out of readFrames() goes through this: a NaN/Inf sample (or anything beyond
// +-8, i.e. not audio at all) is replaced by silence and counted.  Hosts disable
// a plug-in that emits invalid data, so one bad sample costs the whole session --
// silence costs nothing audible.
inline unsigned sanitizeOut(float** out, int frameCount, int chans)
{
    unsigned bad = 0;
    for (int ch = 0; ch < chans && ch < 2; ++ch)
    {
        float* p = out[ch];
        if (p == nullptr)
            continue;
        for (int i = 0; i < frameCount; ++i)
        {
            // NaN fails both comparisons, which is exactly what we want here.
            if (!(p[i] > -8.0f && p[i] < 8.0f))
            {
                p[i] = 0.0f;
                ++bad;
            }
        }
    }
    return bad;
}

// build 35 (1.2.13): adaptive jitter-buffer bounds (see captureThread()).
// 1.2.15: floor lowered 25 -> 15 ms.  Field measurement (2026-12-07, real
// machine, 48k/24-bit BaiZe Play 1): the writer delivers in 10 ms bursts and
// 25 ms still produced a +47 underrun burst on the way down.  15 = one 10 ms
// block + 5 ms slack; the adaptive loop climbs back to 60 ms by itself when
// that is not enough, so the floor is a starting guess, not a promise.
constexpr int kJitterMinMs    = 20;
constexpr int kJitterMaxMs    = 60;
constexpr int kJitterStepMs   = 5;
constexpr int kMicPrebufferChunks = 3;   // 15 ms (3 x 5 ms) cushion for kernel Mic ring
constexpr int kRenderBacklogMs    = 80;  // allow up to 80 ms jitter before trimming render ring
constexpr int kRenderChunkMs  = 5;    // 5 ms chunking in IPC threads (200 Hz)
}   // namespace

// COM lifetime helper (bugfix 2026-09-29 -- "Studio One crashes after a while")
//
// Every one of these helpers used to do:
//     HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
//     if (hr != S_OK && hr != S_FALSE && hr != RPC_E_CHANGED_MODE) return ...;
//     ... CoUninitialize();            // unconditional!
// On a host's STA UI thread (Studio One's message thread) CoInitializeEx
// returns **RPC_E_CHANGED_MODE**: our call did NOT increment the thread's COM
// init count, so that CoUninitialize() decremented the HOST's count instead.
// enumerateWdmEndpoints() runs from the editor timer every 2 s, so the host's
// apartment was being torn down over and over -> crash after a while.
//
// ScopedCom only uninitialises when WE actually counted (S_OK / S_FALSE), and
// because it is a scope guard every early `return` is covered too.
class ScopedCom
{
public:
    ScopedCom()
    {
        mHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const HRESULT hr = mHr;
        mCounted = (hr == S_OK || hr == S_FALSE);
        mUsable  = (mCounted || hr == RPC_E_CHANGED_MODE);
        // H3 (1.2.9): remember WHICH thread counted.  CoUninitialize() only
        // balances an init on the same thread; calling it from another thread
        // (or twice) decrements a count we never incremented.
        if (mCounted)
            mThreadId = GetCurrentThreadId();
        if (!mUsable)
            wdmLog("ScopedCom: CoInitializeEx failed hr=0x%08lx", (unsigned long)hr);
    }
    ~ScopedCom()
    {
        // Guarded: if this object is ever destroyed on another thread than the
        // one that counted, skip the CoUninitialize -- leaking one COM init on a
        // dying thread is harmless (the thread's apartment dies with it), while
        // a mismatched CoUninitialize corrupts the HOST's count.
        if (mCounted && mThreadId == GetCurrentThreadId())
            CoUninitialize();
    }
    // false -> COM is unusable on this thread, the caller must bail out.
    bool usable() const { return mUsable; }
    HRESULT result() const { return mHr; }

private:
    HRESULT mHr = E_FAIL;
    bool  mCounted = false;
    bool  mUsable  = false;
    DWORD mThreadId = 0;
};

// R-2: do NOT spawn a worker thread from close()/teardown() -- during DAW exit
// or plugin unload (Loader Lock held by FreeLibrary/ExitProcess) CreateThread
// can block in DLL_THREAD_ATTACH and a synchronous wait would deadlock the host.
// Instead the bridge's own MTA worker thread releases its local COM interfaces
// before it exits (same process MTA); close()/teardown() only perform a direct
// fallback release on the caller (openWorker failure paths are MTA as well).
static void vdReleaseComNow(IUnknown* obj, bool stopAudioClient = false)
{
    if (obj == nullptr)
        return;
    if (stopAudioClient)
        static_cast<IAudioClient*>(obj)->Stop();
    obj->Release();
}

//------------------------------------------------------------------------------
// 1.2.16: resolve the cable from the ENDPOINT ITSELF, not from its name.
//
// buildWaveInterfaceMaps() keys its table by the *interface* friendly name
// ("BaiZe Play 1"), while the bridge is opened with the *endpoint* friendly
// name.  Those coincide only while nobody renames the endpoint: the endpoint
// name lives in AudioEndpointBuilder's property store (MMDevices\...,2) and the
// user can change it in the Sound control panel ("BaiZe Play 1" -> "NetEase").
// After such a rename refForEndpointName() misses, IPC is refused with
// "endpoint name does not map to a cable" and the bridge falls back to WASAPI
// loopback for good -- even though the cable is perfectly healthy.
//
// A device's PKEY_Device_Interface ({233164c8-...},1) is the KSCATEGORY_AUDIO
// interface path ("...\waveplay3") and is NOT touched by renaming, so ask the
// device for it directly.  The name table stays as a fallback for exotic
// topologies where the property is unavailable.
//------------------------------------------------------------------------------
static const PROPERTYKEY kPkeyDeviceInterface = {
    { 0x233164c8, 0x1b2c, 0x4c7d, { 0xbc, 0x68, 0xb6, 0x71, 0x68, 0x7a, 0x25, 0x67 } }, 1 };

// "...\?\root#media#0001#{6994ad04-...}\waveplay3" -> "waveplay3"
static std::wstring refFromInterfacePath(const std::wstring& path)
{
    if (path.empty())
        return {};
    const size_t slash = path.find_last_of(L'\\');
    std::wstring last = (slash != std::wstring::npos) ? path.substr(slash + 1) : path;
    const size_t hash = last.find(L'#');
    if (hash != std::wstring::npos)
        last = last.substr(0, hash);
    return vdLower(last);
}

static bool readDeviceInterfaceRef(IMMDevice* dev, std::wstring& ref)
{
    if (dev == nullptr)
        return false;
    IPropertyStore* props = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props)))
        return false;
    PROPVARIANT var;
    PropVariantInit(&var);
    bool ok = false;
    if (SUCCEEDED(props->GetValue(kPkeyDeviceInterface, &var)) && var.vt == VT_LPWSTR)
    {
        ref = refFromInterfacePath(var.pwszVal);
        ok  = !ref.empty();
    }
    PropVariantClear(&var);
    props->Release();
    return ok;
}

// "BaiZe Play 1 (BaiZe WDM-TO-VST)" -> "baize play 1"; also strips the
// full-width parenthesis some localised shells use.
static std::wstring endpointBaseName(const std::wstring& s)
{
    std::wstring base = s;
    size_t cut = base.find(L'(');
    const size_t fullWidth = base.find(L'\uff08');
    if (fullWidth != std::wstring::npos && (cut == std::wstring::npos || fullWidth < cut))
        cut = fullWidth;
    if (cut != std::wstring::npos)
        base = base.substr(0, cut);
    while (!base.empty() && (base.back() == L' ' || base.back() == L'\t'))
        base.pop_back();
    return vdLower(base);
}

static bool sameEndpointName(const std::wstring& a, const std::wstring& b)
{
    if (_wcsicmp(a.c_str(), b.c_str()) == 0)
        return true;
    return !a.empty() && !b.empty() && endpointBaseName(a) == endpointBaseName(b);
}

// Enumerate ACTIVE endpoints of both flows looking for the one the caller
// selected, then read ITS interface reference string.  Returns {} if the
// endpoint is not there (disabled / removed) or has no interface property.
static std::wstring findEndpointRefByName(const std::wstring& epName)
{
    std::wstring found;
    if (epName.empty())
        return found;

    ScopedCom com;
    if (!com.usable())
        return found;

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))))
        return found;

    const EDataFlow flows[2] = { eRender, eCapture };
    for (int f = 0; f < 2 && found.empty(); ++f)
    {
        IMMDeviceCollection* col = nullptr;
        if (FAILED(enumerator->EnumAudioEndpoints(flows[f], DEVICE_STATE_ACTIVE, &col)))
            continue;
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count && found.empty(); ++i)
        {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)))
                continue;
            if (sameEndpointName(endpointFriendlyName(dev), epName))
            {
                std::wstring ref;
                if (readDeviceInterfaceRef(dev, ref))
                    found = ref;
            }
            dev->Release();
        }
        col->Release();
    }
    enumerator->Release();
    return found;
}

// The display name of the endpoint that owns a given interface reference
// string -- used to pair Mic N <-> Play N after the user renamed either side.
static std::wstring findEndpointNameByRef(const std::wstring& ref, bool capture)
{
    std::wstring found;
    if (ref.empty())
        return found;

    ScopedCom com;
    if (!com.usable())
        return found;

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))))
        return found;

    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(capture ? eCapture : eRender,
                                                 DEVICE_STATE_ACTIVE, &col)))
    {
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count && found.empty(); ++i)
        {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)))
                continue;
            std::wstring r;
            if (readDeviceInterfaceRef(dev, r) && _wcsicmp(r.c_str(), ref.c_str()) == 0)
                found = endpointFriendlyName(dev);
            dev->Release();
        }
        col->Release();
    }
    enumerator->Release();
    return found;
}

// Single entry point used by the bridge and the pairing helpers: device
// property first (rename-proof), name table second (legacy fallback).
static std::wstring endpointReference(const std::wstring& epName)
{
    std::wstring ref = findEndpointRefByName(epName);
    if (!ref.empty())
        return ref;

    std::map<std::wstring, std::wstring> nameToRef, refToName;
    buildWaveInterfaceMaps(nameToRef, refToName);
    return vdLower(refForEndpointName(nameToRef, epName));
}

static int cableFromInterfaceRef(const std::wstring& ref, bool capture)
{
    if (!capture && ref.size() >= 9 && ref.compare(0, 8, L"waveplay") == 0)
    {
        const wchar_t d = ref[8];
        if (d >= L'1' && d <= L'4')
            return static_cast<int>(d - L'0');
    }
    if (capture && ref.size() >= 8 && ref.compare(0, 7, L"wavemic") == 0)
    {
        const wchar_t d = ref[7];
        if (d >= L'1' && d <= L'4')
            return static_cast<int>(d - L'0');
    }
    return 0;
}

static const PROPERTYKEY kPkeyAudioEngineDeviceFormat = {
    { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x8e, 0x33, 0x86, 0xf1, 0x88 } }, 0 };

// Read an endpoint's configured Windows default mix/pin format from
// PKEY_AudioEngine_DeviceFormat (rate & bits per sample).
static bool readEndpointConfiguredFormat(IMMDevice* dev, int& outRate, int& outBits)
{
    outRate = 0;
    outBits = 0;
    if (!dev)
        return false;

    IPropertyStore* props = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props)) || !props)
        return false;

    PROPVARIANT var;
    PropVariantInit(&var);
    bool ok = false;
    if (SUCCEEDED(props->GetValue(kPkeyAudioEngineDeviceFormat, &var)) &&
        var.vt == VT_BLOB &&
        var.blob.pBlobData != nullptr &&
        var.blob.cbSize >= sizeof(WAVEFORMATEX))
    {
        const auto* wf = reinterpret_cast<const WAVEFORMATEX*>(var.blob.pBlobData);
        outRate = static_cast<int>(wf->nSamplesPerSec);
        outBits = static_cast<int>(wf->wBitsPerSample);
        if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            var.blob.cbSize >= sizeof(WAVEFORMATEXTENSIBLE))
        {
            const auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(var.blob.pBlobData);
            if (wfe->Samples.wValidBitsPerSample > 0)
                outBits = static_cast<int>(wfe->Samples.wValidBitsPerSample);
        }
        ok = (outRate > 0 && outBits > 0);
    }
    PropVariantClear(&var);
    props->Release();
    return ok;
}

// If an idle Play ring (WritePos == 0) still reports an old boot-probe format
// (e.g. 192 kHz / 32-bit) that disagrees with the endpoint's Windows default
// format, briefly open & close a shared-mode IAudioClient so AudioSrv opens the
// kernel WaveRT stream at the configured Windows format immediately.
static bool syncIdleRenderEndpointFormat(const wchar_t* deviceName, int ringRate, int ringBits)
{
    if (!deviceName || !*deviceName)
        return false;

    ScopedCom com;
    if (!com.usable())
        return false;

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))) || !enumerator)
        return false;

    IMMDeviceCollection* devices = nullptr;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices)) || !devices)
    {
        enumerator->Release();
        return false;
    }

    IMMDevice* matched = nullptr;
    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count && !matched; ++i)
    {
        IMMDevice* dev = nullptr;
        if (FAILED(devices->Item(i, &dev)) || !dev)
            continue;
        if (sameEndpointName(endpointFriendlyName(dev), deviceName))
            matched = dev;
        else
            dev->Release();
    }
    devices->Release();
    enumerator->Release();

    if (!matched)
        return false;

    int winRate = 0, winBits = 0;
    const bool haveFmt = readEndpointConfiguredFormat(matched, winRate, winBits);
    if (!haveFmt || (winRate == ringRate && winBits == ringBits))
    {
        matched->Release();
        return false;
    }

    bool nudged = false;
    IAudioClient* client = nullptr;
    if (SUCCEEDED(matched->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(&client))) && client)
    {
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(client->GetMixFormat(&mix)) && mix)
        {
            if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0,
                                             kBufferDuration, 0, mix, nullptr)))
            {
                client->Start();
                client->Stop();
                nudged = true;
                wdmLog("  IPC: nudged idle endpoint [%ls] kernel format %d/%d -> %d/%d",
                       deviceName, ringRate, ringBits, winRate, winBits);
            }
            CoTaskMemFree(mix);
        }
        client->Release();
    }
    matched->Release();
    return nudged;
}

//==============================================================================
std::vector<WdmEndpointItem> enumerateWdmEndpointItems(bool capture)
{
    std::vector<WdmEndpointItem> result;

    ScopedCom com;
    if (!com.usable())
        return result;

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr))
        return result;

    IMMDeviceCollection* devices = nullptr;
    hr = enumerator->EnumAudioEndpoints(capture ? eCapture : eRender,
                                        DEVICE_STATE_ACTIVE, &devices);
    if (FAILED(hr))
    {
        enumerator->Release();
        return result;
    }

    std::map<std::wstring, std::wstring> nameToRef, refToName;
    bool builtMaps = false;

    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count; ++i)
    {
        IMMDevice* dev = nullptr;
        if (FAILED(devices->Item(i, &dev)))
            continue;

        IPropertyStore* props = nullptr;
        std::wstring name;
        std::wstring ref;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)))
        {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) &&
                var.vt == VT_LPWSTR)
                name = var.pwszVal;
            PropVariantClear(&var);

            if (name.empty())
            {
                PropVariantInit(&var);
                if (SUCCEEDED(props->GetValue(PKEY_Device_DeviceDesc, &var)) &&
                    var.vt == VT_LPWSTR)
                    name = var.pwszVal;
                PropVariantClear(&var);
            }

            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(kPkeyDeviceInterface, &var)) &&
                var.vt == VT_LPWSTR && var.pwszVal)
                ref = refFromInterfacePath(var.pwszVal);
            PropVariantClear(&var);

            props->Release();
        }

        if (!name.empty())
        {
            int cable = cableFromInterfaceRef(ref, capture);
            if (cable == 0)
            {
                if (!builtMaps)
                {
                    buildWaveInterfaceMaps(nameToRef, refToName);
                    builtMaps = true;
                }
                cable = cableFromInterfaceRef(vdLower(refForEndpointName(nameToRef, name)), capture);
            }
            if (cable == 0)
            {
                const int n = nameSuffixNumber(name);
                if (n >= 1 && n <= 4)
                    cable = n;
            }
            result.push_back({ std::move(name), cable });
        }
        dev->Release();
    }

    devices->Release();
    enumerator->Release();
    return result;   // ScopedCom balances CoUninitialize (only if we counted)
}

std::vector<std::wstring> enumerateWdmEndpoints(bool capture)
{
    const auto items = enumerateWdmEndpointItems(capture);
    std::vector<std::wstring> result;
    result.reserve(items.size());
    for (const auto& it : items)
        result.push_back(it.name);
    return result;
}

//==============================================================================
// mapWdmCounterpart / mapMicToPlay
//==============================================================================
namespace
{
    size_t ciFindSubstr(const std::wstring& hay, const std::wstring& needle)
    {
        if (hay.size() < needle.size())
            return std::wstring::npos;
        for (size_t i = 0; i + needle.size() <= hay.size(); ++i)
        {
            size_t j = 0;
            while (j < needle.size() &&
                   std::towlower(hay[i + j]) == std::towlower(needle[j]))
                ++j;
            if (j == needle.size())
                return i;
        }
        return std::wstring::npos;
    }
}

std::wstring mapWdmCounterpart(const std::wstring& name)
{
    // Swap the "Play"/"Mic" marker (case-insensitive): "BaiZe Play 1" ->
    // "BaiZe Mic 1" and vice versa.  A name-based fallback for pairing.
    const size_t p = ciFindSubstr(name, L"play");
    if (p != std::wstring::npos)
    {
        std::wstring out = name;
        return out.replace(p, 4, L"mic");
    }
    const size_t m = ciFindSubstr(name, L"mic");
    if (m != std::wstring::npos)
    {
        std::wstring out = name;
        return out.replace(m, 3, L"play");
    }
    return name;
}

std::wstring mapMicToPlay(const std::wstring& name)
{
    // "BaiZe Mic N" -> "BaiZe Play N" (the cable's render endpoint).  A
    // name-based fallback used when association/reference lookup fails.
    const size_t m = ciFindSubstr(name, L"mic");
    if (m != std::wstring::npos)
    {
        std::wstring out = name;
        return out.replace(m, 3, L"play");
    }
    return name;
}

//==============================================================================
// findPairedRenderForMic / findPairedCaptureForSpeaker
//==============================================================================
std::wstring findPairedRenderForMic(const std::wstring& micName)
{
    ScopedCom com;
    if (!com.usable())
        return {};

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr))
        return {};

    // 1) Find the selected Mic's cable association GUID.
    GUID micAssoc = GUID_NULL;
    {
        IMMDeviceCollection* caps = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &caps)))
        {
            UINT count = 0;
            caps->GetCount(&count);
            for (UINT i = 0; i < count; ++i)
            {
                IMMDevice* dev = nullptr;
                if (FAILED(caps->Item(i, &dev)))
                    continue;
                std::wstring n = endpointFriendlyName(dev);
                if (_wcsicmp(n.c_str(), micName.c_str()) == 0 ||
                    wcsstr(n.c_str(), micName.c_str()) != nullptr)
                {
                    micAssoc = endpointAssociation(dev);
                    dev->Release();
                    break;
                }
                dev->Release();
            }
            caps->Release();
        }
    }

    std::wstring result;
    if (!IsEqualGUID(micAssoc, GUID_NULL))
    {
        // 2) The cable's render endpoint (Play) carries the same association
        //    GUID; there is exactly one render per cable, so take it.
        std::wstring firstCand;
        IMMDeviceCollection* rend = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &rend)))
        {
            UINT count = 0;
            rend->GetCount(&count);
            for (UINT i = 0; i < count; ++i)
            {
                IMMDevice* dev = nullptr;
                if (FAILED(rend->Item(i, &dev)))
                    continue;
                GUID a = endpointAssociation(dev);
                if (assocFamily(a) == assocFamily(micAssoc))
                {
                    std::wstring n = endpointFriendlyName(dev);
                    if (firstCand.empty())
                        firstCand = n;
                }
                dev->Release();
            }
            rend->Release();
        }
        result = firstCand;
    }

    // Fallback: the driver's endpoint properties may not have been applied
    // (association unreadable).  Derive the paired Play from the
    // "Mic N" -> "Play N" naming convention.
    if (result.empty())
    {
        std::vector<std::wstring> renderNames;
        IMMDeviceCollection* rend = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &rend)))
        {
            UINT count = 0;
            rend->GetCount(&count);
            for (UINT i = 0; i < count; ++i)
            {
                IMMDevice* dev = nullptr;
                if (SUCCEEDED(rend->Item(i, &dev)))
                {
                    renderNames.push_back(endpointFriendlyName(dev));
                    dev->Release();
                }
            }
            rend->Release();
        }
        result = nameFallbackPlayForMic(micName, renderNames);
    }

    // Ground truth: pair by the wave interface reference string (waveplayN for
    // the same cable as the selected Mic).  Works with ANY user naming -- the
    // reference comes from the endpoint's own interface property, not from the
    // (user-renamable) display name.
    if (result.empty())
    {
        const std::wstring micRef = endpointReference(micName);
        if (micRef.compare(0, 7, L"wavemic") == 0 && micRef.size() == 8)
        {
            std::wstring playRef = L"waveplay";
            playRef += micRef[7];
            result = findEndpointNameByRef(playRef, false);
        }
    }

    enumerator->Release();
    return result;   // ScopedCom balances CoUninitialize (only if we counted)
}

std::wstring findPairedCaptureForSpeaker(const std::wstring& renderName)
{
    ScopedCom com;
    if (!com.usable())
        return {};

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr))
        return {};

    // 1) Find the selected render (Speaker/Out) endpoint's cable association.
    GUID renderAssoc = GUID_NULL;
    {
        IMMDeviceCollection* rend = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &rend)))
        {
            UINT count = 0;
            rend->GetCount(&count);
            for (UINT i = 0; i < count; ++i)
            {
                IMMDevice* dev = nullptr;
                if (FAILED(rend->Item(i, &dev)))
                    continue;
                std::wstring n = endpointFriendlyName(dev);
                if (_wcsicmp(n.c_str(), renderName.c_str()) == 0 ||
                    wcsstr(n.c_str(), renderName.c_str()) != nullptr)
                {
                    renderAssoc = endpointAssociation(dev);
                    dev->Release();
                    break;
                }
                dev->Release();
            }
            rend->Release();
        }
    }

    std::wstring result;
    if (!IsEqualGUID(renderAssoc, GUID_NULL))
    {
        // 2) Among CAPTURE endpoints of the same cable, prefer the Mic role.
        std::wstring micCand, micNameCand, firstCand;
        IMMDeviceCollection* caps = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &caps)))
        {
            UINT count = 0;
            caps->GetCount(&count);
            for (UINT i = 0; i < count; ++i)
            {
                IMMDevice* dev = nullptr;
                if (FAILED(caps->Item(i, &dev)))
                    continue;
                GUID a = endpointAssociation(dev);
                if (assocFamily(a) == assocFamily(renderAssoc))
                {
                    std::wstring n = endpointFriendlyName(dev);
                    if (firstCand.empty())
                        firstCand = n;
                    // The INF intentionally registers the capture endpoints with
                    // FormFactor=0x2 (LineLevel + KSNODETYPE_LINE_CONNECTOR for the
                    // line/RCA icon, see CLAUDE.md v1.2.36), while a stock
                    // microphone is 4.  Accept both as the Mic role of this cable.
                    const int ff = endpointFormFactor(dev);
                    if (ff == 4 || ff == 2)   // Microphone / LineLevel
                        micCand = n;
                    if (micNameCand.empty() && wcsstr(n.c_str(), L"(Mic)") != nullptr)
                        micNameCand = n;
                }
                dev->Release();
            }
            caps->Release();
        }
        if (!micCand.empty())
            result = micCand;
        else if (!micNameCand.empty())
            result = micNameCand;
        else
            result = firstCand;
    }

    // Fallback: "Play N" pairs with "Mic N".
    if (result.empty())
    {
        const int n = nameSuffixNumber(renderName);
        if (n > 0)
        {
            const int micNum = n;
            IMMDeviceCollection* caps = nullptr;
            if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &caps)))
            {
                UINT count = 0;
                caps->GetCount(&count);
                for (UINT i = 0; i < count; ++i)
                {
                    IMMDevice* dev = nullptr;
                    if (FAILED(caps->Item(i, &dev)))
                        continue;
                    std::wstring n2 = endpointFriendlyName(dev);
                    if (nameSuffixNumber(n2) == micNum)
                    {
                        result = n2;
                        dev->Release();
                        break;
                    }
                    dev->Release();
                }
                caps->Release();
            }
        }
    }

    // Ground truth: pair by the wave interface reference string (the Mic on
    // the same cable as the selected Play).  Rename-proof, same as above.
    if (result.empty())
    {
        const std::wstring rref = endpointReference(renderName);
        if (rref.compare(0, 8, L"waveplay") == 0 && rref.size() == 9)
        {
            std::wstring micRef = L"wavemic";
            micRef += rref[8];
            result = findEndpointNameByRef(micRef, true);
        }
    }

    enumerator->Release();
    return result;   // ScopedCom balances CoUninitialize (only if we counted)
}

//==============================================================================
// WdmRingBuffer
//==============================================================================
bool WdmRingBuffer::init(size_t bytes)
{
    destroy();
    size_t size = 1;
    while (size < bytes)
        size <<= 1;
    if (size == 0)
        return false;

    mBuf = new (std::nothrow) uint8_t[size];
    if (!mBuf)
        return false;
    mSize = size;
    mMask = size - 1;
    std::memset(mBuf, 0, size);
    mWrite.store(0, std::memory_order_relaxed);
    mRead.store(0, std::memory_order_relaxed);
    return true;
}

void WdmRingBuffer::destroy()
{
    delete[] mBuf;
    mBuf = nullptr;
    mSize = 0;
    mMask = 0;
}

bool WdmRingBuffer::write(const void* data, size_t bytes)
{
    if (!mBuf || bytes == 0)
        return false;

    // L3 (1.2.9): the producer touches mWrite ONLY.
    //
    // The old code moved mRead forward ("drop oldest") to make room.  That makes
    // the producer a second writer of the consumer's cursor: if the consumer
    // committed mRead at the same moment, its store overwrote the producer's and
    // mRead could end up BEHIND where it should be, so the consumer replayed
    // samples it had already emitted (occasional repeat of old audio) -- and the
    // committed-but-overwritten region could be overwritten while being read.
    // Now: if the whole block does not fit, drop the whole block.  A dropped
    // block is a short gap (and M1 already removed the over-feeding that made
    // this happen periodically); a replayed block is an audible artifact.
    const uint64_t w = mWrite.load(std::memory_order_relaxed);
    const uint64_t r = mRead.load(std::memory_order_acquire);
    const size_t   used = (size_t)(w - r);

    if (bytes > mSize)
        return false;
    if (used + bytes > mSize)
        return false;    // consumer is behind: drop this block, never move mRead

    const uint8_t* src = static_cast<const uint8_t*>(data);
    size_t offset = (size_t)(w & mMask);
    size_t first  = bytes < (mSize - offset) ? bytes : (mSize - offset);
    std::memcpy(mBuf + offset, src, first);
    if (first < bytes)
        std::memcpy(mBuf, src + first, bytes - first);
    mWrite.store(w + bytes, std::memory_order_release);
    return true;
}

size_t WdmRingBuffer::read(void* data, size_t bytes)
{
    if (!mBuf || bytes == 0)
        return 0;

    const uint64_t w = mWrite.load(std::memory_order_acquire);
    const uint64_t r = mRead.load(std::memory_order_relaxed);
    const size_t available = (size_t)(w - r);
    const size_t toCopy = available < bytes ? available : bytes;

    uint8_t* dst = static_cast<uint8_t*>(data);
    if (toCopy > 0)
    {
        size_t offset = (size_t)(r & mMask);
        size_t first  = toCopy < (mSize - offset) ? toCopy : (mSize - offset);
        std::memcpy(dst, mBuf + offset, first);
        if (first < toCopy)
            std::memcpy(dst + first, mBuf, toCopy - first);
        mRead.store(r + toCopy, std::memory_order_release);
    }
    if (toCopy < bytes)
        std::memset(dst + toCopy, 0, bytes - toCopy);
    return toCopy;
}

size_t WdmRingBuffer::discardUpTo(uint64_t targetWritePos)
{
    if (!mBuf)
        return 0;
    const uint64_t w = mWrite.load(std::memory_order_acquire);
    const uint64_t r = mRead.load(std::memory_order_relaxed);
    if (targetWritePos > w)
        targetWritePos = w;
    if (targetWritePos <= r)
        return 0;
    uint64_t drop = targetWritePos - r;
    const uint64_t available = w - r;
    if (drop > available)
        drop = available;
    if (drop == 0)
        return 0;
    mRead.store(r + drop, std::memory_order_release);
    return (size_t)drop;
}

size_t WdmRingBuffer::discard(size_t bytes)
{
    if (!mBuf || bytes == 0)
        return 0;
    const uint64_t w = mWrite.load(std::memory_order_acquire);
    const uint64_t r = mRead.load(std::memory_order_relaxed);
    const size_t available = (size_t)(w - r);
    const size_t drop = available < bytes ? available : bytes;
    if (drop > 0)
        mRead.store(r + drop, std::memory_order_release);
    return drop;
}

//==============================================================================
// WdmBridge
//==============================================================================
WdmBridge::WdmBridge()
    : mDevice(nullptr), mClient(nullptr), mMixFormat(nullptr), mEvent(nullptr),
      mIpcFile(nullptr), mIpcBase(nullptr), mIpcShared(nullptr), mIpcMirror(nullptr),
      mIpcReadPos(0), mIpcCable(0), mIpcWriterBusy(false), mIpcJitterMs(kJitterMinMs),
      mMode(WdmMode::WasapiExclusive),
      mLastFormatSerial(0)
{
    WdmFormatSnapshot none;   // sampleRate 0 -> "not open", converters no-op
    publishFormat(none);
}

WdmBridge::~WdmBridge()
{
    close();
}

//------------------------------------------------------------------------------
// M3: format snapshot publish/read (single writer, seqlock).
//------------------------------------------------------------------------------
void WdmBridge::publishFormat(const WdmFormatSnapshot& fmt)
{
    // 1.2.33 (audit #1): the snapshot used to be a non-atomic POD copied while
    // readers copied it too (data race / UB even with the sequence word).  All
    // fields are atomic now; a mutex serialises publishers (worker threads only,
    // never the audio callback).
    std::lock_guard<std::mutex> lk(mFmtWriteMutex);
    const unsigned seq  = mFmtSeq.load(std::memory_order_relaxed);
    const unsigned base = seq & ~1u;                      // always start even
    mFmtSeq.store(base + 1u, std::memory_order_release);  // odd: update in progress
    mFmtSampleRate.store(fmt.sampleRate, std::memory_order_relaxed);
    mFmtChannels.store(fmt.channels, std::memory_order_relaxed);
    mFmtBits.store(fmt.bits, std::memory_order_relaxed);
    mFmtBlockAlign.store(fmt.blockAlign, std::memory_order_relaxed);
    mFmtIsFloat.store(fmt.isFloat, std::memory_order_relaxed);
    mFmtBytesPerFrame.store(fmt.bytesPerFrame, std::memory_order_relaxed);
    mFmtSeq.store(base + 2u, std::memory_order_release);  // even: consistent
}

WdmFormatSnapshot WdmBridge::fmtSnapshot() const
{
    WdmFormatSnapshot out;
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        const unsigned before = mFmtSeq.load(std::memory_order_acquire);
        if (before & 1u)
            continue;                                    // writer in progress
        out.sampleRate    = mFmtSampleRate.load(std::memory_order_relaxed);
        out.channels      = mFmtChannels.load(std::memory_order_relaxed);
        out.bits          = mFmtBits.load(std::memory_order_relaxed);
        out.blockAlign    = mFmtBlockAlign.load(std::memory_order_relaxed);
        out.isFloat       = mFmtIsFloat.load(std::memory_order_relaxed);
        out.bytesPerFrame = mFmtBytesPerFrame.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (mFmtSeq.load(std::memory_order_acquire) == before)
        {
            out.sequence = before >> 1;
            return out;
        }
    }
    // Never observed a stable snapshot (practically impossible: publishes are
    // rare and short).  Return an all-zero snapshot -- valid() rejects it --
    // instead of a possibly inconsistent mix of two formats.
    return WdmFormatSnapshot{};
}

void WdmBridge::setReason(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(mReasonMutex);
    mReason = buf;
}

std::string WdmBridge::reasonText() const
{
    std::lock_guard<std::mutex> lk(mReasonMutex);
    return mReason;
}

void WdmBridge::setHostSampleRate(int rate)
{
    const int previous = mHostSampleRate.exchange(rate, std::memory_order_acq_rel);
    if (previous != rate)
    {
        // M2: the interpolation ratio changed -> the interpolator's internal
        // history is meaningless now.  Caught by the next read/writeFrames (it
        // compares the mode + rate) but reset eagerly as well so nothing stale
        // survives.
        mFormatChanged.store(1, std::memory_order_release);
    }
}

//------------------------------------------------------------------------------
// L2 / L4 (1.2.9) -- converters.
//
// L2: the 32-bit float -> int case multiplied by 2147483648.0f and clamped at
//     2147483647.0f.  In binary32 that literal IS 2147483648.0f, so the clamp
//     did nothing and a full-scale sample became INT_MIN (0x80000000) -- i.e.
//     full-scale positive flipped to full-scale negative = a loud crack.  The
//     clamp is now done in double precision with the largest float that still
//     converts in range (2147483520.0f = 0x7FFFFF80).
// L4: the default branch zero-filled n*4 bytes, which only matches 32-bit.  The
//     frame byte count now comes from the snapshot (bytesPerFrame), so an
//     unexpected format can never write past the caller's buffer.
//------------------------------------------------------------------------------
void WdmBridge::formatToFloat(const WdmFormatSnapshot& fmt, const BYTE* src,
                              float* dst, int frames)
{
    const int n = frames * fmt.channels;
    if (n <= 0 || src == nullptr || dst == nullptr)
        return;
    const size_t frameBytes = static_cast<size_t>(frames) *
                              static_cast<size_t>(fmt.bytesPerFrame);

    if (fmt.isFloat && fmt.bits == 32)
    {
        std::memcpy(dst, src, vdMin(frameBytes, static_cast<size_t>(n) * 4));
        return;
    }
    switch (fmt.bits)
    {
    case 32:
    {
        const int32_t* s = reinterpret_cast<const int32_t*>(src);
        for (int i = 0; i < n; ++i)
            dst[i] = (float)s[i] * (1.0f / 2147483648.0f);
        break;
    }
    case 24:
        for (int i = 0; i < n; ++i)
        {
            int32_t v = src[0] | (src[1] << 8) | (src[2] << 16);
            if (v & 0x800000)
                v |= ~0xFFFFFF;
            dst[i] = (float)v * (1.0f / 8388608.0f);
            src += 3;
        }
        break;
    case 16:
    {
        const int16_t* s = reinterpret_cast<const int16_t*>(src);
        for (int i = 0; i < n; ++i)
            dst[i] = (float)s[i] * (1.0f / 32768.0f);
        break;
    }
    default:
        // L4: clear only the REAL frame bytes (was n*4 regardless of format).
        std::memset(dst, 0, frameBytes);
        break;
    }
}

void WdmBridge::floatToFormat(const WdmFormatSnapshot& fmt, const float* src,
                              BYTE* dst, int frames)
{
    const int n = frames * fmt.channels;
    if (n <= 0 || src == nullptr || dst == nullptr)
        return;
    const size_t frameBytes = static_cast<size_t>(frames) *
                              static_cast<size_t>(fmt.bytesPerFrame);

    if (fmt.isFloat && fmt.bits == 32)
    {
        std::memcpy(dst, src, vdMin(frameBytes, static_cast<size_t>(n) * 4));
        return;
    }
    switch (fmt.bits)
    {
    case 32:
    {
        int32_t* d = reinterpret_cast<int32_t*>(dst);
        for (int i = 0; i < n; ++i)
        {
            // L2: see the note above -- 2147483647.0f == 2147483648.0f in float,
            // so compare in double and clamp to the largest in-range float.
            // Also guard NaN/Inf -> 0 so bad host samples never wrap to INT_MIN.
            const double v = std::isfinite(src[i])
                                 ? static_cast<double>(src[i]) * 2147483648.0
                                 : 0.0;
            if (v >= 2147483647.0)       d[i] = 2147483647;
            else if (v <= -2147483648.0) d[i] = (-2147483647 - 1);
            else                         d[i] = static_cast<int32_t>(v);
        }
        break;
    }
    case 24:
        for (int i = 0; i < n; ++i)
        {
            double scaled = std::isfinite(src[i])
                                ? static_cast<double>(src[i]) * 8388608.0
                                : 0.0;
            if (scaled > 8388607.0)       scaled = 8388607.0;
            else if (scaled < -8388608.0) scaled = -8388608.0;
            const int32_t v = static_cast<int32_t>(scaled);
            dst[0] = static_cast<BYTE>(v & 0xFF);
            dst[1] = static_cast<BYTE>((v >> 8) & 0xFF);
            dst[2] = static_cast<BYTE>((v >> 16) & 0xFF);
            dst += 3;
        }
        break;
    case 16:
    {
        int16_t* d = reinterpret_cast<int16_t*>(dst);
        for (int i = 0; i < n; ++i)
        {
            float v = std::isfinite(src[i]) ? (src[i] * 32768.0f) : 0.0f;
            if (v > 32767.0f) v = 32767.0f;
            else if (v < -32768.0f) v = -32768.0f;
            d[i] = (int16_t)v;
        }
        break;
    }
    default:
        // L4: real frame bytes, not n*4.
        std::memset(dst, 0, frameBytes);
        break;
    }
}

bool WdmBridge::open(const wchar_t* deviceName, bool capture, WdmMode mode,
                     bool loopback)
{
    close();
    mMode = mode;
    mIpcWriterBusy = false;

    // 1.2.15: one entry line per open.  The 2026-12-07 field log had five
    // "IPC open refused ()" lines with an EMPTY reason and no "IPC: device="
    // line in front of them -- the call returned before the IPC branch without
    // stating why.  With this line every refusal is attributable.
    wdmLog("  open: dev=[%ls] capture=%d mode=%d loopback=%d",
           deviceName ? deviceName : L"(null)", (int)capture, (int)mode,
           (int)loopback);

    if (mode == WdmMode::KernelStreaming)
    {
        setReason("WDM-KS mode retired");
        return false;
    }

    if (mode == WdmMode::IpcSharedMemory)
    {
        // Map the cable's shared mirror section by name; the driver's bridge
        // thread copies ring <-> section based on the direction flag.
        wdmLogDriverIdentity();
        std::wstring name = deviceName;
        int cable = 0;
        {
            // 1.2.16: ask the device for its own interface reference (a user
            // rename of the endpoint name cannot break this); the friendly-name
            // table stays as a fallback.
            const std::wstring ref = endpointReference(name);
            if (ref.size() >= 9 && ref.compare(0, 8, L"waveplay") == 0)
                cable = ref[8] - L'0';
            else if (ref.size() >= 8 && ref.compare(0, 7, L"wavemic") == 0)
                cable = ref[7] - L'0';
            wdmLog("  IPC: device=[%ls] ref=[%ls] -> cable %d", deviceName, ref.c_str(), cable);
        }
        if (cable < 1 || cable > 4)
            cable = nameSuffixNumber(name);
        if (cable < 1 || cable > 4)
        {
            wdmLog("  IPC: cannot map [%ls] to a cable", deviceName);
            // 1.2.15: this path used to return without a reason, which is how
            // the UI ended up showing "IPC open refused ()".
            setReason("endpoint name does not map to a cable (waveplayN/wavemicN)");
            return false;
        }
        mIpcCable = cable;

        if (!capture)
        {
            wchar_t semName[64];
            swprintf_s(semName, 64, L"Local\\BaiZeMicWriter_%d", cable);
            HANDLE hSem = CreateSemaphoreW(nullptr, 1, 1, semName);
            if (hSem == nullptr)
            {
                // 1.2.33 (audit #3): fail CLOSED.  The semaphore is the only
                // single-writer guard for one Mic channel; silently continuing
                // after a creation failure let two VST-TO-WDM instances write
                // the same ring.  Refuse the connection with a clear reason.
                const DWORD err = GetLastError();
                wdmLog("  IPC: CreateSemaphoreW(%ls) failed 0x%08lx -- refusing writer open",
                       semName, err);
                setReason("IPC Mic %d writer guard unavailable (CreateSemaphoreW failed 0x%08lx)",
                          cable, err);
                return false;
            }
            const DWORD waitRc = WaitForSingleObject(hSem, 0);
            if (waitRc != WAIT_OBJECT_0)
            {
                const DWORD waitErr = GetLastError();
                CloseHandle(hSem);
                mIpcWriterBusy = true;
                wdmLog("  IPC: Mic %d writer claim failed (wait=%lu, err=%lu)%s", cable,
                       (unsigned long)waitRc, (unsigned long)waitErr,
                       (waitRc == WAIT_TIMEOUT) ? " -- already claimed by another VST-TO-WDM writer" : "");
                setReason("Mic %d \xe5\xb7\xb2\xe8\xa2\xab\xe5\x8f\xa6\xe4\xb8\x80\xe8\xb7\xaf VST-TO-WDM \xe5\x8d\xa0\xe7\x94\xa8\xef\xbc\x8c\xe8\xaf\xb7\xe6\x94\xb9\xe9\x80\x89\xe5\x85\xb6\xe4\xbb\x96\xe9\x80\x9a\xe9\x81\x93", cable);
                return false;
            }
            mIpcWriterSem = hSem;
        }

        // Direction decides WHICH ring we talk to (build 10 / plugin 1.1.0):
        //   capture (WDM-TO-VST reads what is playing) -> PLAY ring  "BaiZeRingN"
        //   render  (VST-TO-WDM feeds the virtual mic) -> MIC ring   "BaiZeMicN"
        // They are two independent kernel rings, so reading Play N and writing
        // Mic N can never disturb each other.
        //
        // WHERE the driver puts the section was finally measured with a namespace
        // probe (plugin 1.2.5): "Local\<name>" and "<name>" both resolve to
        // \Sessions\<mySession>\BaseNamedObjects\<name>, "\Global\<name>" resolves
        // to the machine-wide namespace, and \Sessions\0\BaseNamedObjects does not
        // exist at all.  The driver now creates the section in the interactive
        // session's BNO, so "Local\<name>" is the one that hits -- the other
        // spellings stay as fallbacks for older drivers.
        mIpcFile  = nullptr;
        mIpcOwned = false;   // H5: ownership is (re)decided by the paths below
        std::wstring usedSection;   // M5: the exact name this bridge holds a ref on
        const wchar_t* prefixes[] = { L"Local\\", L"", L"Global\\", L"Global\\Global\\" };
        for (const wchar_t* p : prefixes)
        {
            wchar_t secName[64];
            wchar_t bare[32];
            if (capture) swprintf_s(bare, 32, L"BaiZeRing%d", cable);
            else         swprintf_s(bare, 32, L"BaiZeMic%d", cable);
            swprintf_s(secName, 64, L"%s%s", p, bare);

            mIpcFile = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, secName);
            if (mIpcFile)
            {
                usedSection = secName;
                wdmLog("  IPC: opened [%ls] cable %d (%s)", secName, cable,
                       capture ? "play ring" : "mic ring");
                break;
            }
            wdmLog("  IPC: OpenFileMapping(%ls) failed 0x%08lx", secName, GetLastError());
        }

        // M5: the mirror we create/reuse and its reference count + direction are
        // process-wide state -> always go through the registry lock.
        {
            std::lock_guard<std::mutex> lk(mirrorRegistryMutex());
            if (mIpcFile == nullptr)
            {
                // build 24/25: nobody created the mirror -- CREATE it ourselves.
                // "Local\<name>" lands in THIS session's BNO and the driver opens
                // it by full path (VdIpcOpenExisting).
                wchar_t own[64];
                if (capture) swprintf_s(own, 64, L"Local\\BaiZeRing%d", cable);
                else         swprintf_s(own, 64, L"Local\\BaiZeMic%d", cable);
                usedSection = own;
                // Keep every object we create for the lifetime of the process:
                //  * the driver may attach later (it polls), and
                //  * if we released it, the driver would keep its handle to the
                //    OLD object (Section != NULL => it stops re-opening) while we
                //    created a NEW one -- the two would never meet again.
                VdMirrorEntry& entry = mirrorRegistry()[own];
                if (entry.handle)
                {
                    mIpcFile = entry.handle;
                    // H5: this handle lives in the process-wide registry, so it is
                    // NOT ours to close -- mark it owned.  Leaving this false (as
                    // the pre-H5 code did) made the first instance that closed a
                    // *reused* mirror close the shared HANDLE out from under every
                    // other instance and leave a dead handle behind.
                    mIpcOwned = true;
                    wdmLog("  IPC: reuse [%ls] cable %d", own, cable);
                }
                else
                {
                    mIpcFile = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                                  PAGE_READWRITE, 0,
                                                  static_cast<DWORD>(sizeof(VD_SHARED_RING) +
                                                                     (1u << 19)),
                                                  own);
                    if (!mIpcFile)
                    {
                        const DWORD err = GetLastError();
                        wdmLog("  IPC: CreateFileMapping(%ls) failed 0x%08lx", own, err);
                        // setReason() is a narrow (vsnprintf) function: pass the
                        // error code, never a wide string.
                        setReason("IPC CreateFileMapping failed 0x%08lx", err);
                        if (mIpcWriterSem != nullptr)
                        {
                            ReleaseSemaphore(mIpcWriterSem, 1, nullptr);
                            CloseHandle(mIpcWriterSem);
                            mIpcWriterSem = nullptr;
                        }
                        return false;
                    }
                    entry.handle = mIpcFile;
                    mIpcOwned = true;
                    wdmLog("  IPC: created [%ls] cable %d (driver will open it)", own, cable);
                }
            }
        }

        mIpcBase = static_cast<BYTE*>(MapViewOfFile(mIpcFile,
                                                    FILE_MAP_READ | FILE_MAP_WRITE,
                                                    0, 0, 0));
        if (!mIpcBase)
        {
            // H5: keep the same rule as close() -- handles that came from (or were
            // put into) the registry stay open for the process lifetime, only a
            // handle we merely opened is ours to release.  Never remove the entry
            // from the registry: the driver may still hold the object.
            const DWORD err = GetLastError();
            if (mIpcFile && !mIpcOwned)
                CloseHandle(mIpcFile);
            mIpcFile  = nullptr;
            mIpcOwned = false;
            if (mIpcWriterSem != nullptr)
            {
                ReleaseSemaphore(mIpcWriterSem, 1, nullptr);
                CloseHandle(mIpcWriterSem);
                mIpcWriterSem = nullptr;
            }
            setReason("IPC MapViewOfFile failed 0x%08lx", err);
            return false;
        }
        mIpcShared = reinterpret_cast<VD_SHARED_RING*>(mIpcBase);
        mIpcMirror = mIpcBase + sizeof(VD_SHARED_RING);
        mIpcReadPos = 0;

        // 1.2.34 (audit #4): if this section is still fresh (Magic == 0), publish
        // an ownership claim (session id, pid, tick) so the driver can pick the
        // right session when several sessions hold same-named sections.  The CAS
        // on Magic guarantees we never write into a header the driver (or a
        // sibling instance) already owns.  Driver build 51 consumes the claim and
        // replaces the header with the real VD_SHARED_RING header (encoding the
        // owner session in Version>>16); an older driver ignores the claim.
        // SubFormat=READY is published last (full barrier).  Preserve any
        // direction bits a sibling instance already declared in Flags.
        if (mIpcShared->Magic == 0)
        {
            DWORD claimPid = GetCurrentProcessId();
            DWORD claimSid = 0;
            if (ProcessIdToSessionId(claimPid, &claimSid) &&
                claimSid >= 1 && claimSid <= 16)
            {
                volatile LONG* magic = reinterpret_cast<volatile LONG*>(&mIpcShared->Magic);
                if (InterlockedCompareExchange(magic,
                                               static_cast<LONG>(VD_SHARED_CLAIM_MAGIC), 0) == 0)
                {
                    const ULONG declaredDir =
                        static_cast<ULONG>(InterlockedCompareExchange(
                            reinterpret_cast<volatile LONG*>(&mIpcShared->Flags), 0, 0)) &
                        VD_IPC_DIR_MASK;
                    mIpcShared->Version       = VD_SHARED_VERSION_BASE;
                    mIpcShared->SampleRate    = claimSid;
                    mIpcShared->Channels      = claimPid;
                    mIpcShared->BitsPerSample = 0;
                    mIpcShared->BlockAlign    = 0;
                    mIpcShared->RingSize      = 0;
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&mIpcShared->Flags),
                                        static_cast<LONG>(declaredDir));
                    mIpcShared->WritePos      = static_cast<LONGLONG>(GetTickCount64());
                    mIpcShared->ReadPos       = 0;
                    mIpcShared->FormatSerial  = 0;
                    mIpcShared->SubFormat     = 0;
                    MemoryBarrier();
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&mIpcShared->SubFormat),
                                        static_cast<LONG>(VD_SHARED_CLAIM_READY));
                }
            }
        }

        // H4: record how much WE mapped/probed.  Everything that comes out of the
        // shared header is validated against this and can never exceed it.
        {
            MEMORY_BASIC_INFORMATION mbi = {};
            if (VirtualQuery(mIpcBase, &mbi, sizeof(mbi)) != 0 &&
                mbi.RegionSize > sizeof(VD_SHARED_RING))
                mIpcMappedBytes = static_cast<size_t>(mbi.RegionSize);
            else
                mIpcMappedBytes = sizeof(VD_SHARED_RING) + (1u << 19);
        }

        // M5: take the process-wide reference and declare the direction.  This
        // must happen before the handshake so another instance closing meanwhile
        // cannot clear our direction.
        holdIpcMirror(usedSection.empty() ? L"" : usedSection.c_str(), mIpcFile,
                      capture ? VD_IPC_DIR_READ : VD_IPC_DIR_WRITE, mIpcOwned);

        // H2 (1.2.9): NO Sleep() loop here any more.
        // P2-12 + 1.2.23: readIpcHeaderSafe() enforces odd/even seqlock on
        // build 38 while still accepting a steady odd serial (10 ms settle) on
        // driver build 37 so single-publish endpoints never stall at ready=0.
        ULONG initSerial = 0;
        WdmFormatSnapshot fmt;
        IpcHeaderReadStatus st = readIpcHeaderSafe(fmt, initSerial, true);
        if (st == IpcHeaderReadStatus::Ready && capture &&
            mIpcShared != nullptr && mIpcShared->WritePos == 0 &&
            syncIdleRenderEndpointFormat(deviceName, fmt.sampleRate, fmt.bits))
        {
            for (int waitPass = 0; waitPass < 12; ++waitPass)
            {
                Sleep(5);
                ULONG newSerial = 0;
                WdmFormatSnapshot newFmt;
                const IpcHeaderReadStatus st2 = readIpcHeaderSafe(newFmt, newSerial, true);
                if (st2 == IpcHeaderReadStatus::Ready && newSerial != initSerial)
                {
                    fmt = newFmt;
                    initSerial = newSerial;
                    break;
                }
            }
        }
        if (st == IpcHeaderReadStatus::Ready)
        {
            mSharedFormat = fmt;
            mLastFormatSerial = initSerial;
            publishFormat(fmt);
            mLatencyMs.store(capture ? mIpcJitterMs : kRenderChunkMs, std::memory_order_relaxed);
            mReady.store(true, std::memory_order_release);
        }
        else if (st == IpcHeaderReadStatus::Refused)
        {
            // H4: refuse to start the worker on a header we do not trust.
            const std::string why = reasonText();
            wdmLog("  IPC: REFUSED cable %d: %s", cable, why.c_str());
            close();
            return false;
        }
        else if (st == IpcHeaderReadStatus::InProgress)
        {
            wdmLog("  IPC: cable %d header updating -- finishing handshake on worker", cable);
            mLatencyMs.store(capture ? mIpcJitterMs : kRenderChunkMs, std::memory_order_relaxed);
        }
        else
        {
            wdmLog("  IPC: cable %d not attached yet (magic 0x%08lx) -- waiting on the worker",
                   cable, mIpcShared ? mIpcShared->Magic : 0UL);
            mLatencyMs.store(capture ? mIpcJitterMs : kRenderChunkMs, std::memory_order_relaxed);
        }

        // The direction was already declared through holdIpcMirror() above (M5:
        // reference-counted, never a bare "Flags = ...").
        mOpen.store(true, std::memory_order_release);
        wdmLog("  IPC: cable %d open (ready=%d)", cable, mReady.load() ? 1 : 0);
        return true;
    }

    // ---- WASAPI (exclusive, event-driven) ----
    wdmLog("WdmBridge::open WASAPI device=[%ls] capture=%d loopback=%d", deviceName, capture, loopback);
    // build 55 (P1-1): COM is owned by the enclosing WdmCapture::open /
    // WdmRender::open scope (ScopedCom) so calls made after this function
    // returns (GetService/Start) remain on an initialized apartment, while the
    // reference is balanced before the bridge can be retired on another thread.
    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr))
    {
        wdmLog("  CoCreateInstance MMDeviceEnumerator failed hr=0x%08x", hr);
        WdmBridge::close();
        return false;
    }

    IMMDeviceCollection* devices = nullptr;
    // Loopback capture opens a RENDER (Speaker) endpoint in shared loopback.
    const EDataFlow flow = loopback ? eRender : (capture ? eCapture : eRender);
    hr = enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &devices);
    if (FAILED(hr))
    {
        enumerator->Release();
        WdmBridge::close();
        return false;
    }

    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count; ++i)
    {
        IMMDevice* dev = nullptr;
        if (FAILED(devices->Item(i, &dev)))
            continue;
        IPropertyStore* props = nullptr;
        std::wstring name;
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
        if (_wcsicmp(name.c_str(), deviceName) == 0 ||
            wcsstr(name.c_str(), deviceName) != nullptr)
        {
            wdmLog("  matched endpoint [%u] name=[%ls]", i, name.c_str());
            mDevice = dev;
            break;
        }
        dev->Release();
    }
    if (!mDevice)
    {
        wdmLog("  device not found among %u %ls endpoints", count,
               flow == eRender ? L"render" : L"capture");
        // Diagnostic: if the endpoint exists but is DISABLED, say so -- a
        // disabled endpoint cannot be opened by WASAPI (VST-TO-WDM then keeps
        // showing "未连接").  IPC mode writes the ring directly and works
        // with a disabled cable.
        IMMDeviceCollection* disc = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_DISABLED, &disc)))
        {
            UINT dc = 0;
            disc->GetCount(&dc);
            for (UINT i = 0; i < dc; ++i)
            {
                IMMDevice* dev = nullptr;
                if (FAILED(disc->Item(i, &dev)))
                    continue;
                IPropertyStore* props = nullptr;
                std::wstring nm;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)))
                {
                    PROPVARIANT var;
                    PropVariantInit(&var);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) &&
                        var.vt == VT_LPWSTR)
                        nm = var.pwszVal;
                    PropVariantClear(&var);
                    props->Release();
                }
                if (!nm.empty() && (nm == deviceName ||
                                    wcsstr(nm.c_str(), deviceName) ||
                                    wcsstr(deviceName, nm.c_str())))
                    wdmLog("  -> it exists but is DISABLED in Windows; use IPC mode");
                dev->Release();
            }
            disc->Release();
        }
        devices->Release();
        enumerator->Release();
        WdmBridge::close();
        return false;
    }

    devices->Release();
    enumerator->Release();

    hr = mDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&mClient));
    if (FAILED(hr))
    {
        wdmLog("  Activate IAudioClient failed hr=0x%08x", hr);
        WdmBridge::close();
        return false;
    }

    hr = mClient->GetMixFormat(&mMixFormat);
    if (FAILED(hr))
    {
        // P1-7 (1.2.13): roll back instead of leaving the device + client open.
        wdmLog("  GetMixFormat failed hr=0x%08x", hr);
        setReason("WASAPI GetMixFormat failed hr=0x%08x", (unsigned)hr);
        WdmBridge::close();
        return false;
    }

    WdmFormatSnapshot fmt;
    fmt.sampleRate = static_cast<int>(mMixFormat->nSamplesPerSec);
    fmt.channels   = static_cast<int>(mMixFormat->nChannels);
    fmt.bits       = static_cast<int>(mMixFormat->wBitsPerSample);
    fmt.blockAlign = static_cast<int>(mMixFormat->nBlockAlign);
    fmt.isFloat    = 0;
    if (mMixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        const WAVEFORMATEXTENSIBLE* ext =
            reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mMixFormat);
        fmt.isFloat = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) ? 1 : 0;
    }
    else if (mMixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
    {
        fmt.isFloat = 1;
    }
    fmt.bytesPerFrame = fmt.channels * fmt.bits / 8;
    if (fmt.bytesPerFrame <= 0)
        fmt.bytesPerFrame = fmt.blockAlign;
    if (!fmt.valid())
    {
        // The engine handed us something the converters cannot represent (e.g. a
        // 20-bit packing or a 6-channel mix): refuse instead of decoding garbage.
        wdmLog("  unsupported mix format: %d Hz, %d ch, %d bits, tag=0x%04x",
               fmt.sampleRate, fmt.channels, fmt.bits, (int)mMixFormat->wFormatTag);
        setReason("WASAPI unsupported mix format %d ch / %d bit / tag 0x%04x",
                  fmt.channels, fmt.bits, (int)mMixFormat->wFormatTag);
        WdmBridge::close();     // P1-7: nothing below would ever clean this up
        return false;
    }
    publishFormat(fmt);
    wdmLog("  mix format: %d Hz, %d ch, %d bits, float=%d, tag=0x%04x",
           fmt.sampleRate, fmt.channels, fmt.bits, fmt.isFloat, (int)mMixFormat->wFormatTag);

    mEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!mEvent)
    {
        wdmLog("  CreateEvent failed err=%lu", GetLastError());
        setReason("CreateEvent failed err=%lu", GetLastError());
        WdmBridge::close();     // P1-7
        return false;
    }

    if (loopback)
    {
        // WASAPI shared loopback: captures exactly what is played to the
        // selected Speaker.  Loopback only exists in shared mode.
        hr = mClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                     AUDCLNT_STREAMFLAGS_LOOPBACK,
                                 kBufferDuration, 0, mMixFormat, nullptr);
    }
    else
    {
        // Exclusive + event-driven for the lowest WASAPI latency.
        hr = mClient->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                 kBufferDuration, 0, mMixFormat, nullptr);
        if (FAILED(hr))
        {
            // Some virtual endpoints reject exclusive mode
            // (AUDCLNT_E_UNSUPPORTED_FORMAT).  Fall back to shared
            // event-driven rendering, which works everywhere.
            wdmLog("  exclusive failed hr=0x%08x, falling back to shared", hr);
            hr = mClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                     kBufferDuration, 0, mMixFormat, nullptr);
        }
    }
    if (FAILED(hr))
    {
        // L1 (1.2.9): this passed a wchar_t* to %s.  In MSVC's CRT %s in a
        // narrow printf means char*, so a wide literal was read as bytes (and
        // terminated on the first 0x00 anyway) -- garbage in the log exactly
        // where the reason matters.  %ls is the wide specifier.
        wdmLog("  Initialize %ls failed hr=0x%08x", loopback ? L"loopback" : L"render", hr);
        setReason("WASAPI Initialize failed hr=0x%08x", (unsigned)hr);
        WdmBridge::close();     // P1-7
        return false;
    }
    hr = mClient->SetEventHandle(mEvent);
    if (FAILED(hr))
    {
        wdmLog("  SetEventHandle failed hr=0x%08x", hr);
        setReason("WASAPI SetEventHandle failed hr=0x%08x", (unsigned)hr);
        WdmBridge::close();     // P1-7
        return false;
    }

    mLatencyMs.store(static_cast<int>(kBufferDuration / 10000), std::memory_order_relaxed);   // 20 ms WASAPI buffer
    mReady.store(true, std::memory_order_release);
    mOpen.store(true, std::memory_order_release);
    return true;
}

void WdmBridge::parkLeakedBridge(std::shared_ptr<WdmBridge> bridge)
{
    if (!bridge)
        return;
    static std::mutex& mtx = *new std::mutex();
    static auto& parked = *new std::vector<std::shared_ptr<WdmBridge>>();
    std::lock_guard<std::mutex> lk(mtx);
    parked.push_back(std::move(bridge));
}

void WdmBridge::releaseBridgeComOnWorker()
{
    if (mClient)
    {
        IAudioClient* client = mClient;
        mClient = nullptr;
        vdReleaseComNow(client, true);
    }
    if (mDevice)
    {
        IMMDevice* device = mDevice;
        mDevice = nullptr;
        vdReleaseComNow(device, false);
    }
    if (mMixFormat)
    {
        CoTaskMemFree(mMixFormat);
        mMixFormat = nullptr;
    }
}

void WdmBridge::close()
{
    if (mLeaked.load(std::memory_order_acquire))
        return;
    // R-2: the worker released these before exiting; direct fallback only.
    releaseBridgeComOnWorker();
    if (mEvent)
    {
        CloseHandle(mEvent);
        mEvent = nullptr;
    }
    // M5 (1.2.9): release OUR direction reference instead of blindly writing
    // VD_IPC_DIR_NONE.  The old code cleared the direction that another live
    // instance (another track, another plug-in instance) was relying on.  See
    // holdIpcMirror() / releaseIpcDirection().
    releaseIpcDirection();
    if (mIpcBase)
    {
        UnmapViewOfFile(mIpcBase);
        mIpcBase = nullptr;
    }
    // H5: Only close handles that are NOT ours.  A mirror we created (or reused
    // from the process-wide registry) is deliberately kept open for the whole
    // process lifetime, because the driver attaches late and a reconnect must
    // meet the SAME object (see the create path in open()).  The pre-H5 code
    // closed mIpcFile unconditionally, which meant:
    //   * close() released the handle but the registry still held the stale
    //     value, so every later open() "reused" a dead HANDLE -> that direction
    //     stayed dead for the rest of the process, and
    //   * two bridges sharing one cached HANDLE double-closed it.
    // The view is still unmapped above; the object itself stays alive.
    if (mIpcFile && !mIpcOwned)
    {
        CloseHandle(mIpcFile);
    }
    if (mIpcWriterSem != nullptr)
    {
        ReleaseSemaphore(mIpcWriterSem, 1, nullptr);
        CloseHandle(mIpcWriterSem);
        mIpcWriterSem = nullptr;
    }
    mIpcFile  = nullptr;
    mIpcOwned = false;   // reset, so the next open() re-decides ownership
    mIpcShared = nullptr;
    mIpcMirror = nullptr;
    mIpcMappedBytes = 0;
    mIpcRingSize = 0;
    mIpcSectionName.clear();
    mIpcDirection = VD_IPC_DIR_NONE;
    mSharedFormatValid.store(false, std::memory_order_release);
    mOpen.store(false, std::memory_order_release);
    mReady.store(false, std::memory_order_release);
}

//------------------------------------------------------------------------------
// M5: reference-counted direction declaration.
//
// Flags in the shared header is a single word shared by every instance that
// talks to the same mirror.  Writing VD_IPC_DIR_NONE on close cut the direction
// off for everybody else.  It is now counted process-wide:
//   * the first live bridge declares the direction in the header,
//   * further bridges only raise the count,
//   * the count reaching zero clears the header (the driver resyncs its
//     direction on reopen anyway).
// Only ever called from open()/close(), never from an audio thread.
//------------------------------------------------------------------------------
static void atomicUpdateIpcFlags(VD_SHARED_RING* shared, ULONG clearMask, ULONG setMask)
{
    if (shared == nullptr)
        return;
    volatile LONG* pFlags = reinterpret_cast<volatile LONG*>(&shared->Flags);
    for (;;)
    {
        const LONG cur = *pFlags;
        const LONG nxt = static_cast<LONG>((static_cast<ULONG>(cur) & ~clearMask) | setMask);
        if (InterlockedCompareExchange(pFlags, nxt, cur) == cur)
            break;
    }
}

void WdmBridge::holdIpcMirror(const wchar_t* name, HANDLE file, LONG direction, bool owned)
{
    mIpcRefFile = file;
    mIpcSectionName = name ? name : L"";
    mIpcRefHeld = true;

    LONG refs = 1;
    {
        std::lock_guard<std::mutex> lk(mirrorRegistryMutex());
        VdMirrorEntry& entry = mirrorRegistry()[mIpcSectionName];
        // BUG-3 (1.2.31): only cache an owned CreateFileMapping handle; a non-owned
        // OpenFileMapping handle will be CloseHandle()'d by close() and must not be reused.
        if (owned && entry.handle == nullptr)
            entry.handle = file;
        ++entry.refCount;
        entry.direction = direction;
        refs = entry.refCount;

        // Declare the direction atomically so we never race with the kernel's
        // InterlockedAnd(~VD_IPC_FLAG_RESET_REQUEST).
        mIpcDirection = direction;
        atomicUpdateIpcFlags(mIpcShared,
                             static_cast<ULONG>(VD_IPC_DIR_MASK),
                             static_cast<ULONG>(direction) & VD_IPC_DIR_MASK);
    }
    wdmLog("  IPC: mirror refs=%ld direction=%ld", refs, (long)direction);
}

void WdmBridge::releaseIpcDirection()
{
    if (!mIpcRefHeld)
        return;

    std::lock_guard<std::mutex> lk(mirrorRegistryMutex());
    bool lastUser = false;
    auto it = mirrorRegistry().find(mIpcSectionName);
    if (it != mirrorRegistry().end())
    {
        if (it->second.refCount > 0)
            --it->second.refCount;
        if (it->second.refCount == 0)
        {
            lastUser = true;
            if (it->second.handle == nullptr)
                mirrorRegistry().erase(it);
        }
    }
    mIpcRefHeld = false;
    mIpcRefFile = nullptr;

    // Only the LAST live user clears the direction, inside mirrorRegistryMutex()
    // and with CAS so a concurrent holdIpcMirror() or kernel reset clear cannot race.
    if (lastUser && mIpcShared != nullptr)
    {
        atomicUpdateIpcFlags(mIpcShared,
                             static_cast<ULONG>(VD_IPC_DIR_MASK),
                             VD_IPC_DIR_NONE);
    }
}

void WdmBridge::reassertIpcDirection()
{
    if (!mIpcRefHeld || mIpcShared == nullptr || mIpcDirection == VD_IPC_DIR_NONE)
        return;

    std::lock_guard<std::mutex> lk(mirrorRegistryMutex());
    atomicUpdateIpcFlags(mIpcShared,
                         static_cast<ULONG>(VD_IPC_DIR_MASK),
                         static_cast<ULONG>(mIpcDirection) & VD_IPC_DIR_MASK);
}

//------------------------------------------------------------------------------
// H4: validate everything the shared header claims.
//
// The pre-1.2.9 code only checked "> 0" (and even then silently fell back to
// 48k/24-bit/2ch), so a header with Channels = 7 or BlockAlign = 1 made the
// worker size its chunk buffer from one field and decode with another -> heap
// overflow write.  The rules are the driver's own format contract:
//   Channels   in {1, 2}
//   Bits       in {16, 24, 32}
//   BlockAlign == Channels * Bits / 8
//   RingSize   is a power of two AND matches the section WE mapped
// Anything else is refused: the worker never starts, and (for the capture
// direction) the caller falls back to WASAPI; the render direction reports the
// reason to the UI/log.
//------------------------------------------------------------------------------
bool WdmBridge::ipcRingSizeOk(ULONG headerRingSize) const
{
    if (headerRingSize == 0)
        return false;
    if ((headerRingSize & (headerRingSize - 1)) != 0)
        return false;                                  // not a power of two
    if (headerRingSize < kMinIpcRingBytes)
        return false;                                  // implausibly small ring
    if (mIpcMappedBytes < sizeof(VD_SHARED_RING))
        return false;
    const size_t mapRing = mIpcMappedBytes - sizeof(VD_SHARED_RING);
    if (headerRingSize > mapRing)
        return false;                                  // would address past the view
    return true;
}

bool WdmBridge::validateIpcHeader(WdmFormatSnapshot& out)
{
    if (mIpcShared == nullptr || mIpcMirror == nullptr)
    {
        setReason("IPC not mapped");
        return false;
    }
    if (mIpcShared->Magic != VD_SHARED_MAGIC)
    {
        setReason("IPC bad magic 0x%08lx (driver not attached)", mIpcShared->Magic);
        return false;
    }
    // The high 16 bits of Version carry the owner session (driver build 51);
    // only the low 16 bits are the real header version (>= 2).
    if ((mIpcShared->Version & 0xFFFFu) < VD_SHARED_VERSION_BASE)
    {
        // Version 1 headers have no FormatSerial/SubFormat; the driver stopped
        // producing them in build 12, and guessing a format from a v1 header is
        // exactly the "decode with the wrong layout" bug.
        setReason("IPC unsupported header version %lu", mIpcShared->Version);
        return false;
    }

    const ULONG ringSize = mIpcShared->RingSize;
    if (!ipcRingSizeOk(ringSize))
    {
        setReason("IPC RingSize 0x%lx invalid (power of two, >= %lu, must fit our %llu-byte mapping)",
                  ringSize, (unsigned long)kMinIpcRingBytes,
                  (unsigned long long)mIpcMappedBytes);
        return false;
    }

    const ULONG rawSub = mIpcShared->SubFormat;
    if (rawSub != VD_SUBFORMAT_PCM && rawSub != VD_SUBFORMAT_FLOAT)
    {
        setReason("IPC unsupported SubFormat %lu", (unsigned long)rawSub);
        return false;
    }

    WdmFormatSnapshot fmt;
    fmt.sampleRate = static_cast<int>(mIpcShared->SampleRate);
    fmt.channels   = static_cast<int>(mIpcShared->Channels);
    fmt.bits       = static_cast<int>(mIpcShared->BitsPerSample);
    fmt.blockAlign = static_cast<int>(mIpcShared->BlockAlign);
    fmt.isFloat    = (rawSub == VD_SUBFORMAT_FLOAT) ? 1 : 0;
    fmt.bytesPerFrame = fmt.channels * fmt.bits / 8;

    if (fmt.channels != 1 && fmt.channels != 2)
    {
        setReason("IPC Channels %d not in {1,2}", fmt.channels);
        return false;
    }
    if (fmt.bits != 16 && fmt.bits != 24 && fmt.bits != 32)
    {
        setReason("IPC BitsPerSample %d not in {16,24,32}", fmt.bits);
        return false;
    }
    if (fmt.blockAlign != fmt.channels * fmt.bits / 8)
    {
        setReason("IPC BlockAlign %d != Channels*Bits/8 (%d)",
                  fmt.blockAlign, fmt.channels * fmt.bits / 8);
        return false;
    }
    if (fmt.sampleRate < 8000 || fmt.sampleRate > 768000)
    {
        // The driver may not have published a format yet (no stream opened):
        // that is NOT an error, the driver will bump FormatSerial when it does.
        // Until then assume the endpoint default 48 kHz / 24-bit / 2 ch, which is
        // what the driver itself falls back to.
        wdmLog("  IPC: no endpoint format published yet (rate=%d) -> assuming 48000/24/2",
               fmt.sampleRate);
        fmt.sampleRate = 48000;
        fmt.channels   = 2;
        fmt.bits       = 24;
        fmt.blockAlign = 6;
        fmt.isFloat    = 0;
        fmt.bytesPerFrame = 6;
    }
    if (!fmt.valid())
    {
        setReason("IPC format failed final validation (%d Hz / %d ch / %d bit / align %d)",
                  fmt.sampleRate, fmt.channels, fmt.bits, fmt.blockAlign);
        return false;
    }

    mIpcRingSize = ringSize;
    out = fmt;
    return true;
}

//------------------------------------------------------------------------------
// build 12: endpoint format adaptation.
//
// The endpoints accept 44.1..192 kHz with 16/24/32-bit PCM or 32-bit float, and
// the format can change at any time (sound panel setting, a DAW opening the
// endpoint in exclusive mode, ...).  The driver publishes the live format in the
// IPC mirror header and bumps FormatSerial.
//
// 1.2.9 CHANGES:
//   * M3 -- this now runs on the WORKER threads only (never in processBlock) and
//     publishes ONE validated POD snapshot that the audio thread reads
//     atomically.  The five former members could tear between the chunk-size and
//     the converter, which is the heap-overflow-write class this removes.
//   * H4 -- the new header is re-validated with the same rules as open(); a
//     header that fails is refused (Reason set) instead of being adopted, and
//     the snapshot keeps its last good value.
//   * M4 -- the plugin no longer touches WritePos/ReadPos.  It sets the reset
//     REQUEST bit in Flags (the driver polls it in VdIpcCopy() and resets the
//     pair itself, without the plugin touching FormatSerial).
//------------------------------------------------------------------------------
WdmBridge::IpcHeaderReadStatus WdmBridge::readIpcHeaderSafe(
    WdmFormatSnapshot& outFmt, ULONG& outSerial, bool allowBriefWait)
{
    if (mIpcShared == nullptr || mIpcShared->Magic != VD_SHARED_MAGIC)
    {
        mOddPendingSerial = 0;
        return IpcHeaderReadStatus::NotAttached;
    }

    ULONG serialBefore = mIpcShared->FormatSerial;
    if ((serialBefore & 1u) != 0)
    {
        if (allowBriefWait)
        {
            // On build 38, FormatSerial is only odd for microseconds inside
            // PublishEndpointFormat().  Wait briefly up to 10 ms; if it stays at
            // the exact same odd value, the loaded driver is build 37 (single
            // increment per format publish), which is safe to read as steady.
            for (int tries = 0; tries < 5; ++tries)
            {
                Sleep(2);
                if (mIpcShared == nullptr || mIpcShared->Magic != VD_SHARED_MAGIC)
                    return IpcHeaderReadStatus::NotAttached;
                const ULONG cur = mIpcShared->FormatSerial;
                if ((cur & 1u) == 0)
                {
                    serialBefore = cur;
                    break;
                }
                if (cur != serialBefore)
                {
                    serialBefore = cur;
                    continue;
                }
            }
        }
        else
        {
            if (serialBefore == mLastFormatSerial)
                return IpcHeaderReadStatus::InProgress;
            const ULONGLONG now = GetTickCount64();
            if (serialBefore != mOddPendingSerial)
            {
                mOddPendingSerial = serialBefore;
                mOddPendingSince  = now;
                return IpcHeaderReadStatus::InProgress;
            }
            if (now - mOddPendingSince < 12)
                return IpcHeaderReadStatus::InProgress;
        }
    }

    mOddPendingSerial = 0;
    MemoryBarrier();
    const bool valid = validateIpcHeader(outFmt);
    MemoryBarrier();

    const ULONG serialAfter = mIpcShared->FormatSerial;
    if (serialAfter != serialBefore)
        return IpcHeaderReadStatus::InProgress;

    outSerial = serialAfter;
    return valid ? IpcHeaderReadStatus::Ready : IpcHeaderReadStatus::Refused;
}

void WdmBridge::refreshIpcFormat()
{
    if (mIpcShared == nullptr)
        return;

    if (mIpcShared->FormatSerial == mLastFormatSerial)
        return;

    WdmFormatSnapshot fmt;
    ULONG serialAfter = 0;
    const IpcHeaderReadStatus st = readIpcHeaderSafe(fmt, serialAfter, false);
    if (st == IpcHeaderReadStatus::NotAttached || st == IpcHeaderReadStatus::InProgress)
        return;
    if (st == IpcHeaderReadStatus::Refused)
    {
        // Refuse the new format: keep the last good snapshot and tell the UI.
        const std::string why = reasonText();
        wdmLog("  IPC: format update REFUSED (serial %lu): %s",
               (unsigned long)serialAfter, why.c_str());
        mLastFormatSerial = serialAfter;   // do not retry the same bad serial
        return;
    }

    const WdmFormatSnapshot prev = fmtSnapshot();
    mLastFormatSerial = serialAfter;

    if (prev.valid() && prev.sampleRate == fmt.sampleRate &&
        prev.channels == fmt.channels && prev.bits == fmt.bits &&
        prev.blockAlign == fmt.blockAlign && prev.isFloat == fmt.isFloat)
    {
        mSharedFormat = fmt;
        mSharedFormatValid.store(true, std::memory_order_release);
        return;                         // serial bumped, format unchanged
    }

    mSharedFormat = fmt;
    mSharedFormatValid.store(true, std::memory_order_release);
    publishFormat(fmt);

    // Byte layout and/or rate changed: drop the mirror cursor so nothing splices
    // two different layouts together, and restart the interpolation state.
    mIpcReadPos = 0;
    mFormatChanged.store(1, std::memory_order_release);

    // M4 / P1-6: ask the DRIVER to reset WritePos/ReadPos as a pair via bit 31
    // of Flags.  Never mutate FormatSerial from the plugin side -- the driver
    // owns FormatSerial exclusively and polls Flags every 2 ms in VdIpcCopy().
    if (mIpcShared != nullptr)
    {
        atomicUpdateIpcFlags(mIpcShared, 0, VD_IPC_FLAG_RESET_REQUEST);
    }

    // H7: drainFormatLog() runs on this worker thread (never on the audio thread).
    publishFormatLog(fmt.sampleRate, fmt.channels, fmt.bits, fmt.isFloat != 0,
                     mLastFormatSerial);
}

//------------------------------------------------------------------------------
// H7: format-change logging without file I/O on the audio thread.
//
// refreshIpcFormat() is called from readFrames()/writeFrames(), i.e. from inside
// processBlock().  It used to call wdmLog() right there, which does
// GetTempPathW + fopen + fputs + fclose -- file I/O in the render callback.  At a
// format change that stalls the callback for far longer than a block and comes
// out as a click/crackle.  So now:
//   audio thread  -> publishFormatLog()  (a few atomic stores, never blocks)
//   worker thread -> drainFormatLog()    (does the real wdmLog)
// Lock-free SPSC ring, release/acquire ordered, drop-on-full.
//------------------------------------------------------------------------------
void WdmBridge::publishFormatLog(int rate, int channels, int bits, bool isFloat,
                                 unsigned long serial)
{
    const unsigned w = mFmtLogWrite.load(std::memory_order_relaxed);
    const unsigned r = mFmtLogRead.load(std::memory_order_acquire);
    if (w - r >= kFmtLogSlots)
        return;                     // worker is behind; diagnostics -> drop it

    FormatLogEntry& e = mFmtLog[w % kFmtLogSlots];
    e.rate     = rate;
    e.channels = channels;
    e.bits     = bits;
    e.isFloat  = isFloat ? 1 : 0;
    e.serial   = serial;
    // Release: the entry above must be visible before the worker sees the bump.
    mFmtLogWrite.store(w + 1, std::memory_order_release);
}

void WdmBridge::drainFormatLog()
{
    for (;;)
    {
        const unsigned r = mFmtLogRead.load(std::memory_order_relaxed);
        if (r == mFmtLogWrite.load(std::memory_order_acquire))
            return;

        const FormatLogEntry& e = mFmtLog[r % kFmtLogSlots];
        wdmLog("  IPC: endpoint format -> %d Hz / %d ch / %d bit%s (serial %lu)",
               e.rate, e.channels, e.bits, e.isFloat ? " float" : "",
               (unsigned long)e.serial);
        // Release: tells the producer the slot is free again.
        mFmtLogRead.store(r + 1, std::memory_order_release);
    }
}

//==============================================================================
// WdmCapture
//==============================================================================
WdmCapture::WdmCapture() : mCapture(nullptr), mThread(nullptr), mRun(0)
{
    mRing.init(kRingBytes);
    mScratchPtrs.resize(2, nullptr);
    mFadeLast[0].store(0.0f);
    mFadeLast[1].store(0.0f);
    prepare(4096);
}

WdmCapture::~WdmCapture()
{
    close();
}

// O1 (1.2.9) + BUG-2 (1.2.31): idempotent reserve so prepareToPlay() never
// re-allocates or resets buffers while the audio thread may be reading.
void WdmCapture::prepare(int maxFrames)
{
    if (maxFrames <= 0)
        return;
    if (mPrepareFrames >= maxFrames && !mScratchInterleaved.empty())
        return;
    // build 55 (P1-2): never reallocate while readFrames() may be touching the
    // vectors.  New callbacks see the flag and return silence; once in-flight
    // callbacks finish, prepare() owns the buffers exclusively.
    WdmPrepareExclusiveScope exclusive(mPrepareGrowing);
    while (mAudioCallCount.load(std::memory_order_seq_cst) != 0)
        Sleep(0);

    mPrepareFrames = maxFrames;
    const int maxCh = 2;
    // Pre-reserve up to 24x resampling (192 kHz endpoint <-> 8 kHz host) +
    // resampler carry margin so readFrames() never allocates on the audio thread.
    const size_t maxSrcFrames =
        (static_cast<size_t>(maxFrames) + static_cast<size_t>(kResampleMaxCarry)) * 24 + 64;
    mScratchInterleaved.assign(maxSrcFrames * maxCh + 1, 0.0f);
    mScratchPtrs.resize(static_cast<size_t>(maxCh), nullptr);
    for (int ch = 0; ch < maxCh; ++ch)
    {
        if (mResampleIn[ch].size() < maxSrcFrames)
            mResampleIn[ch].resize(maxSrcFrames, 0.0f);
        // P1-3 (1.2.12): reserve the carry here so readFrames() never allocates.
        mCarryIn[ch].assign(static_cast<size_t>(kResampleMaxCarry), 0.0f);
    }
    mCarryFrames.store(0, std::memory_order_relaxed);
}

bool WdmCapture::open(const wchar_t* deviceName, WdmMode mode, bool loopback)
{
    // build 55 (P1-1): balance COM at the end of THIS open scope (covers both
    // WdmBridge::open and the subsequent GetService/Start calls).
    ScopedCom openCom;
    if (!openCom.usable())
    {
        setReason("CoInitializeEx failed hr=0x%08x", (unsigned)openCom.result());
        return false;
    }

    if (!WdmBridge::open(deviceName, true, mode, loopback))
        return false;

    mWasapiLoopback = (mode == WdmMode::WasapiExclusive) ? loopback : false;
    mWasapiLoopbackIdle.store(false, std::memory_order_relaxed);

    if (mode == WdmMode::WasapiExclusive)
    {
        // P1-7 (1.2.13): every early failure used to leave the device, the
        // client, the mix format and the event open for the lifetime of the
        // object -- a leak per failed open(), and a stale format published to the
        // UI.  Roll the bridge back on each exit.
        HRESULT hr = mClient->GetService(IID_PPV_ARGS(&mCapture));
        if (FAILED(hr))
        {
            wdmLog("  WdmCapture::open: GetService(IAudioCaptureClient) hr=0x%08x", hr);
            setReason("WASAPI GetService failed hr=0x%08x", (unsigned)hr);
            WdmBridge::close();
            return false;
        }
        hr = mClient->Start();
        if (FAILED(hr))
        {
            wdmLog("  WdmCapture::open: IAudioClient::Start hr=0x%08x", hr);
            setReason("WASAPI Start failed hr=0x%08x", (unsigned)hr);
            if (mCapture) { mCapture->Release(); mCapture = nullptr; }
            WdmBridge::close();
            return false;
        }
    }

    InterlockedExchange(&mRun, 1);
    mThread = CreateThread(nullptr, 0, captureThreadProc, this, 0, nullptr);
    if (!mThread)
    {
        // The worker is what finishes the IPC handshake and copies the mirror, so
        // without it the bridge can never become usable: undo everything.
        InterlockedExchange(&mRun, 0);
        // P0-9: release the COM capture client created above before closing.
        if (mCapture)
        {
            IAudioCaptureClient* cap = mCapture;
            mCapture = nullptr;
            vdReleaseComNow(cap, false);
        }
        WdmBridge::close();
        return false;
    }
    return true;
}

void WdmCapture::close()
{
    InterlockedExchange(&mRun, 0);

    // P0-3 (1.2.12): once close() has abstained from tearing the bridge down
    // (the worker refused to stop), it must stay abstained.  A second call (for
    // example the destructor after an explicit close()) would otherwise release
    // mCapture and unmap the IPC view under the still-running worker.
    if (mLeaked.load(std::memory_order_acquire))
        return;

    if (mThread)
    {
        SetEvent(mEvent);
        // M6 (1.2.9): the return value MUST be checked.  Ignoring a timeout meant
        // CloseHandle() dropped our only handle on a still-running thread and the
        // object (mRing, the IPC view, ...) could be destroyed while the thread
        // was using it -- use-after-free, and the thread then wrote into freed
        // heap.  Now: if the thread does not stop in time we release the HANDLE
        // but LEAK this object on purpose (the caller must drop its shared_ptr;
        // see the retired-bridge list in the processors).  Leaking a bridge that
        // failed to stop is bounded and far better than corrupting memory.
        const DWORD wait = WaitForSingleObject(mThread, kThreadJoinTimeoutMs);
        if (wait == WAIT_OBJECT_0)
        {
            CloseHandle(mThread);
            mThread = nullptr;
        }
        else
        {
            // P0-3 (1.2.12): the worker is STILL RUNNING.  It reads mIpcShared,
            // mIpcMirror, mRing and mCapture on every iteration, so releasing
            // mCapture or calling WdmBridge::close() here (that unmaps the shared
            // section and nulls mIpcShared/mIpcBase) turns the next worker
            // iteration into a use-after-free / unmapped-page fault inside the
            // host.  Leak the handle and the whole bridge on purpose: a bounded
            // leak is the only safe outcome once the join has timed out.
            wdmLog("WdmCapture::close: worker did not exit in %lu ms (wait=0x%lx) -- leaking this bridge",
                   (unsigned long)kThreadJoinTimeoutMs, (unsigned long)wait);
            CloseHandle(mThread);
            mThread = nullptr;
            mLeaked.store(true, std::memory_order_release);
            return;                      // P0-3: no teardown while the worker lives
        }
    }
    teardown();
}

// P0-3 (1.2.12): everything that is only safe once the worker thread is gone.
void WdmCapture::teardown()
{
    if (mCapture)
    {
        IAudioCaptureClient* cap = mCapture;
        mCapture = nullptr;
        vdReleaseComNow(cap, false);
    }
    WdmBridge::close();
}

DWORD WINAPI WdmCapture::captureThreadProc(LPVOID p)
{
    static_cast<WdmCapture*>(p)->captureThread();
    return 0;
}

//------------------------------------------------------------------------------
// H2 (1.2.9): the IPC handshake used to be a 100 x Sleep(50) loop inside open(),
// which blocked the caller (the editor's device change / the host's
// prepareToPlay) for up to 5 seconds and -- together with the bridge mutex --
// stalled the audio thread as well.  It now runs here, on the worker thread:
// non-blocking for everybody else, and it keeps polling until the driver
// attaches (the mirror is created by us and the driver may come later).
//------------------------------------------------------------------------------
bool WdmCapture::ipcHandshakeOnWorker()
{
    for (;;)
    {
        if (InterlockedCompareExchange(&mRun, 1, 1) != 1)
            return false;                       // shutting down

        VD_SHARED_RING* shared = mIpcShared;
        if (shared != nullptr && shared->Magic == VD_SHARED_MAGIC)
        {
            // Re-assert our direction bit in case the driver just initialized it.
            reassertIpcDirection();

            WdmFormatSnapshot fmt;
            ULONG serialAfter = 0;
            const IpcHeaderReadStatus st = readIpcHeaderSafe(fmt, serialAfter, true);
            if (st == IpcHeaderReadStatus::Refused)
            {
                const std::string why = reasonText();
                wdmLog("  IPC capture: header REFUSED (worker not started): %s", why.c_str());
                return false;                   // H4: never start on a bad header
            }
            if (st == IpcHeaderReadStatus::Ready)
            {
                mSharedFormat = fmt;
                mLastFormatSerial = serialAfter;
                publishFormat(fmt);
                mFormatChanged.store(1, std::memory_order_release);
                mReady.store(true, std::memory_order_release);
                wdmLog("  IPC capture: cable %d ready, %d Hz / %d ch / %d bit%s (serial %lu)",
                       mIpcCable, fmt.sampleRate, fmt.channels, fmt.bits,
                       fmt.isFloat ? " float" : "", (unsigned long)mLastFormatSerial);
                return true;
            }
            Sleep(2);
            continue;
        }
        Sleep(25);                              // worker thread waiting on driver attach
    }
}

void WdmCapture::captureThread()
{
    // build 35 (1.2.13): get out of the normal scheduler's way before the first
    // Sleep(1) poll (see the AudioThreadPriority note).
    AudioThreadPriority prio;
    prio.acquire();

    if (mMode == WdmMode::IpcSharedMemory)
    {
        // H2/M4 (1.2.9): finish the handshake HERE (open() no longer waits) and
        // then copy, once per iteration, from ONE validated format snapshot.
        if (!ipcHandshakeOnWorker())
        {
            // Header was refused after open() had already published this bridge.
            // The worker cannot join itself, so release the IPC mapping/direction
            // and the Mic writer semaphore directly on its own thread and mark
            // the bridge closed/unready; openWorker() will then rebuild it.
            if (InterlockedCompareExchange(&mRun, 1, 1) == 1)
                WdmBridge::close();
            return;
        }

        // build 57 (OPT-7): acquire 1 ms granularity only while active; idle
        // pollSleep() releases it around the 8 ms low-power wait below.
        ScopedTimerResolution timerRes;
        timerRes.enter();

        WdmFormatSnapshot fmt = mSharedFormat;
        ULONG chunkFrames = 0;
        ULONG chunkBytes  = 0;
        ULONG jitterBytes = 0;
        std::vector<BYTE>  data;
        std::vector<float> convBuf;
        auto recompute = [&](const WdmFormatSnapshot& f)
        {
            const ULONG frames = static_cast<ULONG>(f.sampleRate / 200);   // 5 ms
            chunkFrames = frames ? frames : 1;
            const ULONG bpf = static_cast<ULONG>(f.bytesPerFrame > 0 ? f.bytesPerFrame : 1);
            chunkBytes  = chunkFrames * bpf;
            // H4: never plan more than the ring can hold -- mIpcMappedBytes and
            // the validated RingSize are the hard bounds.
            const ULONG ringSize = mIpcShared ? mIpcShared->RingSize : 0;
            if (ringSize > sizeof(VD_SHARED_RING) && mIpcMappedBytes > sizeof(VD_SHARED_RING))
            {
                const ULONG maxRing = static_cast<ULONG>(
                    vdMin<size_t>(ringSize, mIpcMappedBytes - sizeof(VD_SHARED_RING)));
                if (chunkBytes > maxRing / 4)
                {
                    // P0-8: clamp whole frames first, then derive chunkBytes, so
                    // chunkFrames / chunkBytes / data / convBuf stay consistent
                    // and formatToFloat never reads past data.
                    const ULONG maxChunkFrames = vdMax<ULONG>(1, (maxRing / 4) / bpf);
                    chunkFrames = vdMin(chunkFrames, maxChunkFrames);
                    chunkBytes = chunkFrames * bpf;
                }
            }
            jitterBytes = static_cast<ULONG>(
                (static_cast<ULONGLONG>(f.sampleRate) * f.bytesPerFrame * mIpcJitterMs) / 1000);
            try
            {
                data.assign(chunkBytes, 0);
                convBuf.assign(static_cast<size_t>(chunkFrames) * f.channels, 0.0f);
            }
            catch (const std::bad_alloc&)
            {
                // H4: a hostile/huge header must not take the worker down.
                wdmLog("  IPC capture: bad_alloc for chunk %lu B / %lu frames -- retrying later",
                       (unsigned long)chunkBytes, (unsigned long)chunkFrames);
                data.clear();
                convBuf.clear();
            }
        };
        recompute(fmt);

        // build 35 (1.2.13) + 1.2.22/1.2.23: adaptive jitter depth (15..60 ms)
        // with cooldown hysteresis + quiet-frame trim step-down.
        unsigned  lastUnderruns       = 0;
        unsigned  lastLoggedUnderruns = 0;
        unsigned  lastLoggedDrops     = 0;
        unsigned  lastLoggedOversized = 0;
        ULONGLONG lastAdaptTick       = GetTickCount64();
        ULONGLONG lastLogTick         = lastAdaptTick;
        ULONGLONG cleanMs             = 0;
        ULONGLONG cleanCooldownMs     = 10000;
        ULONGLONG lastStepDownTick    = 0;
        LONG64    pendingTrimBytes    = 0;
        ULONGLONG trimArmedTick       = 0;
        LONG64    prevWp              = mIpcShared ? mIpcShared->WritePos : 0;
        ULONGLONG lastWpAdvanceTick   = lastAdaptTick;
        ULONGLONG intervalCopiedBytes = 0;
        bool      sawIdleInTick       = false;
        bool      adaptArmed          = false;
        bool      waitingForFill      = false;
        bool      pendingResetAck     = false;

        auto idlePollSleep = [&](ULONGLONG nowTicks)
        {
            if (nowTicks - lastWpAdvanceTick >= 100)
            {
                timerRes.leave();
                Sleep(8);
            }
            else
            {
                timerRes.enter();
                Sleep(1);
            }
        };

        while (InterlockedCompareExchange(&mRun, 1, 1) == 1)
        {
            drainFormatLog();

            refreshIpcFormat();
            const WdmFormatSnapshot cur = fmtSnapshot();
            if (cur.sequence != fmt.sequence || cur.sampleRate != fmt.sampleRate ||
                cur.channels != fmt.channels || cur.blockAlign != fmt.blockAlign)
            {
                timerRes.enter();
                const bool rateOrChansChanged = (cur.sampleRate != fmt.sampleRate || cur.channels != fmt.channels);
                fmt = cur;
                mFormatChanged.store(0, std::memory_order_release);
                recompute(fmt);
                adaptArmed = false;
                waitingForFill = false;
                intervalCopiedBytes = 0;
                if (rateOrChansChanged)
                {
                    // P0-9 / R-5: never touch mRead from the producer thread;
                    // ask the consumer to drop only data older than this write
                    // cursor so newly arrived new-format audio is preserved.
                    mRingDiscardTarget.store(mRing.writePos(), std::memory_order_release);
                    mRingDiscardRequest.store(1, std::memory_order_release);
                }
                // build 55 (P2-1): wait for the kernel to acknowledge the reset
                // request bit without timing out after 40 ms.  Until it is clear
                // we skip copying and never align mIpcReadPos to a pre-reset head.
                if ((mIpcShared->Flags & VD_IPC_FLAG_RESET_REQUEST) != 0)
                {
                    pendingResetAck = true;
                }
                else
                {
                    mIpcReadPos = 0;
                }
                wdmLog("  IPC capture: chunks re-derived -> %d Hz / align %d / %lu bytes",
                       fmt.sampleRate, fmt.blockAlign, (unsigned long)chunkBytes);
            }
            if (pendingResetAck)
            {
                if (mIpcShared == nullptr ||
                    (mIpcShared->Flags & VD_IPC_FLAG_RESET_REQUEST) != 0)
                {
                    timerRes.enter();
                    Sleep(2);
                    continue;
                }
                pendingResetAck = false;
                mIpcReadPos = 0;
            }
            if (data.empty() || convBuf.empty() || !fmt.valid())
            {
                Sleep(10);      // retry the allocation later
                continue;
            }

            const ULONGLONG now = GetTickCount64();
            const LONG64 wp = mIpcShared->WritePos;
            if (wp != prevWp)
            {
                prevWp = wp;
                lastWpAdvanceTick = now;
                timerRes.enter();   // audio resumed: restore 1 ms Sleep granularity
            }
            else if (now - lastWpAdvanceTick >= 40)
            {
                // Driver WritePos has stopped advancing: Windows Play endpoint is
                // idle/paused, so DAW readFrames() underruns are silence, not jitter.
                sawIdleInTick = true;
            }

            // ---- Adaptive jitter depth (15..60 ms) + 10 s counter line -------
            if (now - lastAdaptTick >= 1000)
            {
                lastAdaptTick = now;
                const unsigned under = mUnderruns.load(std::memory_order_relaxed);
                const ULONGLONG oneSecBytes =
                    static_cast<ULONGLONG>(fmt.sampleRate) * fmt.bytesPerFrame;
                const bool activeSecond =
                    adaptArmed && !sawIdleInTick &&
                    (now - lastWpAdvanceTick < 40) &&
                    (intervalCopiedBytes >= oneSecBytes / 2);

                if (!activeSecond)
                {
                    // Idle/paused or still warming up: keep baseline synced, no bump.
                    lastUnderruns = under;
                    cleanMs = 0;
                    if (now - lastWpAdvanceTick >= 1000)
                    {
                        pendingTrimBytes = 0;
                        cleanCooldownMs = 10000;
                        if (mIpcJitterMs != kJitterMinMs)
                        {
                            mIpcJitterMs = kJitterMinMs;
                            mLatencyMs.store(mIpcJitterMs, std::memory_order_relaxed);
                            recompute(fmt);
                            wdmLog("  IPC capture: idle -> jitter buffer reset to %d ms",
                                   mIpcJitterMs);
                        }
                        // Drain/advance mIpcReadPos to wp and wait for jitterBytes of
                        // *new* audio before pulling again (never rewind and replay old
                        // paused audio every 1 s!).
                        if (mIpcReadPos != wp && mIpcReadPos != 0)
                            mIpcReadPos = wp;
                        adaptArmed = false;
                        waitingForFill = true;
                    }
                }
                else if (under != lastUnderruns)
                {
                    lastUnderruns = under;
                    cleanMs = 0;
                    pendingTrimBytes = 0;
                    if (lastStepDownTick != 0 && (now - lastStepDownTick) < 20000)
                        cleanCooldownMs = vdMin<ULONGLONG>(60000, cleanCooldownMs * 2);
                    if (mIpcJitterMs + kJitterStepMs <= kJitterMaxMs)
                    {
                        mIpcJitterMs += kJitterStepMs;
                        mLatencyMs.store(mIpcJitterMs, std::memory_order_relaxed);
                        recompute(fmt);
                        // P1-2.1: never rewind mIpcReadPos (that replayed up to
                        // 5 ms of already-heard audio).  Instead wait for the
                        // larger jitter cushion of NEW audio to arrive; the local
                        // ring soft-fills any brief gap without repeating samples.
                        waitingForFill = true;
                        pendingTrimBytes = 0;
                        wdmLog("  IPC capture: active underrun -> jitter buffer %d ms",
                               mIpcJitterMs);
                    }
                }
                else if (mIpcJitterMs > kJitterMinMs)
                {
                    cleanMs += 1000;
                    if (cleanMs >= cleanCooldownMs)
                    {
                        cleanMs = 0;
                        mIpcJitterMs = vdMax(kJitterMinMs, mIpcJitterMs - 5);
                        mLatencyMs.store(mIpcJitterMs, std::memory_order_relaxed);
                        recompute(fmt);
                        lastStepDownTick = now;
                        const LONG64 curAvail = wp - mIpcReadPos;
                        if (curAvail > static_cast<LONG64>(jitterBytes + chunkBytes))
                        {
                            LONG64 advance = curAvail - static_cast<LONG64>(jitterBytes);
                            advance -= (advance % fmt.blockAlign);
                            if (advance > 0)
                            {
                                pendingTrimBytes = advance;
                                trimArmedTick = now;
                            }
                        }
                        wdmLog("  IPC capture: %llu s clean -> jitter buffer %d ms",
                               (unsigned long long)(cleanCooldownMs / 1000), mIpcJitterMs);
                    }
                }
                else if (cleanCooldownMs > 10000)
                {
                    cleanMs += 1000;
                    if (cleanMs >= 30000)
                    {
                        cleanMs = 0;
                        cleanCooldownMs = 10000;
                    }
                }
                intervalCopiedBytes = 0;
                sawIdleInTick = false;
            }
            if (now - lastLogTick >= 10000)
            {
                lastLogTick = now;
                const unsigned under = mUnderruns.load(std::memory_order_relaxed);
                const unsigned drops = mRingDrops.load(std::memory_order_relaxed);
                const int      host  = hostSampleRate();
                const double   ratio = (fmt.sampleRate > 0 && host > 0)
                                     ? static_cast<double>(fmt.sampleRate) / host : 1.0;
                const unsigned nonfinite = mNonFinite.load(std::memory_order_relaxed);
                const unsigned badrate   = mBadRate.load(std::memory_order_relaxed);
                const unsigned resyncs   = mResyncCount.load(std::memory_order_relaxed);
                wdmLog("  IPC capture: %d Hz ratio=%.6f carry=%d underruns=%u(+%u) "
                       "drops=%u(+%u) resyncs=%u nonfinite=%u badrate=%u lag=%dms prio=%s",
                       fmt.sampleRate, ratio, mCarryFrames.load(std::memory_order_relaxed),
                       under, under - lastLoggedUnderruns,
                       drops, drops - lastLoggedDrops,
                       resyncs, nonfinite, badrate,
                       mIpcJitterMs, prio.obtained);
                lastLoggedUnderruns = under;
                lastLoggedDrops     = drops;
                const unsigned oversized = mOversizedBlocks.load(std::memory_order_relaxed);
                if (oversized != lastLoggedOversized)
                {
                    lastLoggedOversized = oversized;
                    wdmLog("  IPC capture: %u oversized block(s) skipped (preallocated scratch exceeded)",
                           oversized);
                }
            }

            // One-time alignment: start reading `jitterBytes` behind the write
            // head so the bridge always has that much data filled ahead.
            if (mIpcReadPos == 0)
            {
                if (wp <= static_cast<LONG64>(jitterBytes))
                {
                    idlePollSleep(now);
                    continue;
                }
                LONG64 aligned = wp - static_cast<LONG64>(jitterBytes);
                aligned -= (aligned % fmt.blockAlign);
                mIpcReadPos = aligned;
                waitingForFill = false;
                continue;
            }

            const LONG64 avail = wp - mIpcReadPos;
            const ULONG headerRing = mIpcShared->RingSize;
            const ULONG ringSize = ipcRingSizeOk(headerRing) ? headerRing : mIpcRingSize;
            if (ringSize == 0)
            {
                Sleep(10);
                continue;
            }
            if (avail < 0)
            {
                mIpcReadPos = 0;   // bridge reset; realign on the next pass
                waitingForFill = false;
                continue;
            }
            if (waitingForFill)
            {
                if (avail < static_cast<LONG64>(jitterBytes))
                {
                    idlePollSleep(now);
                    continue;
                }
                waitingForFill = false;
            }
            if (avail > static_cast<LONG64>(ringSize / 2))
            {
                // P1-4: host stalled longer than half the IPC ring; jump ahead
                // to jitterBytes behind wp so latency recovers immediately.
                LONG64 aligned = wp - static_cast<LONG64>(jitterBytes);
                if (aligned < 0)
                    aligned = 0;
                aligned -= (aligned % fmt.blockAlign);
                mIpcReadPos = aligned;
                mResyncCount.fetch_add(1, std::memory_order_relaxed);
                mFadeRequest.store(1, std::memory_order_release);
                continue;
            }
            if (avail >= static_cast<LONG64>(chunkBytes))
            {
                const ULONG mask = ringSize - 1;
                const ULONG off = static_cast<ULONG>(mIpcReadPos & mask);
                const ULONG toCopy = vdMin(chunkBytes, ringSize);
                const ULONG room = ringSize - off;
                const ULONG first = vdMin(toCopy, room);
                std::memcpy(data.data(), mIpcMirror + off, first);
                if (first < toCopy)
                    std::memcpy(data.data() + first, mIpcMirror, toCopy - first);
                if (toCopy < chunkBytes)
                    std::memset(data.data() + toCopy, 0, chunkBytes - toCopy);
                mIpcReadPos += toCopy;
                intervalCopiedBytes += toCopy;

                formatToFloat(fmt, data.data(), convBuf.data(),
                              static_cast<int>(chunkFrames));
                if (pendingTrimBytes > 0)
                {
                    float peak = 0.0f;
                    const size_t totalFloats = static_cast<size_t>(chunkFrames) * fmt.channels;
                    for (size_t i = 0; i < totalFloats; ++i)
                    {
                        const float a = convBuf[i] < 0.0f ? -convBuf[i] : convBuf[i];
                        if (a > peak) peak = a;
                    }
                    if (peak < 0.005f || (now - trimArmedTick >= 3000))
                    {
                        const LONG64 availNow = wp - mIpcReadPos;
                        const LONG64 maxSafe = (availNow > static_cast<LONG64>(jitterBytes + chunkBytes))
                                                   ? (availNow - static_cast<LONG64>(jitterBytes))
                                                   : 0;
                        LONG64 trim = vdMin(pendingTrimBytes, maxSafe);
                        trim -= (trim % fmt.blockAlign);
                        if (trim > 0)
                        {
                            mIpcReadPos += trim;
                            if (peak >= 0.005f)
                                mFadeRequest.store(1, std::memory_order_release);
                        }
                        pendingTrimBytes = 0;
                    }
                }
                if (!mRing.write(convBuf.data(),
                                 static_cast<size_t>(chunkFrames) *
                                     static_cast<size_t>(fmt.channels) * 4))
                    mRingDrops.fetch_add(1, std::memory_order_relaxed);

                if (!adaptArmed)
                {
                    // Arm adaptation only once real audio chunks are flowing so
                    // cold-start alignment underruns never trigger a bogus bump.
                    adaptArmed = true;
                    lastUnderruns = mUnderruns.load(std::memory_order_relaxed);
                    cleanMs = 0;
                }
            }
            else if (avail < 0)
            {
                mIpcReadPos = 0;   // bridge reset; realign on the next pass
            }
            else
            {
                idlePollSleep(now);
            }
        }
        timerRes.leave();
        return;
    }

    // WASAPI exclusive / loopback capture (event-driven)
    ScopedCom com;   // this is a fresh worker thread; balanced on scope exit
    auto failWasapi = [&](const char* what, HRESULT hr)
    {
        wdmLog("  WASAPI capture: %s failed hr=0x%08x -- closing for reconnect",
               what, (unsigned)hr);
        setReason("WASAPI capture %s failed hr=0x%08x", what, (unsigned)hr);
        mReady.store(false, std::memory_order_release);
        mOpen.store(false, std::memory_order_release);
        mWasapiLoopbackIdle.store(false, std::memory_order_relaxed);
    };
    std::vector<float> convBuf;
    while (InterlockedCompareExchange(&mRun, 1, 1) == 1)
    {
        const DWORD waitRc = WaitForSingleObject(mEvent, 1000);
        if (waitRc == WAIT_FAILED)
        {
            failWasapi("Wait", HRESULT_FROM_WIN32(GetLastError()));
            break;
        }
        if (waitRc != WAIT_OBJECT_0)
        {
            // Shared-mode loopback produces no packets while the endpoint is
            // silent.  Flag that benign idle state so readFrames() does not count
            // continuous silence as playback underruns.
            if (mWasapiLoopback)
                mWasapiLoopbackIdle.store(true, std::memory_order_relaxed);
            continue;
        }
        mWasapiLoopbackIdle.store(false, std::memory_order_relaxed);

        const WdmFormatSnapshot fmt = fmtSnapshot();
        if (!fmt.valid())
            continue;

        bool fatal = false;
        for (;;)
        {
            UINT32 packets = 0;
            HRESULT hr = mCapture->GetNextPacketSize(&packets);
            if (FAILED(hr))
            {
                failWasapi("GetNextPacketSize", hr);
                fatal = true;
                break;
            }
            if (packets == 0)
                break;

            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = mCapture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr))
            {
                failWasapi("GetBuffer", hr);
                fatal = true;
                break;
            }
            if (frames > 0)
            {
                const size_t want = static_cast<size_t>(frames) * fmt.channels;
                try
                {
                    if (convBuf.size() < want)
                        convBuf.resize(want);
                }
                catch (const std::bad_alloc&)
                {
                    hr = mCapture->ReleaseBuffer(frames);
                    if (FAILED(hr))
                    {
                        failWasapi("ReleaseBuffer", hr);
                        fatal = true;
                        break;
                    }
                    continue;
                }
                // P1-5 (1.2.13): a SILENT packet carries no usable payload.  The
                // old code decoded `data` first and only then looked at the flag,
                // so whatever was in that buffer (the previous packet's content,
                // or memory the engine never filled) went into the ring before the
                // break.  Zero it first and publish the silence.
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr)
                    std::memset(convBuf.data(), 0, want * sizeof(float));
                else
                    formatToFloat(fmt, data, convBuf.data(), static_cast<int>(frames));
                mRing.write(convBuf.data(), want * 4);
            }
            hr = mCapture->ReleaseBuffer(frames);
            if (FAILED(hr))
            {
                failWasapi("ReleaseBuffer", hr);
                fatal = true;
                break;
            }
        }
        if (fatal)
            break;
    }
    // R-2: release the capture COM client on this MTA worker thread before
    // ScopedCom balances CoUninitialize; teardown() then has nothing to do.
    if (mCapture)
    {
        IAudioCaptureClient* cap = mCapture;
        mCapture = nullptr;
        vdReleaseComNow(cap, false);
    }
    releaseBridgeComOnWorker();
    // ScopedCom (declared above) balances CoUninitialize here.
}

//------------------------------------------------------------------------------
// M2: reset + short crossfade around any discontinuity.
//
// juce::LagrangeInterpolator carries its 5-point history across calls, which is
// what makes it gapless -- and exactly what makes a format/rate change click:
// the first samples out of the new configuration are computed from the OLD
// samples' history.  On every format-serial change, host-rate change or reopen
// we therefore reset() the interpolators and ramp the first ~2 ms in from the
// last value of the previous block.
//------------------------------------------------------------------------------
void WdmCapture::resetResamplers()
{
    for (int ch = 0; ch < 2; ++ch)
        mResampler[ch].reset();
    mFadeSamples.store(0, std::memory_order_relaxed);
    // P1-3 (1.2.12): the carry belongs to the OLD stream (format/rate/reopen).
    // Keeping it would splice unrelated samples into the fresh interpolator.
    mCarryFrames.store(0, std::memory_order_relaxed);
}

void WdmCapture::armFade(const WdmFormatSnapshot& fmt)
{
    const int rate = fmt.sampleRate > 0 ? fmt.sampleRate : 48000;
    mFadeTotal = vdMax(1, rate * kFadeOutMs / 1000);
    mFadeSamples.store(mFadeTotal, std::memory_order_release);
}

void WdmCapture::applyFade(float** out, int frameCount)
{
    int n = mFadeSamples.load(std::memory_order_acquire);
    if (n <= 0 || mFadeTotal <= 0)
        return;
    const float total = static_cast<float>(mFadeTotal);
    for (int i = 0; i < frameCount && n > 0; ++i, --n)
    {
        const float g = static_cast<float>(mFadeTotal - n + 1) / total;
        for (int ch = 0; ch < 2; ++ch)
        {
            if (out[ch] == nullptr)
                continue;
            const float prev = mFadeLast[ch].load(std::memory_order_relaxed);
            out[ch][i] = prev + (out[ch][i] - prev) * g;
            mFadeLast[ch].store(out[ch][i], std::memory_order_relaxed);
        }
    }
    mFadeSamples.store(vdMax(0, n), std::memory_order_release);
}

void WdmCapture::readFrames(float** out, int frameCount)
{
    if (!out || !out[0] || !out[1])
        return;
    if (frameCount <= 0)
        return;
    WdmAudioCallScope callScope(mAudioCallCount);
    if (mPrepareGrowing.load(std::memory_order_seq_cst) || !isOpen())
    {
        for (int ch = 0; ch < 2; ++ch)
            std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
        return;
    }
    // H2: while the IPC handshake is still running there is no format to decode
    // with; output silence rather than reading the ring with a stale one.
    if (mMode == WdmMode::IpcSharedMemory && !isReady())
    {
        for (int ch = 0; ch < 2; ++ch)
            std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
        return;
    }

    // P0-9 / R-5: consumer-side ring discard request from the producer worker.
    if (mRingDiscardRequest.exchange(0, std::memory_order_acq_rel) != 0)
        mRing.discardUpTo(mRingDiscardTarget.load(std::memory_order_acquire));

    // M3: ONE snapshot for this whole call -- the ring read, the channel spread
    // and the resampler ratio all come from it, so a format change published
    // mid-block can never mix two layouts.
    const WdmFormatSnapshot fmt = fmtSnapshot();
    const int chans = fmt.channels > 0 ? fmt.channels : 2;
    if (!fmt.valid())
    {
        for (int ch = 0; ch < 2; ++ch)
            std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
        return;
    }

    // M2: detect a discontinuity (format change, host-rate change, reopen) and
    // reset the interpolators + arm the crossfade exactly once per change.
    const bool resampling = isResampling();
    const int hostRate = hostSampleRate();   // P0-9: snapshot once

    // 1.2.17: a zero/unknown rate turns ratio into 0 or inf and the Lagrange
    // interpolator into a NaN factory.  Silence beats a disabled plug-in.
    if (resampling && (fmt.sampleRate <= 0 || hostRate <= 0))
    {
        mBadRate.fetch_add(1, std::memory_order_relaxed);
        for (int ch = 0; ch < 2; ++ch)
            std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
        return;
    }

    if (fmt.sequence != mLastFmtSeq || chans != mLastFmtChans ||
        resampling != mLastResampling)
    {
        mLastFmtSeq    = fmt.sequence;
        mLastFmtChans  = chans;
        mLastResampling = resampling;
        resetResamplers();
        armFade(fmt);
        mFadeRequest.store(0, std::memory_order_relaxed);
    }
    else if (mFadeRequest.exchange(0, std::memory_order_acq_rel) != 0)
    {
        armFade(fmt);
    }

    // O1/build 54: never grow a vector on the audio thread.  A block larger
    // than prepare() reserved is dropped to silence and counted for the worker.
    const size_t want = static_cast<size_t>(frameCount) * static_cast<size_t>(chans);
    if (mScratchInterleaved.size() < want)
    {
        mOversizedBlocks.fetch_add(1, std::memory_order_relaxed);
        for (int ch = 0; ch < 2; ++ch)
            std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
        return;
    }

    // ---- rate adaptation (build 12) -----------------------------------------
    // The endpoint may run at any rate from 44.1 to 192 kHz, which usually
    // differs from the DAW project rate, so interpolate endpoint -> project.
    if (resampling)
    {
        const int host = hostRate;
        const double ratio = static_cast<double>(fmt.sampleRate) /
                             static_cast<double>(host);          // in per out
        // P1-3 (1.2.12): pull only the frames this block cannot satisfy from the
        // carry, and keep whatever the interpolator did not consume for the next
        // block.  The old ceil() + kResampleMargin read (and then discarded) the
        // margin frames on EVERY call; at a 48 kHz endpoint with a 44.1 kHz
        // project that is ~2 frames per block, which drained the 85 ms jitter
        // buffer in about 20 s and then cycled through silence.  One frame of
        // slack is enough: the interpolator needs ceil(n * ratio) inputs for n
        // outputs and may consume at most one more.
        const int needIn = juce::jmax(1, static_cast<int>(std::ceil(frameCount * ratio)) + 1);

        // Keep all curCarry frames so tiny variable host blocks never drop audio.
        if (mCarryIn[0].size() < kResampleMaxCarry ||
            mCarryIn[1].size() < kResampleMaxCarry)
        {
            mOversizedBlocks.fetch_add(1, std::memory_order_relaxed);
            mCarryFrames.store(0, std::memory_order_relaxed);
            for (int ch = 0; ch < 2; ++ch)
                std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
            return;
        }
        const int curCarry = mCarryFrames.load(std::memory_order_relaxed);
        const int carry   = juce::jlimit(0, kResampleMaxCarry, curCarry);
        const int fresh   = juce::jmax(0, needIn - carry);
        const int availIn = carry + fresh;

        if (mScratchInterleaved.size() < static_cast<size_t>(fresh) * chans + 1)
        {
            mOversizedBlocks.fetch_add(1, std::memory_order_relaxed);
            for (int ch = 0; ch < 2; ++ch)
                std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
            mCarryFrames.store(0, std::memory_order_relaxed);
            return;
        }
        // build 35 (1.2.13): read() still zero-fills whatever it could not
        // supply, but the silent tail is now replaced by the last real frame,
        // ramped down over ~2 ms -- a fade instead of a step -- and the first
        // real block after the gap is ramped back in by armFade().
        if (fresh > 0)
        {
            const size_t wantFloats = static_cast<size_t>(fresh) *
                                      static_cast<size_t>(chans);
            const size_t haveBytes  = mRing.read(mScratchInterleaved.data(), wantFloats * 4);
            const size_t haveFloats = haveBytes / 4;
            const size_t haveFrames = (chans > 0) ? (haveFloats / static_cast<size_t>(chans)) : 0;
            if (haveFrames > 0)
                for (int ch = 0; ch < chans && ch < 2; ++ch)
                    mLastFrame[ch] = mScratchInterleaved[
                        (haveFrames - 1) * static_cast<size_t>(chans) +
                        static_cast<size_t>(ch)];
            if (haveFloats < wantFloats)
            {
                if (!(mMode == WdmMode::WasapiExclusive && mWasapiLoopback &&
                      mWasapiLoopbackIdle.load(std::memory_order_relaxed)))
                {
                    mUnderruns.fetch_add(1, std::memory_order_relaxed);
                }
                mInUnderrun = true;
                softFillUnderrun(mScratchInterleaved.data(), haveFloats, wantFloats, chans,
                                 mLastFrame, fmt.sampleRate * kFadeOutMs / 1000);
            }
            else if (mInUnderrun)
            {
                mInUnderrun = false;
                armFade(fmt);               // ramp back in instead of stepping
            }
        }

        const int outs = chans < 2 ? chans : 2;
        int left = 0;
        for (int ch = 0; ch < outs; ++ch)
        {
            const size_t needSrcBuf = static_cast<size_t>(availIn + kResampleMargin);
            if (mResampleIn[ch].size() < needSrcBuf)
            {
                mOversizedBlocks.fetch_add(1, std::memory_order_relaxed);
                for (int c = 0; c < 2; ++c)
                    std::memset(out[c], 0, static_cast<size_t>(frameCount) * 4);
                mCarryFrames.store(0, std::memory_order_relaxed);
                return;
            }

            float* src = mResampleIn[ch].data();
            for (int i = 0; i < carry; ++i)
                src[i] = mCarryIn[ch][static_cast<size_t>(i)];
            for (int i = 0; i < fresh; ++i)
                src[carry + i] = mScratchInterleaved[static_cast<size_t>(i) * chans + ch];
            for (int i = availIn; i < availIn + kResampleMargin; ++i)
                src[i] = 0.0f;

            const int used = mResampler[ch].process(ratio, src, out[ch], frameCount);

            // Frames the interpolator did not reach: they become the HEAD of the
            // next block, in order -- nothing is dropped and nothing repeats.
            const int keep = juce::jmax(0, juce::jmin(kResampleMaxCarry, availIn - used));
            if (ch == 0 || keep < left)
                left = keep;
            const int n = left;
            for (int i = 0; i < n; ++i)
                mCarryIn[ch][static_cast<size_t>(i)] = src[used + i];
        }
        mCarryFrames.store(left, std::memory_order_relaxed);
        for (int ch = outs; ch < 2; ++ch)
            std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
        applyFade(out, frameCount);
        // 1.2.17: nothing non-finite may leave this function.
        mNonFinite.fetch_add(sanitizeOut(out, frameCount, outs), std::memory_order_relaxed);
        for (int ch = 0; ch < outs && ch < 2; ++ch)
            if (out[ch])
                mFadeLast[ch].store(out[ch][frameCount - 1], std::memory_order_relaxed);
        return;
    }

    // ---- straight pass-through (endpoint rate == project rate) --------------
    // build 35 (1.2.13): same soft underrun handling as the resampling path.
    {
        const size_t wantFloats = static_cast<size_t>(frameCount) *
                                  static_cast<size_t>(chans);
        const size_t haveBytes  = mRing.read(mScratchInterleaved.data(), wantFloats * 4);
        const size_t haveFloats = haveBytes / 4;
        const size_t haveFrames = (chans > 0) ? (haveFloats / static_cast<size_t>(chans)) : 0;
        if (haveFrames > 0)
            for (int ch = 0; ch < chans && ch < 2; ++ch)
                mLastFrame[ch] = mScratchInterleaved[
                    (haveFrames - 1) * static_cast<size_t>(chans) + static_cast<size_t>(ch)];
        if (haveFloats < wantFloats)
        {
            if (!(mMode == WdmMode::WasapiExclusive && mWasapiLoopback &&
                  mWasapiLoopbackIdle.load(std::memory_order_relaxed)))
            {
                mUnderruns.fetch_add(1, std::memory_order_relaxed);
            }
            mInUnderrun = true;
            softFillUnderrun(mScratchInterleaved.data(), haveFloats, wantFloats, chans,
                             mLastFrame, fmt.sampleRate * kFadeOutMs / 1000);
        }
        else if (mInUnderrun)
        {
            mInUnderrun = false;
            armFade(fmt);
        }
    }

    const int outs = chans < 2 ? chans : 2;
    for (int ch = 0; ch < outs; ++ch)
        for (int i = 0; i < frameCount; ++i)
            out[ch][i] = mScratchInterleaved[static_cast<size_t>(i) * chans + ch];
    for (int ch = outs; ch < 2; ++ch)
        std::memset(out[ch], 0, static_cast<size_t>(frameCount) * 4);
    applyFade(out, frameCount);
    // 1.2.17: same guard as the resampling path.
    mNonFinite.fetch_add(sanitizeOut(out, frameCount, outs), std::memory_order_relaxed);
    for (int ch = 0; ch < outs && ch < 2; ++ch)
        if (out[ch])
            mFadeLast[ch].store(out[ch][frameCount - 1], std::memory_order_relaxed);
}

//==============================================================================
// WdmRender
//==============================================================================
WdmRender::WdmRender() : mRender(nullptr), mThread(nullptr), mRun(0)
{
    mRing.init(kRingBytes);
    mScratchPtrs.resize(2, nullptr);
    mFadeLast[0].store(0.0f);
    mFadeLast[1].store(0.0f);
    prepare(4096);
}

WdmRender::~WdmRender()
{
    close();
}

bool WdmRender::open(const wchar_t* deviceName, WdmMode mode)
{
    // build 55 (P1-1): balanced COM scope covering base open + GetService/Start.
    ScopedCom openCom;
    if (!openCom.usable())
    {
        setReason("CoInitializeEx failed hr=0x%08x", (unsigned)openCom.result());
        return false;
    }

    if (!WdmBridge::open(deviceName, false, mode))
        return false;

    if (mode == WdmMode::WasapiExclusive)
    {
        // P1-7 (1.2.13): roll back on every early failure -- see the note in
        // WdmCapture::open().
        HRESULT hr = mClient->GetService(IID_PPV_ARGS(&mRender));
        if (FAILED(hr))
        {
            wdmLog("  WdmRender::open: GetService(IAudioRenderClient) hr=0x%08x", hr);
            setReason("WASAPI GetService failed hr=0x%08x", (unsigned)hr);
            WdmBridge::close();
            return false;
        }
        hr = mClient->Start();
        if (FAILED(hr))
        {
            wdmLog("  WdmRender::open: IAudioClient::Start hr=0x%08x", hr);
            setReason("WASAPI Start failed hr=0x%08x", (unsigned)hr);
            if (mRender) { mRender->Release(); mRender = nullptr; }
            WdmBridge::close();
            return false;
        }
    }

    InterlockedExchange(&mRun, 1);
    mThread = CreateThread(nullptr, 0, renderThreadProc, this, 0, nullptr);
    if (!mThread)
    {
        InterlockedExchange(&mRun, 0);
        // P0-9: release the COM render client created above before closing.
        if (mRender)
        {
            IAudioRenderClient* ren = mRender;
            mRender = nullptr;
            vdReleaseComNow(ren, false);
        }
        WdmBridge::close();
        return false;
    }
    return true;
}

void WdmRender::close()
{
    std::lock_guard<std::mutex> lk(mLifecycleMutex);
    InterlockedExchange(&mRun, 0);

    // P0-3 (1.2.12): see the WdmCapture::close() note -- a second close() must
    // not tear down a bridge whose worker was already declared leaked.
    if (mLeaked.load(std::memory_order_acquire))
        return;

    if (mThread)
    {
        SetEvent(mEvent);
        // M6 (1.2.9): check the wait result -- see the WdmCapture::close() note.
        // A timed-out worker means the object must not be destroyed under it.
        const DWORD wait = WaitForSingleObject(mThread, kThreadJoinTimeoutMs);
        if (wait == WAIT_OBJECT_0)
        {
            CloseHandle(mThread);
            mThread = nullptr;
        }
        else
        {
            // P0-3 (1.2.12): the worker is still running and owns mRender plus the
            // IPC view; see the WdmCapture::close() note.  Leak, never tear down.
            wdmLog("WdmRender::close: worker did not exit in %lu ms (wait=0x%lx) -- leaking this bridge",
                   (unsigned long)kThreadJoinTimeoutMs, (unsigned long)wait);
            CloseHandle(mThread);
            mThread = nullptr;
            mLeaked.store(true, std::memory_order_release);
            return;                      // P0-3: no teardown while the worker lives
        }
    }
    teardown();
}

// P0-3 (1.2.12): everything that is only safe once the worker thread is gone.
void WdmRender::teardown()
{
    if (mRender)
    {
        IAudioRenderClient* ren = mRender;
        mRender = nullptr;
        vdReleaseComNow(ren, false);
    }
    WdmBridge::close();
}

// build 55 (P1-4): stop the render worker and release the Mic writer semaphore
// before the bridge itself is retired.  This lets the same VST-TO-WDM instance
// switch 1 -> 2 -> 1 within the 200 ms retire grace window without colliding
// with its own old Local\BaiZeMicWriter_N.  The bridge object stays alive for
// the audio-thread grace period; only its worker and writer guard are released.
bool WdmRender::stopWorkerAndReleaseWriter()
{
    std::lock_guard<std::mutex> lk(mLifecycleMutex);
    InterlockedExchange(&mRun, 0);
    if (mLeaked.load(std::memory_order_acquire))
        return false;

    if (mThread)
    {
        SetEvent(mEvent);
        const DWORD wait = WaitForSingleObject(mThread, kThreadJoinTimeoutMs);
        if (wait == WAIT_OBJECT_0)
        {
            CloseHandle(mThread);
            mThread = nullptr;
        }
        else
        {
            CloseHandle(mThread);
            mThread = nullptr;
            mLeaked.store(true, std::memory_order_release);
            return false;
        }
    }
    // build 56: never leave a published bridge looking online after its worker
    // has been stopped.  If the replacement open() fails, audio callbacks return
    // silence instead of queueing into a ring nobody drains.
    mReady.store(false, std::memory_order_release);
    mOpen.store(false, std::memory_order_release);
    if (mIpcWriterSem != nullptr)
    {
        ReleaseSemaphore(mIpcWriterSem, 1, nullptr);
        CloseHandle(mIpcWriterSem);
        mIpcWriterSem = nullptr;
    }
    return true;
}

DWORD WINAPI WdmRender::renderThreadProc(LPVOID p)
{
    static_cast<WdmRender*>(p)->renderThread();
    return 0;
}

// H2: the render direction's handshake, identical in shape to the capture one.
bool WdmRender::ipcHandshakeOnWorker()
{
    for (;;)
    {
        if (InterlockedCompareExchange(&mRun, 1, 1) != 1)
            return false;

        VD_SHARED_RING* shared = mIpcShared;
        if (shared != nullptr && shared->Magic == VD_SHARED_MAGIC)
        {
            // build 37: same as the capture handshake -- a freshly initialised
            // section may have lost our WRITE bit, and without it the driver
            // copies nothing and the virtual mic stays silent.
            reassertIpcDirection();

            WdmFormatSnapshot fmt;
            ULONG serialAfter = 0;
            const IpcHeaderReadStatus st = readIpcHeaderSafe(fmt, serialAfter, true);
            if (st == IpcHeaderReadStatus::Refused)
            {
                const std::string why = reasonText();
                wdmLog("  IPC render: header REFUSED (worker not started): %s", why.c_str());
                return false;                   // H4: never start on a bad header
            }
            if (st == IpcHeaderReadStatus::Ready)
            {
                mSharedFormat = fmt;
                mLastFormatSerial = serialAfter;
                publishFormat(fmt);
                mFormatChanged.store(1, std::memory_order_release);
                mReady.store(true, std::memory_order_release);
                wdmLog("  IPC render: cable %d ready, %d Hz / %d ch / %d bit%s (serial %lu)",
                       mIpcCable, fmt.sampleRate, fmt.channels, fmt.bits,
                       fmt.isFloat ? " float" : "", (unsigned long)mLastFormatSerial);
                return true;
            }
            Sleep(2);
            continue;
        }
        Sleep(25);
    }
}

void WdmRender::renderThread()
{
    // build 35 (1.2.13): see the AudioThreadPriority note (captureThread).
    AudioThreadPriority prio;
    prio.acquire();

    if (mMode == WdmMode::IpcSharedMemory)
    {
        // H2/M4 (1.2.9): finish the handshake here (open() no longer waits), then
        // stream from ONE validated snapshot per iteration.  WritePos/ReadPos are
        // NEVER touched by the plugin any more -- a reset is only *requested*.
        if (!ipcHandshakeOnWorker())
        {
            // Header was refused after open() had already published this bridge.
            // The worker cannot join itself, so release the IPC mapping/direction
            // and the Mic writer semaphore directly on its own thread and mark
            // the bridge closed/unready; openWorker() will then rebuild it.
            if (InterlockedCompareExchange(&mRun, 1, 1) == 1)
                WdmBridge::close();
            return;
        }

        // build 57 (OPT-7): see captureThread(); idle pollSleep() releases the
        // 1 ms timer request while the host is silent.
        ScopedTimerResolution timerRes;
        timerRes.enter();
        WdmFormatSnapshot fmt = mSharedFormat;
        ULONG chunkFrames = 0;
        ULONG chunkBytes  = 0;
        std::vector<BYTE>  data;
        std::vector<float> convBuf;
        auto recompute = [&](const WdmFormatSnapshot& f)
        {
            const ULONG frames = static_cast<ULONG>(f.sampleRate / 200);   // 5 ms
            chunkFrames = frames ? frames : 1;
            const ULONG bpf = static_cast<ULONG>(f.bytesPerFrame > 0 ? f.bytesPerFrame : 1);
            chunkBytes  = chunkFrames * bpf;
            const ULONG ringSize = mIpcShared ? mIpcShared->RingSize : 0;
            if (ringSize > sizeof(VD_SHARED_RING) && mIpcMappedBytes > sizeof(VD_SHARED_RING))
            {
                const ULONG maxRing = static_cast<ULONG>(
                    vdMin<size_t>(ringSize, mIpcMappedBytes - sizeof(VD_SHARED_RING)));
                if (chunkBytes > maxRing / 4)
                {
                    // P0-8: clamp whole frames first, then derive chunkBytes.
                    const ULONG maxChunkFrames = vdMax<ULONG>(1, (maxRing / 4) / bpf);
                    chunkFrames = vdMin(chunkFrames, maxChunkFrames);
                    chunkBytes = chunkFrames * bpf;
                }
            }
            try
            {
                data.assign(chunkBytes, 0);
                convBuf.assign(static_cast<size_t>(chunkFrames) * f.channels, 0.0f);
            }
            catch (const std::bad_alloc&)
            {
                wdmLog("  IPC render: bad_alloc for chunk %lu B / %lu frames -- retrying later",
                       (unsigned long)chunkBytes, (unsigned long)chunkFrames);
                data.clear();
                convBuf.clear();
            }
        };
        recompute(fmt);

        // build 35 (1.2.13): diagnostic counters (see the 10 s log below).
        unsigned  lastLoggedOverruns = 0;
        unsigned  lastLoggedOversized = 0;
        ULONGLONG lastLogTick        = GetTickCount64();
        ULONGLONG lastActiveTick     = lastLogTick;
        bool      pendingResetAck    = false;
        bool      needPrebuffer      = true;
        ULONG     lastCushionMs      = 0;

        auto idlePollSleep = [&](ULONGLONG nowTicks)
        {
            if (nowTicks - lastActiveTick >= 100)
            {
                timerRes.leave();
                Sleep(8);
            }
            else
            {
                timerRes.enter();
                Sleep(1);
            }
        };

        while (InterlockedCompareExchange(&mRun, 1, 1) == 1)
        {
            drainFormatLog();
            const ULONGLONG now = GetTickCount64();

            // M3: refresh from the driver's header, then use ONE local copy.
            refreshIpcFormat();
            // build 58: the driver advertises its adaptive Mic cushion in Flags
            // bits 8..11 (10 ms units).  Mirror it into the UI latency instead
            // of pretending the render path is always a fixed 5 ms chunk.
            if (mIpcShared != nullptr)
            {
                const ULONG enc = (mIpcShared->Flags & VD_IPC_FLAG_CUSHION_MASK) >>
                                  VD_IPC_FLAG_CUSHION_SHIFT;
                if (enc >= 1UL && enc <= 10UL)
                {
                    const int cushionMs = static_cast<int>(enc * 10UL);
                    if (mLatencyMs.load(std::memory_order_relaxed) != cushionMs)
                    {
                        mLatencyMs.store(cushionMs, std::memory_order_relaxed);
                        if (static_cast<ULONG>(cushionMs) != lastCushionMs)
                        {
                            lastCushionMs = static_cast<ULONG>(cushionMs);
                            wdmLog("  IPC render: adaptive Mic cushion = %d ms", cushionMs);
                        }
                    }
                }
            }
            const WdmFormatSnapshot cur = fmtSnapshot();
            if (cur.sequence != fmt.sequence || cur.sampleRate != fmt.sampleRate ||
                cur.channels != fmt.channels || cur.blockAlign != fmt.blockAlign)
            {
                timerRes.enter();
                const bool rateOrChansChanged = (cur.sampleRate != fmt.sampleRate || cur.channels != fmt.channels);
                fmt = cur;
                mFormatChanged.store(0, std::memory_order_release);
                recompute(fmt);
                // renderThread is the ring CONSUMER (reads/discards mRead only);
                // discard() here obeys the SPSC contract.
                if (rateOrChansChanged)
                    mRing.discard(mRing.used());
                needPrebuffer = true;
                // build 55 (P2-1): do not time out after 40 ms and write while the
                // driver is still resetting the pair; wait for the ack before any
                // mirror write.
                if ((mIpcShared->Flags & VD_IPC_FLAG_RESET_REQUEST) != 0)
                    pendingResetAck = true;
                // M4: the mirror now holds two byte layouts, but we must NOT zero
                // the driver's cursors.  refreshIpcFormat() already set the reset
                // request bit + bumped FormatSerial for the driver to act on.
                wdmLog("  IPC render: chunks re-derived -> %d Hz / align %d / %lu bytes (reset requested)",
                       fmt.sampleRate, fmt.blockAlign, (unsigned long)chunkBytes);
            }
            if (pendingResetAck)
            {
                if (mIpcShared == nullptr ||
                    (mIpcShared->Flags & VD_IPC_FLAG_RESET_REQUEST) != 0)
                {
                    timerRes.enter();
                    Sleep(2);
                    continue;
                }
                pendingResetAck = false;
            }
            if (data.empty() || convBuf.empty() || !fmt.valid())
            {
                Sleep(10);
                continue;
            }

            // 1.2.40: allow up to 80 ms (kRenderBacklogMs) before trimming, and
            // trim back to 30 ms (6 chunks) instead of 10 ms so normal DAW/OS
            // scheduling jitter never triggers resyncs or drains m_MicRing dry.
            const size_t chunkFloatBytes = static_cast<size_t>(chunkFrames) *
                                           static_cast<size_t>(fmt.channels) * 4;
            const size_t maxBacklogBytes =
                static_cast<size_t>(fmt.sampleRate / 1000) *
                static_cast<size_t>(kRenderBacklogMs) *
                static_cast<size_t>(fmt.channels) * 4u;
            const size_t backlogTarget = vdMax(chunkFloatBytes * 6, maxBacklogBytes);
            const size_t backlogLimit  = vdMin(mRing.capacity() / 2, backlogTarget);
            const size_t usedBytes = mRing.used();
            if (usedBytes > backlogLimit)
            {
                size_t drop = usedBytes - chunkFloatBytes * 6;
                const size_t frameFloatBytes = static_cast<size_t>(fmt.channels) * 4;
                drop -= (drop % frameFloatBytes);
                if (drop > 0)
                {
                    mRing.discard(drop);
                    mResyncCount.fetch_add(1, std::memory_order_relaxed);
                }
            }

            // Wait for a full chunk (or initial 15 ms prebuffer cushion after
            // start/reset/idle) from the DAW before writing to the mirror.
            if (now - lastActiveTick >= 200)
                needPrebuffer = true;
            const size_t minReadyBytes = needPrebuffer
                ? (chunkFloatBytes * static_cast<size_t>(kMicPrebufferChunks))
                : chunkFloatBytes;
            if (mRing.used() < minReadyBytes)
            {
                idlePollSleep(now);
                continue;
            }
            needPrebuffer = false;
            timerRes.enter();   // DAW audio resumed: restore 1 ms granularity
            lastActiveTick = now;

            // Validate RingSize before indexing mIpcMirror.
            const ULONG headerRing = mIpcShared->RingSize;
            const ULONG ringSize = ipcRingSizeOk(headerRing) ? headerRing : mIpcRingSize;
            if (ringSize <= chunkBytes)
            {
                Sleep(10);
                continue;
            }

            // Don't overwrite undrained data the bridge hasn't picked up yet.
            // Check BEFORE consuming mRing so a full mirror never loses data.
            const LONG64 wp = mIpcShared->WritePos;
            const LONG64 rp = mIpcShared->ReadPos;
            if (wp - rp > static_cast<LONG64>(ringSize - chunkBytes))
            {
                // P2.3: nobody is consuming the mirror (no recorder on this
                // Mic).  Back off at 8 ms and release the 1 ms timer resolution
                // instead of spinning at 1000 Hz with the system timer pinned.
                timerRes.leave();
                Sleep(8);
                continue;
            }

            mRing.read(convBuf.data(),
                       static_cast<size_t>(chunkFrames) *
                           static_cast<size_t>(fmt.channels) * 4);
            floatToFormat(fmt, convBuf.data(), data.data(), static_cast<int>(chunkFrames));

            const ULONG mask = ringSize - 1;
            const ULONG off = static_cast<ULONG>(wp & mask);
            ULONG toWrite = chunkBytes;
            const ULONG room = ringSize - off;
            const ULONG first = vdMin(toWrite, room);
            std::memcpy(mIpcMirror + off, data.data(), first);
            if (first < toWrite)
                std::memcpy(mIpcMirror, data.data() + first, toWrite - first);
            _InterlockedExchange64(&mIpcShared->WritePos, wp + static_cast<LONG64>(toWrite));
            if (now - lastLogTick >= 10000)
            {
                lastLogTick = now;
                const unsigned over = mOverruns.load(std::memory_order_relaxed);
                const unsigned resyncs = mResyncCount.load(std::memory_order_relaxed);
                wdmLog("  IPC render: %d Hz dropped-blocks=%u(+%u) resyncs=%u prio=%s",
                       fmt.sampleRate, over, over - lastLoggedOverruns, resyncs, prio.obtained);
                lastLoggedOverruns = over;
                const unsigned oversized = mOversizedBlocks.load(std::memory_order_relaxed);
                if (oversized != lastLoggedOversized)
                {
                    lastLoggedOversized = oversized;
                    wdmLog("  IPC render: %u oversized block(s) skipped (preallocated scratch exceeded)",
                           oversized);
                }
            }
            // NOTE: no Sleep here -- drain the next ready chunk immediately so
            // the plugin-side ring can never overflow.
        }
        timerRes.leave();
        return;
    }

    // WASAPI exclusive render (event-driven)
    ScopedCom com;   // this is a fresh worker thread; balanced on scope exit
    auto failWasapi = [&](const char* what, HRESULT hr)
    {
        wdmLog("  WASAPI render: %s failed hr=0x%08x -- closing for reconnect",
               what, (unsigned)hr);
        setReason("WASAPI render %s failed hr=0x%08x", what, (unsigned)hr);
        mReady.store(false, std::memory_order_release);
        mOpen.store(false, std::memory_order_release);
    };
    UINT32 bufferFrames = 0;
    HRESULT hr = mClient->GetBufferSize(&bufferFrames);
    if (FAILED(hr))
    {
        failWasapi("GetBufferSize", hr);
        if (mRender)
        {
            IAudioRenderClient* ren = mRender;
            mRender = nullptr;
            vdReleaseComNow(ren, false);
        }
        releaseBridgeComOnWorker();
        return;
    }
    std::vector<float> convBuf;

    while (InterlockedCompareExchange(&mRun, 1, 1) == 1)
    {
        const DWORD waitRc = WaitForSingleObject(mEvent, 1000);
        if (waitRc == WAIT_FAILED)
        {
            failWasapi("Wait", HRESULT_FROM_WIN32(GetLastError()));
            break;
        }
        if (waitRc != WAIT_OBJECT_0)
            continue;

        const WdmFormatSnapshot fmt = fmtSnapshot();
        if (!fmt.valid())
            continue;

        UINT32 padding = 0;
        hr = mClient->GetCurrentPadding(&padding);
        if (FAILED(hr))
        {
            failWasapi("GetCurrentPadding", hr);
            break;
        }
        UINT32 avail = bufferFrames > padding ? bufferFrames - padding : 0;
        if (avail == 0)
            continue;

        const size_t availFloats = static_cast<size_t>(avail) * fmt.channels;
        try
        {
            if (convBuf.size() < availFloats)
                convBuf.resize(availFloats);
        }
        catch (const std::bad_alloc&)
        {
            continue;
        }
        mRing.read(convBuf.data(), availFloats * 4);

        BYTE* dst = nullptr;
        hr = mRender->GetBuffer(avail, &dst);
        if (FAILED(hr))
        {
            failWasapi("GetBuffer", hr);
            break;
        }
        if (dst == nullptr)
        {
            failWasapi("GetBuffer", E_POINTER);
            break;
        }
        floatToFormat(fmt, convBuf.data(), dst, static_cast<int>(avail));
        hr = mRender->ReleaseBuffer(avail, 0);
        if (FAILED(hr))
        {
            failWasapi("ReleaseBuffer", hr);
            break;
        }
    }
    // R-2: release the render COM client on this MTA worker thread before exit.
    if (mRender)
    {
        IAudioRenderClient* ren = mRender;
        mRender = nullptr;
        vdReleaseComNow(ren, false);
    }
    releaseBridgeComOnWorker();
    // ScopedCom (declared above) balances CoUninitialize here.
}

//------------------------------------------------------------------------------
// M2 for the render direction: same reset + ramp, applied to the DAW block
// before it is resampled/queued.
//------------------------------------------------------------------------------
void WdmRender::resetResamplers()
{
    for (int ch = 0; ch < 2; ++ch)
        mResampler[ch].reset();
    mFadeSamples.store(0, std::memory_order_relaxed);
    // P1-3 (1.2.12): drop the carry with the stream it came from.
    mCarryFrames.store(0, std::memory_order_relaxed);
}

void WdmRender::armFade(const WdmFormatSnapshot& fmt)
{
    const int rate = fmt.sampleRate > 0 ? fmt.sampleRate : 48000;
    mFadeTotal = vdMax(1, rate * kFadeOutMs / 1000);
    mFadeSamples.store(mFadeTotal, std::memory_order_release);
}

void WdmRender::applyFade(float** in, int frameCount)
{
    int n = mFadeSamples.load(std::memory_order_acquire);
    if (n <= 0 || mFadeTotal <= 0)
        return;
    const float total = static_cast<float>(mFadeTotal);
    for (int i = 0; i < frameCount && n > 0; ++i, --n)
    {
        const float g = static_cast<float>(mFadeTotal - n + 1) / total;
        for (int ch = 0; ch < 2; ++ch)
        {
            if (in[ch] == nullptr)
                continue;
            const float prev = mFadeLast[ch].load(std::memory_order_relaxed);
            const float v = prev + (in[ch][i] - prev) * g;
            mFadeLast[ch].store(v, std::memory_order_relaxed);
            in[ch][i] = v;
        }
    }
    mFadeSamples.store(vdMax(0, n), std::memory_order_release);
}

// O1: reserve the audio-thread scratch once, from prepareToPlay.
void WdmRender::prepare(int maxFrames)
{
    if (maxFrames <= 0)
        return;
    if (mPrepareFrames >= maxFrames && !mScratchBlock.empty())
        return;
    // build 55 (P1-2): coordinate with writeFrames() before reallocating.
    WdmPrepareExclusiveScope exclusive(mPrepareGrowing);
    while (mAudioCallCount.load(std::memory_order_seq_cst) != 0)
        Sleep(0);

    mPrepareFrames = maxFrames;
    const int maxCh = 2;
    mScratchBlock.assign(static_cast<size_t>(maxFrames) * maxCh, 0.0f);
    // Reserve up to 24x resampling (8 kHz host <-> 192 kHz endpoint) plus carry.
    // The resampled output can be longer than the project block; the source
    // buffer only ever needs totalIn + margin (<= maxFrames + carry + margin).
    const size_t resampledFrames =
        (static_cast<size_t>(maxFrames) + static_cast<size_t>(kResampleMaxCarry)) * 24 + 64;
    mScratchResampled.assign(resampledFrames * maxCh, 0.0f);
    mScratchSrc.assign(static_cast<size_t>(maxFrames) + static_cast<size_t>(kResampleMaxCarry) + 64, 0.0f);
    mScratchTmp.assign(resampledFrames, 0.0f);
    mScratchPtrs.resize(static_cast<size_t>(maxCh), nullptr);
    // P1-3 (1.2.12): the per-channel carry, reserved up front (no audio-thread alloc).
    for (int ch = 0; ch < maxCh; ++ch)
        mCarryIn[ch].assign(static_cast<size_t>(kResampleMaxCarry), 0.0f);
    mCarryFrames.store(0, std::memory_order_relaxed);
}

void WdmRender::writeFrames(float** in, int frameCount)
{
    if (!isOpen() || !in || frameCount <= 0)
        return;
    WdmAudioCallScope callScope(mAudioCallCount);
    if (mPrepareGrowing.load(std::memory_order_seq_cst))
        return;
    // H2: no format to convert with until the handshake completed.
    if (mMode == WdmMode::IpcSharedMemory && !isReady())
        return;

    // M3: one snapshot for the whole call.
    const WdmFormatSnapshot fmt = fmtSnapshot();
    const int chans = fmt.channels > 0 ? fmt.channels : 2;
    if (!fmt.valid())
        return;

    // M2: detect a discontinuity once and reset/arm.
    const bool resampling = isResampling();
    const int hostRate = hostSampleRate();   // P0-9: snapshot once
    if (resampling && hostRate <= 0)
        return;                              // no valid project rate -> skip block
    if (fmt.sequence != mLastFmtSeq || chans != mLastFmtChans ||
        resampling != mLastResampling)
    {
        mLastFmtSeq     = fmt.sequence;
        mLastFmtChans   = chans;
        mLastResampling = resampling;
        resetResamplers();
        armFade(fmt);
    }

    const size_t blockFloats = static_cast<size_t>(frameCount) *
                               static_cast<size_t>(chans);
    if (mScratchBlock.size() < blockFloats)
    {
        // Build 54: no audio-thread allocation.  Skip this block (the ring
        // keeps the previous audio) and let the worker report the overflow.
        mOversizedBlocks.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // P1-2.3: sanitize the input BEFORE the fade so non-finite samples never
    // enter applyFade() / mFadeLast (which would poison the fade for the whole
    // ramp).  The host's buffer is our processBlock buffer.
    for (int ch = 0; ch < chans && ch < 2; ++ch)
    {
        if (in[ch] == nullptr)
            continue;
        for (int i = 0; i < frameCount; ++i)
        {
            if (!std::isfinite(in[ch][i]))
                in[ch][i] = 0.0f;
        }
    }
    // M2: ramp the first samples in (in place on the DAW buffer) and then
    // de-interleave once.  When no fade is pending applyFade() returns
    // immediately, so this stays a single pass over the block.
    applyFade(in, frameCount);
    for (int ch = 0; ch < chans; ++ch)
        for (int i = 0; i < frameCount; ++i)
        {
            const float s = in[ch][i];
            mScratchBlock[static_cast<size_t>(i) * chans + ch] = std::isfinite(s) ? s : 0.0f;
        }
    for (int ch = 0; ch < chans && ch < 2; ++ch)
        mFadeLast[ch].store(mScratchBlock[static_cast<size_t>(frameCount - 1) * chans + ch],
                           std::memory_order_relaxed);

    // ---- rate adaptation (build 12): project rate -> endpoint rate ----------
    if (resampling)
    {
        const double ratio   = static_cast<double>(hostRate) /
                               static_cast<double>(fmt.sampleRate);      // in per out
        // P1-3 (1.2.12): emit only the endpoint frames that the project material
        // actually fills, counting the frames carried from the previous block.
        // The old ceil() + kResampleMargin over-produced ~2 frames per call,
        // which overflowed the ring every few seconds and made
        // WdmRingBuffer::write drop whole chunks (10-20 ms holes).  needOut is
        // still the only size used below, so the bytes written to the ring always
        // match the number of frames actually produced.
        if (mCarryIn[0].size() < kResampleMaxCarry ||
            mCarryIn[1].size() < kResampleMaxCarry)
        {
            mOversizedBlocks.fetch_add(1, std::memory_order_relaxed);
            mCarryFrames.store(0, std::memory_order_relaxed);
            return;
        }
        const int curCarry = mCarryFrames.load(std::memory_order_relaxed);
        const int carry   = juce::jlimit(0, kResampleMaxCarry, curCarry);
        const int totalIn = carry + frameCount;
        const int needOut = static_cast<int>(std::floor(static_cast<double>(totalIn) / ratio));

        if (needOut <= 0)
        {
            // Not one complete endpoint frame's worth yet: park the project frames
            // (bounded) and write nothing, rather than padding with silence.
            const int keep = juce::jmin(totalIn, kResampleMaxCarry);
            for (int ch = 0; ch < chans && ch < 2; ++ch)
            {
                for (int i = 0; i < keep; ++i)
                    mCarryIn[ch][static_cast<size_t>(i)] =
                        (i < carry) ? mCarryIn[ch][static_cast<size_t>(i)]
                                    : mScratchBlock[static_cast<size_t>(i - carry) * chans + ch];
            }
            mCarryFrames.store(keep, std::memory_order_relaxed);
            return;
        }

        // Producing needOut endpoint frames consumes ~needOut * ratio project
        // frames, i.e. possibly MORE than totalIn, and the interpolator has no
        // upper bound of its own -- it just advances through the buffer.  Give it
        // a zero-padded tail instead of letting it read past the end of the block
        // (the same heap-over-read class as the H1 fix).  The padded tail only
        // affects the last couple of samples.
        const int srcFrames = juce::jmax(totalIn,
                                         static_cast<int>(std::ceil(needOut * ratio))
                                             + kResampleMargin);

        const size_t needFloats = static_cast<size_t>(needOut) * chans;
        if (mScratchResampled.size() < needFloats ||
            mScratchSrc.size() < static_cast<size_t>(srcFrames) ||
            mScratchTmp.size() < static_cast<size_t>(needOut))
        {
            mOversizedBlocks.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        std::fill(mScratchResampled.begin(),
                  mScratchResampled.begin() + static_cast<ptrdiff_t>(needFloats), 0.0f);

        const int ins = chans < 2 ? chans : 2;
        int left = 0;
        for (int ch = 0; ch < ins; ++ch)
        {
            float* src = mScratchSrc.data();
            for (int i = 0; i < carry; ++i)
                src[i] = mCarryIn[ch][static_cast<size_t>(i)];
            for (int i = 0; i < frameCount; ++i)
                src[carry + i] = mScratchBlock[static_cast<size_t>(i) * chans + ch];
            for (int i = totalIn; i < srcFrames; ++i)
                src[i] = 0.0f;                     // zero-padded tail (H1 class)

            const int used = mResampler[ch].process(ratio, src, mScratchTmp.data(), needOut);
            for (int i = 0; i < needOut; ++i)
                mScratchResampled[static_cast<size_t>(i) * chans + ch] =
                    mScratchTmp[static_cast<size_t>(i)];

            // Project frames this call did not consume: carry them in order.
            const int keep = juce::jmax(0, juce::jmin(kResampleMaxCarry, totalIn - used));
            if (ch == 0 || keep < left)
                left = keep;
            const int n = left;
            for (int i = 0; i < n; ++i)
                mCarryIn[ch][static_cast<size_t>(i)] = src[used + i];
        }
        mCarryFrames.store(left, std::memory_order_relaxed);
        // Copy whatever else the endpoint expects (mono -> stereo etc.).
        for (int i = 0; i < needOut; ++i)
            for (int ch = ins; ch < chans; ++ch)
                mScratchResampled[static_cast<size_t>(i) * chans + ch] =
                    (ins > 0) ? mScratchResampled[static_cast<size_t>(i) * chans] : 0.0f;

        if (!mRing.write(mScratchResampled.data(), needFloats * 4))
            mOverruns.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (!mRing.write(mScratchBlock.data(), blockFloats * 4))
        mOverruns.fetch_add(1, std::memory_order_relaxed);
}
