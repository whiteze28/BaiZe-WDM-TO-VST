//------------------------------------------------------------------------------
// WDM-TO-VST : "play system audio into the host"
//
// Reads the PCM that is being played to the selected virtual cable's
// Play endpoint (looped by the kernel to its Mic endpoint) and feeds it
// into the DAW as this plugin's output.  Drop it on a track with no input:
// its output is the system audio, ready for further VST processing.
//
// The endpoint is user-selectable in the editor (defaults to the WDM2VST
// capture cable) and persisted across sessions.
//
// 1.2.9 THREADING (H2/H3, code audit):
//   * processBlock NEVER takes a lock and never waits.  It reads the published
//     bridge through a plain std::atomic<WdmCapture*> (a couple of instructions,
//     no reference counting, no internal spinlock).  A UI device change, an
//     editor refresh, releaseResources(), or the bridge's own close() (which
//     joins a worker thread and can take seconds) can therefore never stall the
//     audio thread.
//     [Why not std::atomic<std::shared_ptr<>>?  MSVC's shared_ptr is not
//     trivially copyable, so that specialization is unavailable here
//     (C2338 static assertion in <atomic>).  The raw-pointer + deferred-delete
//     hand-off below gives the same "never destroyed under a reader"
//     guarantee.]
//   * open() runs on a dedicated non-realtime worker thread, not on the message
//     thread: the IPC open used to Sleep() up to 5 s waiting for the driver and
//     the WASAPI open enumerates devices, and doing that from a UI callback froze
//     the editor.
//   * the old bridge is never destroyed on the audio thread.  It is parked in a
//     retired list and released from the message loop.
//
// 1.2.10 REGRESSION FIX (user-reported): "the first selection makes no sound,
// re-selecting the same cable fixes it".  1.2.9 asked the open worker with a
// single boolean flag and cleared that flag BEFORE reading the requested
// device/mode, so a request could be consumed and silently dropped -- and any
// single failed attempt (driver not attached yet, header not valid yet) was
// given up on for good.  The request is now a GENERATION plus its content,
// written and taken under mOpenMutex (see the OpenRequest note below), and a
// request that cannot be served retries with backoff instead of being dropped.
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
#include <vector>

#include "wdm_audio.h"
#include "WdmDeviceEditor.h"

class WdmToVstAudioProcessor : public juce::AudioProcessor,
                               public WdmUi::DeviceSelector
{
public:
    WdmToVstAudioProcessor()
        : AudioProcessor(BusesProperties()
                             // Present the same 2-in/2-out Fx shape as VST-TO-WDM
                             // so racks scan and load them identically.  The input
                             // bus is accepted but ignored; the output carries
                             // the captured system audio.
                             .withInput("Input", juce::AudioChannelSet::stereo())
                             .withOutput("Output", juce::AudioChannelSet::stereo()))
    {
        mPtrs.resize(2, nullptr);
        mSpare.assign(8192, 0.0f);
        mOpenWorker = std::thread([this] { openWorker(); });
    }

    ~WdmToVstAudioProcessor() override
    {
        {
            mAlive->store(false, std::memory_order_release);
            std::lock_guard<std::mutex> lk(mOpenMutex);
            mOpenStop.store(true, std::memory_order_release);
        }
        mOpenCv.notify_all();
        if (mOpenWorker.joinable())
            mOpenWorker.join();          // the open worker must be gone before we die

        // H3: drop our references here (message thread) and destroy everything
        // that was retired.  A bridge whose worker refused to stop leaks itself on
        // purpose (M6).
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
        auto cap = currentBridgeShared();
        if (cap)
        {
            // M2: new host rate -> the interpolators' history is invalid.
            cap->setHostSampleRate(static_cast<int>(sampleRate));
            cap->prepare(maxBlk);
        }
        requestOpen();
    }

    void releaseResources() override
    {
        // Cancel any in-flight openWorker attempt so an orphan bridge cannot be
        // published after releaseResources() returns.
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
        // destroys a bridge while processBlock is inside readFrames().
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
            buffer.clear();
            updateMeter(buffer);
            return;
        }

        // H2: lock-free.  The pointed-to bridge is kept alive by mBridgeShared /
        // the retired list, so it cannot be destroyed between this load and the
        // call below (destruction only ever happens on the message loop).
        WdmCapture* cap = mBridge.load(std::memory_order_acquire);

        if (cap == nullptr || !cap->isOpen() || !cap->isReady())
        {
            buffer.clear();
            updateMeter(buffer);
            return;
        }

        const int chans = buffer.getNumChannels();
        if (chans <= 0)
        {
            updateMeter(buffer);
            return;
        }

        // O1: no allocation here.  The channel pointers are the buffer's own
        // channels, so readFrames can write straight into the output.
        const int useChans = chans > 2 ? 2 : chans;
        for (int ch = 0; ch < 2; ++ch)
            mPtrs[static_cast<size_t>(ch)] = (ch < useChans) ? buffer.getWritePointer(ch)
                                                             : nullptr;
        for (int ch = useChans; ch < 2; ++ch)
        {
            // readFrames always renders two channels; give the missing ones a
            // scratch so they are still well-defined (and silent).  The scratch
            // is preallocated in the constructor / prepareToPlay: NEVER resize()
            // in the audio callback (1.2.33 audit #2).  If the host hands us a
            // mono block larger than anything prepared, degrade to silence.
            if (mSpare.size() < static_cast<size_t>(frames))
            {
                buffer.clear();
                updateMeter(buffer);
                return;
            }
            std::memset(mSpare.data(), 0, static_cast<size_t>(frames) * sizeof(float));
            mPtrs[static_cast<size_t>(ch)] = mSpare.data();
        }

        cap->readFrames(mPtrs.data(), frames);

        // readFrames renders at most two channels; silence anything above.
        for (int ch = 2; ch < chans; ++ch)
            buffer.clear(ch, 0, frames);

        updateMeter(buffer);
    }

    //--- DeviceSelector ------------------------------------------------------
    // WDM-TO-VST reads a PLAYBACK device's sound into the host, so the picker
    // lists render (Speaker) endpoints; the bridge captures the paired Mic
    // (the kernel loopback of that Speaker).
    bool isCaptureDirection() const override { return false; }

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
        auto cap = currentBridgeShared();
        if (!cap || !cap->isOpen())
        {
            const std::string why = lastReason();
            if (!why.empty())
                return juce::String::fromUTF8(why.c_str());
            return WdmUi::C("\xe6\x9c\xaa\xe8\xbf\x9e\xe6\x8e\xa5\xe8\xae\xbe\xe5\xa4\x87\xef\xbc\x88\xe8\xaf\xb7\xe5\x9c\xa8\xe4\xb8\x8a\xe6\x96\xb9\xe9\x80\x89\xe6\x8b\xa9\xef\xbc\x89");
        }
        if (!cap->isReady())
            return WdmUi::C("\xe6\xad\xa3\xe5\x9c\xa8\xe8\xbf\x9e\xe6\x8e\xa5\xe8\xae\xbe\xe5\xa4\x87\xe2\x80\xa6");   // connecting...
        const WdmMode eff = effectiveMode(cap->mode());
        const juce::String modeName = (eff == WdmMode::IpcSharedMemory)
                                          ? "IPC"
                                          : WdmUi::C("\x57\x41\x53\x41\x50\x49\xe5\x9b\x9e\xe7\x8e\xaf");
        juce::String fmt = juce::String(cap->sampleRate()) + "Hz/"
                         + (cap->isFloat() ? juce::String("32f")
                                           : juce::String(cap->bitsPerSample()) + "bit");
        juce::String src = cap->isResampling()
                               ? WdmUi::C("\x20\xc2\xb7\x20\xe9\x87\x8d\xe9\x87\x87\xe6\xa0\xb7")
                               : juce::String();
        return juce::String(modeName)
               + WdmUi::C("\x20\xc2\xb7\x20\xe5\xbb\xb6\xe8\xbf\x9f")
               + juce::String(cap->latencyMs()) + "ms"
               + WdmUi::C("\x20\xc2\xb7\x20\xe5\xb7\xb2\xe8\xbf\x9e\xe6\x8e\xa5\x20")
               + fmt + src + juce::String(" / ")
               + juce::String(cap->channels())
               + WdmUi::C("\x20\xe5\xa3\xb0\xe9\x81\x93");
    }

    WdmMode getMode() const override
    {
        return effectiveMode(mMode.load());
    }

    bool setMode(WdmMode mode) override
    {
        const WdmMode use = effectiveMode(mode);
        mMode.store(use);
        // P1-2.2: always notify the open worker.  Even when the requested mode
        // matches the published bridge (e.g. the user explicitly clicks WASAPI
        // while the auto fallback is already running), the worker must observe a
        // new generation to clear its ipcRecheck flag; an identical healthy bridge
        // is merged and not rebuilt.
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
        auto cap = currentBridgeShared();
        if (cap && cap->isOpen())
        {
            info.connected  = true;
            info.ready      = cap->isReady();
            info.modeName   = (effectiveMode(cap->mode()) == WdmMode::IpcSharedMemory)
                                  ? "IPC"
                                  : WdmUi::C("\x57\x41\x53\x41\x50\x49\xe5\x9b\x9e\xe7\x8e\xaf");
            info.sampleRate = cap->sampleRate();
            info.channels   = cap->channels();
            info.latencyMs  = cap->latencyMs();
            info.bitsPerSample  = cap->bitsPerSample();
            info.floatFormat    = cap->isFloat();
            info.resampling     = cap->isResampling();
            info.hostSampleRate = cap->hostSampleRate();
        }
        else
        {
            // H4: surface WHY the connection was refused (IPC validation, bad
            // magic, ...) in the footer, not only in the log file.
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
    const juce::String getName() const override { return "WDM-TO-VST"; }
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
        uint8_t mode = 0;
        uint8_t scale = 100;
        {
            std::lock_guard<std::mutex> lk(mNameMutex);
            s = juce::String(mDeviceName.c_str());
            scale = static_cast<uint8_t>(mScalePercent);
        }
        const WdmMode m = mMode.load();
        mode = (m == WdmMode::KernelStreaming) ? 1
             : (m == WdmMode::IpcSharedMemory) ? 2 : 0;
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
        // scale (default 100%).  A saved KS value is folded into WASAPI loopback
        // (see effectiveMode): KS is gone since the Play->Mic kernel loopback
        // was removed in build 10.
        WdmMode mode = WdmMode::IpcSharedMemory;
        if (sizeInBytes >= 4 + static_cast<int>(len) + 1)
            mode = (p[4 + len] == 1) ? WdmMode::KernelStreaming
                 : (p[4 + len] == 2) ? WdmMode::IpcSharedMemory
                                     : WdmMode::WasapiExclusive;
        mode = effectiveMode(mode);
        int scale = 100;
        if (sizeInBytes >= 4 + static_cast<int>(len) + 2)
            scale = p[4 + len + 1];
        {
            std::lock_guard<std::mutex> lk(mNameMutex);
            mScalePercent = juce::jlimit(100, 200, scale);
            mMode.store(mode);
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
    // build 10 / plugin 1.1.0: the kernel no longer loops Play N into Mic N
    // (they now own separate rings so they can be used simultaneously), which
    // removes the old WDM-KS trick of "capture the cable's paired Mic to read
    // the Play loopback".  This plugin therefore supports exactly two modes:
    //   WASAPI shared loopback  (default, reads the Play endpoint directly)
    //   IPC shared memory       (reads the driver's PLAY ring mirror)
    // A KS value (from the UI or from an older saved state) is folded into
    // WASAPI loopback.
    static WdmMode effectiveMode(WdmMode m)
    {
        return (m == WdmMode::KernelStreaming) ? WdmMode::WasapiExclusive : m;
    }

    // The published bridge as a shared_ptr (message/worker side).
    std::shared_ptr<WdmCapture> currentBridgeShared() const
    {
        std::lock_guard<std::mutex> lk(mRetiredMutex);
        return mBridgeShared;
    }

    // --- bridge hand-off (H2/H3) ---------------------------------------------
    // Publish a new bridge: swap the shared_ptr, store its raw address for the
    // audio thread, and park the previous owner in the retired list so the object
    // stays alive until the message loop releases it.  Never destroys anything
    // here, so it is safe to call from the worker thread and from the message
    // thread.
    void retainBridge(std::shared_ptr<WdmCapture> next)
    {
        std::shared_ptr<WdmCapture> old;
        {
            std::lock_guard<std::mutex> lk(mRetiredMutex);
            old = std::move(mBridgeShared);
            mBridgeShared = std::move(next);
            mBridge.store(mBridgeShared.get(), std::memory_order_release);
            if (old)
                mRetired.push_back({ std::move(old), std::chrono::steady_clock::now() });
        }
        // Release the parked bridges on the message loop (never on the audio
        // thread, and never inline in a host callback).  In offline renders
        // without a MessageManager, drain on this worker thread once safe.
        auto alive = mAlive;
        if (!juce::MessageManager::callAsync([this, alive] {
                if (alive->load(std::memory_order_acquire))
                    drainRetired(false);
            }))
        {
            drainRetired(false);
            return;
        }
        // 1.2.35: same delayed re-drain as VST-TO-WDM -- the immediate async
        // callback runs before the 200 ms grace window expires, so old bridges
        // were only ever freed by the next channel switch.
        scheduleDelayedDrain();
    }

    // 1.2.35: one delayed drain after the 200 ms grace window; re-arms while any
    // retired bridge is still pending.  Message thread only, alive-guarded.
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

    // Alias kept for readability at the call sites that mean "drop everything".
    void retire(std::shared_ptr<WdmCapture> next) { retainBridge(std::move(next)); }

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
            // P0-7: close() the bridge before checking wasLeaked(); otherwise a
            // worker that fails to stop only sets mLeaked inside the destructor
            // and the members are freed underneath the live worker (UAF).
            entry.bridge->close();
            if (activeReadersRemain || entry.bridge->wasLeaked())
            {
                wdmLog("WDM-TO-VST: parking retired bridge for process lifetime");
                WdmBridge::parkLeakedBridge(std::move(entry.bridge));
            }
        }
        gone.clear();
    }

    // Ask the open worker to (re)build the bridge from the current device/mode.
    //
    // 1.2.10 (regression fix): the request CONTENT (device + mode) and its
    // GENERATION are written under mOpenMutex and the worker is notified while
    // that lock is still held, so the wakeup can never be lost and the content
    // the worker reads always belongs to the generation it took.  The old
    // protocol only published a boolean and the worker cleared it before reading
    // the device name -- a request arriving in that window (or one whose content
    // could not be resolved) was consumed and dropped, which is the "first
    // selection is silent" the user reported.  1.2.9 also read mDeviceName here
    // under mNameMutex and in the worker under mOpenMutex, i.e. two different
    // locks: the name is now snapshotted under mNameMutex only.
    //
    // Lock order: mNameMutex -> mOpenMutex (never the other way round).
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
            mOpenReq.mode   = effectiveMode(mMode.load());
            ++mOpenRequestGen;        // a NEW generation: never merged away
            mOpenCv.notify_one();     // notified WHILE holding the lock
        }
    }

    // Non-realtime worker: builds bridges.  `open()` is the slow part (WASAPI
    // enumerates devices; IPC creates/opens the section and validates the
    // header), and running it here keeps both the audio thread and the message
    // thread responsive.  The worker never blocks the audio thread: it only
    // publishes a fully built bridge.
    //
    // 1.2.10: one attempt is no longer the whole story.  1.2.9 dropped a request
    // for good as soon as a single open() failed (driver not attached yet, the
    // IPC header not valid yet, the endpoint list momentarily empty, no usable
    // default name), which turned "the driver attached a second later" into
    // permanent silence.  A request that cannot be served now retries with
    // backoff (200 ms doubling to a 5 s cap) for at least 30 s, and a published
    // bridge that never becomes ready is rebuilt after a grace period.  A newer
    // request always wins immediately, and identical content is only merged when
    // the bridge it produced is already open AND ready (a working bridge is left
    // alone, a stuck one is retried).
    void openWorker()
    {
        constexpr int kRetryFirstMs  = 200;     // first retry delay
        constexpr int kRetryMaxMs    = 5000;    // backoff cap
        constexpr int kRetryBudgetMs = 30000;   // keep retrying a request this long
        // build 56: must exceed the driver's max unmapped-bridge retry gap.
        constexpr int kReadyGraceMs  = 2500;    // "open but not ready" grace period
        // 1.2.15: while the bridge runs on the WASAPI fallback although IPC was
        // requested, re-check IPC this often.  A failed re-check backs off -- it
        // must never replace a working bridge.
        constexpr int kIpcRecheckMs        = 5000;
        constexpr int kIpcRecheckBackoffMs = 30000;

        uint64_t servedGen    = 0;              // generation currently being served
        bool     retryActive  = false;          // a retry/watch deadline is armed
        bool     retryGaveUp  = false;          // 30 s budget exhausted -> wait for new request
        bool     bridgeWasHealthy = false;      // published bridge reached ready
        int      retryDelayMs = kRetryFirstMs;
        std::chrono::steady_clock::time_point retryAt;
        std::chrono::steady_clock::time_point requestStart =
            std::chrono::steady_clock::now();
        std::wstring builtDevice;               // content of the published bridge
        WdmMode      builtMode  = WdmMode::WasapiExclusive;
        bool         haveBuilt  = false;
        bool         ipcRecheck = false;        // armed while on the WASAPI fallback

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
                        // Take the generation and the content IN THE SAME LOCK: no
                        // request can slip between "observed" and "consumed".
                        servedGen        = mOpenRequestGen;
                        retryActive      = false;
                        retryGaveUp      = false;
                        bridgeWasHealthy = false;
                        ipcRecheck       = false;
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
                        // build 55/56: health tick only for a bridge that actually
                        // reached ready; after a 30 s budget give-up wait for a
                        // new request instead of rebuilding forever every 500 ms.
                        if (mOpenCv.wait_for(lk, std::chrono::milliseconds(500)) ==
                            std::cv_status::timeout)
                        {
                            healthTick = true;
                            break;
                        }
                        continue;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (ipcRecheck && now < retryAt)
                    {
                        const auto stepAt = now + std::chrono::milliseconds(500);
                        if (stepAt < retryAt)
                        {
                            if (mOpenCv.wait_until(lk, stepAt) == std::cv_status::timeout)
                            {
                                healthTick = true;
                                break;
                            }
                            continue;
                        }
                    }
                    if (mOpenCv.wait_until(lk, retryAt) == std::cv_status::timeout)
                        break;                    // same request, one more attempt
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
                if (retryActive && ipcRecheck)
                {
                    if (cur && cur->isOpen())
                        continue;   // fallback still alive; keep the re-check deadline
                    // fallback died during the 30 s re-check cooldown: reconnect now
                    retryActive      = false;
                    retryGaveUp      = false;
                    bridgeWasHealthy = false;
                    ipcRecheck       = false;
                    retryDelayMs     = kRetryFirstMs;
                    requestStart     = std::chrono::steady_clock::now();
                }
                else
                {
                    if (cur && cur->isOpen() && cur->isReady())
                        continue;   // still healthy; keep watching
                    // healthy bridge died unexpectedly -> fresh 30 s budget
                    retryActive      = false;
                    retryGaveUp      = false;
                    bridgeWasHealthy = false;
                    ipcRecheck       = false;
                    retryDelayMs     = kRetryFirstMs;
                    requestStart     = std::chrono::steady_clock::now();
                }
            }

            const WdmMode mode = effectiveMode(req.mode);
            std::wstring name  = req.device;
            if (name.empty())
            {
                name = WdmUi::pickDefaultDeviceName(false);   // playback picker
                if (!name.empty())
                {
                    std::lock_guard<std::mutex> lk(mNameMutex);
                    if (mDeviceName.empty())
                        mDeviceName = name;
                }
            }

            // Arm the next attempt of the CURRENT generation (bounded retry).
            // `readyGrace` is for the "published but not ready yet" watch.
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
                    wdmLog("WDM-TO-VST: giving up after %lld ms (%s, [%ls]) -- "
                           "waiting for a new request", elapsedMs(), why, name.c_str());
                    return false;
                }
                retryAt = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(delayMs);
                retryActive = true;
                retryGaveUp = false;
                wdmLog("WDM-TO-VST: %s ([%ls]) -- retrying in %d ms",
                       why, name.c_str(), delayMs);
                return true;
            };

            if (name.empty())
            {
                // No endpoint to open at all right now (driver not started yet, or
                // the endpoint list is momentarily empty).  1.2.9 consumed the
                // request here and dropped it forever: keep retrying instead.
                if (!armRetry("no usable endpoint name", false))
                    setLastReason("no usable WDM endpoint yet");
                continue;
            }

            // ---- content merge -----------------------------------------------
            // A request identical to the bridge we already published needs no
            // rebuild while that bridge is WORKING; a bridge that is open but
            // never becomes ready is rebuilt after the grace period (1.2.9 left
            // it silent forever when the worker handshake had bailed out).
            // 1.2.15: an IPC re-check while the fallback is running.  The merge
            // condition below only merges identical modes, so a fallback bridge is
            // normally replaced by a fresh attempt -- that would drop audio on
            // every check while IPC is still refused.  `recheck` marks an attempt
            // that must NOT publish a second fallback.
            const bool recheck = (ipcRecheck && haveBuilt &&
                                  name == builtDevice && mode != builtMode);

            if (haveBuilt && name == builtDevice && mode == builtMode)
            {
                auto cur = currentBridgeShared();
                if (cur && cur->isOpen() && cur->isReady())
                {
                    retryActive      = false;
                    retryGaveUp      = false;
                    bridgeWasHealthy = true;
                    continue;                             // already connected
                }
                if (cur && cur->isOpen() && elapsedMs() < kReadyGraceMs)
                {
                    retryAt = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kReadyGraceMs);
                    retryActive = true;
                    retryGaveUp = false;
                    continue;                             // handshake in flight
                }
            }

            // ---- attempt the open --------------------------------------------
            const bool loopback = (mode == WdmMode::WasapiExclusive);
            // 1.2.35: reclaim retired bridges already past the grace window so
            // switching back to a channel does not reuse stale resources.
            drainRetired(false);
            auto next = std::make_shared<WdmCapture>();
            next->setHostSampleRate(static_cast<int>(mSampleRate.load(std::memory_order_acquire)));
            next->prepare(mMaxBlock.load());

            if (!next->open(name.c_str(), mode, loopback))
            {
                if (recheck)
                {
                    // Keep ipcRecheck = true while running on the WASAPI fallback
                    // so subsequent 30s retries stay in recheck mode and never
                    // rebuild/replace the working fallback bridge.
                    retryDelayMs = kIpcRecheckBackoffMs;
                    retryAt = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kIpcRecheckBackoffMs);
                    retryActive = true;
                    wdmLog("WDM-TO-VST: IPC re-check refused (%s) -> keeping WASAPI, "
                           "next try in %d s", next->reasonText().c_str(),
                           kIpcRecheckBackoffMs / 1000);
                    continue;
                }

                // P2-4: if a saved/foreign name does not exist while active render
                // endpoints are present, fall back to the default endpoint.
                if (!req.device.empty())
                {
                    const auto eps = enumerateWdmEndpoints(false);
                    bool exists = false;
                    for (const auto& ep : eps)
                        if (ep == name) { exists = true; break; }
                    if (!eps.empty() && !exists)
                    {
                        const std::wstring def = WdmUi::pickDefaultDeviceName(false);
                        if (!def.empty() && def != name)
                        {
                            wdmLog("WDM-TO-VST: saved device [%ls] missing -> falling back to [%ls]",
                                   name.c_str(), def.c_str());
                            {
                                std::lock_guard<std::mutex> lk(mNameMutex);
                                if (mDeviceName == req.device)
                                    mDeviceName = def;
                            }
                            name = def;
                            auto retryDef = std::make_shared<WdmCapture>();
                            retryDef->setHostSampleRate(static_cast<int>(mSampleRate.load(std::memory_order_acquire)));
                            retryDef->prepare(mMaxBlock.load());
                            if (retryDef->open(name.c_str(), mode, loopback))
                            {
                                next = std::move(retryDef);
                                goto opened_ok;
                            }
                        }
                    }
                }

                // H4: keep the reason so the UI can show it, and fall back to
                // WASAPI loopback in the read direction (the user's requirement:
                // IPC refused -> WASAPI, with the refusal reported).
                setLastReason(next->reasonText());
                if (mode == WdmMode::IpcSharedMemory)
                {
                    wdmLog("WDM-TO-VST: IPC open refused (%s) -> falling back to WASAPI loopback",
                           next->reasonText().c_str());
                    auto fallback = std::make_shared<WdmCapture>();
                    fallback->setHostSampleRate(static_cast<int>(mSampleRate.load(std::memory_order_acquire)));
                    fallback->prepare(mMaxBlock.load());
                    if (fallback->open(name.c_str(), WdmMode::WasapiExclusive, true))
                    {
                        setLastReason(next->reasonText());   // refusal still reported
                        next = std::move(fallback);
                    }
                    else
                    {
                        setLastReason(fallback->reasonText());
                        next = nullptr;
                    }
                }
                else
                {
                    next = nullptr;
                }
            }
            opened_ok:
            if (!next)
            {
                // 1.2.10: never give up on a request after ONE failed attempt --
                // that is what made a driver that attached a moment later silent.
                armRetry("open failed", false);
                continue;
            }

            // BUG-1 (1.2.31): during an IPC re-check while WASAPI fallback is running,
            // verify the IPC handshake actually becomes ready within ~450 ms (covers
            // kernel 400 ms active probe cycle) before swapping bridges; otherwise
            // keep WASAPI uninterrupted for 30 s.
            if (recheck && next->mode() == WdmMode::IpcSharedMemory && !next->isReady())
            {
                bool aborted = false;
                for (int waitMs = 0; waitMs < 450 && !next->isReady(); waitMs += 15)
                {
                    {
                        std::lock_guard<std::mutex> lk(mOpenMutex);
                        if (mOpenStop.load(std::memory_order_acquire) ||
                            mOpenPaused ||
                            mOpenRequestGen != servedGen)
                        {
                            aborted = true;
                            break;
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
                if (aborted)
                    continue;
                if (!next->isReady())
                {
                    retryDelayMs = kIpcRecheckBackoffMs;
                    retryAt = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kIpcRecheckBackoffMs);
                    retryActive = true;
                    wdmLog("WDM-TO-VST: IPC re-check not ready within 450 ms -> keeping WASAPI, "
                           "next try in %d s", kIpcRecheckBackoffMs / 1000);
                    continue;
                }
            }

            // Re-check the request generation: a newer request wins and this
            // bridge is discarded unpublished (it is destroyed here, on the
            // worker thread -- never in an audio callback).
            {
                std::lock_guard<std::mutex> lk(mOpenMutex);
                if (mOpenStop.load(std::memory_order_acquire) ||
                    mOpenPaused ||
                    mOpenRequestGen != servedGen)
                    continue;
            }

            const bool gotRequestedMode = (next->mode() == mode);
            const bool ready            = next->isReady();
            const WdmMode actualMode    = next->mode();
            if (gotRequestedMode)
                setLastReason(std::string());
            wdmLog("WDM-TO-VST: bridge open -> %ls (%s)%s", name.c_str(),
                   actualMode == WdmMode::IpcSharedMemory ? "IPC" : "WASAPI",
                   gotRequestedMode ? "" : " [WASAPI fallback]");

            retainBridge(std::move(next));

            haveBuilt    = true;
            builtDevice  = name;
            // Remember the mode the published bridge ACTUALLY uses: if IPC was
            // refused and the WASAPI fallback is running, a later identical
            // request must re-attempt IPC instead of being merged into it.
            builtMode    = actualMode;
            bridgeWasHealthy = ready;
            retryGaveUp      = false;
            retryDelayMs = kRetryFirstMs;
            if (ready)
                retryActive = false;          // working: nothing left to watch
            else
                armRetry("bridge open but not ready yet", true);

            // 1.2.15: on the WASAPI fallback, keep looking for IPC.  The fallback
            // costs a 20 ms loopback buffer plus a float mix round-trip; the IPC
            // ring costs only the jitter buffer -- and at insert time the driver
            // is often not attached yet, which is exactly how a plugin ends up
            // parked on the slow path for the rest of the session.
            if (ready && !gotRequestedMode)
            {
                ipcRecheck   = true;
                retryDelayMs = kIpcRecheckMs;
                retryAt = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kIpcRecheckMs);
                retryActive = true;
            }
            else if (ready)
            {
                ipcRecheck = false;
            }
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

    // Peak level of the captured output (L/R), written by the audio thread,
    // read by the editor's timer.  The editor applies its own release smoothing.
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

    // Audio thread <-> message thread bridge hand-off (see the header comment).
    //  * mBridge      : audio-thread-visible raw pointer (lock-free load)
    //  * mBridgeShared: the owning shared_ptr (message/worker side)
    //  * mRetired     : previous owners, released from the message loop
    struct RetiredBridge
    {
        std::shared_ptr<WdmCapture>           bridge;
        std::chrono::steady_clock::time_point retiredAt;
    };
    std::atomic<WdmCapture*>              mBridge{ nullptr };
    std::shared_ptr<WdmCapture>           mBridgeShared;
    mutable std::mutex                    mRetiredMutex;
    std::vector<RetiredBridge>            mRetired;
    std::atomic<int>                      mActiveReaders{ 0 };
    std::shared_ptr<std::atomic<bool>>    mAlive{ std::make_shared<std::atomic<bool>>(true) };

    // O1: audio-thread scratch (no per-block allocation).
    std::vector<float*>     mPtrs;
    std::vector<float>      mSpare;
    std::atomic<int>        mAudioCallCount{ 0 };
    std::atomic<bool>       mPrepareGrowing{ false };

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

    // Name / mode / scale are message-thread state (the worker reads copies).
    mutable std::mutex      mNameMutex;
    std::wstring            mDeviceName;
    std::atomic<WdmMode>    mMode{ WdmMode::IpcSharedMemory };
    std::atomic<int>        mMaxBlock{ 1024 };
    std::atomic<double>     mSampleRate{ 48000.0 };

    // H4 rejection reason (UTF-8).
    mutable std::mutex      mReasonMutex;
    std::string             mLastReason;

    std::atomic<float>      mLevelL{ 0.0f };
    std::atomic<float>      mLevelR{ 0.0f };
    int                     mScalePercent = 100;   // editor window scale (persisted)
};
