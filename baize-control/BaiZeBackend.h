//------------------------------------------------------------------------------
// BaiZeBackend.h - Live Windows driver/endpoint/IPC probe + actions
//------------------------------------------------------------------------------
#pragma once

#include <JuceHeader.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

struct ChannelStatus
{
    int          cableIndex = 0;         // 1..4
    bool         isCapture  = false;     // false = Play (Render), true = Mic (Capture)
    juce::String refString;              // "waveplay1" / "wavemic1"
    juce::String defaultName;            // "BaiZe Play 1" / "BaiZe Mic 1"
    bool         present    = false;
    bool         enabled    = false;     // DEVICE_STATE_ACTIVE
    juce::String stateLabel;             // Localized state
    juce::String displayName;            // Current outer Sound-panel name (DeviceDesc/FriendlyName)
    juce::String bridgeName;             // Underlying topology bridge pin name (Levels tab)
    juce::String endpointId;
    int          sampleRate = 0;
    int          bitsPerSample = 0;
    int          channels = 0;

    // Non-intrusive read-only IPC mirror status (Global\BaiZeRingN / Global\BaiZeMicN)
    bool         ipcMapped    = false;
    bool         ipcActive    = false;   // (Flags & VD_IPC_DIR_MASK) != 0
    bool         ipcStreaming = false;   // WritePos moved since previous poll
    int          ipcSampleRate = 0;
    int          ipcBits = 0;
    uint64_t     ipcWritePos = 0;
    uint64_t     ipcReadPos  = 0;
};

struct DriverOverview
{
    bool         elevated = false;
    bool         deviceInstalled = false;
    bool         deviceHealthy   = false;
    uint32_t     problemCode     = 0;
    juce::String pnpStatusText;
    juce::String pnpInstanceId;
    juce::String driverBuild;          // e.g. "build42"
    juce::String ipcLayout;            // e.g. "2"
    juce::String ipcStatusRaw;
    juce::String sysFileVersion;
    juce::String infDriverVer;         // e.g. "12/30/2026  2.18.50.862"
    juce::String wdmToVstVersion;
    juce::String vstToWdmVersion;
    juce::String controlVersion;
};

struct SystemSnapshot
{
    DriverOverview          driver;
    std::array<ChannelStatus, 8> channels; // 0..3 Play 1..4, 4..7 Mic 1..4
    int                     activeEndpoints = 0;
    int                     streamingCount  = 0;
};

struct ActionResult
{
    bool         ok = false;
    bool         needsElevation = false;
    int          changedCount = 0;
    juce::String message;
};

// Log / temporary-file inventory for the control console's cleanup tab.
struct TempLogItem
{
    juce::File   file;
    juce::String name;
    juce::int64  sizeBytes = 0;
    juce::Time   modified;
    bool         isDirectory = false;
};

struct ControlConfig
{
    juce::String updateManifestUrl;
};

class BaiZeBackend
{
public:
    BaiZeBackend();
    ~BaiZeBackend();

    BaiZeBackend(const BaiZeBackend&) = delete;
    BaiZeBackend& operator=(const BaiZeBackend&) = delete;

    SystemSnapshot probeSystem(bool fullRefresh = true);

    // build 57 (OPT-6): called from the PnP notification callback when an audio
    // endpoint arrives or disappears, so the next probe refreshes static data
    // only on a real device change instead of every 10 seconds.
    void markDevicesDirty() { mDevicesDirty.store(true, std::memory_order_release); }

    ActionResult renameEndpoints(const std::array<juce::String, 8>& targetNames);
    ActionResult setAllDefaultFormat(int sampleRate, int bitsPerSample);

    // Diagnostic logs / update downloads kept in %TEMP%.  Listing is read-only;
    // deletion only accepts entries under the current user temp directory.
    std::vector<TempLogItem> listTemporaryLogs() const;
    bool deleteTemporaryLogs(const std::vector<juce::File>& files,
                             int& outRemoved, int& outFailed) const;

    bool openSoundControlPanel() const;
    bool relaunchElevated() const;
    juce::String exportDiagnosticsReport(const SystemSnapshot& snap) const;

    ControlConfig loadConfig() const;
    bool saveConfig(const ControlConfig& cfg) const;

    static std::array<juce::String, 8> defaultNames();

private:
    void ensureDeviceNotifications();

    std::array<uint64_t, 8>      mLastWritePos {};
    bool                         mHasCachedStatic = false;
    DriverOverview               mCachedOverview;
    std::array<ChannelStatus, 8> mCachedStaticChannels;
    int                          mCachedActiveEndpoints = 0;

    std::atomic<bool>            mDevicesDirty { false };
    bool                         mNotifyInitialised = false;
    void*                        mNotifyRender = nullptr;
    void*                        mNotifyCapture = nullptr;
};
