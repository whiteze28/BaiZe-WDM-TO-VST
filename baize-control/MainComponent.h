//------------------------------------------------------------------------------
// MainComponent.h - Industrial Console desktop UI for BaiZeControl
//------------------------------------------------------------------------------
#pragma once

#include <JuceHeader.h>
#include "BaiZeBackend.h"
#include "BaiZeUpdater.h"
#include "BzTheme.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

class ChannelRowWidget : public juce::Component
{
public:
    ChannelRowWidget(int index, std::function<void(int)> onApplySingle);

    void updateFromStatus(const ChannelStatus& st, bool syncEditorText);
    void setBusy(bool busy);
    juce::String getEditedName() const;
    void setEditedName(const juce::String& name);

    void paint(juce::Graphics& g) override;
    void resized() override;

private:
    int mIndex = 0;
    ChannelStatus mStatus;
    juce::TextEditor mNameEditor;
    juce::TextButton mApplyBtn;
    std::function<void(int)> mOnApply;
    bool mInitializedEditor = false;
};

class MainComponent : public juce::Component,
                        private juce::Timer
{
public:
    MainComponent();
    ~MainComponent() override;

    void refreshNow(bool syncNameEditors = false, bool fullRefresh = true);
    void selectTabForPreview(int tabIndex) { switchTab(tabIndex); }

    void paint(juce::Graphics& g) override;
    void resized() override;

private:
    void timerCallback() override;
    void switchTab(int tabIndex);
    void probeWorker();
    void applySnapshot(SystemSnapshot snap, bool syncNameEditors);

    void handleElevate();
    void handleManualRefresh();
    void handleApplyAllNames();
    void handleApplySingleName(int index);
    void startRenameAsync(std::array<juce::String, 8> targets);
    void handleResetDefaultNames();
    void handleSetDefaultFormat(int bitsPerSample);
    void handleExportDiag();
    void setActionBusy(bool busy);

    void handleCheckUpdate();
    void handleDownloadUpdate();
    void handleShowManifestTemplate();
    void appendUpdateLog(const juce::String& line);

    BzLookAndFeel mLookAndFeel;
    BaiZeBackend  mBackend;
    SystemSnapshot mSnapshot;
    ControlConfig  mConfig;

    int mActiveTab = 0; // 0 = Channels & Rename, 1 = Versions & Update

    // Header buttons
    juce::TextButton mElevateBtn;
    juce::TextButton mSoundPanelBtn;
    juce::TextButton mRefreshBtn;
    juce::TextButton mFormatBtn;
    juce::TextButton mFormat32Btn;
    juce::TextButton mDiagBtn;

    // Navigation tabs
    juce::TextButton mTabChannelsBtn;
    juce::TextButton mTabUpdatesBtn;

    // Tab 0 controls
    juce::TextButton mPresetDefaultBtn;
    juce::TextButton mApplyAllNamesBtn;
    std::array<std::unique_ptr<ChannelRowWidget>, 8> mRows;

    // Tab 1 controls
    juce::TextEditor mManifestUrlEditor;
    juce::TextButton mCheckUpdateBtn;
    juce::TextButton mDownloadUpdateBtn;
    juce::TextButton mTemplateBtn;
    juce::TextEditor mUpdateLogBox;

    UpdateCheckOutcome mLastUpdateCheck;
    std::atomic<bool>  mUpdateBusy { false };
    std::atomic<bool>  mActionBusy { false };

    juce::String mStatusFooter;
    bool mStatusIsError = false;
    bool mFirstLoad = true;

    std::mutex              mProbeMutex;
    std::condition_variable mProbeCv;
    std::thread             mProbeThread;
    bool                    mProbeStop = false;
    bool                    mProbeRequested = false;
    bool                    mProbeRequestSyncNames = false;
    bool                    mProbeRequestFull = false;
    bool                    mProbeReady = false;
    bool                    mPendingSyncNames = false;
    SystemSnapshot          mPendingSnapshot;
    int                     mProbeTick = 0;
};
