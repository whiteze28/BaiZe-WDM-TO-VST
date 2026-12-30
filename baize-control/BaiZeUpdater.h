//------------------------------------------------------------------------------
// BaiZeUpdater.h - WinHTTP server manifest check + SHA256 self-update
//------------------------------------------------------------------------------
#pragma once

#include <JuceHeader.h>
#include <functional>

struct RemoteReleaseInfo
{
    bool         valid = false;
    juce::String controlVersion;
    juce::String controlUrl;
    juce::String controlSha256;
    juce::String driverBuild;
    juce::String driverVer;
    juce::String driverUrl;
    juce::String driverSha256;
    juce::String pluginsVersion;
    juce::String notes;
    juce::String rawSummary;
};

struct UpdateCheckOutcome
{
    bool              ok = false;
    bool              hasControlUpdate = false;
    bool              hasDriverUpdate  = false;
    bool              hasPluginUpdate  = false;
    juce::String      statusMessage;
    RemoteReleaseInfo remote;
};

class BaiZeUpdater
{
public:
    static juce::String sampleManifestJson();
    static int compareVersions(const juce::String& a, const juce::String& b);

    static UpdateCheckOutcome checkManifestSync(const juce::String& url,
                                                const juce::String& localControlVer,
                                                const juce::String& localDriverBuild,
                                                const juce::String& localPluginsVer);

    static bool downloadAndVerifySync(const juce::String& url,
                                      const juce::String& expectedSha256,
                                      const juce::File& targetFile,
                                      juce::String& outMessage);

    static bool launchDownloadedUpdate(const juce::File& downloadedFile,
                                       juce::String& outMessage);
};
