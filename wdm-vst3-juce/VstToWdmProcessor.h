//------------------------------------------------------------------------------
// VST-TO-WDM : "宿主声音传给录制"
//
// Takes the DAW's processed audio and writes it into the selected cable's MIC
// ring through the shared-memory bridge, so any recording/streaming application
// capturing that cable's "BaiZe Mic N" endpoint hears the host.  The plugin
// passes the audio through its outputs so you can monitor it.
//
// The endpoint is user-selectable in the editor (defaults to the WDM2VST
// render cable) and persisted across sessions.
//
// 1.2.9 THREADING (H2/H3, code audit): same contract as WDM-TO-VST --
//   * processBlock never takes a lock (atomic<std::shared_ptr<>>, lock-free on
//     MSVC) and never allocates,
//   * open() runs on a dedicated worker thread, never on the message thread,
//   * the old bridge is destroyed on the message loop, never in a callback.
//
// 1.2.10 REGRESSION FIX (same defect as WDM-TO-VST): the open request is a
// GENERATION plus its content, taken under one lock, so a wakeup can not be lost
// and a request is never consumed without being served; a failed attempt retries
// with backoff instead of being dropped for good.
//------------------------------------------------------------------------------
#pragma once

#include <JuceHeader.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "wdm_audio.h"
#include "WdmDeviceEditor.h"

class VstToWdmAudioProcessor : public juce::AudioProcessor,
                               public WdmUi::DeviceSelector
{
public:
    VstToWdmAudioProcessor()
        : AudioProcessor(BusesProperties()
                             .withInput("Input", juce::AudioChannelSet::stereo())
                             .withOutput("Output", juce::AudioChannelSet::stereo()))
    {
        mPtrs.resize(2, nullptr);
        mSpare.assign(8192, 0.0f);
        mOpenWorker = std::thread([this] { openWorker(); });
    }

    ~VstToWdmAudioProcessor() override
    {
        {
            mAlive->store(false, std::memory_order_release);
            std::lock_guard<std::mutex> lk(mOpenMutex);
            mOpenStop.store(true, std::memory_order_release);
        }
        mOpenCv.notify_all();
        if (mOpenWorker.joinable())
            mOpenWorker.join();

        retire(nullptr);
        drainRetired(true);
    }

    void prepareToPlay(double sampleRate, int samplesPerBlock) override
    {
        mSampleRate.store(sampleRate, std::memory_order_release);
        const int maxBlk = juce::jmax(32, samplesPerBlock);
        mMaxBlock.store(maxBlk);
        if (mSpare.size() < static_cast<size_t>(maxBlk))
        {
            // P1-2.3: wait for in-flight audio callbacks before growing mSpare.
            WdmPrepareExclusiveScope excl(mPrepareGrowing);
            for (int w = 0; w < 50 && mAudioCallCount.load(std::memory_order_seq_cst) != 0; ++w)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (mAudioCallCount.load(std::memory_order_seq_cst) == 0)
                mSpare.assign(static_cast<size_t>(maxBlk), 0.0f);
        }
        auto render = currentBridgeShared();
        if (render)
        {
            // M2: new host rate -> the interpolators' history is invalid.
            render->setHostSampleRate(static_cast<int>(sampleRate));
            render->prepare(maxBlk);
        }
        requestOpen();
    }

    void releaseResources() override
    {
        {
            std::lock_guard<std::mutex> lk(mOpenMutex);
            mOpenPaused = true;
            ++mOpenRequestGen;
        }
        retire(nullptr);
    }

    void processBlock(juce::AudioBuffer<float>& buffer,
                      juce::MidiBuffer& /*midi*/) override
    {
        const int frames = buffer.getNumSamples();

        // P2-2: count active audio-thread readers so drainRetired() never
        // destroys a bridge while processBlock is inside writeFrames().
        struct ReaderScope
        {
            std::atomic<int>& c;
            explicit ReaderScope(std::atomic<int>& r) : c(r) { c.fetch_add(1, std::memory_order_acq_rel); }
            ~ReaderScope() { c.fetch_sub(1, std::memory_order_acq_rel); }
        } readerScope(mActiveReaders);

        // P1-2.3: audio callback admission around mSpare growth in prepareToPlay.
        WdmAudioCallScope audioScope(mAudioCallCount);
        if (mPrepareGrowing.load(std::memory_order_seq_cst))
        {
            updateMeter(buffer);
            return;
        }

        // H2: lock-free (see the WDM-TO-VST note).  The bridge stays alive until
        // the message loop releases it, so no reference counting is needed here.
        WdmRender* render = mBridge.load(std::memory_order_acquire);

        // If the bridge is not open the buffer already holds the DAW audio, so
        // leaving it untouched keeps monitoring working.
        if (render != nullptr && render->isOpen() && render->isReady() && frames > 0)
        {
            const int chans = buffer.getNumChannels();
            if (chans > 0)
            {
                // P2-21 + O1: clamp to mPtrs's 2-slot capacity and supply a
                // zeroed spare if the host ever provides a single channel.
                const int useChans = chans > 2 ? 2 : chans;
                for (int ch = 0; ch < 2; ++ch)
                    mPtrs[static_cast<size_t>(ch)] = (ch < useChans) ? buffer.getWritePointer(ch)
                                                                     : nullptr;
                for (int ch = useChans; ch < 2; ++ch)
                {
                    // 1.2.33 (audit #2): never resize() in the audio callback.
                    // If the preallocated scratch cannot cover an oversized mono
                    // block, leave the missing channel null so writeFrames() is
                    // skipped for this block (safe degradation, no allocation).
                    if (mSpare.size() < static_cast<size_t>(frames))
                    {
                        mPtrs[static_cast<size_t>(ch)] = nullptr;
                        break;
                    }
                    std::memset(mSpare.data(), 0, static_cast<size_t>(frames) * sizeof(float));
                    mPtrs[static_cast<size_t>(ch)] = mSpare.data();
                }
                if (mPtrs[0] != nullptr && mPtrs[1] != nullptr)
                    render->writeFrames(mPtrs.data(), frames);
            }
        }

        updateMeter(buffer);
    }

    //--- DeviceSelector ------------------------------------------------------
    // VST-TO-WDM outputs the host sound to a MICROPHONE (recording) endpoint,
    // so the picker lists capture (Mic) endpoints; the bridge renders to the
    // paired Speaker, whose kernel loopback puts the audio on the chosen Mic.
    bool isCaptureDirection() const override { return true; }

    juce::String getCurrentDevice() const override
    {
        std::lock_guard<std::mutex> lk(mNameMutex);
        return mDeviceName.empty() ? juce::String()
                                   : juce::String(mDeviceName.c_str());
    }

    bool setDevice(const juce::String& name) override
    {
        const std::wstring wn(name.toWideCharPointer());
        if (wn.empty())
            return false;
        {
            std::lock_guard<std::mutex> lk(mNameMutex);
            mDeviceName = wn;
        }
        requestOpen();
        return true;   // the worker reports success; the UI shows "connecting"
    }

    juce::String getConnectionStatus() const override
    {
        auto render = currentBridgeShared();
        if (!render || !render->isOpen())
        {
            const std::string why = lastReason();
            if (!why.empty())
                return juce::String::fromUTF8(why.c_str());
            return WdmUi::C("\xe6\x9c\xaa\xe8\xbf\x9e\xe6\x8e\xa5\xe8\xae\xbe\xe5\xa4\x87\xef\xbc\x88\xe8\xaf\xb7\xe5\x9c\xa8\xe4\xb8\x8a\xe6\x96\xb9\xe9\x80\x89\xe6\x8b\xa9\xef\xbc\x89");
        }
        if (!render->isReady())
            return WdmUi::C("\xe7\xad\x89\xe5\xbe\x85\xe8\x99\x9a\xe6\x8b\x9f\xe9\xba\xa6\xe6\xbf\x80\xe6\xb4\xbb\xe2\x80\xa6");   // "等待虚拟麦激活…"
        // 虚拟麦克风固定走 IPC 直写内核 MIC ring（见 openForMic 的说明）。
        const juce::String modeName = "IPC";
        juce::String fmt = juce::String(render->sampleRate()) + "Hz/"
                         + (render->isFloat() ? juce::String("32f")
                                              : juce::String(render->bitsPerSample()) + "bit");
        juce::String src = render->isResampling()
                               ? WdmUi::C("\x20\xc2\xb7\x20\xe9\x87\x8d\xe9\x87\x87\xe6\xa0\xb7")
                               : juce::String();
        return juce::String(modeName)
               + WdmUi::C("\x20\xc2\xb7\x20\xe5\xbb\xb6\xe8\xbf\x9f")
               + juce::String(render->latencyMs()) + "ms"
               + WdmUi::C("\x20\xc2\xb7\x20\xe5\xb7\xb2\xe8\xbf\x9e\xe6\x8e\xa5\x20")
               + fmt + src + juce::String(" / ")
               + juce::String(render->channels())
               + WdmUi::C("\x20\xe5\xa3\xb0\xe9\x81\x93");
    }

    WdmMode getMode() const override
    {
        // 永远是 IPC：Mic N 只能由插件直写内核 MIC ring 喂（1.1.0 起）。
        return WdmMode::IpcSharedMemory;
    }

    bool setMode(WdmMode mode) override
    {
        juce::ignoreUnused(mode);
        auto render = currentBridgeShared();
        if (render && render->isOpen())
            return true;
        requestOpen();
        return true;
    }

    float getMeterLevel(int channel) const override
    {
        return channel == 0 ? mLevelL.load() : mLevelR.load();
    }

    WdmUi::ConnectionInfo getConnectionInfo() const override
    {
        WdmUi::ConnectionInfo info;
        auto render = currentBridgeShared();
        if (render && render->isOpen())
        {
            info.connected  = true;
            info.ready      = render->isReady();
            info.modeName   = "IPC";   // 虚拟麦克风固定 IPC 直写（1.1.0 起）
            info.sampleRate = render->sampleRate();
            info.channels   = render->channels();
            info.latencyMs  = render->latencyMs();
            info.bitsPerSample  = render->bitsPerSample();
            info.floatFormat    = render->isFloat();
            info.resampling     = render->isResampling();
            info.hostSampleRate = render->hostSampleRate();
        }
        else
        {
            // H4: the write direction has no WASAPI fallback (the mic ring is IPC
            // only), so this reason is the user's only explanation.
            info.reason = lastReason();
        }
        return info;
    }

    int getScalePercent() const override
    {
        std::lock_guard<std::mutex> lk(mNameMutex);
        return mScalePercent;
    }

    void setScalePercent(int pct) override
    {
        std::lock_guard<std::mutex> lk(mNameMutex);
        mScalePercent = juce::jlimit(100, 200, pct);
    }

    //--- editor --------------------------------------------------------------
    juce::AudioProcessorEditor* createEditor() override
    {
        return new WdmDeviceEditor(*this, *this);
    }
    bool hasEditor() const override { return true; }

    //--- identity ------------------------------------------------------------
    const juce::String getName() const override { return "VST-TO-WDM"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    //--- state persistence ---------------------------------------------------
    // Format: [4B len][len B UTF-8 device name][1B mode][1B scale%].
    // Backward compatible: missing trailing bytes default to WASAPI / 100%.
    void getStateInformation(juce::MemoryBlock& destData) override
    {
        juce::String s;
        uint8_t mode = 2;      // mic = IPC direct write
        uint8_t scale = 100;
        {
            std::lock_guard<std::mutex> lk(mNameMutex);
            s = juce::String(mDeviceName.c_str());
            scale = static_cast<uint8_t>(mScalePercent);
        }
        const std::string utf8 = s.toStdString();
        const uint32_t len = static_cast<uint32_t>(utf8.size());
        destData.append(&len, 4);
        destData.append(utf8.data(), utf8.size());
        destData.append(&mode, 1);
        destData.append(&scale, 1);
    }

    void setStateInformation(const void* data, int sizeInBytes) override
    {
        if (sizeInBytes < 4)
            return;
        const auto* p = static_cast<const uint8_t*>(data);
        uint32_t len = 0;
        std::memcpy(&len, p, 4);
        if (4 + static_cast<size_t>(len) > static_cast<size_t>(sizeInBytes))
            return;
        const juce::String s = (len == 0)
            ? juce::String()
            : juce::String::fromUTF8(reinterpret_cast<const char*>(p + 4),
                                     static_cast<int>(len));

        // Backward compatible: trailing bytes store mode (default WASAPI) and
        // scale (default 100%).  The mode byte is now ignored for this plugin:
        // the virtual mic is always fed by IPC direct write, so an old saved
        // "WASAPI/KS" value must not make us render into a Play endpoint that no
        // longer loops to the Mic.
        int scale = 100;
        if (sizeInBytes >= 4 + static_cast<int>(len) + 2)
            scale = p[4 + len + 1];
        {
            std::lock_guard<std::mutex> lk(mNameMutex);
            mScalePercent = juce::jlimit(100, 200, scale);
        }

        {
            const std::wstring wn(s.toWideCharPointer());
            {
                std::lock_guard<std::mutex> lk(mNameMutex);
                mDeviceName = wn;
            }
            requestOpen();
        }
    }

private:
    // The published bridge as a shared_ptr (message/worker side).
    std::shared_ptr<WdmRender> currentBridgeShared() const
    {
        std::lock_guard<std::mutex> lk(mRetiredMutex);
        return mBridgeShared;
    }

    // --- bridge hand-off (H2/H3) ---------------------------------------------
    // Publish a new bridge, store its raw address for the audio thread, and park
    // the previous owner in the retired list.  Never destroys anything here.
    void retainBridge(std::shared_ptr<WdmRender> next)
    {
        std::shared_ptr<WdmRender> old;
        {
            std::lock_guard<std::mutex> lk(mRetiredMutex);
            old = std::move(mBridgeShared);
            mBridgeShared = std::move(next);
            mBridge.store(mBridgeShared.get(), std::memory_order_release);
            if (old)
                mRetired.push_back({ std::move(old), std::chrono::steady_clock::now() });
        }
        auto alive = mAlive;
        if (!juce::MessageManager::callAsync([this, alive] {
                if (alive->load(std::memory_order_acquire))
                    drainRetired(false);
            }))
        {
            drainRetired(false);
            return;
        }
        // 1.2.35 (channel-switch fix): the async callback above runs inside the
        // 200 ms grace window, frees nothing and is never re-run.  The retired
        // bridge therefore kept its `Local\BaiZeMicN` writer semaphore until the
        // NEXT channel switch, so a 1 -> 2 -> 1 click failed with "Mic 1 already
        // claimed by another VST-TO-WDM writer" and stayed silent.  Keep one
        // delayed drain scheduled until the retired list is empty.
        scheduleDelayedDrain();
    }

    // 1.2.35: one delayed drain after the 200 ms grace window; re-arms itself
    // while any retired bridge is still waiting (e.g. an active processBlock or
    // a host with a slow message loop).  Runs on the message thread; guarded by
    // the alive flag because the host may destroy the processor meanwhile.
    void scheduleDelayedDrain()
    {
        auto alive = mAlive;
        juce::Timer::callAfterDelay(250, [this, alive] {
            if (!alive->load(std::memory_order_acquire))
                return;
            drainRetired(false);
            bool pending = false;
            {
                std::lock_guard<std::mutex> lk(mRetiredMutex);
                pending = !mRetired.empty();
            }
            if (pending)
                scheduleDelayedDrain();
        });
    }

    void retire(std::shared_ptr<WdmRender> next) { retainBridge(std::move(next)); }

    // Destroy retired bridges once no audio thread is inside processBlock() and
    // the grace window has elapsed (or forceAll in teardown, waiting briefly for
    // active readers and parking if any thread refuses to exit).
    void drainRetired(bool forceAll = false)
    {
        if (forceAll)
        {
            for (int w = 0; w < 50 && mActiveReaders.load(std::memory_order_acquire) != 0; ++w)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool activeReadersRemain = (mActiveReaders.load(std::memory_order_acquire) != 0);
        std::vector<RetiredBridge> gone;
        {
            std::lock_guard<std::mutex> lk(mRetiredMutex);
            if (mRetired.empty())
                return;
            if (!forceAll && activeReadersRemain)
                return;
            const auto now = std::chrono::steady_clock::now();
            for (auto it = mRetired.begin(); it != mRetired.end();)
            {
                const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       now - it->retiredAt).count();
                if (forceAll || ageMs >= 200)
                {
                    gone.push_back(std::move(*it));
                    it = mRetired.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        for (auto& entry : gone)
        {
            if (!entry.bridge)
                continue;
            // P0-7: close() first so wasLeaked() reflects a failed worker join
            // and the bridge is parked instead of being destructed under it.
            entry.bridge->close();
            if (activeReadersRemain || entry.bridge->wasLeaked())
            {
                wdmLog("VST-TO-WDM: parking retired bridge for process lifetime");
                WdmBridge::parkLeakedBridge(std::move(entry.bridge));
            }
        }
        gone.clear();
    }

    // Ask the open worker to (re)build the bridge from the current mic.
    //
    // 1.2.10 (regression fix): the request CONTENT and its GENERATION are written
    // under mOpenMutex, and the notify happens while that lock is still held, so
    // the worker can neither miss the wakeup nor consume a request it does not
    // serve.  1.2.9 published only a boolean (cleared by the worker before it
    // read the device name) and read mDeviceName under a different mutex than the
    // writers used.  Lock order: mNameMutex -> mOpenMutex.
    void requestOpen()
    {
        std::wstring name;
        {
            std::lock_guard<std::mutex> lk(mNameMutex);
            name = mDeviceName;
        }
        {
            std::lock_guard<std::mutex> lk(mOpenMutex);
            mOpenPaused     = false;
            mOpenReq.device = std::move(name);
            mOpenReq.mode   = WdmMode::IpcSharedMemory;   // mic = IPC direct write
            ++mOpenRequestGen;
            mOpenCv.notify_one();     // notified WHILE holding the lock
        }
    }

    // Resolve the cable's Play render endpoint that feeds the given mic: first
    // by the per-cable endpoint ASSOCIATION GUID (robust against renames), then
    // by the "Mic"->"Play" name mapping.  Returns empty when the name is not a
    // mic we can pair -- the caller must then FAIL rather than open an
    // arbitrary render endpoint.
    static std::wstring resolveOutForMic(const std::wstring& micName)
    {
        std::wstring target = findPairedRenderForMic(micName);
        if (target.empty())
            target = mapMicToPlay(micName);
        if (target.empty() || target == micName)
            return {};
        return target;
    }

    // Non-realtime worker: builds the bridge.
    //
    // 1.2.10 (regression fix): the request is a GENERATION plus its content,
    // both taken under mOpenMutex (see requestOpen), so a wakeup can never be
    // lost and a request is never consumed without being served.  1.2.9 cleared
    // a boolean BEFORE reading the device name and dropped a request for good
    // after a single failed open -- exactly the "first selection is silent,
    // switching away and back fixes it" the user reported: the request was
    // consumed while the driver had not attached yet, or while the name was
    // still empty, and nothing retried it.
    //
    // A request that cannot be served now retries with backoff (200 ms doubling
    // to a 5 s cap) for at least 30 s; a bridge that is open but never becomes
    // ready is rebuilt after a grace period.  A newer request always wins
    // immediately, and an identical request is only merged when the bridge it
    // produced is already open AND ready.
    void openWorker()
    {
        constexpr int kRetryFirstMs  = 200;
        constexpr int kRetryMaxMs    = 5000;
        constexpr int kRetryBudgetMs = 30000;
        // build 56: must exceed the driver's max unmapped-bridge retry gap
        // (400 ms poll + 1000 ms backoff = ~1.4 s).
        constexpr int kReadyGraceMs  = 2500;

        uint64_t servedGen    = 0;
        bool     retryActive  = false;
        bool     retryGaveUp  = false;   // 30 s budget exhausted -> wait for new request
        bool     bridgeWasHealthy = false; // only watch a bridge that reached ready
        int      retryDelayMs = kRetryFirstMs;
        std::chrono::steady_clock::time_point retryAt;
        std::chrono::steady_clock::time_point requestStart =
            std::chrono::steady_clock::now();
        std::wstring builtDevice;
        bool         haveBuilt = false;

        auto elapsedMs = [&requestStart]
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - requestStart).count();
        };

        for (;;)
        {
            // ---- wait for work: a new generation, or a retry deadline --------
            OpenRequest req;
            bool healthTick = false;
            {
                std::unique_lock<std::mutex> lk(mOpenMutex);
                for (;;)
                {
                    if (mOpenStop.load(std::memory_order_acquire))
                        return;
                    if (mOpenRequestGen != servedGen)
                    {
                        servedGen        = mOpenRequestGen;
                        retryActive      = false;
                        retryGaveUp      = false;
                        bridgeWasHealthy = false;
                        retryDelayMs     = kRetryFirstMs;
                        requestStart     = std::chrono::steady_clock::now();
                        break;
                    }
                    if (!retryActive)
                    {
                        if (!haveBuilt || mOpenPaused || !bridgeWasHealthy || retryGaveUp)
                        {
                            mOpenCv.wait(lk);
                            continue;
                        }
                        // build 55/56: only a bridge that was previously healthy
                        // is health-ticked; a request that exhausted its 30 s
                        // retry budget waits for an explicit new request instead
                        // of rebuilding every 500 ms forever.
                        if (mOpenCv.wait_for(lk, std::chrono::milliseconds(500)) ==
                            std::cv_status::timeout)
                        {
                            healthTick = true;
                            break;
                        }
                        continue;
                    }
                    if (mOpenCv.wait_until(lk, retryAt) == std::cv_status::timeout)
                        break;
                }
                if (mOpenStop.load(std::memory_order_acquire))
                    return;
                if (mOpenPaused)
                {
                    retryActive = false;
                    continue;
                }
                req = mOpenReq;
            }

            if (healthTick)
            {
                auto cur = currentBridgeShared();
                if (cur && cur->isOpen() && cur->isReady())
                    continue;   // still healthy; keep watching
                // bridge died after being healthy -> fresh 30 s retry budget
                retryActive      = false;
                retryGaveUp      = false;
                bridgeWasHealthy = false;
                retryDelayMs     = kRetryFirstMs;
                requestStart     = std::chrono::steady_clock::now();
            }

            std::wstring name = req.device;
            if (name.empty())
            {
                name = WdmUi::pickDefaultDeviceName(true);   // recording picker
                if (!name.empty())
                {
                    std::lock_guard<std::mutex> lk(mNameMutex);
                    if (mDeviceName.empty())
                        mDeviceName = name;
                }
            }

            auto armRetry = [&](const char* why, bool readyGrace) -> bool
            {
                int delayMs = retryDelayMs;
                retryDelayMs = vdMin(retryDelayMs * 2, kRetryMaxMs);
                if (readyGrace)
                    delayMs = vdMax(delayMs, kReadyGraceMs);
                if (elapsedMs() + delayMs > kRetryBudgetMs)
                {
                    retryActive = false;
                    retryGaveUp = true;
                    bridgeWasHealthy = false;
                    wdmLog("VST-TO-WDM: giving up after %lld ms (%s, [%ls]) -- "
                           "waiting for a new request", elapsedMs(), why, name.c_str());
                    return false;
                }
                retryAt = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(delayMs);
                retryActive = true;
                retryGaveUp = false;
                wdmLog("VST-TO-WDM: %s ([%ls]) -- retrying in %d ms",
                       why, name.c_str(), delayMs);
                return true;
            };

            if (name.empty())
            {
                if (!armRetry("no usable mic endpoint name", false))
                    setLastReason("no usable WDM mic endpoint yet");
                continue;
            }

            // ---- content merge -----------------------------------------------
            if (haveBuilt && name == builtDevice)
            {
                auto cur = currentBridgeShared();
                if (cur && cur->isOpen())
                {
                    if (cur->isReady())
                    {
                        retryActive = false;
                        retryGaveUp = false;
                        bridgeWasHealthy = true;
                        continue;   // connected
                    }
                    // Open but handshake not complete (or worker exited on a
                    // refused header): surface the reason and rebuild after the
                    // grace period instead of parking on it forever.
                    const std::string why = cur->reasonText();
                    if (!why.empty())
                        setLastReason(why);
                    if (elapsedMs() < kReadyGraceMs)
                    {
                        retryAt = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(kReadyGraceMs);
                        retryActive = true;
                        continue;
                    }
                }
            }

            // build 10 / plugin 1.1.0: the kernel no longer loops Play N into
            // Mic N, so a virtual microphone can ONLY be fed by writing the
            // cable's MIC ring directly through the shared-memory bridge
            // (section "Local\BaiZeMicN").  Always IPC, whatever the UI says.
            wdmLog("VST-TO-WDM: selected mic=[%ls] -> IPC direct write (mic ring)", name.c_str());
            // 1.2.35: reclaim any retired bridge that is already past the grace
            // window before trying to acquire the Mic writer semaphore.  Without
            // this, a quick 1 -> 2 -> 1 switch collides with our OWN retired Mic 1
            // bridge (its worker still holds the semaphore) and open() fails.
            drainRetired(false);
            auto next = std::make_shared<WdmRender>();
            next->setHostSampleRate(static_cast<int>(mSampleRate.load(std::memory_order_acquire)));
            next->prepare(mMaxBlock.load());
            bool opened = next->open(name.c_str(), WdmMode::IpcSharedMemory);
            if (!opened && next->ipcWriterBusy())
            {
                // build 55 (P1-4): the Mic writer semaphore is still held by OUR
                // retired (or current) bridge from a channel switch < 200 ms ago.
                // Stop that worker and release its semaphore, then retry once.
                const int busyCable = next->ipcCable();
                if (busyCable >= 1 && busyCable <= 4 &&
                    quiesceOwnWriterForCable(busyCable))
                {
                    auto retryOwn = std::make_shared<WdmRender>();
                    retryOwn->setHostSampleRate(static_cast<int>(mSampleRate.load(std::memory_order_acquire)));
                    retryOwn->prepare(mMaxBlock.load());
                    if (retryOwn->open(name.c_str(), WdmMode::IpcSharedMemory))
                    {
                        next = std::move(retryOwn);
                        opened = true;
                    }
                }
            }
            if (!opened)
            {
                // P2-4: if a saved/foreign name does not exist while active
                // capture endpoints are present, fall back to the default mic.
                bool switched = false;
                if (!req.device.empty())
                {
                    const auto eps = enumerateWdmEndpoints(true);
                    bool exists = false;
                    for (const auto& ep : eps)
                        if (ep == name) { exists = true; break; }
                    if (!eps.empty() && !exists)
                    {
                        const std::wstring def = WdmUi::pickDefaultDeviceName(true);
                        if (!def.empty() && def != name)
                        {
                            wdmLog("VST-TO-WDM: saved mic [%ls] missing -> falling back to [%ls]",
                                   name.c_str(), def.c_str());
                            {
                                std::lock_guard<std::mutex> lk(mNameMutex);
                                if (mDeviceName == req.device)
                                    mDeviceName = def;
                            }
                            name = def;
                            auto retryDef = std::make_shared<WdmRender>();
                            retryDef->setHostSampleRate(static_cast<int>(mSampleRate.load(std::memory_order_acquire)));
                            retryDef->prepare(mMaxBlock.load());
                            if (retryDef->open(name.c_str(), WdmMode::IpcSharedMemory))
                            {
                                next = std::move(retryDef);
                                switched = true;
                            }
                        }
                    }
                }
                if (!switched)
                {
                    // H4: the write direction has no fallback, so record WHY (the
                    // worker also logs it) and let the UI show it.
                    setLastReason(next->reasonText());
                    wdmLog("  -> open failed: %s", next->reasonText().c_str());
                    armRetry("open failed", false);
                    continue;
                }
            }

            // Re-check the generation: a newer request wins and this bridge is
            // discarded unpublished (destroyed here, on the worker thread).
            {
                std::lock_guard<std::mutex> lk(mOpenMutex);
                if (mOpenStop.load(std::memory_order_acquire) ||
                    mOpenPaused ||
                    mOpenRequestGen != servedGen)
                    continue;
            }

            const bool ready = next->isReady();
            const std::string openReason = next->reasonText();
            if (ready)
                setLastReason(std::string());
            else if (!openReason.empty())
                setLastReason(openReason);
            wdmLog("  -> %s", ready ? "connected"
                                   : "open (waiting on worker handshake)");
            retainBridge(std::move(next));

            haveBuilt        = true;
            builtDevice      = name;
            bridgeWasHealthy = ready;
            retryGaveUp      = false;
            retryDelayMs     = kRetryFirstMs;
            if (ready)
                retryActive = false;
            else
                armRetry("bridge open but not ready yet", true);
        }
    }

    void setLastReason(const std::string& why)
    {
        std::lock_guard<std::mutex> lk(mReasonMutex);
        mLastReason = why;
    }

    std::string lastReason() const
    {
        std::lock_guard<std::mutex> lk(mReasonMutex);
        return mLastReason;
    }

    // build 55 (P1-4): stop our own workers holding the given Mic writer cable
    // semaphore so a rapid 1 -> 2 -> 1 switch does not collide with ourselves.
    bool quiesceOwnWriterForCable(int cable)
    {
        if (cable < 1 || cable > 4)
            return false;
        bool quiesced = false;
        auto cur = currentBridgeShared();
        if (cur && cur->ipcCable() == cable && cur->stopWorkerAndReleaseWriter())
            quiesced = true;

        std::vector<std::shared_ptr<WdmRender>> candidates;
        {
            std::lock_guard<std::mutex> lk(mRetiredMutex);
            for (auto& entry : mRetired)
            {
                if (entry.bridge && entry.bridge->ipcCable() == cable)
                    candidates.push_back(entry.bridge);
            }
        }
        for (auto& bridge : candidates)
        {
            if (bridge && bridge->stopWorkerAndReleaseWriter())
                quiesced = true;
        }
        if (quiesced)
            wdmLog("VST-TO-WDM: released own Mic %d writer semaphore for rapid switch", cable);
        return quiesced;
    }

    // Peak level of the DAW audio passing through (L/R), written by the audio
    // thread, read by the editor's timer (which applies release smoothing).
    void updateMeter(const juce::AudioBuffer<float>& b)
    {
        const int n = b.getNumSamples();
        float l = 0.0f, r = 0.0f;
        if (n > 0 && b.getNumChannels() > 0)
        {
            const float* dl = b.getReadPointer(0);
            for (int i = 0; i < n; ++i) l = juce::jmax(l, std::abs(dl[i]));
            if (b.getNumChannels() > 1)
            {
                const float* dr = b.getReadPointer(1);
                for (int i = 0; i < n; ++i) r = juce::jmax(r, std::abs(dr[i]));
            }
        }
        mLevelL.store(l);
        mLevelR.store(r);
    }

    // Published bridge (lock-free hand-off; see the header comment).
    struct RetiredBridge
    {
        std::shared_ptr<WdmRender>            bridge;
        std::chrono::steady_clock::time_point retiredAt;
    };
    std::atomic<WdmRender*>               mBridge{ nullptr };
    std::shared_ptr<WdmRender>            mBridgeShared;
    mutable std::mutex                    mRetiredMutex;
    std::vector<RetiredBridge>            mRetired;
    std::atomic<int>                      mActiveReaders{ 0 };
    std::shared_ptr<std::atomic<bool>>    mAlive{ std::make_shared<std::atomic<bool>>(true) };

    // ---- open worker (H2 + 1.2.10 request protocol) -------------------------
    // The request is the GENERATION COUNTER plus its content, both protected by
    // mOpenMutex.  Requesters bump the generation under the lock and notify while
    // still holding it; the worker's predicate is "generation changed" and it
    // takes the generation in the same lock, so a request can neither be lost
    // between the notify and the wait nor be consumed without being served.
    struct OpenRequest
    {
        std::wstring device;
        WdmMode      mode = WdmMode::IpcSharedMemory;
    };

    std::mutex              mOpenMutex;
    std::condition_variable mOpenCv;
    std::thread             mOpenWorker;
    OpenRequest             mOpenReq;             // guarded by mOpenMutex
    uint64_t                mOpenRequestGen = 0;  // guarded by mOpenMutex
    bool                    mOpenPaused = false;  // guarded by mOpenMutex
    std::atomic<bool>       mOpenStop{ false };

    // Name / scale are message-thread state (the worker reads a copy).
    mutable std::mutex      mNameMutex;
    std::wstring            mDeviceName;
    std::atomic<int>        mMaxBlock{ 1024 };
    std::atomic<double>     mSampleRate{ 48000.0 };              // project rate (build 12)

    // H4 rejection reason (UTF-8).
    mutable std::mutex      mReasonMutex;
    std::string             mLastReason;

    // O1: audio-thread channel pointers (no per-block allocation).
    std::vector<float*>     mPtrs{ nullptr, nullptr };
    std::vector<float>      mSpare;
    std::atomic<int>        mAudioCallCount{ 0 };
    std::atomic<bool>       mPrepareGrowing{ false };

    std::atomic<float>      mLevelL{ 0.0f };
    std::atomic<float>      mLevelR{ 0.0f };
    int                     mScalePercent = 100;   // editor window scale (persisted)
};
