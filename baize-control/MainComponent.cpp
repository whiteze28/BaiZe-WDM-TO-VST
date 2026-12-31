//------------------------------------------------------------------------------
// MainComponent.cpp - Industrial Console UI implementation for BaiZeControl
//
// Pure ASCII source with UTF-8 byte escapes via BzUi::C().
//------------------------------------------------------------------------------
#include "MainComponent.h"

namespace
{
constexpr int kHeaderH = 56;
constexpr int kOledH   = 82;
constexpr int kTabH    = 34;
constexpr int kFooterH = 28;
constexpr int kPad     = 14;

struct ChannelCols
{
    int pillX   = 6;
    int pillW   = 64;
    int editX   = 76;
    int editW   = 176;
    int bridgeX = 0;
    int bridgeW = 104;
    int fmtX    = 0;
    int fmtW    = 84;
    int ipcX    = 0;
    int ipcW    = 114;
    int btnX    = 0;
    int btnW    = 60;

    static ChannelCols compute(int rowW)
    {
        ChannelCols c;
        c.btnX    = rowW - 6 - c.btnW;
        c.ipcX    = c.btnX - 8 - c.ipcW;
        c.fmtX    = c.ipcX - 8 - c.fmtW;
        c.bridgeX = c.fmtX - 8 - c.bridgeW;
        c.editW   = juce::jmax(110, c.bridgeX - 8 - c.editX);
        return c;
    }
};

// build 57 (OPT-6): only fields that actually affect painted pixels take part
// in the change test; IPC cursor positions and raw registry strings change
// without any visible difference and must not trigger repaints.
bool channelPaintStateEqual(const ChannelStatus& a, const ChannelStatus& b)
{
    return a.cableIndex == b.cableIndex &&
           a.isCapture == b.isCapture &&
           a.present == b.present &&
           a.enabled == b.enabled &&
           a.stateLabel == b.stateLabel &&
           a.bridgeName == b.bridgeName &&
           a.sampleRate == b.sampleRate &&
           a.bitsPerSample == b.bitsPerSample &&
           a.ipcMapped == b.ipcMapped &&
           a.ipcActive == b.ipcActive &&
           a.ipcStreaming == b.ipcStreaming &&
           a.ipcSampleRate == b.ipcSampleRate;
}

bool driverPaintStateEqual(const DriverOverview& a, const DriverOverview& b)
{
    return a.deviceInstalled == b.deviceInstalled &&
           a.deviceHealthy == b.deviceHealthy &&
           a.problemCode == b.problemCode &&
           a.pnpStatusText == b.pnpStatusText &&
           a.pnpInstanceId == b.pnpInstanceId &&
           a.driverBuild == b.driverBuild &&
           a.ipcLayout == b.ipcLayout &&
           a.sysFileVersion == b.sysFileVersion &&
           a.infDriverVer == b.infDriverVer &&
           a.wdmToVstVersion == b.wdmToVstVersion &&
           a.vstToWdmVersion == b.vstToWdmVersion &&
           a.controlVersion == b.controlVersion;
}
} // namespace

//==============================================================================
ChannelRowWidget::ChannelRowWidget(int index, std::function<void(int)> onApplySingle)
    : mIndex(index),
      mApplyBtn(BzUi::C("\xe5\xba\x94\xe7\x94\xa8")), // "应用"
      mOnApply(std::move(onApplySingle))
{
    mNameEditor.setFont(BzUi::uiFont(12.5f));
    mNameEditor.setBorder(juce::BorderSize<int>(2, 8, 2, 8));
    mNameEditor.setColour(juce::TextEditor::backgroundColourId, BzUi::colKeyBg);
    mNameEditor.setColour(juce::TextEditor::textColourId, BzUi::colTitle);
    mNameEditor.setJustification(juce::Justification::centredLeft);
    mNameEditor.onReturnKey = [this] {
        if (mOnApply)
            mOnApply(mIndex);
    };
    addAndMakeVisible(mNameEditor);

    mApplyBtn.onClick = [this] {
        if (mOnApply)
            mOnApply(mIndex);
    };
    addAndMakeVisible(mApplyBtn);
}

void ChannelRowWidget::updateFromStatus(const ChannelStatus& st, bool syncEditorText)
{
    const bool paintChanged = !channelPaintStateEqual(mStatus, st);
    mStatus = st;
    if (!mInitializedEditor || syncEditorText)
    {
        const juce::String text = st.displayName.isNotEmpty() ? st.displayName : st.defaultName;
        if (mNameEditor.getText() != text)
            mNameEditor.setText(text, juce::dontSendNotification);
        mInitializedEditor = true;
    }
    if (paintChanged)
        repaint();
}

void ChannelRowWidget::setBusy(bool busy)
{
    mApplyBtn.setEnabled(!busy);
    mNameEditor.setEnabled(!busy);
}

juce::String ChannelRowWidget::getEditedName() const
{
    return mNameEditor.getText().trim();
}

void ChannelRowWidget::setEditedName(const juce::String& name)
{
    mNameEditor.setText(name, juce::dontSendNotification);
    mInitializedEditor = true;
}

void ChannelRowWidget::paint(juce::Graphics& g)
{
    const auto b = getLocalBounds().toFloat().reduced(0.5f);
    g.setColour(BzUi::colModBg);
    g.fillRoundedRectangle(b, 5.0f);
    g.setColour(BzUi::colHair);
    g.drawRoundedRectangle(b, 5.0f, 1.0f);

    // 1) Channel keycap pill: [PLAY 1] / [MIC 1]
    const ChannelCols cols = ChannelCols::compute(getWidth());
    const bool isMic = mStatus.isCapture;
    const juce::Rectangle<float> pill((float)cols.pillX, 5.0f, (float)cols.pillW, b.getHeight() - 10.0f);
    g.setColour(isMic ? BzUi::colTxOrange : BzUi::colInk);
    g.fillRoundedRectangle(pill, 4.0f);
    g.setColour(juce::Colours::white);
    g.setFont(BzUi::monoFont(11.5f, true));
    const juce::String tag = (isMic ? "MIC " : "PLAY ") + juce::String(mStatus.cableIndex);
    g.drawText(tag, pill, juce::Justification::centred, false);

    // 3) Bridge connector underlying name ("级别" tab label)
    g.setFont(BzUi::uiFont(11.8f));
    g.setColour(mStatus.bridgeName.isNotEmpty() ? BzUi::colBody : BzUi::colDim);
    const juce::String br = mStatus.bridgeName.isNotEmpty() ? mStatus.bridgeName : "-";
    g.drawText(br, cols.bridgeX, 0, cols.bridgeW, getHeight(), juce::Justification::centredLeft, true);

    // 4) Format badge
    juce::String fmtStr = "--";
    juce::Colour fmtCol = BzUi::colDim;
    if (mStatus.sampleRate > 0 && mStatus.bitsPerSample > 0)
    {
        fmtStr = juce::String::formatted("%db / %.1fk",
                                         mStatus.bitsPerSample,
                                         mStatus.sampleRate / 1000.0);
        // Clean integer formatting for exact kHz like 48 / 96 / 192
        if (mStatus.sampleRate % 1000 == 0)
            fmtStr = juce::String::formatted("%db / %dk",
                                             mStatus.bitsPerSample,
                                             mStatus.sampleRate / 1000);
        fmtCol = BzUi::colTitle;
    }
    g.setFont(BzUi::monoFont(11.8f, false));
    g.setColour(fmtCol);
    g.drawText(fmtStr, cols.fmtX, 0, cols.fmtW, getHeight(), juce::Justification::centredLeft, false);

    // 5) Live IPC & Endpoint status pill
    juce::Colour dotCol = BzUi::colDim;
    juce::String stText = mStatus.stateLabel;
    if (!mStatus.present)
    {
        dotCol = BzUi::colOledRed;
    }
    else if (!mStatus.enabled)
    {
        dotCol = BzUi::colOledAmber;
    }
    else if (mStatus.ipcStreaming)
    {
        dotCol = juce::Colour(0xFF179C62);
        stText = BzUi::C("\x49\x50\x43\x20\xe6\x8e\xa8\xe6\xb5\x81\xe4\xb8\xad"); // "IPC 推流中"
        if (mStatus.ipcSampleRate > 0)
            stText += juce::String::formatted(" %dk", mStatus.ipcSampleRate / 1000);
    }
    else if (mStatus.ipcActive)
    {
        dotCol = juce::Colour(0xFF2B7CE9);
        stText = BzUi::C("\x49\x50\x43\x20\xe5\xb7\xb2\xe8\xbf\x9e\xe6\x8e\xa5"); // "IPC 已连接"
    }
    else
    {
        dotCol = juce::Colour(0xFF2A9D68);
        stText = BzUi::C("\xe5\xb0\xb1\xe7\xbb\xaa"); // "就绪"
        if (mStatus.ipcMapped)
            stText += " (IPC)";
    }

    const float dotY = (getHeight() - 8.0f) * 0.5f;
    g.setColour(dotCol);
    g.fillEllipse((float)cols.ipcX, dotY, 8.0f, 8.0f);
    g.setFont(BzUi::uiFont(11.8f));
    g.setColour(BzUi::colTitle);
    g.drawText(stText, cols.ipcX + 13, 0, cols.ipcW - 13, getHeight(),
               juce::Justification::centredLeft, true);
}

void ChannelRowWidget::resized()
{
    const ChannelCols cols = ChannelCols::compute(getWidth());
    const int h = getHeight();
    mApplyBtn.setBounds(cols.btnX, 4, cols.btnW, h - 8);
    mNameEditor.setBounds(cols.editX, 4, cols.editW, h - 8);
}

//==============================================================================
MainComponent::MainComponent()
    : mElevateBtn(""),
      mSoundPanelBtn(BzUi::C("\xe5\xa3\xb0\xe9\x9f\xb3\xe9\x9d\xa2\xe6\x9d\xbf")), // "声音面板"
      mRefreshBtn(BzUi::C("\xe5\x88\xb7\xe6\x96\xb0")), // "刷新"
      mFormatBtn("24b/48k"),
      mFormat32Btn("32b/48k"),
      mDiagBtn(BzUi::C("\xe5\xaf\xbc\xe5\x87\xba\xe8\xaf\x8a\xe6\x96\xad")), // "导出诊断"
      mTabChannelsBtn(BzUi::C("\xe9\x80\x9a\xe9\x81\x93\xe4\xb8\x8e\xe6\x94\xb9\xe5\x90\x8d")), // "通道与改名"
      mTabUpdatesBtn(BzUi::C("\xe7\x89\x88\xe6\x9c\xac\xe4\xb8\x8e\xe8\x87\xaa\xe6\x9b\xb4\xe6\x96\xb0")), // "版本与自更新"
      mPresetDefaultBtn(BzUi::C("\xe9\xbb\x98\xe8\xae\xa4\x20\x42\x61\x69\x5a\x65\x20\xe5\x91\xbd\xe5\x90\x8d")), // "默认 BaiZe 命名"
      mApplyAllNamesBtn(BzUi::C("\xe5\xba\x94\xe7\x94\xa8\xe5\x85\xa8\xe9\x83\xa8\xe6\x94\xb9\xe5\x90\x8d")), // "应用全部改名"
      mCheckUpdateBtn(BzUi::C("\xe6\xa3\x80\xe6\x9f\xa5\xe6\x9b\xb4\xe6\x96\xb0")), // "检查更新"
      mDownloadUpdateBtn(BzUi::C("\xe4\xb8\x8b\xe8\xbd\xbd\xe5\xb9\xb6\xe6\x9b\xb4\xe6\x96\xb0")), // "下载并更新"
      mTemplateBtn(BzUi::C("\xe6\x9f\xa5\xe7\x9c\x8b\x20\x4d\x61\x6e\x69\x66\x65\x73\x74\x20\xe6\xa0\xbc\xe5\xbc\x8f")) // "查看 Manifest 格式"
{
    setLookAndFeel(&mLookAndFeel);
    mConfig = mBackend.loadConfig();

    // Header actions
    mElevateBtn.onClick    = [this] { handleElevate(); };
    mSoundPanelBtn.onClick = [this] { mBackend.openSoundControlPanel(); };
    mRefreshBtn.onClick    = [this] { handleManualRefresh(); };
    mFormatBtn.onClick     = [this] { handleSetDefaultFormat(24); };
    mFormat32Btn.onClick   = [this] { handleSetDefaultFormat(32); };
    mDiagBtn.onClick       = [this] { handleExportDiag(); };
    addAndMakeVisible(mElevateBtn);
    addAndMakeVisible(mSoundPanelBtn);
    addAndMakeVisible(mRefreshBtn);
    addAndMakeVisible(mFormatBtn);
    addAndMakeVisible(mFormat32Btn);
    addAndMakeVisible(mDiagBtn);

    // Tabs
    mTabChannelsBtn.onClick = [this] { switchTab(0); };
    mTabUpdatesBtn.onClick  = [this] { switchTab(1); };
    addAndMakeVisible(mTabChannelsBtn);
    addAndMakeVisible(mTabUpdatesBtn);

    // Tab 0 buttons & rows
    mPresetDefaultBtn.onClick   = [this] { handleResetDefaultNames(); };
    mApplyAllNamesBtn.onClick   = [this] { handleApplyAllNames(); };
    mApplyAllNamesBtn.setColour(juce::TextButton::buttonColourId, BzUi::colTxOrange);
    mApplyAllNamesBtn.setColour(juce::TextButton::textColourOffId, juce::Colours::white);

    addAndMakeVisible(mPresetDefaultBtn);
    addAndMakeVisible(mApplyAllNamesBtn);

    for (int i = 0; i < 8; ++i)
    {
        mRows[(size_t)i] = std::make_unique<ChannelRowWidget>(
            i, [this](int idx) { handleApplySingleName(idx); });
        addAndMakeVisible(*mRows[(size_t)i]);
    }

    // Tab 1 controls
    mManifestUrlEditor.setFont(BzUi::monoFont(11.5f));
    mManifestUrlEditor.setTextToShowWhenEmpty(
        "https://your-server.example.com/baize/version.json",
        BzUi::colDim);
    mManifestUrlEditor.setText(mConfig.updateManifestUrl, juce::dontSendNotification);
    addChildComponent(mManifestUrlEditor);

    mCheckUpdateBtn.setColour(juce::TextButton::buttonColourId, BzUi::colTxOrange);
    mCheckUpdateBtn.setColour(juce::TextButton::textColourOffId, juce::Colours::white);
    mCheckUpdateBtn.onClick    = [this] { handleCheckUpdate(); };
    mDownloadUpdateBtn.onClick = [this] { handleDownloadUpdate(); };
    mTemplateBtn.onClick       = [this] { handleShowManifestTemplate(); };
    mDownloadUpdateBtn.setEnabled(false);
    addChildComponent(mCheckUpdateBtn);
    addChildComponent(mDownloadUpdateBtn);
    addChildComponent(mTemplateBtn);

    mUpdateLogBox.setMultiLine(true);
    mUpdateLogBox.setReadOnly(true);
    mUpdateLogBox.setScrollbarsShown(true);
    mUpdateLogBox.setFont(BzUi::uiFont(11.5f));
    mUpdateLogBox.setColour(juce::TextEditor::backgroundColourId, BzUi::colOledBg);
    mUpdateLogBox.setColour(juce::TextEditor::textColourId, BzUi::colOledFg);
    mUpdateLogBox.setColour(juce::TextEditor::outlineColourId, BzUi::colOledBorder);
    mUpdateLogBox.setText(
        BzUi::C("\xe5\xa1\xab\xe5\x85\xa5\xe6\x9c\x8d\xe5\x8a\xa1\xe5\x99\xa8\xe6\xb8\x85\xe5\x8d\x95\x20\x55\x52\x4c\xef\xbc\x8c\xe7\x82\xb9\xe5\x87\xbb\xe3\x80\x8c\xe6\xa3\x80\xe6\x9f\xa5\xe6\x9b\xb4\xe6\x96\xb0\xe3\x80\x8d\xe5\x8d\xb3\xe5\x8f\xaf\xe9\x80\x9a\xe8\xbf\x87\x20\x57\x69\x6e\x48\x54\x54\x50\x20\xe8\x8e\xb7\xe5\x8f\x96\xe7\xba\xbf\xe4\xb8\x8a\xe7\x89\x88\xe6\x9c\xac\xe4\xb8\x8e\x20\x53\x48\x41\x32\x35\x36\x20\xe6\xa0\xa1\xe9\xaa\x8c\xe3\x80\x82"),
        juce::dontSendNotification);
    addChildComponent(mUpdateLogBox);

    switchTab(0);
    setSize(680, 648);

    mProbeThread = std::thread([this] { probeWorker(); });
    refreshNow(true);
    startTimerHz(20);
}

MainComponent::~MainComponent()
{
    stopTimer();
    {
        std::lock_guard<std::mutex> lk(mProbeMutex);
        mProbeStop = true;
    }
    mProbeCv.notify_all();
    if (mProbeThread.joinable())
        mProbeThread.join();
    setLookAndFeel(nullptr);
}

void MainComponent::probeWorker()
{
    for (;;)
    {
        bool syncNames = false;
        bool fullRefresh = true;
        {
            std::unique_lock<std::mutex> lk(mProbeMutex);
            mProbeCv.wait(lk, [this] { return mProbeStop || mProbeRequested; });
            if (mProbeStop)
                return;
            mProbeRequested = false;
            syncNames = mProbeRequestSyncNames;
            mProbeRequestSyncNames = false;
            fullRefresh = mProbeRequestFull;
            mProbeRequestFull = false;
        }

        SystemSnapshot snap = mBackend.probeSystem(fullRefresh);

        {
            std::lock_guard<std::mutex> lk(mProbeMutex);
            mPendingSnapshot = std::move(snap);
            mPendingSyncNames = mPendingSyncNames || syncNames;
            mProbeReady = true;
        }
    }
}

void MainComponent::timerCallback()
{
    SystemSnapshot snap;
    bool hasSnap = false;
    bool syncNames = false;
    {
        std::lock_guard<std::mutex> lk(mProbeMutex);
        if (mProbeReady)
        {
            snap = std::move(mPendingSnapshot);
            syncNames = mPendingSyncNames;
            mPendingSyncNames = false;
            mProbeReady = false;
            hasSnap = true;
        }
    }
    if (hasSnap)
        applySnapshot(std::move(snap), syncNames);

    if (++mProbeTick >= 20)
    {
        mProbeTick = 0;
        // build 57 (OPT-6): one light probe per second (registry IpcStatus +
        // mapped IPC rings only).  File versions, PnP topology and endpoint
        // properties are cached and refreshed only on startup, manual refresh,
        // an action, or a real endpoint arrival/removal notification.
        refreshNow(false, false);
    }
}

void MainComponent::refreshNow(bool syncNameEditors, bool fullRefresh)
{
    {
        std::lock_guard<std::mutex> lk(mProbeMutex);
        mProbeRequested = true;
        if (syncNameEditors)
            mProbeRequestSyncNames = true;
        if (fullRefresh)
            mProbeRequestFull = true;
    }
    mProbeCv.notify_one();
}

void MainComponent::applySnapshot(SystemSnapshot snap, bool syncNameEditors)
{
    const bool firstLoad = mFirstLoad;
    const bool oldElevated = mSnapshot.driver.elevated;
    const bool driverChanged = !driverPaintStateEqual(mSnapshot.driver, snap.driver);
    const bool countsChanged =
        mSnapshot.activeEndpoints != snap.activeEndpoints ||
        mSnapshot.streamingCount != snap.streamingCount;

    mSnapshot = std::move(snap);

    const bool elev = mSnapshot.driver.elevated;
    if (firstLoad || oldElevated != elev)
    {
        mElevateBtn.setButtonText(
            elev ? BzUi::C("\xe7\xae\xa1\xe7\x90\x86\xe5\x91\x98\xe5\xb0\xb1\xe7\xbb\xaa") // "管理员就绪"
                 : BzUi::C("\xe7\x82\xb9\xe5\x87\xbb\xe6\x8f\x90\xe6\x9d\x83"));        // "点击提权"
        mElevateBtn.setColour(juce::TextButton::buttonColourId,
                              elev ? BzUi::colModBg : BzUi::colInk);
        mElevateBtn.setColour(juce::TextButton::textColourOffId,
                              elev ? juce::Colour(0xFF179C62) : BzUi::colOledAmber);
    }
    const bool enableElevate = !elev && !mActionBusy.load(std::memory_order_acquire);
    if (mElevateBtn.isEnabled() != enableElevate)
        mElevateBtn.setEnabled(enableElevate);

    for (int i = 0; i < 8; ++i)
    {
        // updateFromStatus repaints its own row only when displayed fields
        // changed; this loop itself no longer forces eight repaints per second.
        mRows[(size_t)i]->updateFromStatus(mSnapshot.channels[(size_t)i],
                                            syncNameEditors || firstLoad);
    }

    if (firstLoad)
    {
        mStatusFooter = BzUi::C("\xe5\xb7\xb2\xe5\xb0\xb1\xe7\xbb\xaa\x20\xc2\xb7\x20\xe5\x8f\xaf\xe7\x9b\xb4\xe6\x8e\xa5\xe4\xbf\xae\xe6\x94\xb9\xe7\xab\xaf\xe7\x82\xb9\xe5\x90\x8d\xe7\xa7\xb0\xe6\x88\x96\xe7\x9b\x91\xe6\x8e\xa7\xe5\xae\x9e\xe6\x97\xb6\x20\x49\x50\x43\x20\xe7\x8a\xb6\xe6\x80\x81");
        mFirstLoad = false;
    }

    if (firstLoad || driverChanged || countsChanged)
        repaint();
}

void MainComponent::switchTab(int tabIndex)
{
    mActiveTab = tabIndex;
    const bool isChan = (tabIndex == 0);

    mTabChannelsBtn.setColour(juce::TextButton::buttonColourId, isChan ? BzUi::colInk : BzUi::colKeyBg);
    mTabChannelsBtn.setColour(juce::TextButton::textColourOffId, isChan ? juce::Colours::white : BzUi::colTitle);

    mTabUpdatesBtn.setColour(juce::TextButton::buttonColourId, !isChan ? BzUi::colInk : BzUi::colKeyBg);
    mTabUpdatesBtn.setColour(juce::TextButton::textColourOffId, !isChan ? juce::Colours::white : BzUi::colTitle);

    mPresetDefaultBtn.setVisible(isChan);
    mApplyAllNamesBtn.setVisible(isChan);
    for (auto& r : mRows)
        r->setVisible(isChan);

    mManifestUrlEditor.setVisible(!isChan);
    mCheckUpdateBtn.setVisible(!isChan);
    mDownloadUpdateBtn.setVisible(!isChan);
    mTemplateBtn.setVisible(!isChan);
    mUpdateLogBox.setVisible(!isChan);

    repaint();
}

void MainComponent::handleElevate()
{
    if (mBackend.relaunchElevated())
    {
        if (auto* app = juce::JUCEApplication::getInstance())
            app->quit();
    }
    else
    {
        mStatusIsError = true;
        mStatusFooter = BzUi::C("\xe6\x8f\x90\xe6\x9d\x83\xe5\x90\xaf\xe5\x8a\xa8\xe5\xb7\xb2\xe5\x8f\x96\xe6\xb6\x88");
        repaint();
    }
}

void MainComponent::handleManualRefresh()
{
    // Full refresh on explicit request; includes static file/PnP/endpoint data.
    refreshNow(true, true);
}

void MainComponent::setActionBusy(bool busy)
{
    mActionBusy.store(busy, std::memory_order_release);
    mPresetDefaultBtn.setEnabled(!busy);
    mApplyAllNamesBtn.setEnabled(!busy);
    mFormatBtn.setEnabled(!busy);
    mFormat32Btn.setEnabled(!busy);
    mElevateBtn.setEnabled(!mSnapshot.driver.elevated && !busy);
    for (auto& r : mRows)
        r->setBusy(busy);
}

void MainComponent::startRenameAsync(std::array<juce::String, 8> targets)
{
    if (mActionBusy.load(std::memory_order_acquire))
        return;

    setActionBusy(true);
    mStatusIsError = false;
    mStatusFooter = BzUi::C("\xe6\xad\xa3\xe5\x9c\xa8\xe5\xba\x94\xe7\x94\xa8\xe7\xab\xaf\xe7\x82\xb9\xe5\x90\x8d\xe7\xa7\xb0\x2e\x2e\x2e"); // applying endpoint names
    repaint();

    juce::Component::SafePointer<MainComponent> safe(this);
    std::thread([safe, targets = std::move(targets)]() {
        // A local backend keeps the worker independent from the component's
        // lifetime (closing the window cannot destroy an in-flight COM call).
        BaiZeBackend backend;
        const ActionResult r = backend.renameEndpoints(targets);
        juce::MessageManager::callAsync([safe, r]() {
            if (!safe)
                return;
            safe->setActionBusy(false);
            safe->mStatusIsError = !r.ok;
            safe->mStatusFooter = r.message;
            safe->repaint();
            if (r.ok)
                safe->refreshNow(true, true);
        });
    }).detach();
}

void MainComponent::handleApplyAllNames()
{
    if (mActionBusy.load(std::memory_order_acquire))
        return;
    std::array<juce::String, 8> targets;
    for (int i = 0; i < 8; ++i)
        targets[(size_t)i] = mRows[(size_t)i]->getEditedName();
    startRenameAsync(std::move(targets));
}

void MainComponent::handleApplySingleName(int index)
{
    if (mActionBusy.load(std::memory_order_acquire))
        return;
    std::array<juce::String, 8> targets;
    for (int i = 0; i < 8; ++i)
        targets[(size_t)i] = (i == index) ? mRows[(size_t)i]->getEditedName() : juce::String();
    startRenameAsync(std::move(targets));
}

void MainComponent::handleResetDefaultNames()
{
    const auto defs = BaiZeBackend::defaultNames();
    for (int i = 0; i < 8; ++i)
        mRows[(size_t)i]->setEditedName(defs[(size_t)i]);
    mStatusIsError = false;
    mStatusFooter = BzUi::C("\xe5\xb7\xb2\xe5\xa1\xab\xe5\x85\xa5\xe9\xbb\x98\xe8\xae\xa4\xe5\x90\x8d\xe7\xa7\xb0\xef\xbc\x8c\xe7\x82\xb9\xe5\x87\xbb\xe3\x80\x8c\xe5\xba\x94\xe7\x94\xa8\xe5\x85\xa8\xe9\x83\xa8\xe6\x94\xb9\xe5\x90\x8d\xe3\x80\x8d\xe7\x94\x9f\xe6\x95\x88");
    repaint();
}

void MainComponent::handleSetDefaultFormat(int bitsPerSample)
{
    if (mActionBusy.load(std::memory_order_acquire))
        return;

    setActionBusy(true);
    mStatusIsError = false;
    mStatusFooter = BzUi::C("\xe6\xad\xa3\xe5\x9c\xa8\xe8\xae\xbe\xe7\xbd\xae\xe9\xbb\x98\xe8\xae\xa4\xe6\xa0\xbc\xe5\xbc\x8f\x2e\x2e\x2e"); // setting default format
    repaint();

    juce::Component::SafePointer<MainComponent> safe(this);
    std::thread([safe, bitsPerSample]() {
        BaiZeBackend backend;
        const ActionResult r = backend.setAllDefaultFormat(48000, bitsPerSample);
        juce::MessageManager::callAsync([safe, r]() {
            if (!safe)
                return;
            safe->setActionBusy(false);
            safe->mStatusIsError = !r.ok;
            safe->mStatusFooter = r.message;
            safe->repaint();
            safe->refreshNow(false, true);
        });
    }).detach();
}

void MainComponent::handleExportDiag()
{
    const juce::String p = mBackend.exportDiagnosticsReport(mSnapshot);
    mStatusIsError = false;
    mStatusFooter = BzUi::C("\xe5\xb7\xb2\xe5\xaf\xbc\xe5\x87\xba\xe8\xaf\x8a\xe6\x96\xad\xe6\x8a\xa5\xe5\x91\x8a: ") + p;
    repaint();
}

void MainComponent::appendUpdateLog(const juce::String& line)
{
    const juce::String ts = juce::Time::getCurrentTime().formatted("[%H:%M:%S] ");
    const juce::String cur = mUpdateLogBox.getText();
    mUpdateLogBox.setText(cur.isEmpty() ? (ts + line) : (cur + "\n" + ts + line),
                          juce::dontSendNotification);
    mUpdateLogBox.moveCaretToEnd();
}

void MainComponent::handleCheckUpdate()
{
    if (mUpdateBusy.exchange(true))
        return;

    const juce::String url = mManifestUrlEditor.getText().trim();
    mConfig.updateManifestUrl = url;
    mBackend.saveConfig(mConfig);

    mCheckUpdateBtn.setEnabled(false);
    mDownloadUpdateBtn.setEnabled(false);
    appendUpdateLog(BzUi::C("\xe6\xad\xa3\xe5\x9c\xa8\xe8\xaf\xb7\xe6\xb1\x82: ") + url);

    const juce::String ctrlVer = mSnapshot.driver.controlVersion;
    const juce::String drvBuild = mSnapshot.driver.driverBuild;
    const juce::String plgVer = mSnapshot.driver.wdmToVstVersion;

    juce::Component::SafePointer<MainComponent> safe(this);
    std::thread([safe, url, ctrlVer, drvBuild, plgVer]() {
        const auto outcome = BaiZeUpdater::checkManifestSync(url, ctrlVer, drvBuild, plgVer);
        juce::MessageManager::callAsync([safe, outcome]() {
            if (!safe)
                return;
            safe->mUpdateBusy = false;
            safe->mCheckUpdateBtn.setEnabled(true);
            safe->mLastUpdateCheck = outcome;

            safe->mStatusIsError = !outcome.ok;
            safe->mStatusFooter = outcome.statusMessage;
            safe->appendUpdateLog(outcome.statusMessage);

            if (outcome.ok && outcome.remote.valid)
            {
                safe->appendUpdateLog(
                    "  Remote -> Control: " + outcome.remote.controlVersion
                    + " | Driver: " + outcome.remote.driverBuild
                    + " | Plugins: " + outcome.remote.pluginsVersion);
                if (outcome.remote.notes.isNotEmpty())
                    safe->appendUpdateLog("  Notes  -> " + outcome.remote.notes);

                const bool canDownload =
                    (outcome.hasDriverUpdate && outcome.remote.driverUrl.isNotEmpty()) ||
                    (outcome.hasControlUpdate && outcome.remote.controlUrl.isNotEmpty());
                safe->mDownloadUpdateBtn.setEnabled(canDownload);
            }
            safe->repaint();
        });
    }).detach();
}

void MainComponent::handleDownloadUpdate()
{
    if (mUpdateBusy.exchange(true))
        return;

    juce::String url, sha, filename;
    if (mLastUpdateCheck.hasDriverUpdate && mLastUpdateCheck.remote.driverUrl.isNotEmpty())
    {
        url = mLastUpdateCheck.remote.driverUrl;
        sha = mLastUpdateCheck.remote.driverSha256;
        filename = "BaiZeUpdateSetup.exe";
    }
    else if (mLastUpdateCheck.hasControlUpdate && mLastUpdateCheck.remote.controlUrl.isNotEmpty())
    {
        url = mLastUpdateCheck.remote.controlUrl;
        sha = mLastUpdateCheck.remote.controlSha256;
        filename = "BaiZeControl.exe.new";
    }
    else
    {
        mUpdateBusy = false;
        return;
    }

    const juce::File target = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                  .getChildFile("BaiZeUpdates")
                                  .getChildFile(filename);

    mDownloadUpdateBtn.setEnabled(false);
    appendUpdateLog(BzUi::C("\xe5\xbc\x80\xe5\xa7\x8b\xe4\xb8\x8b\xe8\xbd\xbd: ") + url);

    juce::Component::SafePointer<MainComponent> safe(this);
    std::thread([safe, url, sha, target]() {
        juce::String msg;
        const bool ok = BaiZeUpdater::downloadAndVerifySync(url, sha, target, msg);
        juce::MessageManager::callAsync([safe, ok, msg, target]() {
            if (!safe)
                return;
            safe->mUpdateBusy = false;
            safe->appendUpdateLog(msg);
            safe->mStatusIsError = !ok;
            safe->mStatusFooter = msg;

            if (ok)
            {
                juce::String launchMsg;
                if (BaiZeUpdater::launchDownloadedUpdate(target, launchMsg))
                {
                    safe->appendUpdateLog(launchMsg);
                    if (target.getFileName().equalsIgnoreCase("BaiZeControl.exe.new"))
                    {
                        if (auto* app = juce::JUCEApplication::getInstance())
                            app->quit();
                    }
                }
                else
                {
                    safe->mStatusIsError = true;
                    safe->mStatusFooter = launchMsg;
                    safe->appendUpdateLog(launchMsg);
                }
            }
            else
            {
                safe->mDownloadUpdateBtn.setEnabled(true);
            }
            safe->repaint();
        });
    }).detach();
}

void MainComponent::handleShowManifestTemplate()
{
    const juce::String tmpl = BaiZeUpdater::sampleManifestJson();
    juce::SystemClipboard::copyTextToClipboard(tmpl);
    mUpdateLogBox.setText(tmpl, juce::dontSendNotification);
    mStatusIsError = false;
    mStatusFooter = BzUi::C("\xe5\xb7\xb2\xe6\x98\xbe\xe7\xa4\xba\xe5\xb9\xb6\xe5\xa4\x8d\xe5\x88\xb6\x20\x76\x65\x72\x73\x69\x6f\x6e\x2e\x6a\x73\x6f\x6e\x20\xe6\xa8\xa1\xe6\x9d\xbf\xe5\x88\xb0\xe5\x89\xaa\xe8\xb4\xb4\xe6\x9d\xbf");
    repaint();
}

//==============================================================================
void MainComponent::paint(juce::Graphics& g)
{
    const int w = getWidth();
    const int h = getHeight();

    // Outer chassis gradient
    juce::ColourGradient chassis(BzUi::colChassisHi, 0.0f, 0.0f,
                                 BzUi::colChassisLo, 0.0f, (float)h, false);
    g.setGradientFill(chassis);
    g.fillAll();

    // Header brand block
    g.setColour(BzUi::colInk);
    g.fillRoundedRectangle((float)kPad, 10.0f, 36.0f, 36.0f, 6.0f);
    g.setColour(BzUi::colTxOrange);
    g.fillRect((float)kPad + 25.0f, 14.0f, 5.0f, 5.0f);
    g.setColour(juce::Colours::white);
    g.setFont(BzUi::monoFont(14.5f, true));
    g.drawText("BZ", kPad, 10, 36, 36, juce::Justification::centred, false);

    g.setColour(BzUi::colTitle);
    g.setFont(BzUi::uiFont(15.5f, true));
    g.drawText("BAIZE CONTROL", kPad + 46, 8, 220, 22, juce::Justification::centredLeft, false);
    g.setColour(BzUi::colBody);
    g.setFont(BzUi::uiFont(11.5f));
    g.drawText(BzUi::C("\xe7\x99\xbd\xe6\xb3\xbd\xe6\x8e\xa7\xe5\x88\xb6\xe5\x8f\xb0\x20\xc2\xb7\x20\x76") // "白泽控制台 · v"
                   + mSnapshot.driver.controlVersion,
               kPad + 46, 29, 220, 18, juce::Justification::centredLeft, false);

    // OLED status readout strip
    const juce::Rectangle<float> oled((float)kPad, (float)kHeaderH,
                                      (float)(w - kPad * 2), (float)kOledH);
    g.setColour(BzUi::colOledBg);
    g.fillRoundedRectangle(oled, 6.0f);
    g.setColour(BzUi::colOledBorder);
    g.drawRoundedRectangle(oled, 6.0f, 1.0f);

    const float colW = oled.getWidth() / 3.0f;
    g.setColour(juce::Colour(0xFF282D38));
    g.drawVerticalLine((int)(oled.getX() + colW), oled.getY() + 12.0f, oled.getBottom() - 12.0f);
    g.drawVerticalLine((int)(oled.getX() + colW * 2.0f), oled.getY() + 12.0f, oled.getBottom() - 12.0f);

    auto drawOledCol = [&](int idx, const juce::String& title,
                           const juce::String& mainLine, const juce::String& subLine,
                           juce::Colour dotCol) {
        const int cx = (int)(oled.getX() + colW * idx + 12.0f);
        const int cw = (int)colW - 22;
        const int cy = (int)oled.getY() + 9;

        g.setColour(dotCol);
        g.fillEllipse((float)cx, (float)(cy + 4), 8.0f, 8.0f);
        g.setColour(BzUi::colOledDim);
        g.setFont(BzUi::uiFont(11.0f, true));
        g.drawText(title, cx + 14, cy, cw - 14, 17, juce::Justification::centredLeft, true);

        g.setColour(BzUi::colOledFg);
        g.setFont(BzUi::uiFont(14.0f, true));
        g.drawText(mainLine, cx, cy + 20, cw, 22, juce::Justification::centredLeft, true);

        g.setColour(BzUi::colOledDim);
        g.setFont(BzUi::uiFont(11.0f));
        g.drawText(subLine, cx, cy + 45, cw, 17, juce::Justification::centredLeft, true);
    };

    // Col 1: Kernel driver
    const auto& d = mSnapshot.driver;
    const juce::Colour drvDot = !d.deviceInstalled ? BzUi::colOledRed
                                : (d.deviceHealthy ? BzUi::colOledGreen : BzUi::colOledAmber);
    const juce::String drvMain =
        (d.driverBuild.isNotEmpty() ? d.driverBuild : juce::String("BaiZeWdmDriver"))
        + BzUi::C(" \xc2\xb7 ")
        + (d.deviceInstalled ? d.pnpStatusText : BzUi::C("\xe6\x9c\xaa\xe5\xae\x89\xe8\xa3\x85"));
    const juce::String drvSub = d.infDriverVer.isNotEmpty() ? ("DriverVer " + d.infDriverVer)
                                                            : d.pnpInstanceId;
    drawOledCol(0, BzUi::C("\xe9\xa9\xb1\xe5\x8a\xa8\xe5\x86\x85\xe6\xa0\xb8 \xc2\xb7 BaiZe WDM"),
                drvMain, drvSub, drvDot);

    // Col 2: VST3 plugins
    const bool hasPlg = d.wdmToVstVersion.isNotEmpty() && d.vstToWdmVersion.isNotEmpty();
    const juce::String plgMain = hasPlg
        ? ("v" + d.wdmToVstVersion + " / v" + d.vstToWdmVersion)
        : BzUi::C("\xe6\x9c\xaa\xe6\xa3\x80\xe6\xb5\x8b\xe5\x88\xb0\x20\x56\x53\x54\x33");
    drawOledCol(1, BzUi::C("VST3 \xc2\xb7 \xe6\xa1\xa5\xe6\x8e\xa5\xe6\x8f\x92\xe4\xbb\xb6"), plgMain,
                "Common Files\\VST3\\BaiZeAudio",
                hasPlg ? BzUi::colOledGreen : BzUi::colOledAmber);

    // Col 3: Channels & streaming
    const juce::String chMain =
        juce::String(mSnapshot.activeEndpoints) + " / 8 "
        + BzUi::C("\xe5\x9c\xa8\xe7\xba\xbf")
        + BzUi::C(" \xc2\xb7 IPC ")
        + juce::String(mSnapshot.streamingCount) + " "
        + BzUi::C("\xe6\xb4\xbb\xe8\xb7\x83");
    drawOledCol(2, BzUi::C("\xe8\x99\x9a\xe6\x8b\x9f\xe9\x80\x9a\xe9\x81\x93\xe4\xb8\x8e\xe5\x85\xb1\xe4\xba\xab\xe5\x86\x85\xe5\xad\x98"),
                chMain,
                d.ipcLayout.isNotEmpty() ? ("IPC Layout v" + d.ipcLayout) : juce::String("Ring 4x Play / 4x Mic"),
                mSnapshot.streamingCount > 0 ? BzUi::colOledGreen
                                             : (mSnapshot.activeEndpoints == 8 ? BzUi::colOledWarm : BzUi::colOledRed));

    // Divider below tabs
    const int contentTop = kHeaderH + kOledH + 10 + kTabH + 10;
    g.setColour(BzUi::colHair);
    g.drawHorizontalLine(contentTop - 4, (float)kPad, (float)(w - kPad));

    if (mActiveTab == 0)
    {
        // Column headers above the 8 rows (aligned identically to ChannelRowWidget)
        const int colHdrY = contentTop + 40;
        const ChannelCols cols = ChannelCols::compute(w - kPad * 2);

        g.setColour(BzUi::colBody);
        g.setFont(BzUi::uiFont(11.5f, true));
        g.drawText(BzUi::C("\xe9\x80\x9a\xe9\x81\x93"), kPad + cols.pillX, colHdrY, cols.pillW, 20, juce::Justification::centredLeft, false);
        g.drawText(BzUi::C("\xe5\xa4\x96\xe5\xb1\x82\xe6\x98\xbe\xe7\xa4\xba\xe5\x90\x8d\xef\xbc\x88\xe5\x8f\xaf\xe7\xbc\x96\xe8\xbe\x91\xef\xbc\x89"),
                   kPad + cols.editX, colHdrY, cols.editW, 20, juce::Justification::centredLeft, false);
        g.drawText(BzUi::C("\xe7\xba\xa7\xe5\x88\xab\xe5\xba\x95\xe5\xb1\x82\xe5\x90\x8d"),
                   kPad + cols.bridgeX, colHdrY, cols.bridgeW, 20, juce::Justification::centredLeft, false);
        g.drawText(BzUi::C("\xe9\xbb\x98\xe8\xae\xa4\xe6\xa0\xbc\xe5\xbc\x8f"),
                   kPad + cols.fmtX, colHdrY, cols.fmtW, 20, juce::Justification::centredLeft, false);
        g.drawText(BzUi::C("\xe7\x8a\xb6\xe6\x80\x81 / IPC"),
                   kPad + cols.ipcX, colHdrY, cols.ipcW, 20, juce::Justification::centredLeft, false);
    }
    else
    {
        // Tab 1: Local Versions Card + Update Card framing
        const juce::Rectangle<float> invCard((float)kPad, (float)contentTop + 4.0f,
                                             (float)(w - kPad * 2), 132.0f);
        g.setColour(BzUi::colModBg);
        g.fillRoundedRectangle(invCard, 6.0f);
        g.setColour(BzUi::colModBd);
        g.drawRoundedRectangle(invCard, 6.0f, 1.0f);

        g.setColour(BzUi::colTitle);
        g.setFont(BzUi::uiFont(13.0f, true));
        g.drawText(BzUi::C("\xe6\x9c\xac\xe6\x9c\xb0\xe7\xbb\x84\xe4\xbb\xb6\xe7\x89\x88\xe6\x9c\xac\xe6\xb8\x85\xe5\x8d\x95"),
                   (int)invCard.getX() + 14, (int)invCard.getY() + 10, 240, 22,
                   juce::Justification::centredLeft, false);

        const int halfW = ((int)invCard.getWidth() - 28) / 2;
        auto drawKv = [&](int col, int row, const juce::String& k, const juce::String& v) {
            const int x = (int)invCard.getX() + 14 + col * halfW;
            const int y = (int)invCard.getY() + 40 + row * 42;
            const int kw = halfW - 12;
            g.setColour(BzUi::colBody);
            g.setFont(BzUi::uiFont(11.0f, true));
            g.drawText(k, x, y, kw, 16, juce::Justification::centredLeft, true);
            g.setColour(BzUi::colTitle);
            g.setFont(BzUi::monoFont(12.0f, false));
            g.drawText(v.isNotEmpty() ? v : "-", x, y + 18, kw, 18, juce::Justification::centredLeft, true);
        };

        drawKv(0, 0, BzUi::C("\x57\x44\x4d\x20\xe9\xa9\xb1\xe5\x8a\xa8\xe5\x86\x85\xe6\xa0\xb8\x20\x28\x42\x61\x69\x5a\x65\x57\x64\x6d\x44\x72\x69\x76\x65\x72\x2e\x73\x79\x73\x29"),
               d.driverBuild + "  |  sys " + d.sysFileVersion);
        drawKv(1, 0, "INF DriverVer / PnP",
               d.infDriverVer + "  (" + d.pnpStatusText + ")");
        drawKv(0, 1, "VST3 Plugins",
               "WDM-TO-VST " + d.wdmToVstVersion + " | VST-TO-WDM " + d.vstToWdmVersion);
        drawKv(1, 1, "BaiZeControl",
               "v" + d.controlVersion + "  (WinHTTP + BCrypt SHA-256)");

        // Update section header
        const int updY = (int)invCard.getBottom() + 12;
        g.setColour(BzUi::colTitle);
        g.setFont(BzUi::uiFont(13.0f, true));
        g.drawText(BzUi::C("\xe6\x9c\x8d\xe5\x8a\xa1\xe5\x99\xa8\xe5\x9c\xa8\xe7\xba\xbf\xe6\xa3\x80\xe6\xb5\x8b\xe4\xb8\x8e\xe8\x87\xaa\xe6\x9b\xb4\xe6\x96\xb0\xef\xbc\x88\xe5\xb7\xb2\xe9\xa2\x84\xe7\x95\x99\xe6\x8e\xa5\xe5\x8f\xa3\xef\xbc\x89"),
                   kPad, updY, w - kPad * 2, 22, juce::Justification::centredLeft, false);
    }

    // Bottom status bar
    g.setColour(BzUi::colHair);
    g.drawHorizontalLine(h - kFooterH - 2, (float)kPad, (float)(w - kPad));
    g.setColour(mStatusIsError ? BzUi::colTxOrange : BzUi::colBody);
    g.setFont(BzUi::uiFont(11.5f));
    g.drawText(mStatusFooter, kPad, h - kFooterH, w - kPad * 2, kFooterH,
               juce::Justification::centredLeft, true);
}

void MainComponent::resized()
{
    const int w = getWidth();
    const int h = getHeight();

    // Header buttons right-aligned (3 compact global actions)
    int rx = w - kPad;
    auto placeHdrBtn = [&](juce::TextButton& btn, int bw) {
        rx -= bw;
        btn.setBounds(rx, 13, bw, 30);
        rx -= 8;
    };
    placeHdrBtn(mDiagBtn, 86);
    placeHdrBtn(mSoundPanelBtn, 86);
    placeHdrBtn(mRefreshBtn, 62);
    placeHdrBtn(mElevateBtn, 106);

    // Navigation tabs (left) + quick global bit-depth presets (right)
    const int tabY = kHeaderH + kOledH + 10;
    mTabChannelsBtn.setBounds(kPad, tabY, 120, kTabH);
    mTabUpdatesBtn.setBounds(kPad + 128, tabY, 130, kTabH);

    mFormat32Btn.setBounds(w - kPad - 88, tabY + 2, 88, kTabH - 4);
    mFormatBtn.setBounds(w - kPad - 88 - 8 - 88, tabY + 2, 88, kTabH - 4);

    const int contentTop = tabY + kTabH + 10;

    // Tab 0 layout
    const int barY = contentTop + 4;
    mPresetDefaultBtn.setBounds(kPad, barY, 136, 30);
    mApplyAllNamesBtn.setBounds(w - kPad - 126, barY, 126, 30);

    const int rowsTop = contentTop + 64;
    const int rowsAvailH = h - kFooterH - 8 - rowsTop;
    const int rowGap = 5;
    const int groupGap = 10;
    const int rowH = juce::jlimit(34, 42, (rowsAvailH - 6 * rowGap - groupGap) / 8);

    int y = rowsTop;
    for (int i = 0; i < 8; ++i)
    {
        if (i == 4)
            y += groupGap;
        mRows[(size_t)i]->setBounds(kPad, y, w - kPad * 2, rowH);
        y += rowH + rowGap;
    }

    // Tab 1 layout
    const int updY = contentTop + 4 + 132 + 40;
    mManifestUrlEditor.setBounds(kPad, updY, w - kPad * 2, 34);

    const int btnY = updY + 42;
    mCheckUpdateBtn.setBounds(kPad, btnY, 112, 32);
    mDownloadUpdateBtn.setBounds(kPad + 120, btnY, 124, 32);
    mTemplateBtn.setBounds(kPad + 252, btnY, 160, 32);

    const int logY = btnY + 42;
    mUpdateLogBox.setBounds(kPad, logY, w - kPad * 2, juce::jmax(80, h - kFooterH - 8 - logY));
}
