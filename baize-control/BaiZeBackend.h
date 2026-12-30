//------------------------------------------------------------------------------
// BaiZeBackend.h - Live Windows driver/endpoint/IPC probe + actions
//------------------------------------------------------------------------------
#pragma once

#include <JuceHeader.h>
#include <array>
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

struct ControlConfig
{
    juce::String updateManifestUrl;
    std::array<juce::String, 8> customNames;
};

class BaiZeBackend
{
public:
    BaiZeBackend();

    SystemSnapshot probeSystem(bool fullRefresh = true);

    ActionResult renameEndpoints(const std::array<juce::String, 8>& targetNames);
    ActionResult setAllDefaultFormat(int sampleRate, int bitsPerSample);

    bool openSoundControlPanel() const;
    bool relaunchElevated() const;
    juce::String exportDiagnosticsReport(const SystemSnapshot& snap) const;

    ControlConfig loadConfig() const;
    bool saveConfig(const ControlConfig& cfg) const;

    static std::array<juce::String, 8> defaultNames();

private:
    std::array<uint64_t, 8>      mLastWritePos {};
    bool                         mHasCachedStatic = false;
    DriverOverview               mCachedOverview;
    std::array<ChannelStatus, 8> mCachedStaticChannels;
    int                          mCachedActiveEndpoints = 0;
};
