//------------------------------------------------------------------------------
// wdm_audio.h - WDM virtual-cable bridge, dual-mode (WASAPI exclusive / WDM-KS)
//
// WdmCapture : reads PCM from a virtual-cable Mic endpoint (the kernel
//              loopback of its Speaker, i.e. "the playback sound") and streams
//              it (as float32) into a ring buffer that the WDM-TO-VST plugin
//              reads in its process() callback.
//
// WdmRender  : streams float32 from a ring buffer (fed by the VST-TO-WDM
//              plugin's process()) into a virtual-cable Speaker endpoint, whose
//              kernel loopback puts it on the matching Mic for recording.
//
// Two low-latency modes, user-selectable:
//   - WdmMode::WasapiExclusive : WASAPI exclusive, event-driven (low latency,
//                                robust, Studio One friendly).
//   - WdmMode::KernelStreaming  : raw WDM-KS filter pin (KSSTREAM_HEADER
//                                streaming model) - lowest latency, bypasses the
//                                audio engine entirely.
//
// The ring buffer is sized for ~25 ms of jitter.
//------------------------------------------------------------------------------
#ifndef WDM_AUDIO_H_
#define WDM_AUDIO_H_

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <juce_audio_basics/juce_audio_basics.h>   // LagrangeInterpolator (build 12)

#include "vd_ipc.h"

// Diagnostic log: appends to %TEMP%\wdm_vst3_diag.log.
//
// RT-SAFETY: NON-REALTIME THREADS ONLY.  This opens/writes/closes a file
// (GetTempPathW + _wfopen_s + fputs + fclose), so it must never be called from
// the audio thread (processBlock / readFrames / writeFrames / any callback) --
// doing so glitches the audio exactly when it happens.  The audio thread reports
// format changes through WdmBridge::publishFormatLog() instead, and the worker
// threads drain that with wdmLog() outside the realtime path.
//
// L7 (1.2.9): the log used to grow without bound (a long Studio One session
// produced a multi-hundred-MB file).  It now rotates once it passes
// kLogRotateBytes: the current file is renamed to wdm_vst3_diag.1.log and a
// fresh one is started, so at most 2 x 2 MB is ever kept.
inline constexpr unsigned long long kLogRotateBytes = 2ull * 1024ull * 1024ull;

inline void wdmLogRotateIfNeeded(const wchar_t* path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad))
        return;   // no log yet -> nothing to rotate
    const unsigned long long size =
        (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (size < kLogRotateBytes)
        return;

    wchar_t oldPath[MAX_PATH];
    wcscpy_s(oldPath, MAX_PATH, path);
    wchar_t* dot = wcsrchr(oldPath, L'.');
    if (dot)
        *dot = L'\0';
    wcscat_s(oldPath, MAX_PATH, L".1.log");
    MoveFileExW(path, oldPath, MOVEFILE_REPLACE_EXISTING);
}

inline void wdmLog(const char* fmt, ...)
{
    // P1-2.4: serialize concurrent log writers (worker / message threads) and
    // build the path with a length check instead of an unchecked wcscat_s.
    static std::mutex& logMutex = *new std::mutex();
    std::lock_guard<std::mutex> logLock(logMutex);

    const wchar_t* const logName = L"wdm_vst3_diag.log";
    wchar_t tmp[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH || n + wcslen(logName) >= MAX_PATH)
    {
        wcscpy_s(tmp, MAX_PATH, L"C:\\");
    }
    wcscat_s(tmp, MAX_PATH, logName);
    wdmLogRotateIfNeeded(tmp);
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp, L"a") == 0 && f)
    {
        va_list ap;
        va_start(ap, fmt);
        char buf[2048];
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        fputs(buf, f);
        fputc('\n', f);
        fclose(f);
    }
}

//------------------------------------------------------------------------------
// L8 (1.2.9): wdm_audio.cpp used to define min()/max() macros BEFORE including
// <map>/<vector>, which is fragile (every header included afterwards inherited
// the macros) and collided with JUCE, which #undefs them.  These inline
// functions replace them; the call sites are identical.
//------------------------------------------------------------------------------
template <typename T>
inline T vdMin(T a, T b) { return a < b ? a : b; }

template <typename T>
inline T vdMax(T a, T b) { return a > b ? a : b; }

// build 55: audio callback admission guard.  prepare() sets the flag and waits
// until the in-flight callback count reaches zero before reallocating scratch;
// while the flag is set, callbacks return immediately (capture outputs silence,
// render drops the block) instead of racing the vector reallocation.
struct WdmAudioCallScope
{
    explicit WdmAudioCallScope(std::atomic<int>& c) : count(c)
    {
        count.fetch_add(1, std::memory_order_seq_cst);
    }
    ~WdmAudioCallScope() { count.fetch_sub(1, std::memory_order_seq_cst); }
    WdmAudioCallScope(const WdmAudioCallScope&) = delete;
    WdmAudioCallScope& operator=(const WdmAudioCallScope&) = delete;
    std::atomic<int>& count;
};

struct WdmPrepareExclusiveScope
{
    explicit WdmPrepareExclusiveScope(std::atomic<bool>& f) : flag(f)
    {
        flag.store(true, std::memory_order_seq_cst);
    }
    ~WdmPrepareExclusiveScope() { flag.store(false, std::memory_order_seq_cst); }
    WdmPrepareExclusiveScope(const WdmPrepareExclusiveScope&) = delete;
    WdmPrepareExclusiveScope& operator=(const WdmPrepareExclusiveScope&) = delete;
    std::atomic<bool>& flag;
};

enum class WdmMode
{
    WasapiExclusive,   // WASAPI 独占 + 事件驱动
    KernelStreaming,   // 真 WDM-KS 内核流式
    IpcSharedMemory,   // 共享内存低延迟（直接读写驱动 mirror section）
};

//------------------------------------------------------------------------------
// Format snapshot (M3, 1.2.9).
//
// The endpoint format used to live in five separate members (mSampleRate /
// mChannels / mBits / mBlockAlign / mFloat) written by one thread and read by
// another.  A torn read between "chunk frames" (derived from the new rate) and
// "mChannels" (still the old value) sized the conversion buffer with the wrong
// channel count -> heap overflow write.  All of it is now ONE POD published
// through a seqlock (mFmtSeq/mFmt); every worker takes a single local copy per
// iteration, and the chunk size, the converter and the buffer size all come from
// that same copy.
//------------------------------------------------------------------------------
struct WdmFormatSnapshot
{
    unsigned sequence   = 0;        // bumped on every publish
    int      sampleRate = 0;
    int      channels   = 0;
    int      bits       = 0;
    int      blockAlign = 0;
    int      isFloat    = 0;
    int      bytesPerFrame = 0;     // channels * bits / 8 (4 for 32f)

    bool valid() const
    {
        if (sampleRate < 8000 || sampleRate > 768000) return false;
        if (channels != 1 && channels != 2)           return false;
        if (bits != 16 && bits != 24 && bits != 32)   return false;
        if (isFloat != 0 && bits != 32)               return false;
        if (blockAlign != channels * bits / 8)        return false;
        if (bytesPerFrame != blockAlign)              return false;
        return true;
    }
};

//------------------------------------------------------------------------------
// Lock-free single-producer / single-consumer ring buffer of bytes.
// Positions are absolute (uint64) and masked for indexing; power-of-two size.
//
// L3 (1.2.9) -- SPSC DISCIPLINE: the producer ONLY ever writes mWrite and the
// consumer ONLY ever writes mRead.  The old write() moved mRead forward to make
// room on overflow, i.e. the producer became a second writer of the consumer's
// cursor, so a lost update could move mRead BACKWARDS and the consumer then
// replayed samples it had already emitted (occasional repeat of old audio).
// Overflow now drops the NEW block whole (documented: a gap is far better than a
// replay) and each cursor has exactly one writer.
//------------------------------------------------------------------------------
class WdmRingBuffer
{
public:
    WdmRingBuffer() : mBuf(nullptr), mSize(0), mMask(0) {}
    ~WdmRingBuffer() { destroy(); }

    bool init(size_t bytes);
    void destroy();
    // producer; if the block does not fit it is dropped whole (never a partial
    // write, never a cursor jump).  Returns false when dropped.
    bool write(const void* data, size_t bytes);
    size_t read(void* data, size_t bytes);           // consumer; zero-fills underrun
    size_t discard(size_t bytes);                    // consumer-only: drop stale bytes
    size_t discardUpTo(uint64_t targetWritePos);     // consumer-only: drop bytes < target
    uint64_t writePos() const { return mWrite.load(std::memory_order_acquire); }

    size_t used() const
    {
        return (size_t)(mWrite.load(std::memory_order_acquire) -
                        mRead.load(std::memory_order_acquire));
    }
    bool empty() const { return used() == 0; }

    size_t capacity() const { return mSize; }

private:
    uint8_t*             mBuf;
    size_t               mSize;
    size_t               mMask;
    std::atomic<uint64_t> mWrite;   // producer-owned
    std::atomic<uint64_t> mRead;    // consumer-owned
};

//------------------------------------------------------------------------------
// Endpoint enumeration (friendly names of active endpoints).
// capture=true -> capture endpoints (mics), otherwise render endpoints.
//------------------------------------------------------------------------------
struct WdmEndpointItem
{
    std::wstring name;
    int          cable = 0;   // 1..4 from waveplayN/wavemicN, 0 if not a BaiZe cable
};

std::vector<std::wstring> enumerateWdmEndpoints(bool capture);
std::vector<WdmEndpointItem> enumerateWdmEndpointItems(bool capture);

//------------------------------------------------------------------------------
// Map a virtual-cable endpoint to its counterpart across the loopback:
//   "Virtual Cable A (Speaker)" -> "Virtual Cable A (Mic)"
//   "Virtual Cable A (Mic)"     -> "Virtual Cable A (Speaker)"
// Used so the user picks the endpoint that matches the intended function while
// the bridge opens the other side of the kernel loopback.  Names without the
// "(Speaker)" / "(Mic)" markers are returned unchanged.
//------------------------------------------------------------------------------
std::wstring mapWdmCounterpart(const std::wstring& name);

//------------------------------------------------------------------------------
// Map a Mic endpoint to its cable's render (Play) endpoint:
//   "BaiZe Mic 1" -> "BaiZe Play 1"
// VST-TO-WDM renders here so the DAW output loops to the selected Mic.  Names
// without a "Mic" marker are returned unchanged.
//------------------------------------------------------------------------------
std::wstring mapMicToPlay(const std::wstring& name);

//------------------------------------------------------------------------------
// Find the RENDER endpoint paired with the given capture (Mic) endpoint, using
// the endpoint ASSOCIATION GUID (per cable, set by the driver INF) instead of
// the friendly name.  Prefers the cable's isolated "(Out)" feed, else the
// "(Speaker)".  Robust against the user renaming endpoints (e.g. "麦克风1").
// Returns empty if no pairing is found.
//------------------------------------------------------------------------------
std::wstring findPairedRenderForMic(const std::wstring& micName);

//------------------------------------------------------------------------------
// Find the CAPTURE (Mic) endpoint paired with the given render endpoint
// (Speaker or Out), using the endpoint ASSOCIATION GUID (per cable, set by the
// driver INF) instead of the friendly name; prefers the Mic role.  Robust
// against the user renaming endpoints.  Returns empty if no pairing is found.
//------------------------------------------------------------------------------
std::wstring findPairedCaptureForSpeaker(const std::wstring& renderName);

//------------------------------------------------------------------------------
// Shared constants (1.2.9).
//------------------------------------------------------------------------------
// M6: how long close() waits for a worker thread before giving up and leaking
// the bridge on purpose (never destroy an object a live thread is using).
inline constexpr DWORD kThreadJoinTimeoutMs = 3000;
// M2: length of the click-suppressing ramp after a format/rate discontinuity.
inline constexpr int kFadeOutMs = 2;
// P1-3 (1.2.12): how many frames of "already dequeued but not yet consumed"
// audio a resampler may carry into its next call.  Raised to 32 (1.2.32) so
// tiny variable host blocks never clamp or discard carried frames.
inline constexpr int kResampleMaxCarry = 32;

//------------------------------------------------------------------------------
// Base: holds the connection (WASAPI client or KS filter/pin) + format info.
//
// 1.2.9 THREADING CONTRACT (H2/H3/M3/M5/M6):
//   * The audio thread NEVER takes a lock and never waits.  It reads the format
//     snapshot and isOpen()/isReady() with atomics only.
//   * All the blocking work (section creation, the driver handshake, closing
//     handles, joining worker threads, COM uninitialisation) happens on worker
//     or message threads.
//   * The worker threads own their bridge through a std::shared_ptr, so a bridge
//     is destroyed on the last owner -- never inside an audio callback.
//------------------------------------------------------------------------------
class WdmBridge
{
public:
    WdmBridge();
    virtual ~WdmBridge();

    // loopback=true: open a RENDER (Speaker) endpoint in WASAPI shared loopback
    // capture mode, so the plugin captures exactly what is played to that
    // Speaker (WDM-TO-VST's playback-source path).
    //
    // H2 (1.2.9): the IPC branch is NON-BLOCKING.  It never Sleep()s waiting for
    // the driver any more; if the driver has not attached yet the bridge comes up
    // "open, not ready" and the worker thread finishes the handshake.  Only the
    // WASAPI branch can still take a few hundred ms (device enumeration +
    // IAudioClient::Initialize), and it runs on the caller's worker thread --
    // which is exactly why processBlock no longer takes the bridge lock.
    bool open(const wchar_t* deviceName, bool capture, WdmMode mode,
              bool loopback = false);
    virtual void close();

    // Process-lifetime parking lot for bridges whose worker refused to stop
    // before timeout: keeps them alive past plugin instance destruction.
    static void parkLeakedBridge(std::shared_ptr<WdmBridge> bridge);

    // isOpen(): the transport exists (mapping/stream created).
    // isReady(): handshake done -- the format is validated and usable.
    bool    isOpen() const { return mOpen.load(std::memory_order_acquire); }
    bool    isReady() const { return mReady.load(std::memory_order_acquire); }
    WdmMode mode() const { return mMode; }
    int     ipcCable() const { return mIpcCable; }
    bool    ipcWriterBusy() const { return mIpcWriterBusy; }
    int     sampleRate() const { return fmtSnapshot().sampleRate; }
    int     channels() const { return fmtSnapshot().channels; }
    int     bitsPerSample() const { return fmtSnapshot().bits; }
    bool    isFloat() const { return fmtSnapshot().isFloat != 0; }
    int     latencyMs() const { return mLatencyMs.load(std::memory_order_relaxed); }

    // H4: why the last open() was refused (IPC validation, bad magic, ...).
    // ASCII/UTF-8, empty when there is nothing to report.  Written by open()
    // (worker thread) and read by the UI: guarded by its own tiny mutex, never
    // touched by the audio thread.
    std::string reasonText() const;

    // M6: true when close() gave up waiting for the worker thread and leaked this
    // bridge on purpose.  The owner must then NOT destroy the object.
    bool wasLeaked() const { return mLeaked.load(std::memory_order_acquire); }

    // Project (DAW) rate; 0 = follow the endpoint rate (no resampling).
    // M2 (1.2.9): changing it resets the interpolators and arms a short
    // crossfade, so switching rates can not produce a click.
    void setHostSampleRate(int rate);
    int  hostSampleRate() const { return mHostSampleRate.load(std::memory_order_acquire); }
    // True when the endpoint and the project rates differ (resampling active).
    bool isResampling() const
    {
        const int endpoint = fmtSnapshot().sampleRate;
        const int host     = mHostSampleRate.load(std::memory_order_acquire);
        return host > 0 && endpoint > 0 && host != endpoint;
    }

protected:
    // M3: every converter takes the SNAPSHOT it must use, so the caller cannot
    // accidentally mix two different formats in one operation.
    static void formatToFloat(const WdmFormatSnapshot& fmt, const BYTE* src,
                              float* dst, int frameCount);
    static void floatToFormat(const WdmFormatSnapshot& fmt, const float* src,
                              BYTE* dst, int frameCount);

    // Publish the live format (open / worker threads) and read it (any thread).
    void publishFormat(const WdmFormatSnapshot& fmt);
    WdmFormatSnapshot fmtSnapshot() const;

    void setReason(const char* fmt, ...);

    // WASAPI handles
    IMMDevice*     mDevice;
    IAudioClient*  mClient;
    WAVEFORMATEX*  mMixFormat;
    HANDLE         mEvent;

    // IPC (shared-memory mirror) handles
    HANDLE         mIpcFile;      // OpenFileMapping handle (or one we created)
    bool           mIpcOwned = false;  // build 25: we created it -> never close it
    BYTE*          mIpcBase;      // mapped base (header + mirror)
    VD_SHARED_RING* mIpcShared;   // mapped header
    BYTE*          mIpcMirror;    // mapped mirror ring (after the header)
    LONG64         mIpcReadPos;   // plugin's read cursor into the mirror
    int            mIpcCable;     // cable number 1..4
    bool           mIpcWriterBusy = false; // last open() failed on Local\BaiZeMicWriter_N
    int            mIpcJitterMs;  // read-ahead jitter buffer in ms (starts at 20)
    // H4: the size WE mapped/probed, compared against the header's RingSize and
    // used as the hard upper bound for every mirror access.
    size_t         mIpcMappedBytes = 0;
    ULONG          mIpcRingSize = 0;   // validated power-of-two ring size cached from header
    // H2/M5: the section name this bridge holds a reference on.
    std::wstring   mIpcSectionName;
    HANDLE         mIpcRefFile = nullptr;
    HANDLE         mIpcWriterSem = nullptr;
    bool           mIpcRefHeld = false;
    LONG           mIpcDirection = VD_IPC_DIR_NONE;

    // H2: the last header snapshot the worker validated (also published to mFmt).
    WdmFormatSnapshot mSharedFormat;
    std::atomic<bool> mSharedFormatValid{ false };

    std::atomic<bool> mOpen{ false };
    std::atomic<bool> mReady{ false };   // handshake complete
    WdmMode mMode;
    std::atomic<int> mLatencyMs{ 0 };   // reported UI latency in ms (per mode)

    // M6: set when the worker refused to stop and the bridge was leaked on purpose.
    std::atomic<bool> mLeaked{ false };

    // ---- M3: format snapshot (1.2.33 data-race fix) --------------------------
    // The old seqlock wrapped a NON-atomic WdmFormatSnapshot (mFmt) copied by
    // assignment while the worker published it -- that is still a C++ data race
    // (UB / torn fields).  Every field is now its own std::atomic, written
    // between the odd/even sequence stores.  Publishers are serialised by
    // mFmtWriteMutex (worker threads only, never the audio callback); readers
    // stay lock-free and retry while the sequence is odd or changed.
    std::atomic<unsigned>   mFmtSeq{ 0 };
    std::atomic<int>        mFmtSampleRate{ 0 };
    std::atomic<int>        mFmtChannels{ 0 };
    std::atomic<int>        mFmtBits{ 0 };
    std::atomic<int>        mFmtBlockAlign{ 0 };
    std::atomic<int>        mFmtIsFloat{ 0 };
    std::atomic<int>        mFmtBytesPerFrame{ 0 };
    std::mutex              mFmtWriteMutex;

    // ---- build 12: host-rate adaptation -------------------------------------
    // The endpoint may run at any rate from 44.1 to 192 kHz (driver build 12),
    // which rarely equals the DAW project rate, so both directions resample
    // between the endpoint rate and mHostSampleRate (project) with JUCE's
    // Lagrange interpolator.  mHostSampleRate == 0 means "same as endpoint".
    std::atomic<int> mHostSampleRate{ 0 };
    ULONG   mLastFormatSerial;   // detects an endpoint format change (IPC)
    ULONG   mOddPendingSerial = 0;      // build 37 compat: tracks unchanged odd serial
    ULONGLONG mOddPendingSince = 0;
    std::atomic<int> mFormatChanged{ 0 };   // worker threads re-derive their chunks

    // ---- H7: format-change logging, kept off the audio thread ----------------
    struct FormatLogEntry
    {
        int           rate;
        int           channels;
        int           bits;
        int           isFloat;
        unsigned long serial;
    };
    static constexpr unsigned kFmtLogSlots = 4;
    FormatLogEntry        mFmtLog[kFmtLogSlots];
    std::atomic<unsigned> mFmtLogWrite{ 0 };   // producer: entries published
    std::atomic<unsigned> mFmtLogRead{ 0 };    // consumer: entries consumed

    // ---- H4 rejection reason -------------------------------------------------
    mutable std::mutex mReasonMutex;
    std::string        mReason;

protected:
    // Re-read the format from the IPC mirror header when the driver bumped
    // FormatSerial.  M3 (1.2.9): called by the WORKER threads, not the audio
    // thread; it publishes a new validated snapshot.
    void refreshIpcFormat();

    // Result of probing/validating the shared IPC format header.
    enum class IpcHeaderReadStatus
    {
        NotAttached,
        InProgress,
        Refused,
        Ready
    };

    // Read + validate format fields with P2-12 odd/even seqlock protection AND
    // backward compatibility for driver build 37 (single increment per publish).
    IpcHeaderReadStatus readIpcHeaderSafe(WdmFormatSnapshot& outFmt,
                                          ULONG& outSerial,
                                          bool allowBriefWait);

    // H4: validate the mapped header against our own section size.  Returns
    // false and sets the reason when the header must be refused.  The caller must
    // then NOT start the worker.
    bool validateIpcHeader(WdmFormatSnapshot& out);

    // H4: true when the mapping is bigger than sizeof(header) + a sane ring and
    // the header's RingSize matches what we can actually address.
    bool ipcRingSizeOk(ULONG headerRingSize) const;

    // M5: declare / release the IPC direction in the shared header through the
    // process-wide reference count, so closing one instance can never clear the
    // direction another live instance relies on.  open()/close() paths only.
    void holdIpcMirror(const wchar_t* name, HANDLE file, LONG direction, bool owned);
    void releaseIpcDirection();

    // build 37: put the direction bits back into the header once the driver has
    // attached.  A driver that maps a brand-new section has to initialise the
    // header, and older builds zeroed it -- which silently erased the direction
    // we declared in open().  Re-asserting after the handshake (i.e. after the
    // driver's Magic is visible) is idempotent and costs one locked read/write.
    void reassertIpcDirection();

    // H7: producer side (publish, never blocks) and consumer side (drain +
    // wdmLog).
    void publishFormatLog(int rate, int channels, int bits, bool isFloat, unsigned long serial);
    void drainFormatLog();

    // R-2: release WASAPI COM interfaces on the bridge's own MTA worker thread
    // (before it exits) so teardown/close never needs to create a thread.
    void releaseBridgeComOnWorker();
};

//------------------------------------------------------------------------------
// Capture bridge: virtual-cable Mic -> ring buffer (float32 interleaved)
//------------------------------------------------------------------------------
class WdmCapture : public WdmBridge
{
public:
    WdmCapture();
    ~WdmCapture() override;

    bool open(const wchar_t* deviceName, WdmMode mode, bool loopback = false);
    void close();

    // Pull up to frameCount frames of float32 into out (de-interleaved).
    // O1 (1.2.9): allocation-free -- the scratch buffers are members reserved in
    // prepare() and only ever grow.
    void readFrames(float** out, int frameCount);
    // O1: reserve the per-block scratch so the audio thread never allocates.
    void prepare(int maxFrames);

private:
    static DWORD WINAPI captureThreadProc(LPVOID p);
    void captureThread();
    // H2: run the IPC handshake (what used to be the Sleep() loop in open()).
    // Runs on the worker thread; returns false when the header is refused.
    bool ipcHandshakeOnWorker();

    IAudioCaptureClient* mCapture;
    HANDLE               mThread;
    volatile LONG        mRun;
    WdmRingBuffer        mRing;

    // Resampling endpoint -> project (build 12).  Kept as members so the
    // interpolation state survives across processBlock calls.
    juce::LagrangeInterpolator mResampler[2];
    std::vector<float>        mResampleIn[2];

    // ---- O1: audio-thread scratch (no allocation in readFrames) -------------
    std::vector<float>  mScratchInterleaved;   // ring -> de-interleaved
    std::vector<float*> mScratchPtrs;
    int                 mPrepareFrames = 0;
    std::atomic<int>    mAudioCallCount{ 0 };
    std::atomic<bool>   mPrepareGrowing{ false };
    bool                mWasapiLoopback = false;
    std::atomic<bool>   mWasapiLoopbackIdle{ false };

    // ---- M2: resampler reset + 1..2 ms crossfade ----------------------------
    // The interpolator keeps state across calls by design, so a format/serial
    // change (or a rate switch, or a reopen) left stale history in it -> a click.
    // On every discontinuity we reset() and ramp the first ~2 ms in.
    std::atomic<int>   mFadeSamples{ 0 };
    int                mFadeTotal = 0;
    std::atomic<float> mFadeLast[2];
    // Last-seen format identity (audio thread only): a change triggers the reset.
    unsigned mLastFmtSeq = 0xFFFFFFFFu;
    int      mLastFmtChans = 0;
    bool     mLastResampling = false;
    void armFade(const WdmFormatSnapshot& fmt);
    void applyFade(float** out, int frameCount);
    void resetResamplers();

    // P1-3 (1.2.12): endpoint frames that were pulled out of the ring in the
    // previous block but not consumed by the interpolator.  They are played at
    // the start of the next block instead of being dropped.
    std::vector<float> mCarryIn[2];
    std::atomic<int>   mCarryFrames{ 0 };

    // ---- build 35 (1.2.13): soft underrun -----------------------------------
    // A starved ring read used to be zero-filled, i.e. a hard step into silence
    // (the "two crackles" at the start of a session while the machine was at
    // full CPU load).  The gap now holds the last real frame and ramps down over
    // ~2 ms, and the first real block afterwards is ramped back in by armFade().
    // mUnderruns is what the worker thread watches to grow the jitter buffer.
    std::atomic<unsigned> mUnderruns{ 0 };
    std::atomic<unsigned> mRingDrops{ 0 };   // whole chunks the ring refused
    std::atomic<unsigned> mResyncCount{ 0 }; // IPC water-level resyncs
    std::atomic<int>      mFadeRequest{ 0 }; // worker asks audio thread to armFade
    float                 mLastFrame[2] = { 0.0f, 0.0f };   // audio thread only
    bool                  mInUnderrun = false;              // audio thread only

    // 1.2.17: output sanity.  Studio One (and most VST3 hosts) disable a plug-in
    // that emits NaN/Inf -- "WDM-TO-VST was disabled because it produced invalid
    // data".  One bad sample from a half-initialised interpolator, a stale ring
    // frame or a zero endpoint rate is enough, and from then on the plug-in is
    // gone for the session.  readFrames() therefore zeroes anything non-finite
    // (or larger than +-8, which no real signal reaches) at the very end and
    // counts it here; mBadRate counts the blocks dropped because the published
    // rate was unusable.
    std::atomic<unsigned> mNonFinite{ 0 };
    std::atomic<unsigned> mBadRate{ 0 };
    // build 54: blocks exceeding the preallocated scratch (never resize on the
    // audio thread). Worker thread logs this counter when it changes.
    std::atomic<unsigned> mOversizedBlocks{ 0 };
    // P0-9 / R-5: producer (captureThread) asks the consumer (audio thread) to
    // drop stale ring data up to the recorded write cursor on a format/rate
    // change; discard() itself is consumer-only.
    std::atomic<int>      mRingDiscardRequest{ 0 };
    std::atomic<uint64_t> mRingDiscardTarget{ 0 };

    // P0-3 (1.2.12): the part of close() that may run only after the worker is
    // confirmed dead.  close() returns early (and leaks) when the join times out.
    void teardown();
};

//------------------------------------------------------------------------------
// Render bridge: ring buffer (float32 interleaved) -> virtual-cable Speaker
//------------------------------------------------------------------------------
class WdmRender : public WdmBridge
{
public:
    WdmRender();
    ~WdmRender() override;

    bool open(const wchar_t* deviceName, WdmMode mode);
    void close();

    // Push up to frameCount frames from in (float** de-interleaved).
    // O1 (1.2.9): allocation-free (member scratch).
    void writeFrames(float** in, int frameCount);
    void prepare(int maxFrames);

    // build 55: stop this render worker and release our Mic writer semaphore
    // without destroying the bridge (used when the same processor switches back
    // within the retired-bridge grace window).
    bool stopWorkerAndReleaseWriter();

private:
    static DWORD WINAPI renderThreadProc(LPVOID p);
    void renderThread();
    bool ipcHandshakeOnWorker();
    // build 56: serialises close()/teardown() with stopWorkerAndReleaseWriter()
    // called from the openWorker thread (prevents double CloseHandle/release).
    std::mutex mLifecycleMutex;

    IAudioRenderClient* mRender;
    HANDLE              mThread;
    volatile LONG       mRun;
    WdmRingBuffer       mRing;

    // Resampling project -> endpoint (build 12); state survives across blocks.
    juce::LagrangeInterpolator mResampler[2];

    // ---- O1: audio-thread scratch ------------------------------------------
    std::vector<float>  mScratchBlock;        // de-interleaved -> interleaved
    std::vector<float>  mScratchResampled;    // project -> endpoint
    std::vector<float>  mScratchSrc;          // one channel, zero-padded tail
    std::vector<float>  mScratchTmp;          // one channel, interpolator out
    std::vector<float*> mScratchPtrs;
    int                 mPrepareFrames = 0;
    std::atomic<int>    mAudioCallCount{ 0 };
    std::atomic<bool>   mPrepareGrowing{ false };

    // ---- M2: resampler reset + 1..2 ms crossfade (see the WdmCapture note) --
    std::atomic<int>   mFadeSamples{ 0 };
    int                mFadeTotal = 0;
    std::atomic<float> mFadeLast[2];
    unsigned mLastFmtSeq = 0xFFFFFFFFu;
    int      mLastFmtChans = 0;
    bool     mLastResampling = false;
    void armFade(const WdmFormatSnapshot& fmt);
    void applyFade(float** in, int frameCount);
    void resetResamplers();

    // P1-3 (1.2.12): project frames the previous block produced but the
    // interpolator did not consume (carried instead of replaced by silence).
    std::vector<float> mCarryIn[2];
    std::atomic<int>   mCarryFrames{ 0 };

    // build 35 (1.2.13): blocks the ring refused because the DAW outran the
    // render worker (logged every 10 s).  Purely diagnostic.
    std::atomic<unsigned> mOverruns{ 0 };
    std::atomic<unsigned> mResyncCount{ 0 }; // ring backlog resyncs
    // build 54: oversized audio blocks skipped instead of allocating in
    // writeFrames(); the render worker logs this counter when it changes.
    std::atomic<unsigned> mOversizedBlocks{ 0 };

    // P0-3 (1.2.12): see the WdmCapture note.
    void teardown();
};

#endif // WDM_AUDIO_H_
