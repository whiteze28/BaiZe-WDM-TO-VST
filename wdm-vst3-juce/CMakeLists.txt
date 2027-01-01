cmake_minimum_required(VERSION 3.15)
# 1.2.42: stability/audit fixes (P0/P1/P2):
#   - drainRetired() closes a retired bridge before checking wasLeaked() and parks
#     bridges whose worker did not stop (no UAF), unused mParked removed.
#   - recompute() clamps chunkFrames (then derives chunkBytes) so data/convBuf stay
#     consistent; capture ring discard is consumer-side (SPSC fix); COM objects
#     are released on an MTA thread and CreateThread failure releases clients.
#   - readFrames/writeFrames snapshot hostSampleRate once with >0 validation;
#     writeFrames sanitizes NaN before applyFade; mSpare growth is gated against
#     audio callbacks; jitter growth no longer rewinds mIpcReadPos (no replay).
#   - setMode always notifies the open worker (clears ipcRecheck); render mirror
#     full backs off 8 ms without pinning 1 ms timer resolution; wdmLog locked and
#     path-checked.
# 1.2.41: adaptive Mic jitter cushion handshake (driver build 58) — UI shows
# real adaptive latency (30..60 ms) and driver prefills/rebuilds the Mic ring.
# 1.2.40: raise Play min jitter buffer to 20 ms & add 15 ms Mic prebuffer / 80 ms render backlog limit
#   - IPC worker threads release timeBeginPeriod(1) before their silent 8 ms
#     poll sleep and re-acquire it as soon as audio activity resumes, instead of
#     pinning the process timer tick at 1 ms for the thread's whole lifetime.
# 1.2.38: second-review fixes:
#   - WdmRender lifecycle mutex serialises stopWorkerAndReleaseWriter()/close()
#     (prevents double CloseHandle/ReleaseSemaphore) and marks bridge offline.
#   - openWorker retryGaveUp stops 500 ms reconnect loop after the 30 s budget;
#     health tick only after a bridge was actually ready; WASAPI fallback
#     ipcRecheck wakes every 500 ms to detect a dead fallback immediately.
#   - kReadyGraceMs 2500 covers the driver's capped 1 s open backoff.
# 1.2.37: performance/stability report fixes:
#   - WASAPI worker fatal errors (DEVICE_INVALIDATED / service restart) now
#     clear mOpen/mReady and exit; openWorker health-ticks and reconnects.
#   - COM init is scoped to open()/worker threads (no leaked openWorker count).
#   - prepare() coordinates with audio callbacks; 24x resampler preallocation
#     covers 8 kHz host <-> 192 kHz endpoint.
#   - LookAndFeel no longer mutates JUCE's process-global default.
#   - rapid VST-TO-WDM channel switch quiesces own old writer semaphore;
#     releaseResources() no longer blocks joining workers.
#   - reset-request ack wait no longer times out at 40 ms; render backlog limit
#     tightened to ~40 ms.
# 1.2.36: code-audit report fixes:
#   - WdmRender/WdmCapture handshake refusal now closes the bridge on the worker
#     thread (releasing the Mic writer semaphore + IPC direction/mapping) and
#     VstToWdmProcessor::openWorker() rebuilds a bridge that never becomes ready
#     after the grace period, surfacing reasonText() in the UI.
#   - readFrames()/writeFrames() no longer resize/assign vectors on the audio
#     thread: prepare() preallocates the worst-case buffers, oversized blocks
#     degrade safely and increment an atomic counter logged by the worker.
# 1.2.35: fix VST-TO-WDM channel switching (1 -> 2 -> 1 stayed silent on the
# first return).  retainBridge()'s async drain ran inside the 200 ms grace
# window and never re-armed, so the retired Mic 1 bridge kept the
# Local\BaiZeMicWriter_1 semaphore until the next switch; the new open then
# failed with "Mic 1 already claimed by another VST-TO-WDM writer".  Both
# processors now schedule a delayed re-drain (250 ms, re-arms while pending) and
# the openWorker drains expired retired bridges before opening a new one.
# 1.2.34 (paired with driver build 51, audit #4): explicit session binding.
# Before the driver initialises a fresh mirror section the creating plugin now
# publishes a claim (session id / pid / GetTickCount64) into the zero header via
# an atomic Magic CAS; driver build 51 validates the claim against the
# \Sessions\<n> directory it came from, prefers actively streaming sections then
# the newest valid claim, hands idle cables over to another session after 3 s,
# and stores the owner session in Version>>16.  Old plugins/drivers stay
# compatible (no claim = path-derived session; high Version bits ignored).
# 1.2.33: first-stage audit fixes from 待排查.txt (plugin side only; driver unchanged):
#   #1 mFmt seqlock data race -- format snapshot fields are std::atomic now and
#      publishers are serialised (no non-atomic object copied across threads).
#   #2 processBlock allocation -- removed mSpare.resize() from both audio
#      callbacks; oversized mono blocks degrade safely instead of allocating.
#   #3 IPC single-writer fail-open -- CreateSemaphoreW failure now refuses the
#      VST-TO-WDM writer open with a logged reason instead of continuing unguarded.
# 1.2.9: the remaining code-audit defects, fixed in one pass.  Plugin side only --
# the driver is untouched (build 32, .sys 78168 B / D12C5D2CA8CF7E80...).
#   H2  processBlock no longer takes the bridge mutex (a UI device change or the
#       bridge's own close() could hold it for seconds); the bridge is published
#       through a lock-free std::atomic<WdmBridge*> and open() runs on a worker
#       thread; the IPC "wait for the driver" Sleep(100x50ms) loop is gone.
#   H3  the bridge can no longer be destroyed inside the audio callback (the old
#       bridge is parked and released from the message loop), close() never
#       blocks forever (M6), and CoUninitialize() only runs on the thread that
#       actually counted the CoInitializeEx().
#   H4  the IPC header is validated (Channels 1/2, Bits 16/24/32, BlockAlign ==
#       Channels*Bits/8, RingSize a power of two matching OUR mapping); a header
#       that fails is refused -- no worker, WASAPI fallback in the read
#       direction, a reported reason in the write direction -- plus a second byte
#       clamp before every mirror copy and bad_alloc handling in the workers.
#   M2  the resamplers are reset on every format/rate discontinuity and the first
#       ~2 ms are crossfaded instead of clicking.
#   M3  SampleRate/Channels/Bits/BlockAlign/float are one atomic seqlock snapshot,
#       so the chunk size and the converter can never disagree (heap overwrite).
#   M4  the plugin no longer zeros the driver's WritePos/ReadPos (a unilateral
#       reset made the driver replay a whole ring = one burst of noise followed by
#       silence).  It sets a reset REQUEST bit + bumps FormatSerial instead; the
#       driver must reset the PAIR -- DRIVER-SIDE WORK REQUIRED, see CLAUDE.md.
#   M5  the mirror cache is mutex-protected and the direction bit is reference
#       counted, so closing one instance can not clear another's direction.
#   M6  both worker joins check WaitForSingleObject and leak the bridge instead of
#       destroying it under a live thread.
#   L1  "%s" printing a wchar_t* -> "%ls"; L2 the 32-bit float clamp that was a
#       no-op in binary32 (full scale wrapped to INT_MIN); L3 the ring buffer is
#       strict SPSC again; L4 the converter default branches clear the real frame
#       bytes; L5 timeBeginPeriod is scoped and balanced; L7 the driver-identity
#       log is synchronised and the log file rotates; L8 the min/max macros are
#       inline functions.
#   O1  the audio callbacks no longer allocate (member scratch, reserved in
#       prepareToPlay).
# 1.2.8: code-audit fix package A (plugin side).  H5 -- WdmBridge::close() must not
# close mirror handles that live in the process-wide vdOwnedMirrors() cache (it did,
# which left a stale handle behind and killed that IPC direction for the rest of the
# process, plus double-closed shared handles).  H7 -- refreshIpcFormat() no longer
# calls wdmLog() from the audio thread (file I/O in processBlock caused clicks at a
# format change); the worker threads log it instead.  M1 -- the resampling blocks
# added "+8" frames per call, which drained the capture jitter buffer and over-fed
# the render ring (periodic gaps/crackle); now ceil() + kResampleMargin (=2).
# 1.2.1 (driver build 15): IPC section naming + reference-string parsing fixes -- the
# plugin now finds "Global\BaiZeRingN"/"Global\BaiZeMicN" (the driver used to
# create them one "Global" level too deep, so every IPC connection silently fell
# back to WASAPI / never reached the mic) and compares the KS reference strings
# case-insensitively (waveplayN/wavemicN are registered as "WavePlayN"/"WaveMicN",
# so the cable number used to fall back to guessing digits from the friendly name).
# 1.2.0 (driver build 12): multi-format endpoints -- 44.1/48/88.2/96/176.4/192 kHz
# with 16/24/32-bit PCM or 32-bit float (48 kHz / 24-bit stays the default).  The
# plugin reads the real endpoint format from the IPC mirror header and resamples
# between the endpoint and the project rate when they differ.
project(WdmVstBridge VERSION 1.2.43 LANGUAGES C CXX)

option(WDM_SANITIZE "Enable AddressSanitizer on Debug builds (MSVC)" OFF)
option(WDM_BUILD_TOOLS "Build standalone diag_endpoints CLI tool" OFF)
if(MSVC AND WDM_SANITIZE)
    add_compile_options($<$<CONFIG:Debug>:/fsanitize=address>)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static CRT so the .vst3 is self-contained (no VC++ redistributable needed).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Source files are UTF-8 (Chinese UI strings); MSVC must not treat them as the
# system ANSI codepage or the labels come out garbled.
if(MSVC)
    add_compile_options(/utf-8)
else()
    add_compile_options(-finput-charset=UTF-8)
endif()

# JUCE via vcpkg.  JUCE 8 bundles the VST3 SDK in
# modules/juce_audio_processors/format_types/VST3_SDK, so no external SDK
# path is required for FORMATS VST3.
find_package(JUCE CONFIG REQUIRED)

#-----------------------------------------------------------------------------
# Install the built plug-ins into the BaiZeAudio sub-folder, NOT the VST3 root.
# The JUCE default is <CommonProgramFiles>/VST3, which produced a SECOND copy of
# the same plug-in ID next to the one in VST3\BaiZeAudio\ -- Studio One then saw
# the very same plug-in twice (different versions, one per folder) and reported
# "produced invalid data".  Keep exactly one copy.
#-----------------------------------------------------------------------------
if(DEFINED ENV{CommonProgramW6432})
    set_property(GLOBAL PROPERTY JUCE_VST3_COPY_DIR "$ENV{CommonProgramW6432}/VST3/BaiZeAudio")
else()
    set_property(GLOBAL PROPERTY JUCE_VST3_COPY_DIR "C:/Program Files/Common Files/VST3/BaiZeAudio")
endif()

#-----------------------------------------------------------------------------
# WDM-TO-VST : "播放声音进宿主"
#-----------------------------------------------------------------------------
juce_add_plugin(WDM-TO-VST
    COMPANY_NAME         "BaiZe Audio"
    PLUGIN_MANUFACTURER_CODE Wdmv
    PLUGIN_CODE          W2Vs
    DESCRIPTION          "Play system audio (Virtual Cable A Mic) into the host"
    FORMATS              VST3
    PRODUCT_NAME         "WDM-TO-VST"
    COPY_PLUGIN_AFTER_BUILD TRUE
)

# Make JuceLibraryCode/JuceHeader.h a real build step.  Our sources #include
# <JuceHeader.h>, and JUCE only ever generates it from an explicit
# juce_generate_juce_header() call -- juce_add_plugin() does NOT do it.  Without
# this the build dies with "C1083: cannot open include file: 'JuceHeader.h'" on
# any tree that does not already happen to have the header (e.g. a fresh clone, or
# after build/ was removed).  This wires up the manual workaround documented in
# 项目交接文档.md §4.4 permanently.
juce_generate_juce_header(WDM-TO-VST)

target_sources(WDM-TO-VST PRIVATE
    WdmToVstPlugin.cpp
    WdmToVstProcessor.h
    wdm_audio.cpp
)
target_include_directories(WDM-TO-VST PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(WDM-TO-VST PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS
    # build 35 (1.2.13): the diagnostic log used to print a hard-coded version
    # string that no release ever updated, so it could never identify the binary.
    # Take it from the build instead.
    WDM_PLUGIN_VERSION="${PROJECT_VERSION}")
target_link_libraries(WDM-TO-VST PRIVATE
    juce::juce_audio_plugin_client
    juce::juce_audio_processors
    juce::juce_recommended_config_flags
    setupapi avrt
)

#-----------------------------------------------------------------------------
# VST-TO-WDM : "宿主声音传给录制"
#-----------------------------------------------------------------------------
juce_add_plugin(VST-TO-WDM
    COMPANY_NAME         "BaiZe Audio"
    PLUGIN_MANUFACTURER_CODE Wdmv
    PLUGIN_CODE          V2Wd
    DESCRIPTION          "Send the host audio to Virtual Cable B Speaker for recording"
    FORMATS              VST3
    PRODUCT_NAME         "VST-TO-WDM"
    COPY_PLUGIN_AFTER_BUILD TRUE
)

# See the WDM-TO-VST note above: JuceHeader.h must be generated by the build itself.
juce_generate_juce_header(VST-TO-WDM)

target_sources(VST-TO-WDM PRIVATE
    VstToWdmPlugin.cpp
    VstToWdmProcessor.h
    wdm_audio.cpp
)
target_include_directories(VST-TO-WDM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(VST-TO-WDM PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS
    WDM_PLUGIN_VERSION="${PROJECT_VERSION}")
target_link_libraries(VST-TO-WDM PRIVATE
    juce::juce_audio_plugin_client
    juce::juce_audio_processors
    juce::juce_recommended_config_flags
    setupapi avrt
)

if(MSVC)
    set_source_files_properties(
        wdm_audio.cpp
        WdmToVstPlugin.cpp
        VstToWdmPlugin.cpp
        PROPERTIES COMPILE_OPTIONS "/W4"
    )
endif()

if(WDM_BUILD_TOOLS)
    add_executable(diag_endpoints diag_endpoints.cpp)
    target_compile_definitions(diag_endpoints PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(diag_endpoints PRIVATE ole32 uuid)
endif()
