/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    common.cpp

Abstract:

    Implementation of the AdapterCommon class. 
--*/

#pragma warning (disable : 4127)

#include <ntifs.h>          // must be first for the security/ACL APIs
#include <initguid.h>
#include "definitions.h"
#include "hw.h"
#include "savedata.h"
#include "endpoints.h"
// build 33 (L item): BZ_FRAME_BYTES -- the single definition of "bytes per frame"
// that the format tables in Filters/ and the validation below both use.
#include "bzformats.h"

//-----------------------------------------------------------------------------
// CSaveData statics
//-----------------------------------------------------------------------------

PSAVEWORKER_PARAM       CSaveData::m_pWorkItems = NULL;
PDEVICE_OBJECT          CSaveData::m_pDeviceObject = NULL;
//=============================================================================
// Classes
//=============================================================================

//=============================================================================
// IPC bridge: mirrors the (nonpaged) kernel ring <-> the (pageable) named
// user-mode section at PASSIVE_LEVEL via one system thread.  The audio DPCs
// never touch the section, so no page-fault-at-DISPATCH problem.
//
// The plugin sets Shared->Flags' DIRECTION bits (Flags & VD_IPC_DIR_MASK) to
// VD_IPC_DIR_READ or VD_IPC_DIR_WRITE after mapping the section; bit 31 of the
// same word is the plugin-1.2.9+ RESET REQUEST bit.  All of these constants live
// in loopback.h (one definition shared with the VD_SHARED_RING layout) so the
// direction mask and the request bit can never drift apart.
//=============================================================================

#define VD_IPC_COPY_MS     2      // active bridge cadence in ms
#define VD_IPC_IDLE_MS     50     // idle bridge cadence in ms (saves CPU wakeups)
// Max bytes copied per cycle.  Must comfortably hold one WASAPI render burst
// even at 192 kHz / 32-bit / stereo (1536 B/ms -> 20 ms = 30720 B) so the
// mirror NEVER has to split or stall backlog.  The scratch buffer lives in
// non-paged pool (single shared CAdapterCommon::m_IpcScratch).
#define VD_IPC_MAX_COPY    32768

// Two bridges per cable since build 10: one for the Play ring (mirrored to
// user-mode, read by WDM-TO-VST = loopback) and one for the Mic ring (written by
// VST-TO-WDM = virtual microphone).  See the m_PlayRingN/m_MicRingN comment above.
#define VD_IPC_BRIDGE_COUNT (VIRTUAL_CABLE_COUNT * 2)

// Max characters (including the NUL) of a mirror section name, e.g.
// "\BaseNamedObjects\Global\BaiZeMic4".  build 20: 64 everywhere -- one
// definition so the create/fallback/report paths cannot disagree.
#define VD_IPC_NAME_CHARS   64

//=============================================================================
// Candidate directories for the mirror sections the USER-MODE PLUGIN creates.
//
// D1-10 (2026-10-02): the driver only ever OPENS these objects now (the
// driver-side creation helper VdCreateNamedRingSection was deleted), so this
// table is the single source of truth for both the retry-open path and the name
// reported in IpcStatus.  It is defined here, above VdIpcCreateBridge, so that
// function can report the primary candidate name.
//
// Naming (measured on a real machine with the namespace probe, see loopback.h):
// user mode's "Local\<name>" and a bare "<name>" both land in
// \Sessions\<session>\BaseNamedObjects, and \Sessions\0\BaseNamedObjects does
// not exist at all -- which is why every plausible session is tried in turn and
// the historical \BaseNamedObjects\Global\ is kept as the last fallback.
//=============================================================================
static const PCWSTR kVdIpcOpenDirs[] =
{
    L"\\Sessions\\1\\BaseNamedObjects\\",
    L"\\Sessions\\2\\BaseNamedObjects\\",
    L"\\Sessions\\3\\BaseNamedObjects\\",
    L"\\Sessions\\4\\BaseNamedObjects\\",
    L"\\Sessions\\5\\BaseNamedObjects\\",
    L"\\Sessions\\6\\BaseNamedObjects\\",
    L"\\Sessions\\7\\BaseNamedObjects\\",
    L"\\Sessions\\8\\BaseNamedObjects\\",
    L"\\Sessions\\9\\BaseNamedObjects\\",
    L"\\Sessions\\10\\BaseNamedObjects\\",
    L"\\Sessions\\11\\BaseNamedObjects\\",
    L"\\Sessions\\12\\BaseNamedObjects\\",
    L"\\Sessions\\13\\BaseNamedObjects\\",
    L"\\Sessions\\14\\BaseNamedObjects\\",
    L"\\Sessions\\15\\BaseNamedObjects\\",
    L"\\Sessions\\16\\BaseNamedObjects\\",
    L"\\BaseNamedObjects\\",
    L"\\BaseNamedObjects\\Global\\",
};
#define VD_IPC_OPEN_DIR_COUNT RTL_NUMBER_OF(kVdIpcOpenDirs)
#define VD_IPC_SESSION_DIR_COUNT 16

//=============================================================================
// Capture (Mic) endpoint volume -- build 11
//
// KSPROPERTY_AUDIO_VOLUMELEVEL values arrive in 1/65536 dB (see
// VOLUME_SIGNED_MINIMUM = -96 * 0x10000 in definitions.h).  The capture stream
// applies the gain in its timer DPC, so the conversion has to produce an
// integer Q16 factor (65536 = 0 dB) -- no floating point in the kernel.
//
// The table holds 0..-96 dB in 1 dB steps; the fractional dB is interpolated.
// It lives in the normal (non-paged) driver .data, so the DPC can read it.
//=============================================================================
#define VD_CAPTURE_GAIN_ONE_DB   58417     // 65536 * 10^(-1/20) ~= 58417
#define VD_CAPTURE_GAIN_STEPS    97        // 0 dB .. -96 dB

static LONG    g_CaptureGainQ16[VD_CAPTURE_GAIN_STEPS];

// M5 (build 33): one-time-initialisation state of the table above.
//   0 = cold, 1 = being built by one thread, 2 = published (every entry valid).
// The old code used a plain "static BOOLEAN ready" flag with a test-then-set, so
// two threads (adapter Init and a topology volume SET) could both run the builder
// and -- because nothing ordered the table stores before the flag store -- a
// reader could observe "ready" while the table was still half written and
// interpolate between a filled and an unfilled entry.
static volatile LONG g_CaptureGainState = 0;

// Build the Q16 gain table.  PASSIVE_LEVEL only (adapter Init / KS volume SET).
static VOID VdInitCaptureGainTable()
{
    // Exactly ONE thread builds the table (InterlockedCompareExchange is the
    // claim); everybody else waits for the published state below.
    if (InterlockedCompareExchange(&g_CaptureGainState, 1, 0) == 0)
    {
        LONG g = 65536;                      // 0 dB
        g_CaptureGainQ16[0] = g;
        for (ULONG i = 1; i < VD_CAPTURE_GAIN_STEPS; ++i)
        {
            g = (LONG)(((LONGLONG)g * VD_CAPTURE_GAIN_ONE_DB) / 65536);
            g_CaptureGainQ16[i] = g;
        }

        // Publish last: a reader can only leave the wait loop once every entry
        // above is visible (InterlockedExchange is a full barrier).
        InterlockedExchange(&g_CaptureGainState, 2);
        return;
    }

    // Another thread is building (or already finished).  Never read the table
    // before it is published.  Both call sites are PASSIVE_LEVEL and the build is
    // ~97 integer divisions, so this cannot spin for long.
    while (InterlockedCompareExchange(&g_CaptureGainState, 2, 2) != 2)
    {
        KeStallExecutionProcessor(1);
    }
}

// KS volume value (1/65536 dB) -> Q16 linear gain.
static LONG VdVolumeValueToQ16(_In_ LONG Value)
{
    if (Value >= 0)
    {
        return 65536;                    // 0 dB or louder -> unity
    }

    // Positive distance below 0 dB, in 1/100 dB.
    LONGLONG db100 = -((LONGLONG)Value * 100) / 65536;
    if (db100 >= 9600)
    {
        return 0;                        // -96 dB or quieter -> silence
    }

    const ULONG whole = (ULONG)(db100 / 100);
    const ULONG frac  = (ULONG)(db100 % 100);
    const LONG  g0    = g_CaptureGainQ16[whole];
    const LONG  g1    = g_CaptureGainQ16[whole + 1];
    return g0 + (LONG)(((LONGLONG)(g1 - g0) * frac) / 100);
}


typedef struct _VD_IPC_BRIDGE
{
    PCLoopbackRingBuffer Ring;
    HANDLE               Section;
    PVOID                Map;
    PVD_SHARED_RING      Shared;
    BYTE*                Mirror;
    // D2-3 (2026-10-02): the 16 KB copy scratch is now ONE buffer shared by every
    // bridge (CAdapterCommon::m_IpcScratch) instead of 16 KB per bridge, i.e.
    // 16 KB non-paged instead of 128 KB.  Only VdIpcCopy() touches it, and that
    // only from the single IPC system thread, so sharing needs no extra lock.
    BYTE*                Scratch;      // non-paged; NOT owned by the bridge
    ULONGLONG            LastRingPos;
    ULONG                LastDir;      // last direction seen (for resync)
    PCWSTR               NamePrefix;   // leaf prefix, e.g. L"BaiZeRing" (for retry-open)
    ULONG                CableIndex;   // 1..4
    ULONG                LastOpenDir;  // D2-2: candidate index (1-based) that worked last
    ULONG                ZombieStrikes;// consecutive dead-section polls while attached
    // build 57 (OPT-1): traffic hint for the pre-scan (avoids a ring spinlock
    // per cycle) and one-shot idle-Mic ring reset latch.
    BOOLEAN              LastReadCopied;
    BOOLEAN              MicIdleResetDone;
    // build 51 (audit #4): explicit session binding / ownership metadata.
    ULONG                OwnerSession; // 1..16, 0 = legacy/global namespace
    ULONG                OwnerPid;     // plugin process id from claim (0 unknown)
    ULONGLONG            ClaimTick;    // plugin claim timestamp in ms (0 unknown)
    ULONGLONG            LastActiveMs; // last time dir was READ/WRITE (ms since boot)
    // build 55: per-bridge open retry backoff + idle-handoff probe throttle.
    ULONG                OpenBackoffMs;
    ULONGLONG            NextOpenAttemptMs;
    ULONGLONG            NextIdleProbeMs;
    // build 51 (audit #6): per-bridge copy telemetry (IPC thread only).
    ULONGLONG            StatCopyCount;
    ULONGLONG            StatCopySumHns;
    ULONGLONG            StatCopyMaxHns;
} VD_IPC_BRIDGE;

///////////////////////////////////////////////////////////////////////////////
// CAdapterCommon
//   
class CAdapterCommon : 
    public IAdapterCommon,
    public IAdapterPowerManagement,
    public CUnknown    
{
    private:
        PSERVICEGROUP           m_pServiceGroupWave;
        PDEVICE_OBJECT          m_pDeviceObject;
        PDEVICE_OBJECT          m_pPhysicalDeviceObject;
        WDFDEVICE               m_WdfDevice;            // Wdf device. 
        DEVICE_POWER_STATE      m_PowerState;  

        PCVirtualAudioDriverHW   m_pHW;                  // Virtual Simple Audio Sample HW object
        PPORTCLSETWHELPER       m_pPortClsEtwHelper;

        static LONG             m_AdapterInstances;     // # of adapter objects.

        DWORD                   m_dwIdleRequests;

        //
        // Per-cable kernel rings.  Since build 10 (v1.1.0) each cable owns TWO
        // INDEPENDENT rings, so the render (Play N) and capture (Mic N)
        // endpoints never share a buffer:
        //   * m_PlayRingN : written by the Play N render stream; mirrored to
        //                   user-mode (BaiZeRingN) so WDM-TO-VST can read what
        //                   is playing -- this is the loopback/loopback source.
        //   * m_MicRingN  : written ONLY by the IPC bridge from VST-TO-WDM;
        //                   read by the Mic N capture stream = virtual microphone.
        // The four cables stay fully isolated from each other.
        //
        CLoopbackRingBuffer     m_PlayRing1;
        CLoopbackRingBuffer     m_PlayRing2;
        CLoopbackRingBuffer     m_PlayRing3;
        CLoopbackRingBuffer     m_PlayRing4;

        CLoopbackRingBuffer     m_MicRing1;
        CLoopbackRingBuffer     m_MicRing2;
        CLoopbackRingBuffer     m_MicRing3;
        CLoopbackRingBuffer     m_MicRing4;

        //
        // IPC bridges (named-section mirror of each ring) + the copy thread.
        // m_Ipc[0 .. VIRTUAL_CABLE_COUNT-1]        -> Play rings (BaiZeRingN)
        // m_Ipc[VIRTUAL_CABLE_COUNT .. COUNT*2-1]  -> Mic rings  (BaiZeMicN)
        //
        VD_IPC_BRIDGE           m_Ipc[VD_IPC_BRIDGE_COUNT];
        KEVENT                  m_IpcStop;
        HANDLE                  m_IpcThread;
        // build 52: high-resolution one-shot timer used to wake the IPC thread at
        // true 2 ms / 8 ms cadence (Win10 2004+ quantizes KeWaitForSingleObject
        // relative timeouts to the 15.6 ms system tick).
        // build 53: the callback context is a dedicated non-paged KEVENT outside
        // CAdapterCommon so a timer callback can never touch freed adapter memory.
        PEX_TIMER               m_IpcTimer;
        PKEVENT                 m_IpcTick;

        // D2-3 (2026-10-02): ONE non-paged 16 KB copy scratch for all eight
        // bridges (was 8 x 16 KB = 128 KB of permanently resident non-paged pool).
        // Allocated in Init(), freed in the destructor, and only ever touched by
        // the single IPC system thread inside VdIpcCopy().
        BYTE*                   m_IpcScratch;

        //
        // Per-endpoint negotiated format, cached by SetEndpointFormat so it can be
        // re-published once the bridges exist (build 17: the bridges are created
        // from the IPC system thread, which can happen AFTER a stream has already
        // opened and published its format).
        //
        // Indexed exactly like m_Ipc: [0..3] Play 1..4, [4..7] Mic 1..4.
        // Layout per entry: 0 = SampleRate, 1 = Channels, 2 = BitsPerSample,
        //                   3 = BlockAlign, 4 = SubFormat
        //
        volatile ULONG          m_EpFormat[VD_IPC_BRIDGE_COUNT][5];
        volatile LONG           m_EpFormatValid[VD_IPC_BRIDGE_COUNT];

        // D2-5 + D1-12 (2026-10-02): ONE dirty BITMAP for all eight endpoints
        // instead of eight independent flags.  Bit i == "bridge i's cached format
        // has not been published yet".  Producers OR their bit in (InterlockedOr,
        // so concurrent opens cannot lose each other's update); the bridge thread
        // takes the whole word away with a single InterlockedExchange and
        // publishes every bridge that was set.  This is both the race fix and one
        // atomic RMW per cycle instead of eight.
        volatile LONG           m_EpFormatDirtyMask;
        KSPIN_LOCK              m_EpFormatLock;

        //
        // Capture (Mic) endpoint volume/mute (build 11; per-cable since build 44).
        // Written from the topology miniport's property SET at PASSIVE_LEVEL,
        // read by each Mic capture stream's timer DPC at DISPATCH_LEVEL -- both
        // arrays are plain non-paged memory (the whole CAdapterCommon object is
        // allocated from non-paged pool).
        //
        volatile LONG           m_CaptureGainQ16[VIRTUAL_CABLE_COUNT][2]; // Q16, 65536 = 0 dB
        volatile LONG           m_CaptureMute[VIRTUAL_CABLE_COUNT][2];    // per channel; 0 = unmuted
        // P1-1.5: per-endpoint mixer store (indexed by eDeviceType, topology node,
        // channel) so changing one endpoint's volume/mute never overwrites the
        // readback of the other seven endpoints.
        volatile LONG           m_MixerVolume[eMaxDeviceType][MAX_TOPOLOGY_NODES][2];
        volatile LONG           m_MixerMute[eMaxDeviceType][MAX_TOPOLOGY_NODES][2];
        // build 55: count of capture streams currently in KSSTATE_RUN per Mic
        // cable (see AddMicCaptureRef / IsMicCaptureActive).
        volatile LONG           m_MicCaptureCount[VIRTUAL_CABLE_COUNT];
        ULONG                   m_ActiveSessionMask;                      // bits 0..15 => Sessions 1..16 present

        friend VOID VdIpcThreadProc(PVOID Context);

        // Create the 8 named mirror sections (Init context: needs the elevated
        // token's SeCreateGlobalPrivilege) and map them (IPC system thread:
        // NtCurrentProcess() is the System process there, so the view is a
        // kernel address that is valid in every context).
        VOID                    InitIpcBridges(void);
        VOID                    MapIpcBridges(void);

        //
        // build 19: per-bridge outcome, published to the registry as
        // Parameters\IpcStatus so user mode (the-IPC-diagnostic) can see EXACTLY which step
        // failed and with which NTSTATUS, instead of guessing why sections are
        // missing.
        //
        LONG                    m_IpcCreateStatus[VD_IPC_BRIDGE_COUNT];
        LONG                    m_IpcMapStatus[VD_IPC_BRIDGE_COUNT];
        WCHAR                   m_IpcName[VD_IPC_BRIDGE_COUNT][VD_IPC_NAME_CHARS];
        VOID                    PublishIpcStatusToRegistry(void);

        //
        // build 33 (IpcStatus self-report): the report used to be written ONCE, at
        // start-up, so the value user mode reads (the-IPC-diagnostic.bat) could be
        // minutes/hours out of date -- it misled a real debugging session.  The
        // bridge thread now re-publishes it whenever the reported state actually
        // changes; these two fields hold the last published state so the check
        // itself stays cheap (no registry write per cycle).
        //
        BOOLEAN                 m_IpcStatusPublished;
        LONG                    m_IpcStatusFingerprint;
        LONG                    ComputeIpcStatusFingerprint(void);
        VOID                    PublishIpcStatusIfChanged(void);

        // build 51 (audit #6): IPC wake / copy / ring-error telemetry.  Written
        // ONLY by the IPC system thread (no interlocking needed), published as
        // Parameters\IpcStats every ~10 s for diagnostics.
        ULONGLONG               m_IpcStatWakeTotal;
        ULONGLONG               m_IpcStatActiveWakes;
        ULONGLONG               m_IpcStatIntervalSumHns;
        ULONGLONG               m_IpcStatIntervalMaxHns;
        ULONGLONG               m_IpcStatHist[14];
        ULONGLONG               m_IpcStatCopyCount;
        ULONGLONG               m_IpcStatCopySumHns;
        ULONGLONG               m_IpcStatCopyMaxHns;
        ULONGLONG               m_IpcStatLastPublishMs;
        // build 52: high-resolution timer diagnostics (published in IpcStats).
        ULONG                   m_IpcTimerWakes;
        ULONG                   m_IpcTimerTimeouts;
        VOID                    PublishIpcStatsToRegistry(void);

        // Write one endpoint's cached format into its bridge's mirror header and
        // bump FormatSerial (seqlock style for the plugin).
        VOID                    PublishEndpointFormat(_In_ ULONG BridgeIndex);

    public:
        //=====================================================================
        // Default CUnknown
        DECLARE_STD_UNKNOWN();
        DEFINE_STD_CONSTRUCTOR(CAdapterCommon);
        ~CAdapterCommon();

        //=====================================================================
        // Default IAdapterPowerManagement
        IMP_IAdapterPowerManagement;

        //=====================================================================
        // IAdapterCommon methods      

        STDMETHODIMP_(NTSTATUS) Init
        (   
            _In_  PDEVICE_OBJECT  DeviceObject
        );

        // Capture (Mic) endpoint volume/mute -- build 11 / build 44 per-cable.
        STDMETHODIMP_(void)     SetCaptureVolume
        (
            _In_  eDeviceType     DeviceType,
            _In_  ULONG           Channel,
            _In_  LONG            VolumeValue
        );

        STDMETHODIMP_(void)     SetCaptureMute
        (
            _In_  eDeviceType     DeviceType,
            _In_  ULONG           Channel,
            _In_  BOOL            Mute
        );

        STDMETHODIMP_(volatile LONG *)  GetCaptureGainPtr(_In_ eDeviceType DeviceType);
        STDMETHODIMP_(volatile LONG *)  GetCaptureMutePtr(_In_ eDeviceType DeviceType);
        STDMETHODIMP_(VOID)             AddMicCaptureRef(_In_ eDeviceType DeviceType, _In_ LONG Delta);
        STDMETHODIMP_(BOOLEAN)          IsMicCaptureActive(_In_ ULONG CableIndex);

        // Publish the endpoint stream's negotiated format (build 12).
        STDMETHODIMP_(void)     SetEndpointFormat
        (
            _In_  eDeviceType     DeviceType,
            _In_  ULONG           SampleRate,
            _In_  ULONG           Channels,
            _In_  ULONG           BitsPerSample,
            _In_  ULONG           BlockAlign,
            _In_  ULONG           SubFormat
        );

        STDMETHODIMP_(PDEVICE_OBJECT)   GetDeviceObject(void);
        
        STDMETHODIMP_(PDEVICE_OBJECT)   GetPhysicalDeviceObject(void);
        
        STDMETHODIMP_(WDFDEVICE)        GetWdfDevice(void);

        STDMETHODIMP_(void)     SetWaveServiceGroup
        (   
            _In_  PSERVICEGROUP   ServiceGroup
        );

        STDMETHODIMP_(BOOL)     bDevSpecificRead();

        STDMETHODIMP_(void)     bDevSpecificWrite
        (
            _In_  BOOL            bDevSpecific
        );
        STDMETHODIMP_(INT)      iDevSpecificRead();

        STDMETHODIMP_(void)     iDevSpecificWrite
        (
            _In_  INT             iDevSpecific
        );
        STDMETHODIMP_(UINT)     uiDevSpecificRead();

        STDMETHODIMP_(void)     uiDevSpecificWrite
        (
            _In_  UINT            uiDevSpecific
        );

        STDMETHODIMP_(BOOL)     MixerMuteRead
        (
            _In_  eDeviceType     DeviceType,
            _In_  ULONG           Index,
            _In_  ULONG           Channel
        );

        STDMETHODIMP_(void)     MixerMuteWrite
        (
            _In_  eDeviceType     DeviceType,
            _In_  ULONG           Index,
            _In_  ULONG           Channel,
            _In_  BOOL            Value
        );

        STDMETHODIMP_(ULONG)    MixerMuxRead(void);

        STDMETHODIMP_(void)     MixerMuxWrite
        (
            _In_  ULONG           Index
        );

        STDMETHODIMP_(void)     MixerReset(void);

        STDMETHODIMP_(LONG)     MixerVolumeRead
        ( 
            _In_  eDeviceType     DeviceType,
            _In_  ULONG           Index,
            _In_  ULONG           Channel
        );

        STDMETHODIMP_(void)     MixerVolumeWrite
        ( 
            _In_  eDeviceType     DeviceType,
            _In_  ULONG           Index,
            _In_  ULONG           Channel,
            _In_  LONG            Value 
        );

        STDMETHODIMP_(LONG)     MixerPeakMeterRead
        ( 
            _In_  ULONG           Index,
            _In_  ULONG           Channel
        );

        STDMETHODIMP_(NTSTATUS) WriteEtwEvent 
        ( 
            _In_ EPcMiniportEngineEvent    miniportEventType,
            _In_ ULONGLONG      ullData1,
            _In_ ULONGLONG      ullData2,
            _In_ ULONGLONG      ullData3,
            _In_ ULONGLONG      ullData4
        );

        STDMETHODIMP_(VOID)     SetEtwHelper
        (
            PPORTCLSETWHELPER _pPortClsEtwHelper
        );

        STDMETHODIMP_(PCLoopbackRingBuffer) GetLoopbackBuffer
        (
            _In_ eDeviceType DeviceType
        );

        STDMETHODIMP_(NTSTATUS) InstallSubdevice
        ( 
            _In_opt_        PIRP                                        Irp,
            _In_            PWSTR                                       Name,
            _In_opt_        PWSTR                                       TemplateName,
            _In_            REFGUID                                     PortClassId,
            _In_            REFGUID                                     MiniportClassId,
            _In_opt_        PFNCREATEMINIPORT                           MiniportCreate,
            _In_            ULONG                                       cPropertyCount,
            _In_reads_opt_(cPropertyCount) const VIRTUALAUDIODRIVER_DEVPROPERTY   * pProperties,
            _In_opt_        PVOID                                       DeviceContext,
            _In_            PENDPOINT_MINIPAIR                          MiniportPair,
            _In_opt_        PRESOURCELIST                               ResourceList,
            _In_            REFGUID                                     PortInterfaceId,
            _Out_opt_       PUNKNOWN                                  * OutPortInterface,
            _Out_opt_       PUNKNOWN                                  * OutPortUnknown,
            _Out_opt_       PUNKNOWN                                  * OutMiniportUnknown
        );
        
        STDMETHODIMP_(NTSTATUS) UnregisterSubdevice
        (
            _In_opt_ PUNKNOWN               UnknownPort
        );
        
        STDMETHODIMP_(NTSTATUS) ConnectTopologies
        (
            _In_ PUNKNOWN                   UnknownTopology,
            _In_ PUNKNOWN                   UnknownWave,
            _In_ PHYSICALCONNECTIONTABLE*   PhysicalConnections,
            _In_ ULONG                      PhysicalConnectionCount
        );
        
        STDMETHODIMP_(NTSTATUS) DisconnectTopologies
        (
            _In_ PUNKNOWN                   UnknownTopology,
            _In_ PUNKNOWN                   UnknownWave,
            _In_ PHYSICALCONNECTIONTABLE*   PhysicalConnections,
            _In_ ULONG                      PhysicalConnectionCount
        );
        
        STDMETHODIMP_(NTSTATUS) InstallEndpointFilters
        (
            _In_opt_    PIRP                Irp, 
            _In_        PENDPOINT_MINIPAIR  MiniportPair,
            _In_opt_    PVOID               DeviceContext,
            _Out_opt_   PUNKNOWN *          UnknownTopology,
            _Out_opt_   PUNKNOWN *          UnknownWave,
            _Out_opt_   PUNKNOWN *          UnknownMiniportTopology,
            _Out_opt_   PUNKNOWN *          UnknownMiniportWave
        );
        
        STDMETHODIMP_(NTSTATUS) RemoveEndpointFilters
        (
            _In_        PENDPOINT_MINIPAIR  MiniportPair,
            _In_opt_    PUNKNOWN            UnknownTopology,
            _In_opt_    PUNKNOWN            UnknownWave
        );

        STDMETHODIMP_(NTSTATUS) GetFilters
        (
            _In_        PENDPOINT_MINIPAIR  MiniportPair,
            _Out_opt_   PUNKNOWN            *UnknownTopologyPort,
            _Out_opt_   PUNKNOWN            *UnknownTopologyMiniport,
            _Out_opt_   PUNKNOWN            *UnknownWavePort,
            _Out_opt_   PUNKNOWN            *UnknownWaveMiniport
        );

        STDMETHODIMP_(NTSTATUS) SetIdlePowerManagement
        (
            _In_        PENDPOINT_MINIPAIR  MiniportPair,
            _In_        BOOL                bEnabled
        );

        STDMETHODIMP_(VOID) Cleanup();

        //=====================================================================
        // friends
        friend NTSTATUS         NewAdapterCommon
        ( 
            _Out_       PUNKNOWN *              Unknown,
            _In_        REFCLSID,
            _In_opt_    PUNKNOWN                UnknownOuter,
            _In_        POOL_FLAGS              PoolFlags
        );

    private:

    LIST_ENTRY m_SubdeviceCache;

    // M9 (build 33): m_SubdeviceCache is walked by the non-paged power path
    // (PowerChangeState / QueryPowerChangeState) AND mutated by the
    // Install/Remove/Empty paths (PAGE segment) -- previously with no lock at all.
    // A remote NDIS-style "power IRP arrives while an endpoint is being torn down"
    // was enough to dereference a record that RemoveCachedSubdevice had just
    // deleted.  Every walk / insert / removal now holds this spin lock; the lock
    // is only ever held around non-paged work (see the note in each user).
    KSPIN_LOCK m_SubdeviceCacheLock;

    NTSTATUS GetCachedSubdevice
    (
        _In_ PWSTR Name,
        _Out_opt_ PUNKNOWN *OutUnknownPort,
        _Out_opt_ PUNKNOWN *OutUnknownMiniport
    );

    NTSTATUS CacheSubdevice
    (
        _In_ PWSTR Name,
        _In_ PUNKNOWN UnknownPort,
        _In_ PUNKNOWN UnknownMiniport
    );
    
    NTSTATUS RemoveCachedSubdevice
    (
        _In_ PWSTR Name
    );

    VOID EmptySubdeviceCache();

    NTSTATUS CreateAudioInterfaceWithProperties
    (
        _In_ PCWSTR                                                 ReferenceString,
        _In_opt_ PCWSTR                                             TemplateReferenceString,
        _In_ ULONG                                                  cPropertyCount,
        _In_reads_opt_(cPropertyCount) const VIRTUALAUDIODRIVER_DEVPROPERTY        *pProperties,
        _Out_ _At_(AudioSymbolicLinkName->Buffer, __drv_allocatesMem(Mem)) PUNICODE_STRING AudioSymbolicLinkName
    );

    NTSTATUS MigrateDeviceInterfaceTemplateParameters
    (
        _In_ PUNICODE_STRING    SymbolicLinkName,
        _In_opt_ PCWSTR         TemplateReferenceString
    );
};

typedef struct _MINIPAIR_UNKNOWN
{
    LIST_ENTRY              ListEntry;
    WCHAR                   Name[MAX_PATH];
    PUNKNOWN                PortInterface;
    PUNKNOWN                MiniportInterface;
    PADAPTERPOWERMANAGEMENT PowerInterface;
} MINIPAIR_UNKNOWN;

#define MAX_DEVICE_REG_KEY_LENGTH 0x100

//
// Used to implement the singleton pattern.
//
LONG  CAdapterCommon::m_AdapterInstances = 0;



//-----------------------------------------------------------------------------
// Functions
//-----------------------------------------------------------------------------

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS VirtualAudioDriverIoSetDeviceInterfacePropertyDataMultiple
(
    _In_ PUNICODE_STRING                                        SymbolicLinkName,
    _In_ ULONG                                                  cPropertyCount,
    _In_reads_opt_(cPropertyCount) const VIRTUALAUDIODRIVER_DEVPROPERTY        *pProperties
)
{
    NTSTATUS ntStatus;

    PAGED_CODE();

    if (pProperties)
    {
        for (ULONG i = 0; i < cPropertyCount; i++)
        {
            ntStatus = IoSetDeviceInterfacePropertyData(
                SymbolicLinkName,
                pProperties[i].PropertyKey,
                LOCALE_NEUTRAL,
                PLUGPLAY_PROPERTY_PERSISTENT,
                pProperties[i].Type,
                pProperties[i].BufferSize,
                pProperties[i].Buffer);

            if (!NT_SUCCESS(ntStatus))
            {
                return ntStatus;
            }
        }
    }

    return STATUS_SUCCESS;
}


//=============================================================================
// D1-10 (2026-10-02): VdCreateNamedRingSection() was DELETED here.
//
// It ran on every boot from CAdapterCommon::InitIpcBridges() and created eight
// named sections with an "Everyone (S-1-1-0): SECTION_MAP_READ |
// SECTION_MAP_WRITE" DACL -- so every local process (including a non-elevated
// one in the same session) could open a writable mapping of the kernel ring
// header.  That directly contradicts the contract this driver moved to in
// build 24 ("the user-mode plugin creates the object, the driver opens it") and
// it widened the attack surface for no benefit.  The driver now never creates a
// section; it only OPENS one (VdIpcOpenExisting) on the IPC system thread.
//
// Verified before deleting: VdCreateNamedRingSection had exactly ONE caller
// (VdIpcCreateBridge), which is reworked below; nothing else in the tree
// referenced it and IpcStatus / the-IPC-diagnostic.bat only consume Section/Shared handles
// and the name strings, never the creation helper.
//=============================================================================


//=============================================================================
// D1-1 (2026-10-02): SECTION SIZE VALIDATION -- the local-privilege-escalation
// primitive this driver used to have.
//
// The contract is "the plugin creates the section, the driver opens it", so the
// SIZE of the section is attacker-controlled: any process in the same session
// (no elevation required) can create a 4 KB object under the very same name.
// The old code then called
//
//     SIZE_T viewSize = 0;
//     ZwMapViewOfSection(..., &viewSize, ...)      // 0 == "map the whole thing"
//
// which maps whatever size the object happens to have, and afterwards used the
// driver's OWN assumed 512 KB ring to index it:
//
//     mask  = Shared->RingSize - 1;                // driver-supplied 0x7FFFF
//     first = min(bytes, Shared->RingSize - mOff);
//     RtlCopyMemory(Mirror + mOff, ...);
//
// With a 4 KB section that is a straight out-of-bounds kernel read AND write
// past the mapping -> arbitrary kernel memory corruption from a non-admin
// process.  Two independent checks now stand in the way:
//
//   1. ZwMapViewOfSection is asked for EXACTLY sizeof(VD_SHARED_RING) +
//      ring->RingSize() bytes, not 0.  If the object is smaller, the call fails
//      with STATUS_INVALID_VIEW_SIZE and the bridge is simply not established.
//      This alone makes every later index provably in bounds, because the view
//      can never be smaller than the window the driver indexes into.
//   2. ZwQuerySection(SectionBasicInformation) re-reads the object's real
//      MaximumSize and requires it to cover our window as well, so a section
//      that is LARGER than we asked for is also rejected instead of being
//      silently accepted (defence in depth; it also catches a lying view size).
//
// SECTION_BASIC_INFORMATION is stable ABI but is not declared by the WDK's
// ntddk.h/ntifs.h/wdm.h, so it is declared here -- do NOT delete this check
// because "the type is missing": that regression already happened once.
//=============================================================================
typedef enum _VD_SECTION_INFORMATION_CLASS
{
    VdSectionBasicInformation = 0,
    VdSectionImageInformation = 1
} VD_SECTION_INFORMATION_CLASS;

typedef struct _VD_SECTION_BASIC_INFORMATION
{
    LARGE_INTEGER BaseAddress;      // PVOID in the original ABI
    LARGE_INTEGER AllocationAttributes;
    LARGE_INTEGER MaximumSize;      // real size of the section object, in bytes
} VD_SECTION_BASIC_INFORMATION, *PVD_SECTION_BASIC_INFORMATION;

// Not exported by any WDK header -> declare it.  Same shape as the Zw* section
// routines wdm.h does declare (ZwOpenSection / ZwMapViewOfSection).
extern "C"
NTSYSAPI
NTSTATUS
NTAPI
ZwQuerySection(
    _In_  HANDLE                        SectionHandle,
    _In_  VD_SECTION_INFORMATION_CLASS  SectionInformationClass,
    _Out_writes_bytes_(SectionInformationLength) PVOID SectionInformation,
    _In_  SIZE_T                        SectionInformationLength,
    _Out_opt_ PSIZE_T                   ReturnLength
    );

// Real (kernel-reported) size of the section object, or 0 if it cannot be read.
static
ULONGLONG
VdQuerySectionMaximumSize(
    _In_ HANDLE Section
    )
{
    VD_SECTION_BASIC_INFORMATION info;
    RtlZeroMemory(&info, sizeof(info));

    SIZE_T returned = 0;
    const NTSTATUS status = ZwQuerySection(Section,
                                           VdSectionBasicInformation,
                                           &info,
                                           sizeof(info),
                                           &returned);
    if (!NT_SUCCESS(status) || returned < sizeof(info))
    {
        DPF(D_ERROR, ("VdQuerySectionMaximumSize: 0x%x (returned %Iu)", status, returned));
        return 0;
    }
    if (info.MaximumSize.QuadPart <= 0)
    {
        return 0;
    }
#ifndef SEC_FILE
#define SEC_FILE     0x00800000UL
#endif
#ifndef SEC_IMAGE
#define SEC_IMAGE    0x01000000UL
#endif
#ifndef SEC_RESERVE
#define SEC_RESERVE  0x04000000UL
#endif
#ifndef SEC_COMMIT
#define SEC_COMMIT   0x08000000UL
#endif
    // P0-1: only accept a pagefile-backed, fully committed section.  A
    // SEC_RESERVE section (uncommitted pages), an image section or a file
    // mapping can raise STATUS_IN_PAGE_ERROR / access violations in the system
    // thread when dereferenced directly (BSOD 0x7E).  Reject them here before
    // VdMapSectionIntoSystemProcess maps the view.
    const ULONG attrs = (ULONG)info.AllocationAttributes.QuadPart;
    if ((attrs & SEC_COMMIT) == 0 ||
        (attrs & (SEC_IMAGE | SEC_FILE | SEC_RESERVE)) != 0)
    {
        DPF(D_ERROR, ("VdQuerySectionMaximumSize: refusing section attrs=0x%lx", attrs));
        return 0;
    }
    return (ULONGLONG)info.MaximumSize.QuadPart;
}

//=============================================================================
// Map a ring section.
//
// build 20 fix -- the real story (proved by the driver's own IpcStatus report:
// create=0x0 x8, map=0xC0000141 x8 == STATUS_INVALID_ADDRESS, which was OUR OWN
// rejection):
//
//   * ZwMapViewOfSection maps into the *user* address space of the target
//     process.  The original code mapped from CAdapterCommon::Init(), i.e. in
//     whatever process triggered the PnP start (devcon.exe during installation);
//     that view died with the process and writing through it later bugchecked
//     0x3B.
//   * build 17/19 tried to force a *kernel* address (ZwOpenProcess, then a hard
//     "base must be >= 0xFFFF800000000000" check) -- but a section view is NEVER
//     a kernel address, so every bridge was rejected (STATUS_INVALID_ADDRESS)
//     and IPC disappeared completely.
//
// The correct rule is context, not address range: the view is created in the
// SYSTEM process (this helper is called from the IPC system thread), and ONLY
// that thread -- which always runs in the System process -- ever dereferences
// it.  Every access site (VdIpcCopy, PublishEndpointFormat) therefore verifies
// PsGetCurrentProcess() == PsInitialSystemProcess first, which turns the old
// "stale view" crash class into a no-op instead of a bugcheck.
//
// D1-1 (2026-10-02): ViewSize is no longer 0.  It is the exact window the
// driver is going to index into, so a plugin-created section that is too small
// cannot be mapped at all.
//=============================================================================
static
NTSTATUS
VdMapSectionIntoSystemProcess(
    _In_  HANDLE  Section,
    _In_  SIZE_T  RequiredSize,
    _Out_ PVOID*  Base
)
{
    *Base = NULL;

    // Only from the IPC system thread: the mapping belongs to that process.
    if (PsGetCurrentProcess() != PsInitialSystemProcess)
    {
        DPF(D_ERROR, ("VdMapSectionIntoSystemProcess: not running in the System process"));
        return STATUS_INVALID_PARAMETER;
    }

    if (RequiredSize < sizeof(VD_SHARED_RING))
    {
        return STATUS_INVALID_PARAMETER;
    }

    PVOID base = NULL;

    // D1-1: explicit size -- never 0 ("map whatever the attacker chose").
    SIZE_T viewSize = RequiredSize;
    NTSTATUS status = ZwMapViewOfSection(Section, NtCurrentProcess(), &base, 0, 0,
                                         NULL, &viewSize, ViewUnmap, 0,
                                         PAGE_READWRITE);
    if (!NT_SUCCESS(status))
    {
        // A section smaller than the requested window lands here as
        // STATUS_INVALID_VIEW_SIZE -- exactly the case we want to refuse.
        DPF(D_ERROR, ("VdMapSectionIntoSystemProcess: map %Iu bytes failed 0x%x",
                      RequiredSize, status));
        return status;
    }
    if (base == NULL)
    {
        return STATUS_INVALID_ADDRESS;
    }

    // The kernel reports how much it actually mapped: it must cover everything
    // we are about to index (>=, because a larger mapping is harmless).
    if (viewSize < RequiredSize)
    {
        DPF(D_ERROR, ("VdMapSectionIntoSystemProcess: view %Iu < required %Iu",
                      viewSize, RequiredSize));
        ZwUnmapViewOfSection(NtCurrentProcess(), base);
        return STATUS_INVALID_VIEW_SIZE;
    }

    *Base = base;
    return STATUS_SUCCESS;
}

// Undo the mapping; also runs on the bridge thread (System process context).
static
VOID
VdUnmapSectionFromSystemProcess(
    _In_ PVOID Base
)
{
    if (Base != NULL)
    {
        ZwUnmapViewOfSection(NtCurrentProcess(), Base);
    }
}

// P0-1 forward declarations: SEH-protected shared-mapping helpers (defined
// below in the non-paged code segment next to VdIpcCopy).
static BOOLEAN VdIpcTryCopy(_Out_writes_bytes_(Len) PVOID Dst, _In_reads_bytes_(Len) const VOID* Src, _In_ SIZE_T Len);
static BOOLEAN VdIpcTryReadUlong(_In_ const volatile ULONG* Src, _Out_ ULONG* Dst);
static BOOLEAN VdIpcTryReadLong64(_In_ const volatile LONGLONG* Src, _Out_ LONGLONG* Dst);

//=============================================================================
// Prepare one bridge: bind it to its kernel ring and allocate the copy scratch.
//
// D1-10 (2026-10-02): this used to CREATE the named section here (via the now
// deleted VdCreateNamedRingSection).  It does not any more -- the section is
// created by the user-mode plugin and merely OPENED by VdIpcOpenExisting() on
// the IPC system thread (VdIpcMapBridge).  What remains is the per-bridge state
// the open/map/copy path needs.
//=============================================================================
NTSTATUS
VdIpcCreateBridge(
    _Inout_ VD_IPC_BRIDGE* b,
    _In_ PCLoopbackRingBuffer ring,
    _In_ ULONG cableIndex,
    _In_ PCWSTR namePrefix,
    _Out_writes_(VD_IPC_NAME_CHARS) PWSTR usedName,
    _In_ BYTE* sharedScratch          // D2-3: shared, caller-owned, non-paged
)
{
    RtlZeroMemory(b, sizeof(*b));
    b->Ring = ring;
    b->NamePrefix = namePrefix;
    b->CableIndex = cableIndex;
    if (usedName != NULL)
    {
        usedName[0] = L'\0';
    }

    // D2-3 (2026-10-02): the scratch is NOT allocated per bridge any more -- it
    // is one buffer owned by the adapter and shared by every bridge, because only
    // the single IPC system thread ever runs VdIpcCopy().  It must still be
    // NON_PAGED: the copies happen at PASSIVE_LEVEL but the buffer is handed to
    // ReadRange()/Write(), which raise to DISPATCH_LEVEL via the ring spinlock,
    // and touching paged memory at DISPATCH page-faults ->
    // DRIVER_IRQL_NOT_LESS_OR_EQUAL.
    b->Scratch = sharedScratch;
    if (b->Scratch == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    // Report the primary candidate name.  Naming (measured, see loopback.h and
    // VdIpcOpenExisting): user mode's "Local\<name>" / "<name>" land in
    // \Sessions\<session>\BaseNamedObjects, which is where the plugin creates
    // the object; \BaseNamedObjects\Global\ is the historical fallback.
    if (usedName != NULL)
    {
        RtlStringCchPrintfW(usedName, VD_IPC_NAME_CHARS, L"%s%s%lu",
                            kVdIpcOpenDirs[0], namePrefix, cableIndex);
    }

    DPF(D_TERSE, ("VdIpcCreateBridge: bridge bound to ring %p (cable %lu, prefix %ls)",
                  ring, cableIndex, namePrefix));
    return STATUS_SUCCESS;
}

//=============================================================================
// OPEN an existing mirror section -- the one the user-mode plugin created.
//
// Why this exists (build 24): with the device started by the PnP manager at
// boot, the driver's context cannot reach \BaseNamedObjects at all (its
// ZwCreateSection returns STATUS_OBJECT_PATH_NOT_FOUND for every spelling,
// while the very same call SUCCEEDED when the installer started the device).
// User mode has no such problem, so the contract is: whoever can, creates --
// the plugin creates "Local\BaiZeRingN" (= \Sessions\<n>\BaseNamedObjects\...)
// and the driver opens it here, trying every plausible location.  Runs on the
// IPC thread (PASSIVE), never from a DPC.
//
// D1-10 (2026-10-02): this is now the ONLY way a bridge obtains a section --
// the driver-side creation path is gone.
//
// NOTE: the candidate-directory table (kVdIpcOpenDirs) and its
// VD_IPC_OPEN_DIR_COUNT live near the top of this file, because
// VdIpcCreateBridge also reports the primary candidate name.
//=============================================================================
static ULONG
VdProbeActiveSessionMask(void)
{
    ULONG mask = 0;
    WCHAR dirPath[48];
    for (ULONG s = 1; s <= VD_IPC_SESSION_DIR_COUNT; ++s)
    {
        RtlStringCchPrintfW(dirPath, RTL_NUMBER_OF(dirPath), L"\\Sessions\\%lu\\BaseNamedObjects", s);
        UNICODE_STRING nm;
        RtlInitUnicodeString(&nm, dirPath);
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, &nm, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        HANDLE hDir = NULL;
        if (NT_SUCCESS(ZwOpenDirectoryObject(&hDir, DIRECTORY_QUERY, &oa)))
        {
            mask |= (1u << (s - 1));
            ZwClose(hDir);
        }
    }
    return mask;
}

//=============================================================================
// build 51 (audit #4): explicit session binding.
//
// Candidates are inspected (header-only mapping) and scored:
//   400  VD_SHARED_MAGIC header with direction READ/WRITE (active stream)
//   300  fresh VD_SHARED_CLAIM_MAGIC claim (newest ClaimTick wins)
//   100  VD_SHARED_MAGIC header with direction NONE (idle plugin)
//    50  fresh / foreign header (plugin just created it, claim not ready yet)
// The claimed session MUST equal the \Sessions\<n>\BaseNamedObjects directory it
// was found in (mismatch is rejected).  For a VD_SHARED_MAGIC header the owner
// session is read from Version>>16 (this build) or the directory (legacy
// Version==2 headers).  wantActiveOnly is used by the idle-owner handoff probe:
// only an actively streaming section or a fresh claim can take the cable over.
//=============================================================================
#define VD_IPC_CAND_FRESH      50
#define VD_IPC_CAND_IDLE       100
#define VD_IPC_CAND_CLAIM      300
#define VD_IPC_CAND_ACTIVE     400

static
NTSTATUS
VdIpcSelectSection(
    _In_  const VD_IPC_BRIDGE* b,
    _In_  ULONG activeSessionMask,
    _In_  ULONG skipDirIndex,
    _In_  BOOLEAN wantActiveOnly,
    _Out_ HANDLE* outSection,
    _Out_ ULONG* outDirIndex,
    _Out_ ULONG* outOwnerSession,
    _Out_ ULONG* outOwnerPid,
    _Out_ ULONGLONG* outClaimTick
)
{
    if (b == NULL || b->NamePrefix == NULL || outSection == NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }
    *outSection = NULL;
    *outDirIndex = 0;
    *outOwnerSession = 0;
    *outOwnerPid = 0;
    *outClaimTick = 0;

    // build 54: a cross-session candidate must be large enough for the caller's
    // FULL ring window (header + ring), not just the header.  A tiny/forged
    // section from another session used to win selection and then fail in
    // VdIpcMapBridge, kicking out a healthy attached plugin.
    const ULONG ringSize = (b->Ring != NULL) ? b->Ring->RingSize() : 0;
    const ULONGLONG requiredMaxSize =
        (ULONGLONG)sizeof(VD_SHARED_RING) + (ULONGLONG)ringSize;

    const ULONG lastDir = (b->LastOpenDir > 0 && b->LastOpenDir <= VD_IPC_OPEN_DIR_COUNT)
                              ? (b->LastOpenDir - 1) : MAXULONG;
    ULONG bestScore = 0;
    ULONG bestDir = MAXULONG;
    ULONG bestKind = 0;      // 1 = initialized header, 2 = claim
    ULONGLONG bestTick = 0;

    for (ULONG i = 0; i < VD_IPC_OPEN_DIR_COUNT; ++i)
    {
        if (i == skipDirIndex)
        {
            continue;
        }
        if (i < VD_IPC_SESSION_DIR_COUNT && (activeSessionMask & (1u << i)) == 0)
        {
            continue;
        }

        const ULONG candSession = (i < VD_IPC_SESSION_DIR_COUNT) ? (i + 1) : 0;
        wchar_t full[VD_IPC_NAME_CHARS];
        RtlStringCchPrintfW(full, VD_IPC_NAME_CHARS, L"%s%s%lu",
                            kVdIpcOpenDirs[i], b->NamePrefix, b->CableIndex);

        UNICODE_STRING nm;
        RtlInitUnicodeString(&nm, full);
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, &nm, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

        HANDLE h = NULL;
        if (!NT_SUCCESS(ZwOpenSection(&h, SECTION_MAP_READ | SECTION_MAP_WRITE, &oa)))
        {
            continue;
        }

        const ULONGLONG maxSize = VdQuerySectionMaximumSize(h);
        PVOID base = NULL;
        if (maxSize < requiredMaxSize ||
            !NT_SUCCESS(VdMapSectionIntoSystemProcess(h, sizeof(VD_SHARED_RING), &base)))
        {
            ZwClose(h);
            continue;
        }

        const VD_SHARED_RING* hdr = (const VD_SHARED_RING*)base;
        ULONG magic = 0, version = 0, subFormat = 0, flags = 0;
        if (!VdIpcTryReadUlong(&hdr->Magic, &magic) ||
            !VdIpcTryReadUlong(&hdr->Version, &version) ||
            !VdIpcTryReadUlong(&hdr->SubFormat, &subFormat) ||
            !VdIpcTryReadUlong(&hdr->Flags, &flags))
        {
            VdUnmapSectionFromSystemProcess(base);
            ZwClose(h);
            continue;
        }

        ULONG kind = 0;
        ULONG ownerSession = 0;
        ULONG ownerPid = 0;
        ULONGLONG claimTick = 0;
        ULONG score = 0;
        BOOLEAN valid = TRUE;

        if (magic == VD_SHARED_CLAIM_MAGIC)
        {
            if (subFormat != VD_SHARED_CLAIM_READY)
            {
                valid = FALSE;      // plugin still writing the claim; retry
            }
            else
            {
                // Fields are written BEFORE SubFormat=READY (InterlockedExchange
                // is a full barrier) -- order our reads after observing READY.
                KeMemoryBarrier();
                ULONG sessionField = 0, pidField = 0;
                LONGLONG claimTicks = 0;
                if (!VdIpcTryReadUlong(&hdr->SampleRate, &sessionField) ||
                    !VdIpcTryReadUlong(&hdr->Channels, &pidField) ||
                    !VdIpcTryReadLong64(&hdr->WritePos, &claimTicks))
                {
                    VdUnmapSectionFromSystemProcess(base);
                    ZwClose(h);
                    continue;
                }
                if (sessionField == 0 || sessionField > VD_IPC_SESSION_DIR_COUNT ||
                    pidField == 0 || claimTicks <= 0 ||
                    (candSession != 0 && sessionField != candSession))
                {
                    valid = FALSE;  // invalid / cross-session claim -> reject
                }
                else
                {
                    kind = 2;
                    ownerSession = sessionField;
                    ownerPid = pidField;
                    claimTick = (ULONGLONG)claimTicks;
                    score = VD_IPC_CAND_CLAIM;
                }
            }
        }
        else if (magic == VD_SHARED_INIT_MAGIC)
        {
            valid = FALSE;          // driver mid-init
        }
        else if (magic == VD_SHARED_MAGIC)
        {
            const ULONG verBase = version & 0xFFFFUL;
            const ULONG verSession = VD_SHARED_VERSION_SESSION(version);
            if (verBase < VD_SHARED_VERSION_BASE ||
                (verSession != 0 && candSession != 0 && verSession != candSession))
            {
                valid = FALSE;
            }
            else
            {
                kind = 1;
                ownerSession = (verSession != 0) ? verSession : candSession;
                const ULONG dir = flags & VD_IPC_DIR_MASK;
                score = (dir == VD_IPC_DIR_READ || dir == VD_IPC_DIR_WRITE)
                            ? VD_IPC_CAND_ACTIVE : VD_IPC_CAND_IDLE;
            }
        }
        else
        {
            // Magic==0: fresh section (an older plugin may never claim) or an
            // unknown header the map path will overwrite.  Lowest priority.
            kind = 3;
            ownerSession = candSession;
            score = VD_IPC_CAND_FRESH;
        }

        VdUnmapSectionFromSystemProcess(base);

        if (!valid ||
            (wantActiveOnly && !(score == VD_IPC_CAND_ACTIVE || score == VD_IPC_CAND_CLAIM)))
        {
            ZwClose(h);
            continue;
        }

        BOOLEAN take = FALSE;
        if (*outSection == NULL)
        {
            take = TRUE;
        }
        else if (score != bestScore)
        {
            take = (score > bestScore);
        }
        else if (kind == 2 && bestKind == 2)
        {
            if (claimTick != bestTick)
            {
                take = (claimTick > bestTick);
            }
            else
            {
                take = (i < bestDir);
            }
        }
        else
        {
            const BOOLEAN isLast = (i == lastDir);
            const BOOLEAN bestIsLast = (bestDir == lastDir);
            if (isLast != bestIsLast)
            {
                take = isLast;
            }
            else
            {
                take = (i < bestDir);
            }
        }

        if (take)
        {
            if (*outSection != NULL)
            {
                ZwClose(*outSection);
            }
            *outSection = h;
            *outDirIndex = i;
            *outOwnerSession = ownerSession;
            *outOwnerPid = ownerPid;
            *outClaimTick = claimTick;
            bestScore = score;
            bestDir = i;
            bestKind = kind;
            bestTick = claimTick;
        }
        else
        {
            ZwClose(h);
        }
    }

    return (*outSection != NULL) ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS
VdIpcOpenExisting(
    _Inout_ VD_IPC_BRIDGE* b,
    _In_    ULONG activeSessionMask
)
{
    if (b == NULL || b->NamePrefix == NULL || b->Section != NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    // build 51 (audit #4): scan all active session directories, validate claims
    // and pick the active/newest owner instead of blindly taking the first hit.
    HANDLE section = NULL;
    ULONG dirIndex = 0;
    ULONG ownerSession = 0;
    ULONG ownerPid = 0;
    ULONGLONG claimTick = 0;

    NTSTATUS status = VdIpcSelectSection(b, activeSessionMask, MAXULONG, FALSE,
                                         &section, &dirIndex, &ownerSession,
                                         &ownerPid, &claimTick);
    if (!NT_SUCCESS(status) || section == NULL)
    {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    b->Section = section;
    b->LastOpenDir = dirIndex + 1;
    b->OwnerSession = ownerSession;
    b->OwnerPid = ownerPid;
    b->ClaimTick = claimTick;
    b->LastActiveMs = (ULONGLONG)(KeQueryInterruptTime() / 10000ULL);

    DPF(D_TERSE, ("VdIpcOpenExisting: dir %lu opened (session %lu, pid %lu, tick %I64u)",
                  dirIndex, ownerSession, ownerPid, claimTick));
    return STATUS_SUCCESS;
}
//=============================================================================
// Open + validate + map one bridge's mirror section.  MUST run on the IPC system
// thread: there NtCurrentProcess() is the System process, so the view is a
// kernel address that is valid in every context.  Mapping needs no privilege of
// its own (unlike creating the named object).
//
// D1-1/D1-2/D1-5 (2026-10-02): this is now a fail-closed function.
//   * the section is opened by name (the plugin owns creation),
//   * its real size is re-checked with ZwQuerySection,
//   * the mapping is requested with an EXPLICIT size,
//   * every header field the copy loop relies on is validated against the
//     driver's own values before a single byte is moved,
//   * the driver -- not whoever happened to touch the object first -- resets
//     WritePos/ReadPos,
//   * and on ANY failure the handle is dropped (Section = NULL) so the next
//     retry tick can pick up a freshly created, well-formed object instead of
//     leaving this bridge permanently dead.
//=============================================================================
static
VOID
VdIpcDropSection(
    _Inout_ VD_IPC_BRIDGE* b
    )
{
    if (b->Map != NULL)
    {
        VdUnmapSectionFromSystemProcess(b->Map);
        b->Map = NULL;
    }
    b->Shared = NULL;
    b->Mirror = NULL;
    b->LastRingPos = 0;
    b->LastDir = 0;
    b->ZombieStrikes = 0;
    // build 51 (audit #4): clear ownership metadata so IpcStatus ses= reflects
    // only currently bound bridges (diagnostics, also drives fingerprint).
    b->OwnerSession = 0;
    b->OwnerPid = 0;
    b->ClaimTick = 0;
    if (b->Section != NULL)
    {
        ZwClose(b->Section);
        b->Section = NULL;
    }
}

NTSTATUS
VdIpcMapBridge(
    _Inout_ VD_IPC_BRIDGE* b,
    _In_    ULONG activeSessionMask = 0xFFFFFFFFu
)
{
    // D1-5: the retry condition is Shared == NULL, NOT Section == NULL.
    // Requiring Section == NULL meant that a single failed map left Section
    // non-NULL forever, so the bridge never retried -- it was dead for the rest
    // of the boot.  Every failure path below drops the handle (VdIpcDropSection)
    // so "no usable mapping" always implies "Section == NULL" and the open is
    // retried on the next tick.
    if (b == NULL || b->Ring == NULL || b->Shared != NULL)
    {
        return STATUS_INVALID_PARAMETER;
    }

    // The plugin owns creation (see VdIpcOpenExisting).
    if (b->Section == NULL)
    {
        NTSTATUS openStatus = VdIpcOpenExisting(b, activeSessionMask);
        if (!NT_SUCCESS(openStatus))
        {
            return openStatus;
        }
    }

    // The driver's ring is a power of two (CLoopbackRingBuffer::Initialize
    // enforces that) -- if it is not, the mask arithmetic below is meaningless.
    const ULONG ringSize = b->Ring->RingSize();
    if (ringSize == 0 || (ringSize & (ringSize - 1)) != 0)
    {
        DPF(D_ERROR, ("VdIpcMapBridge: bad driver ring size 0x%lx", ringSize));
        VdIpcDropSection(b);
        return STATUS_INVALID_PARAMETER;
    }

    // The window we are going to index into: header + the whole ring.
    const ULONGLONG required64 = (ULONGLONG)sizeof(VD_SHARED_RING) + (ULONGLONG)ringSize;
    if (required64 > (ULONGLONG)MAXULONG_PTR)
    {
        VdIpcDropSection(b);
        return STATUS_INVALID_PARAMETER;
    }
    const SIZE_T required = (SIZE_T)required64;

    // ---- D1-1 layer 2: ask the object how big it really is ----------------
    const ULONGLONG maxSize = VdQuerySectionMaximumSize(b->Section);
    if (maxSize == 0 || maxSize < required64)
    {
        DPF(D_ERROR, ("VdIpcMapBridge: section too small (0x%I64x < 0x%I64x) -- refusing",
                      maxSize, required64));
        VdIpcDropSection(b);
        return STATUS_INVALID_VIEW_SIZE;
    }

    // ---- D1-1 layer 1: map EXACTLY our window (never ViewSize = 0) --------
    PVOID base = NULL;
    NTSTATUS status = VdMapSectionIntoSystemProcess(b->Section, required, &base);
    if (!NT_SUCCESS(status))
    {
        VdIpcDropSection(b);
        return status;
    }

    b->Map = base;
    b->Shared = (PVD_SHARED_RING)base;
    b->Mirror = (BYTE*)base + sizeof(VD_SHARED_RING);

    // build 30 note: reading the magic used to be a raw unaligned ULONG load of
    // attacker-influenced shared memory.  Copy it into a local instead.
    ULONG magic = 0;
    if (!VdIpcTryReadUlong(&b->Shared->Magic, &magic))
    {
        VdIpcDropSection(b);
        return STATUS_INVALID_ADDRESS;
    }

    if (magic != VD_SHARED_MAGIC)
    {
        // build 51 (audit #4): take exclusive ownership of a non-initialized
        // header with an atomic CAS BEFORE touching any field.  This makes the
        // plugin's claim CAS (0 -> CLAIM) and our fresh-header initialisation
        // mutually exclusive: either the plugin wins and we retry once its claim
        // is READY, or we win and the plugin's CAS fails so it never writes into
        // our header.
        if (magic == VD_SHARED_CLAIM_MAGIC)
        {
            ULONG sub = 0;
            if (!VdIpcTryReadUlong(&b->Shared->SubFormat, &sub))
            {
                VdIpcDropSection(b);
                return STATUS_INVALID_ADDRESS;
            }
            if (sub != VD_SHARED_CLAIM_READY ||
                InterlockedCompareExchange((volatile LONG*)&b->Shared->Magic,
                                           (LONG)VD_SHARED_INIT_MAGIC,
                                           (LONG)VD_SHARED_CLAIM_MAGIC) != (LONG)VD_SHARED_CLAIM_MAGIC)
            {
                VdIpcDropSection(b);
                return STATUS_RETRY;
            }
        }
        else if (magic == VD_SHARED_INIT_MAGIC)
        {
            VdIpcDropSection(b);
            return STATUS_RETRY;
        }
        else
        {
            if (InterlockedCompareExchange((volatile LONG*)&b->Shared->Magic,
                                           (LONG)VD_SHARED_INIT_MAGIC,
                                           (LONG)magic) != (LONG)magic)
            {
                VdIpcDropSection(b);
                return STATUS_RETRY;
            }
        }

        // Fresh object (Magic == VD_SHARED_INIT_MAGIC): we own the header now,
        // lay down a clean one.
        //
        // build 37 (silent after a device switch in the plugin): the plugin
        // declares its direction (Flags & VD_IPC_DIR_MASK) the moment it maps
        // the section -- on a plugin-created object that happens BEFORE this
        // first mapping, i.e. while Magic is still 0.  RtlZeroMemory() used to
        // wipe that declaration, so every later copy cycle below saw dir == 0
        // and moved nothing; the ring stayed silent until the plugin closed and
        // reopened the section ("switch the device a second time").
        //
        // build 53 (handshake-race hardening): do NOT zero the Flags word at all.
        // holdIpcMirror() may CAS the direction bits concurrently with this first
        // init; zeroing and restoring a previously-read copy could lose a write
        // that lands between the read and the zero.  Zero every other byte, then
        // sanitize Flags in place with an atomic CAS loop (keeping only a valid
        // READ/WRITE direction and dropping request/invalid bits) so a concurrent
        // plugin direction write is never overwritten.
        const SIZE_T flagsOffset = FIELD_OFFSET(VD_SHARED_RING, Flags);
        const SIZE_T flagsEnd = flagsOffset + sizeof(ULONG);
        if (required > flagsEnd)
        {
            if (flagsOffset > 0)
            {
                RtlZeroMemory(base, flagsOffset);
            }
            RtlZeroMemory((PBYTE)base + flagsEnd, required - flagsEnd);
        }
        else
        {
            RtlZeroMemory(base, required);
        }

        // build 51 (audit #4): encode the owning session in the high 16 bits of
        // Version (low 16 bits stay 2).  The old plugin accepts any Version>=2.
        b->Shared->Version       = VD_SHARED_VERSION_MAKE(b->OwnerSession);
        b->Shared->SampleRate    = 48000;
        b->Shared->Channels      = 2;
        b->Shared->BitsPerSample = 24;
        b->Shared->BlockAlign    = 6;
        b->Shared->SubFormat     = VD_SUBFORMAT_PCM;
        b->Shared->RingSize      = ringSize;

        // build 53: sanitize the preserved Flags word with a rebounding CAS.
        {
            volatile LONG* pFlags = (volatile LONG*)&b->Shared->Flags;
            for (;;)
            {
                const LONG cur = *pFlags;
                const ULONG dir = (ULONG)cur & VD_IPC_DIR_MASK;
                const LONG clean = (LONG)((dir == VD_IPC_DIR_READ || dir == VD_IPC_DIR_WRITE)
                                             ? dir : VD_IPC_DIR_NONE);
                if (InterlockedCompareExchange(pFlags, clean, cur) == cur)
                {
                    break;
                }
            }
        }

        b->LastRingPos           = 0;

        // Publish Magic LAST (with a full barrier): plugins only trust a header
        // whose fields are already initialised.
        KeMemoryBarrier();
        InterlockedExchange((volatile LONG*)&b->Shared->Magic, (LONG)VD_SHARED_MAGIC);
    }

    // ---- D1-2: force every field the copy loop depends on ----------------
    // The copy loop computes mask = RingSize - 1 and indexes Mirror + (pos &
    // mask), so a hostile RingSize / BlockAlign / Channels / Bits combination is
    // a memory-safety problem, not a cosmetic one.  The driver therefore does
    // not "trust and repair": it overwrites the layout fields with its own
    // values and only validates what a user-mode producer legitimately sets.
    b->Shared->Version  = VD_SHARED_VERSION_MAKE(b->OwnerSession);
    b->Shared->RingSize = ringSize;

    const ULONG channels = b->Shared->Channels;
    const ULONG bits     = b->Shared->BitsPerSample;
    const ULONG align    = b->Shared->BlockAlign;

    const BOOLEAN channelsOk = (channels == 1 || channels == 2);
    const BOOLEAN bitsOk     = (bits == 16 || bits == 24 || bits == 32);
    const BOOLEAN alignOk    = channelsOk && bitsOk &&
                               (bits % 8 == 0) &&
                               (align == BZ_FRAME_BYTES(channels, bits));

    if (!channelsOk || !bitsOk || !alignOk)
    {
        DPF(D_ERROR, ("VdIpcMapBridge: bad header ch=%lu bits=%lu align=%lu -- refusing",
                      channels, bits, align));
        VdIpcDropSection(b);
        return STATUS_INVALID_PARAMETER;
    }

    // D1-3: the DRIVER owns the start position.  The old code only reset these
    // when it wrote a brand-new header, so a leftover WritePos/ReadPos from
    // whoever owned the object before was used as-is -- an arbitrary start
    // offset for the very first copy.  This is a first-initialisation path
    // (Shared was NULL), so resetting is safe: no live plugin is mid-stream on
    // this mapping yet.
    InterlockedExchange64(&b->Shared->WritePos, 0);
    InterlockedExchange64(&b->Shared->ReadPos, 0);

    b->LastRingPos = 0;
    // build 51: idle-owner switch clock starts at mapping time.
    b->LastActiveMs = (ULONGLONG)(KeQueryInterruptTime() / 10000ULL);

    // build 11 (Q16 gain) + build 20 note: b->LastDir deliberately stays 0 so
    // the first copy cycle resyncs the streams.
    b->OpenBackoffMs      = 0;
    b->NextOpenAttemptMs  = 0;
    b->NextIdleProbeMs    = 0;
    return STATUS_SUCCESS;
}

VOID
VdIpcCleanupBridge(
    _Inout_ VD_IPC_BRIDGE* b
)
{
    VdIpcDropSection(b);
    // D2-3: Scratch is owned by CAdapterCommon (shared), NOT freed here.
    b->Scratch = NULL;
    b->LastRingPos = 0;
}

// One copy cycle for a bridge.  Runs at PASSIVE_LEVEL (the bridge thread).
//
// IMPORTANT: every copy amount is rounded DOWN to a whole 24-bit stereo frame
// (6 bytes).  The original 2048-byte cap used arbitrary sizes, so a single
// WASAPI burst (10 ms = 2880 bytes > 2048) dropped the backlog AND left the
// mirror stream byte-misaligned (2048 % 6 == 2) -- the plugin then decoded
// shifted 24-bit frames as harsh noise ("crackle") even with a jitter buffer.
// Whole-frame copies with NO backlog drop keep the mirror frame-aligned and
// lossless.
//=============================================================================
// D1-4 (2026-10-02): position helpers.
//
// Absolute positions are 64-bit counters; the mirror index is a 32-bit value
// masked with RingSize-1.  Every place that turns a position into an offset must
// guarantee off < ringSize BEFORE computing "ringSize - off", otherwise a
// hostile/absent RingSize (0 -> mask 0xFFFFFFFF, ringSize - off underflowing)
// produces "Mirror + 0xFFFFFFF0"-style writes.
//=============================================================================

// 64-bit ring size the copy loop can safely mask against, or 0 if unusable.
// Requires the bridge to be mapped, because VdIpcMapBridge is what forces
// Shared->RingSize to the driver's own value and rejects a bad one.
#pragma code_seg()

// P0-1: shared-mapping accesses run inside SEH so a paged-out / invalid page in
// a user-created section can never fault the system thread (BSOD 0x7E).  These
// helpers must stay plain POD (no object unwinding) so __try is legal in WDK C++.
static
BOOLEAN
VdIpcTryCopy(
    _Out_writes_bytes_(Len) PVOID       Dst,
    _In_reads_bytes_(Len)   const VOID* Src,
    _In_                    SIZE_T      Len
    )
{
    __try
    {
        RtlCopyMemory(Dst, Src, Len);
        return TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return FALSE;
    }
}

static
BOOLEAN
VdIpcTryReadUlong(
    _In_  const volatile ULONG* Src,
    _Out_ ULONG*                Dst
    )
{
    __try
    {
        *Dst = *Src;
        return TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return FALSE;
    }
}

static
BOOLEAN
VdIpcTryReadLong64(
    _In_  const volatile LONGLONG* Src,
    _Out_ LONGLONG*                Dst
    )
{
    __try
    {
        *Dst = *Src;
        return TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return FALSE;
    }
}

static
ULONGLONG
VdIpcValidRingSize(
    _In_ const VD_IPC_BRIDGE* b
    )
{
    if (b->Ring == NULL || b->Shared == NULL)
    {
        return 0;
    }

    // P0-2: use the kernel-owned ring size, never the user-writable shared
    // header field (it can be changed concurrently between check and copy).
    // VdIpcMapBridge already overwrites Shared->RingSize with this same value.
    const ULONGLONG size = (ULONGLONG)b->Ring->RingSize();

    // power of two and non-zero
    if (size == 0 || (size & (size - 1)) != 0)
    {
        return 0;
    }
    return size;
}

// Clamp an absolute position into [0, ringSize) using 64-bit (unsigned)
// comparisons so a stale or hostile value can never underflow the later
// "ringSize - off" subtraction.
static
ULONGLONG
VdIpcClampOffset64(
    _In_ ULONGLONG Pos,
    _In_ ULONGLONG RingSize
    )
{
    if (RingSize == 0)
    {
        return 0;
    }
    if (Pos >= RingSize)
    {
        return Pos & (RingSize - 1);
    }
    return Pos;
}

// Volatile-free 64-bit read of a shared header position.
//
// build 32 REGRESSION FIX: build 31 read these through a 32-BIT window
// ((ULONG)v).  That is bit-identical to the old code only while the counters are
// below 4 GiB; the mirror counters are absolute and grow forever, so after
// ~4 GiB (~4 h of 24-bit/48 kHz stereo) the truncated WritePos falls below the
// truncated ReadPos, "wp > rp" becomes false and -- in the WRITE direction --
// the bridge simply stops draining the mirror (virtual mic goes silent) until
// another 4 GiB have been written.  The counters are 8-byte aligned and written
// with InterlockedExchange*, so the full-width read is the correct one.
static
LONGLONG
VdIpcPos64(
    _In_ const volatile LONGLONG* p
    )
{
    LONGLONG v = 0;
    // R-4: SEH-protected read (returns 0 on a faulting shared page).
    if (!VdIpcTryReadLong64(p, &v))
    {
        return 0;
    }
    return v;
}

static
ULONG
VdIpcReadFlags(
    _In_ const VD_IPC_BRIDGE* b
    )
{
    ULONG flags = 0;
    if (b == NULL || b->Shared == NULL)
    {
        return 0;
    }
    if (!VdIpcTryReadUlong(&b->Shared->Flags, &flags))
    {
        return 0;
    }
    return flags;
}

static
VOID
VdIpcCopyImpl(
    _Inout_ VD_IPC_BRIDGE* b,
    _In_    BOOLEAN        micCaptureActive
)
{
    if (b == NULL || b->Shared == NULL || b->Ring == NULL || b->Scratch == NULL)
    {
        return;
    }

    // build 20: the mirror view lives in the SYSTEM process's address space, so
    // it may only be touched from the System process -- which is exactly where
    // this thread runs.  Checking it here turns the old "stale view from a dead
    // user process" bugcheck into a no-op.
    if (PsGetCurrentProcess() != PsInitialSystemProcess)
    {
        return;
    }

    // build 33 (M4): read the word ONCE, then split it.  Bit 31 is the plugin's
    // "reset the pair" request and MUST NOT be mistaken for a direction -- every
    // direction comparison in this function now goes through VD_IPC_DIR_MASK.
    const ULONG rawFlags = b->Shared->Flags;
    const ULONG dir      = rawFlags & VD_IPC_DIR_MASK;
    const BOOLEAN resetRequested = (rawFlags & VD_IPC_FLAG_RESET_REQUEST) != 0;

    // reset request protocol, plugin 1.2.9+ (M4):
    // only ever touch the MIRROR counters of the shared header -- never the
    // driver's own absolute ring counters (see the build 32 regression note
    // below: clamping/resetting LastRingPos into the mirror's [0, RingSize)
    // space is what produced the "whole ring of new data" burst).
    //
    // build 54: acknowledge the reset (clear RESET_REQUEST) only AFTER the
    // cursors/ring have been reset and a full barrier has been issued.  The
    // plugin waits for this bit to become 0 before reading/writing again; if we
    // cleared it first, it could act on the old WritePos between the clear and
    // the InterlockedExchange64 below.

    // Direction changed (0->READ/WRITE, READ<->WRITE, ...): RESYNC the streams.
    // Without this, a plugin connecting MID-playback made the mirror replay the
    // ring's entire backlog (the bridge started at LastRingPos=0 and copied at
    // 8MB/s) -- a ~1-2s fast-forward of old audio that sounds like crackle.
    // After the resync the mirror carries ONLY live audio from the moment of
    // connection.
    if (dir != b->LastDir)
    {
        b->LastDir = dir;
        b->LastReadCopied = FALSE;
        if (dir == VD_IPC_DIR_READ)
        {
            b->LastRingPos = b->Ring->WritePosition();   // drop pre-existing backlog
            InterlockedExchange64(&b->Shared->WritePos, 0);
        }
        else if (dir == VD_IPC_DIR_WRITE)
        {
            b->Ring->Reset();                            // drop stale ring audio
            b->MicIdleResetDone = FALSE;
            InterlockedExchange64(&b->Shared->WritePos, 0);
            InterlockedExchange64(&b->Shared->ReadPos, 0);
        }
        if (resetRequested)
        {
            KeMemoryBarrier();
            InterlockedAnd((volatile LONG*)&b->Shared->Flags,
                           (LONG)(~VD_IPC_FLAG_RESET_REQUEST));
        }
        return;   // skip this cycle; the fresh copy starts next cycle
    }

    // The direction is unchanged, so this is a pure reset request (plugin 1.2.9+
    // raised bit 31, typically right after the endpoint format changed and it
    // bumped FormatSerial).  Acknowledge it exactly like the direction resync
    // above, so the plugin's fresh cursor starts on fresh audio:
    //   * reset the PAIR of mirror cursors (WritePos = ReadPos = 0) -- this is the
    //     "pair reset" the plugin asked for;
    //   * READ  (plugin consumes our loopback): drop the ring backlog we have not
    //     mirrored yet, so no PRE-reset audio (which the plugin would interpret
    //     with its NEW format) is replayed into the mirror;
    //   * WRITE (plugin feeds our virtual mic): drop the stale ring audio the Mic
    //     endpoint would otherwise still drain.
    // b->LastDir stays as it is -- the direction really did not change, and
    // re-running the resync path above on the next cycle would reset twice.
    if (resetRequested)
    {
        b->LastReadCopied = FALSE;
        if (dir == VD_IPC_DIR_READ)
        {
            b->LastRingPos = b->Ring->WritePosition();
        }
        else if (dir == VD_IPC_DIR_WRITE)
        {
            b->Ring->Reset();
            b->MicIdleResetDone = FALSE;
        }
        InterlockedExchange64(&b->Shared->WritePos, 0);
        InterlockedExchange64(&b->Shared->ReadPos, 0);
        // Publish all resets before releasing the plugin from its wait loop.
        KeMemoryBarrier();
        InterlockedAnd((volatile LONG*)&b->Shared->Flags,
                       (LONG)(~VD_IPC_FLAG_RESET_REQUEST));
        return;   // skip this cycle; the fresh copy starts next cycle
    }

    // Whole frames only, using the frame size the endpoint actually negotiated
    // (the old hardcoded 6 misaligned 16/32-bit streams).
    const ULONG align = b->Ring->BlockAlign();
    const ULONG frameAlign = (align == 0) ? 1 : align;

    if (dir == VD_IPC_DIR_READ)
    {
        // ================= ring -> mirror =================
        //
        // D1-4: the MIRROR offset comes from the shared header, so it is clamped
        // into [0, ringSize) with 64-bit comparisons before any
        // "ringSize - off" subtraction happens.
        //
        // build 32 REGRESSION FIX: LastRingPos must NOT be clamped.  It is not a
        // mirror offset -- it lives in the RING's own absolute byte-counter space,
        // the same space as Ring->WritePosition() (ReadRange() masks it itself
        // and advances it forever).  build 31 wrapped it with
        // VdIpcClampOffset64(LastRingPos, ringSize64) and then stored the wrapped
        // value back, so every ringSize bytes the counter restarted near 0 while
        // WritePosition() kept growing -> "wp - LastRingPos" reported a whole
        // ring (~512 KB) of new data each 2 ms cycle and the bridge copied at
        // 16 KB/cycle (8 MB/s) instead of the ring's real 288 KB/s.  The mirror
        // then carried a ~28x fast-forward replay of the ring history instead of
        // live audio = sustained sizzle/pop in WDM-TO-VST IPC.
        //
        // D2-1: only the ring -> scratch copy happens under the ring spinlock.
        // The scratch -> mirror copies and the WritePos commit run OUTSIDE it,
        // so the audio DPCs are not blocked for the whole 16 KB transfer.
        // This is race-free because in the READ direction the bridge thread is
        // the only writer of the mirror's WritePos (the plugin owns ReadPos).
        const ULONGLONG ringSize64 = VdIpcValidRingSize(b);
        if (ringSize64 == 0)
        {
            b->LastReadCopied = FALSE;
            return;                      // no trustworthy ring size -> no copy
        }

        // build 57 (OPT-1): one spinlock acquisition both reads the current
        // write position and copies the available ring range into Scratch.
        // Previously this path took the ring lock twice (WritePosition +
        // ReadRange) and the pre-scan below took it a third time.
        ULONG bytes = 0;
        const ULONGLONG wp = b->Ring->ReadAvailable(
            b->LastRingPos, frameAlign, VD_IPC_MAX_COPY, ringSize64,
            b->Scratch, &bytes);

        // D1-13: absolute counters are unsigned -- "<= 0" was always false.
        const ULONGLONG newBytes = (wp > b->LastRingPos) ? (wp - b->LastRingPos) : 0;
        if (newBytes == 0)
        {
            b->LastReadCopied = FALSE;
            return;
        }

        // build 44: if the copy thread was starved longer than a full ring wrap,
        // the data at LastRingPos was already overwritten by the producer DPC.
        // Resync to the live head cleanly instead of copying stale/torn slots.
        if (newBytes > ringSize64)
        {
            b->LastRingPos = wp;
            b->LastReadCopied = FALSE;
            return;
        }

        if (bytes == 0)
        {
            b->LastReadCopied = FALSE;
            return;
        }

        // Mirror offsets are modulo ringSize in the shared header, so the 64-bit
        // clamp is applied first and the mask second.
        const ULONG mirrorOff = (ULONG)VdIpcClampOffset64(
            (ULONGLONG)VdIpcPos64(&b->Shared->WritePos), ringSize64);
        const ULONG firstPart = (ULONG)(ringSize64 - (ULONGLONG)mirrorOff);

        // --- outside the ring lock ---
        b->LastRingPos += (ULONGLONG)bytes;
        b->LastReadCopied = TRUE;

        const ULONG first = min(bytes, firstPart);
        if (!VdIpcTryCopy(b->Mirror + mirrorOff, b->Scratch, first) ||
            (first < bytes && !VdIpcTryCopy(b->Mirror, b->Scratch + first, bytes - first)))
        {
            VdIpcDropSection(b);
            b->LastReadCopied = FALSE;
            return;
        }
        InterlockedExchangeAdd64(&b->Shared->WritePos, (LONGLONG)bytes);
    }
    else if (dir == VD_IPC_DIR_WRITE)
    {
        // ================= mirror -> ring =================
        //
        // D1-4: mirror read/write positions are unsigned counters -- compare
        // them as such and clamp before masking.  build 32: read the FULL 64-bit
        // counters (see VdIpcPos64); the clamp below is exactly the historical
        // "& (RingSize - 1)" because RingSize is a power of two.
        const ULONGLONG ringSize64 = VdIpcValidRingSize(b);
        if (ringSize64 == 0)
        {
            return;
        }

        // build 55: nobody is recording from this Mic cable.  Do not keep
        // copying VST-TO-WDM audio into m_MicRingN (where it would fill the
        // 512 KB ring, overflow every 5 ms and later replay ~1.8 s of stale
        // history when a recorder starts).  Acknowledge the bytes in the mirror
        // immediately, drop the kernel ring backlog, and wait until a capture
        // stream enters KSSTATE_RUN.
        if (!micCaptureActive)
        {
            // build 57 (OPT-1): reset the kernel Mic ring at most ONCE per
            // inactive episode.  VST-TO-WDM keeps advancing the mirror while
            // nobody records, so wpNow != rpNow is true on every cycle; the
            // old code re-took the ring spinlock and called Reset() ~200x/s
            // even though the ring was already empty.
            if (!b->MicIdleResetDone)
            {
                b->Ring->Reset();
                b->MicIdleResetDone = TRUE;
            }
            const LONGLONG wpNow = VdIpcPos64(&b->Shared->WritePos);
            const LONGLONG rpNow = VdIpcPos64(&b->Shared->ReadPos);
            if (wpNow != rpNow)
            {
                InterlockedExchange64(&b->Shared->ReadPos, wpNow);
            }
            b->LastReadCopied = FALSE;
            return;
        }
        b->MicIdleResetDone = FALSE;

        const ULONGLONG rp = (ULONGLONG)VdIpcPos64(&b->Shared->ReadPos);
        const ULONGLONG wp = (ULONGLONG)VdIpcPos64(&b->Shared->WritePos);

        // D1-13: unsigned -> "wp - rp" underflow is impossible with this test.
        const ULONGLONG n = (wp > rp) ? (wp - rp) : 0;
        if (n == 0)
        {
            return;
        }

        // build 54: guard a producer that jumped more than a full ring ahead.
        // The mirror slots between rp and wp were overwritten at least once, so
        // copying them would feed torn/stale data into the Mic ring.  Discard
        // the backlog and resync the read cursor to the writer head.
        if (n > ringSize64)
        {
            InterlockedExchange64(&b->Shared->ReadPos, (LONGLONG)wp);
            return;
        }

        ULONG bytes = (ULONG)min(n, (ULONGLONG)VD_IPC_MAX_COPY);
        bytes -= (bytes % frameAlign);   // whole frames only
        if (bytes == 0)
        {
            return;
        }

        const ULONGLONG mOff    = VdIpcClampOffset64(rp, ringSize64);
        const ULONGLONG firstPart = ringSize64 - mOff;      // safe: mOff < ringSize64

        // mirror -> scratch: no kernel lock needed (the mirror is pageable
        // shared memory owned by the bridge thread's process view).
        const ULONG first = (ULONG)min((ULONGLONG)bytes, firstPart);
        if (!VdIpcTryCopy(b->Scratch, b->Mirror + mOff, first) ||
            (first < bytes && !VdIpcTryCopy(b->Scratch + first, b->Mirror, bytes - first)))
        {
            VdIpcDropSection(b);
            return;
        }

        // scratch -> ring: Ring::Write() takes the ring spinlock itself, so the
        // lock is held only for this half of the transfer (D2-1).  The mirror
        // range was already snapshotted above.
        b->Ring->Write(b->Scratch, bytes);
        InterlockedExchangeAdd64(&b->Shared->ReadPos, (LONGLONG)bytes);
    }
}

// R-4: every shared-header dereference inside VdIpcCopy is covered by one SEH
// frame; on an access violation / in-page error the bridge is dropped safely.
VOID
VdIpcCopy(
    _Inout_ VD_IPC_BRIDGE* b,
    _In_    BOOLEAN        micCaptureActive
    )
{
    if (b == NULL)
    {
        return;
    }
    __try
    {
        VdIpcCopyImpl(b, micCaptureActive);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        b->LastReadCopied = FALSE;
        b->LastDir = 0;
        VdIpcDropSection(b);
    }
}

// build 51 (audit #6): QPC -> 100 ns units.  Non-paged: called from the bridge
// thread every cycle; also used for copy-duration accounting.
static
ULONGLONG
VdNowHns(void)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER pc = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0 || pc.QuadPart <= 0)
    {
        return 0;
    }
    const ULONGLONG f = (ULONGLONG)freq.QuadPart;
    const ULONGLONG c = (ULONGLONG)pc.QuadPart;
    return (c / f) * 10000000ULL + ((c % f) * 10000000ULL) / f;
}

// build 52: high-resolution timer callback (runs at DISPATCH_LEVEL).
// Only signals the dedicated non-paged KEVENT allocated in Init (never part of
// CAdapterCommon, so a late callback can never touch freed adapter memory).
#pragma code_seg()
static
VOID
VdIpcTimerCallback(
    _In_     PEX_TIMER Timer,
    _In_opt_ PVOID     Context
)
{
    UNREFERENCED_PARAMETER(Timer);
    if (Context != NULL)
    {
        KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    }
}

// Histogram bucket of a wake interval.  14 buckets by upper bound (us):
// 500,1000,1500,2000,3000,5000,8000,10000,15000,20000,30000,50000,100000,>=100ms.
static
ULONG
VdIpcWakeHistBucket(_In_ ULONGLONG Hns)
{
    const ULONGLONG us = Hns / 10ULL;
    if (us < 500ULL)    return 0;
    if (us < 1000ULL)   return 1;
    if (us < 1500ULL)   return 2;
    if (us < 2000ULL)   return 3;
    if (us < 3000ULL)   return 4;
    if (us < 5000ULL)   return 5;
    if (us < 8000ULL)   return 6;
    if (us < 10000ULL)  return 7;
    if (us < 15000ULL)  return 8;
    if (us < 20000ULL)  return 9;
    if (us < 30000ULL)  return 10;
    if (us < 50000ULL)  return 11;
    if (us < 100000ULL) return 12;
    return 13;
}

// build 58: advertise the Mic ring's current adaptive cushion (30..60 ms) in
// Flags bits 8..11 for VST-TO-WDM's UI.  The CAS only touches those four bits
// so direction/request bits written by plugins can never be lost.
static
VOID
VdIpcPublishCushionBits(
    _Inout_ VD_IPC_BRIDGE* b,
    _In_    ULONG          CushionMs
)
{
    if (b == NULL || b->Shared == NULL)
    {
        return;
    }
    const ULONG enc = (CushionMs / 10UL) & 0xFUL;
    __try
    {
        volatile LONG* pFlags = (volatile LONG*)&b->Shared->Flags;
        LONG cur = *pFlags;
        for (;;)
        {
            const LONG next = (LONG)(((ULONG)cur & ~VD_IPC_FLAG_CUSHION_MASK) |
                                     (enc << VD_IPC_FLAG_CUSHION_SHIFT));
            if (next == cur)
            {
                return;
            }
            if (InterlockedCompareExchange(pFlags, next, cur) == cur)
            {
                return;
            }
            cur = *pFlags;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        VdIpcDropSection(b);
    }
}

// The bridge thread: every ~2ms, copy all bridges (4 Play rings + 4 Mic rings
// since build 10).  Stops on m_IpcStop.
VOID
VdIpcThreadProc(
    _In_ PVOID Context
)
{
    CAdapterCommon* common = static_cast<CAdapterCommon*>(Context);
    if (common == NULL)
    {
        PsTerminateSystemThread(STATUS_INVALID_PARAMETER);
        return;
    }

    ULONG openRetryMs = 0;
    BOOLEAN statsWereActive = FALSE;

    LARGE_INTEGER delay;
    delay.QuadPart = -10000LL * VD_IPC_IDLE_MS;

    // build 18: the sections were CREATED in Init() already (that context has
    // SeCreateGlobalPrivilege enabled -- creating them from a system thread made
    // every bridge fail on a real machine).  Map them HERE: this thread was
    // created with PsCreateSystemThread, so it runs in the System process
    // context, which is what makes NtCurrentProcess() mapping a kernel address
    // (valid in every context, independent of any user process).
    common->MapIpcBridges();

    ULONGLONG idleMs = 0;
    ULONGLONG lastTick100ns = KeQueryInterruptTime();
    ULONGLONG lastWakeHns = 0;
    ULONG     prevStepMs = 0;

    for (;;)
    {
        // build 50: adapt polling cadence using real elapsed interrupt time:
        //   - active audio / dirty format / direction change -> 2 ms (VD_IPC_COPY_MS)
        //   - plugins attached, silent >= 1 s                -> 8 ms (stays < 15 ms jitter depth)
        //   - zero plugins mapped                            -> 50 ms (VD_IPC_IDLE_MS)
        const ULONGLONG loopNowMs = (ULONGLONG)(KeQueryInterruptTime() / 10000ULL);
        const BOOLEAN dirtyPending = (InterlockedCompareExchange(&common->m_EpFormatDirtyMask, 0, 0) != 0);
        BOOLEAN anyDir = FALSE;
        BOOLEAN anyTraffic = dirtyPending;
        for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
        {
            VD_IPC_BRIDGE* b = &common->m_Ipc[i];
            if (b->Shared == NULL)
            {
                continue;
            }
            const ULONG flagsNow = VdIpcReadFlags(b);
            const ULONG dir = flagsNow & VD_IPC_DIR_MASK;
            if (dir == VD_IPC_DIR_NONE)
            {
                if (b->LastActiveMs == 0)
                {
                    b->LastActiveMs = loopNowMs;
                }
                continue;
            }
            // build 51 (audit #4): track when this owner was last active so the
            // retry round can hand the cable to another session after 3 s idle.
            b->LastActiveMs = loopNowMs;
            anyDir = TRUE;
            if (dir != b->LastDir || (flagsNow & VD_IPC_FLAG_RESET_REQUEST) != 0)
            {
                anyTraffic = TRUE;
                break;
            }
            if (dir == VD_IPC_DIR_READ)
            {
                // build 57 (OPT-1): VdIpcCopy records whether the last cycle
                // actually copied ring data.  Using that hint avoids a ring
                // spinlock in this pre-scan; ongoing audio still keeps the
                // 2 ms cadence because idleMs is reset whenever a copy lands.
                if (b->LastReadCopied)
                {
                    anyTraffic = TRUE;
                    break;
                }
            }
            if (dir == VD_IPC_DIR_WRITE && VdIpcPos64(&b->Shared->WritePos) != VdIpcPos64(&b->Shared->ReadPos))
            {
                anyTraffic = TRUE;
                break;
            }
        }

        if (anyTraffic)
        {
            idleMs = 0;
        }
        // P2.2: when the device is in D3 (sleeping) no audio stream can be
        // running; drop the IPC thread to the 50 ms idle cadence and skip the
        // session/rescan probes until the device wakes up again.
        const BOOLEAN deviceAsleep = (common->m_PowerState != PowerDeviceD0);
        const ULONG stepMs = deviceAsleep ? VD_IPC_IDLE_MS
                             : (!anyDir ? VD_IPC_IDLE_MS
                                        : ((idleMs < 1000ULL) ? VD_IPC_COPY_MS : 8UL));
        delay.QuadPart = -10000LL * (LONGLONG)stepMs;

        // build 52: on Win10 2004+ KeWaitForSingleObject relative timeouts are
        // quantized to the 15.6 ms system tick.  For active/silent cadences
        // (<=8 ms) arm the high-resolution one-shot ExTimer and wait on either
        // the stop event or the timer callback's tick event.  The 50 ms idle
        // path (no plugin attached) stays on the plain wait so no high-res
        // timer is armed while idle.
        BOOLEAN stopRequested = FALSE;
        if (common->m_IpcTimer != NULL && common->m_IpcTick != NULL && stepMs <= 8UL)
        {
            EXT_SET_PARAMETERS setParams;
            ExInitializeSetTimerParameters(&setParams);

            LARGE_INTEGER safetyDelay;
            safetyDelay.QuadPart = -10000LL * (LONGLONG)(stepMs + 20UL);

            KeClearEvent(common->m_IpcTick);
            // ExSetTimer's BOOLEAN return reports whether the timer was ALREADY
            // pending before this call -- FALSE is the normal "armed now" result
            // (it is not a success/failure flag).  DueTime MUST be negative
            // (relative) for EX_TIMER_HIGH_RESOLUTION and Period MUST be >= 0.
            (void)ExSetTimer(common->m_IpcTimer, -10000LL * (LONGLONG)stepMs, 0, &setParams);

            PVOID waitObjs[2] = { &common->m_IpcStop, common->m_IpcTick };
            const NTSTATUS ws = KeWaitForMultipleObjects(
                2, waitObjs, WaitAny, Executive, KernelMode, FALSE, &safetyDelay, NULL);
            ExCancelTimer(common->m_IpcTimer, NULL);

            if (ws == STATUS_WAIT_1)
            {
                common->m_IpcTimerWakes++;
            }
            else if (ws == STATUS_TIMEOUT)
            {
                common->m_IpcTimerTimeouts++;
            }
            else
            {
                // STATUS_WAIT_0 (m_IpcStop signaled) or unexpected status
                stopRequested = TRUE;
            }
        }
        else
        {
            if (KeWaitForSingleObject(&common->m_IpcStop, Executive, KernelMode,
                                      FALSE, &delay) != STATUS_TIMEOUT)
            {
                stopRequested = TRUE;
            }
        }

        if (stopRequested)
        {
            break;
        }

        // build 51 (audit #6): actual wake interval (QPC), recorded only while
        // the previous cycle was on the active 2 ms cadence (drops idle sleeps).
        const ULONGLONG wakeHns = VdNowHns();
        if (lastWakeHns != 0 && wakeHns > lastWakeHns)
        {
            const ULONGLONG deltaHns = wakeHns - lastWakeHns;
            common->m_IpcStatWakeTotal++;
            if (prevStepMs == VD_IPC_COPY_MS)
            {
                common->m_IpcStatActiveWakes++;
                common->m_IpcStatIntervalSumHns += deltaHns;
                if (deltaHns > common->m_IpcStatIntervalMaxHns)
                {
                    common->m_IpcStatIntervalMaxHns = deltaHns;
                }
                const ULONG bucket = VdIpcWakeHistBucket(deltaHns);
                if (bucket < 14)
                {
                    common->m_IpcStatHist[bucket]++;
                }
            }
        }
        if (wakeHns != 0)
        {
            lastWakeHns = wakeHns;
        }
        prevStepMs = stepMs;

        const ULONGLONG now100ns = KeQueryInterruptTime();
        const ULONGLONG nowMs = now100ns / 10000ULL;
        const ULONG elapsedMs = (now100ns > lastTick100ns)
            ? (ULONG)(((now100ns - lastTick100ns) / 10000ULL) > 60000ULL ? 60000ULL : ((now100ns - lastTick100ns) / 10000ULL))
            : stepMs;
        lastTick100ns = now100ns;

        if (!anyTraffic && anyDir && idleMs < 60000ULL)
        {
            idleMs += elapsedMs;
        }

        // build 48/55: retry unmapped bridges + drop zombie sections whose user-mode
        // host has exited (~1500 ms idle, ~400 ms active).  Unmapped bridges now
        // back off individually while another channel is active (500 ms -> 1 s cap)
        // and idle-owner handoff probes are throttled to 2 s per bridge;
        // this avoids rescanning all 16 session directories every 400 ms.
        openRetryMs += elapsedMs;
        // P2.2: keep the normal bridge-open/format retry cadence even while the
        // device is in D3 (a plugin may attach at any time; delaying this by a
        // minute made the new bridge look permanently missing).
        const ULONG retryPeriodMs = anyDir ? 400UL : 1500UL;
        if (openRetryMs >= retryPeriodMs)
        {
            openRetryMs = 0;
            BOOLEAN needOpen = FALSE;
            BOOLEAN needSessionProbe = FALSE;
            ULONG   idleProbeMask = 0;

            for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
            {
                VD_IPC_BRIDGE* b = &common->m_Ipc[i];
                if (b->Shared != NULL && b->Section != NULL)
                {
                    PUBLIC_OBJECT_BASIC_INFORMATION obi = {};
                    if (NT_SUCCESS(ZwQueryObject(b->Section, ObjectBasicInformation,
                                                 &obi, sizeof(obi), NULL)) &&
                        obi.HandleCount <= 1)
                    {
                        b->ZombieStrikes++;
                        if (b->ZombieStrikes >= 2)
                        {
                            VdIpcDropSection(b);
                            common->m_IpcMapStatus[i] = STATUS_OBJECT_NAME_NOT_FOUND;
                            needOpen = TRUE;
                        }
                    }
                    else
                    {
                        b->ZombieStrikes = 0;

                        // build 51 (audit #4): active-session handoff.  If this
                        // cable's current owner has been idle (direction NONE)
                        // for >= 3 s, probe the OTHER sessions; a fresh claim or
                        // an actively streaming section there takes over.
                        const ULONG dirNow = VdIpcReadFlags(b) & VD_IPC_DIR_MASK;
                        if (dirNow != VD_IPC_DIR_NONE)
                        {
                            b->LastActiveMs = nowMs;
                        }
                        else if (b->LastActiveMs == 0)
                        {
                            b->LastActiveMs = nowMs;
                        }
                        else if (nowMs >= b->LastActiveMs &&
                                 (nowMs - b->LastActiveMs) >= 3000ULL &&
                                 nowMs >= b->NextIdleProbeMs)
                        {
                            b->NextIdleProbeMs = nowMs + 2000ULL;
                            idleProbeMask |= (1u << i);
                            needSessionProbe = TRUE;
                        }
                    }
                }
                else if (b->Shared == NULL)
                {
                    if (!anyDir)
                    {
                        // Idle adapter: keep the original fast attach cadence.
                        b->OpenBackoffMs     = 0;
                        b->NextOpenAttemptMs = 0;
                    }
                    if (nowMs >= b->NextOpenAttemptMs)
                    {
                        needOpen = TRUE;
                        needSessionProbe = TRUE;
                    }
                }
            }

            if (needSessionProbe)
            {
                common->m_ActiveSessionMask = VdProbeActiveSessionMask();
            }

            if (idleProbeMask != 0)
            {
                for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
                {
                    if ((idleProbeMask & (1u << i)) == 0)
                    {
                        continue;
                    }
                    VD_IPC_BRIDGE* b = &common->m_Ipc[i];
                    if (b->Shared == NULL || b->Section == NULL)
                    {
                        continue;
                    }
                    HANDLE newSec = NULL;
                    ULONG newDir = 0, newOwner = 0, newPid = 0;
                    ULONGLONG newTick = 0;
                    const ULONG skip = (b->LastOpenDir > 0) ? (b->LastOpenDir - 1) : MAXULONG;
                    if (NT_SUCCESS(VdIpcSelectSection(b, common->m_ActiveSessionMask, skip, TRUE,
                                                      &newSec, &newDir, &newOwner, &newPid, &newTick)) &&
                        newSec != NULL)
                    {
                        VdIpcDropSection(b);
                        b->Section = newSec;
                        b->LastOpenDir = newDir + 1;
                        b->OwnerSession = newOwner;
                        b->OwnerPid = newPid;
                        b->ClaimTick = newTick;
                        b->ZombieStrikes = 0;
                        NTSTATUS switchStatus = VdIpcMapBridge(b, common->m_ActiveSessionMask);
                        common->m_IpcMapStatus[i] = (LONG)switchStatus;
                        if (!NT_SUCCESS(switchStatus))
                        {
                            needOpen = TRUE;
                        }
                        else if (common->m_EpFormatValid[i] != 0)
                        {
                            // P1-1.2: idle hand-off to another session -> publish
                            // the real negotiated endpoint format into the new header.
                            InterlockedOr(&common->m_EpFormatDirtyMask, (LONG)(1UL << i));
                        }
                    }
                    else if (newSec != NULL)
                    {
                        ZwClose(newSec);
                    }
                }
            }

            if (needOpen)
            {
                for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
                {
                    VD_IPC_BRIDGE* b = &common->m_Ipc[i];
                    if (b->Shared == NULL &&
                        (nowMs >= b->NextOpenAttemptMs || !anyDir))
                    {
                        NTSTATUS retryStatus = VdIpcMapBridge(b, common->m_ActiveSessionMask);
                        common->m_IpcMapStatus[i] = (LONG)retryStatus;
                        if (NT_SUCCESS(retryStatus))
                        {
                            b->OpenBackoffMs     = 0;
                            b->NextOpenAttemptMs = 0;
                            // P1-1.2: a fresh/reconnected section starts with the
                            // driver's default header format; mark the cached
                            // endpoint format dirty so PublishEndpointFormat()
                            // pushes the real running format again.
                            if (common->m_EpFormatValid[i] != 0)
                            {
                                InterlockedOr(&common->m_EpFormatDirtyMask, (LONG)(1UL << i));
                            }
                        }
                        else if (anyDir)
                        {
                            // build 56: cap at 1 s so the worst retry gap
                            // (400 ms poll + 1 s) stays below plugin kReadyGraceMs.
                            if (b->OpenBackoffMs == 0)
                                b->OpenBackoffMs = 500;
                            else
                                b->OpenBackoffMs = 1000;
                            b->NextOpenAttemptMs = nowMs + b->OpenBackoffMs;
                        }
                    }
                }
            }

            // build 33 (IpcStatus self-report): every retry round may have changed
            // which bridges are mapped (and/or the NTSTATUS of a failed one), so
            // re-publish the human-readable state whenever it really changed.
            common->PublishIpcStatusIfChanged();

            // build 51 (audit #6): publish the telemetry block every 10 s while
            // audio is active, plus one final snapshot after the last bridge goes
            // idle.  build 55: no periodic non-volatile registry writes while no
            // plugin direction is active (saves idle disk hive flushes).
            const BOOLEAN statsDue =
                (common->m_IpcStatLastPublishMs == 0) ||
                (nowMs >= common->m_IpcStatLastPublishMs &&
                 (nowMs - common->m_IpcStatLastPublishMs) >= 10000ULL);
            const BOOLEAN statsWanted =
                statsDue &&
                ((common->m_IpcStatLastPublishMs == 0) || anyDir || statsWereActive);
            if (statsWanted)
            {
                common->m_IpcStatLastPublishMs = nowMs;
                common->PublishIpcStatsToRegistry();
                statsWereActive = anyDir;
            }
        }

        for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
        {
            VD_IPC_BRIDGE* b = &common->m_Ipc[i];
            if (b->Shared != NULL)
            {
                // Only measure cycles that actually have a declared direction
                // (idle/no-op calls would otherwise dominate the average).
                const ULONG dirForStats = VdIpcReadFlags(b) & VD_IPC_DIR_MASK;
                const ULONGLONG copyStartHns =
                    (dirForStats == VD_IPC_DIR_READ || dirForStats == VD_IPC_DIR_WRITE)
                        ? VdNowHns() : 0;
                VdIpcCopy(b, (b->CableIndex > 0)
                                 ? common->IsMicCaptureActive(b->CableIndex - 1)
                                 : FALSE);
                const ULONGLONG copyEndHns = (copyStartHns != 0) ? VdNowHns() : 0;
                if (copyStartHns != 0 && copyEndHns > copyStartHns)
                {
                    const ULONGLONG copyDurHns = copyEndHns - copyStartHns;
                    b->StatCopyCount++;
                    b->StatCopySumHns += copyDurHns;
                    if (copyDurHns > b->StatCopyMaxHns)
                    {
                        b->StatCopyMaxHns = copyDurHns;
                    }
                    common->m_IpcStatCopyCount++;
                    common->m_IpcStatCopySumHns += copyDurHns;
                    if (copyDurHns > common->m_IpcStatCopyMaxHns)
                    {
                        common->m_IpcStatCopyMaxHns = copyDurHns;
                    }
                }
                // build 58: keep the plugin-visible Mic cushion in sync with the
                // ring's adaptive target (only for a Mic bridge in WRITE mode).
                if (b->Ring != NULL &&
                    (VdIpcReadFlags(b) & VD_IPC_DIR_MASK) == VD_IPC_DIR_WRITE)
                {
                    VdIpcPublishCushionBits(b, b->Ring->CushionTargetMs());
                }
            }
            common->PublishEndpointFormat(i);   // no-op unless a format changed
        }
    }

    // Tear the bridges down from this same context (unmapping needs the process
    // the view lives in).  The destructor's cleanup call is then a no-op.
    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        VdIpcCleanupBridge(&common->m_Ipc[i]);
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS
NewAdapterCommon
(
    _Out_       PUNKNOWN *              Unknown,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN                UnknownOuter,
    _In_        POOL_FLAGS               PoolFlags
)
/*++

Routine Description:

  Creates a new CAdapterCommon

Arguments:

  Unknown - 

  UnknownOuter -

  PoolType

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    ASSERT(Unknown);

    NTSTATUS ntStatus;

    //
    // This sample supports only one instance of this object.
    // (b/c of CSaveData's static members and Bluetooth HFP logic). 
    //
    if (InterlockedCompareExchange(&CAdapterCommon::m_AdapterInstances, 1, 0) != 0)
    {
        ntStatus = STATUS_DEVICE_BUSY;
        DPF(D_ERROR, ("NewAdapterCommon failed, only one instance is allowed"));
        goto Done;
    }
    
    //
    // Allocate an adapter object.
    //
    CAdapterCommon *p = new(PoolFlags, MINADAPTER_POOLTAG) CAdapterCommon(UnknownOuter);
    if (p == NULL)
    {
        InterlockedDecrement(&CAdapterCommon::m_AdapterInstances);
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        DPF(D_ERROR, ("NewAdapterCommon failed, 0x%x", ntStatus));
        goto Done;
    }

    // 
    // Success.
    //
    *Unknown = PUNKNOWN((PADAPTERCOMMON)(p));
    (*Unknown)->AddRef(); 
    ntStatus = STATUS_SUCCESS; 

Done:    
    return ntStatus;
} // NewAdapterCommon

//=============================================================================
#pragma code_seg("PAGE")
CAdapterCommon::~CAdapterCommon
( 
    void 
)
/*++

Routine Description:

  Destructor for CAdapterCommon.

Arguments:

Return Value:

  void

--*/
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::~CAdapterCommon]"));

    // Stop the IPC copy thread and release the mirror sections.
    BOOLEAN threadStopped = TRUE;
    if (m_IpcThread != NULL)
    {
        threadStopped = FALSE;
        KeSetEvent(&m_IpcStop, 0, FALSE);

        PETHREAD ipcThread = NULL;
        if (NT_SUCCESS(ObReferenceObjectByHandle(m_IpcThread,
                                                 THREAD_ALL_ACCESS,
                                                 *PsThreadType,
                                                 KernelMode,
                                                 (PVOID*)&ipcThread,
                                                 NULL)) &&
            ipcThread != NULL)
        {
            // P0-3: wait for the IPC thread to actually exit (no 3 s timeout).
            // Returning while the thread still runs would let this object and the
            // driver code be freed underneath it (UAF bugcheck) -- the thread
            // checks m_IpcStop at least every 50 ms, so this wait is normally
            // short.  Blocking PnP removal is preferable to a use-after-free.
            NTSTATUS waitSt = KeWaitForSingleObject(ipcThread, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(ipcThread);
            if (waitSt == STATUS_SUCCESS)
            {
                threadStopped = TRUE;
            }
            else
            {
                DPF(D_ERROR, ("~CAdapterCommon: IPC thread wait returned 0x%x", waitSt));
            }
        }
        else
        {
            DPF(D_ERROR, ("~CAdapterCommon: ObReferenceObjectByHandle(IPC thread) failed -- leaking scratch/bridges safely"));
        }

        ZwClose(m_IpcThread);
        m_IpcThread = NULL;
    }

    // build 53: timer lifetime hardening.  The ExTimer callback context is the
    // dedicated non-paged KEVENT m_IpcTick allocated in Init (never memory inside
    // CAdapterCommon).  If the IPC thread exited, Cancel=TRUE/Wait=TRUE waits for
    // any in-flight DISPATCH_LEVEL callback before we delete the timer and free
    // the event (CAdapterCommon is destroyed at PASSIVE_LEVEL).  If the worker
    // refused to stop, leak BOTH timer and event so a later callback can never
    // dereference freed memory.
    if (m_IpcTimer != NULL)
    {
        if (threadStopped)
        {
            ExDeleteTimer(m_IpcTimer, TRUE, TRUE, NULL);
            m_IpcTimer = NULL;
        }
        else
        {
            // Intentional leak: the worker may still arm/cancel/reference it.
            m_IpcTimer = NULL;
        }
    }
    if (m_IpcTick != NULL)
    {
        if (threadStopped)
        {
            ExFreePoolWithTag(m_IpcTick, 'kcTI');
        }
        // else: intentional leak alongside the leaked timer
        m_IpcTick = NULL;
    }

    if (!threadStopped)
    {
        // P2-8: if the IPC thread did not confirm exit, never free m_IpcScratch
        // or tear down bridges under it (a bounded leak beats a UAF bugcheck).
        m_IpcScratch = NULL;
    }
    else
    {
        for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
        {
            VdIpcCleanupBridge(&m_Ipc[i]);
        }

        // D2-3: release the shared copy scratch (freed only after every bridge has
        // been unbound above, and only after the IPC thread has been joined).
        if (m_IpcScratch != NULL)
        {
            ExFreePoolWithTag(m_IpcScratch, 'pbVI');
            m_IpcScratch = NULL;
        }
    }

    if (m_pHW)
    {
        delete m_pHW;
        m_pHW = NULL;
    }

    SAFE_RELEASE(m_pPortClsEtwHelper);
    SAFE_RELEASE(m_pServiceGroupWave);
 
    if (m_WdfDevice)
    {
        WdfObjectDelete(m_WdfDevice);
        m_WdfDevice = NULL;
    }

    InterlockedDecrement(&CAdapterCommon::m_AdapterInstances);
    ASSERT(CAdapterCommon::m_AdapterInstances == 0);
} // ~CAdapterCommon  

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(PDEVICE_OBJECT)   
CAdapterCommon::GetDeviceObject
(
    void
)
/*++

Routine Description:

  Returns the deviceobject

Arguments:

Return Value:

  PDEVICE_OBJECT

--*/
{
    PAGED_CODE();
    
    return m_pDeviceObject;
} // GetDeviceObject

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(PDEVICE_OBJECT)   
CAdapterCommon::GetPhysicalDeviceObject
(
    void
)
/*++

Routine Description:

  Returns the PDO.

Arguments:

Return Value:

  PDEVICE_OBJECT

--*/
{
    PAGED_CODE();
    
    return m_pPhysicalDeviceObject;
} // GetPhysicalDeviceObject

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(WDFDEVICE)   
CAdapterCommon::GetWdfDevice
(
    void
)
/*++

Routine Description:

  Returns the associated WDF miniport device. Note that this is NOT an audio
  miniport. The WDF miniport device is the WDF device associated with the
  adapter.

Arguments:

Return Value:

  WDFDEVICE

--*/
{
    PAGED_CODE();
    
    return m_WdfDevice;
} // GetWdfDevice

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS
CAdapterCommon::Init
( 
    _In_  PDEVICE_OBJECT          DeviceObject 
)
/*++

Routine Description:

    Initialize adapter common object.

Arguments:

    DeviceObject - pointer to the device object

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::Init]"));

    ASSERT(DeviceObject);

    NTSTATUS        ntStatus    = STATUS_SUCCESS;

    m_pServiceGroupWave     = NULL;
    m_pDeviceObject         = DeviceObject;
    m_pPhysicalDeviceObject = NULL;
    m_WdfDevice             = NULL;
    m_PowerState            = PowerDeviceD0;
    m_pHW                   = NULL;
    m_pPortClsEtwHelper     = NULL;

    //
    // Capture (Mic) volume/mute start at unity (0 dB, unmuted) -- set here, at
    // the very top, so even a partially initialised adapter never silences the
    // Mic (the object memory is zeroed, and a zero gain would mean silence).
    // Windows/apps push the real value through the KS volume/mute nodes.
    //
    VdInitCaptureGainTable();
    for (ULONG c = 0; c < VIRTUAL_CABLE_COUNT; ++c)
    {
        m_CaptureGainQ16[c][0] = 65536;
        m_CaptureGainQ16[c][1] = 65536;
        m_CaptureMute[c][0]    = 0;
        m_CaptureMute[c][1]    = 0;
        m_MicCaptureCount[c]   = 0;
    }
    for (ULONG d = 0; d < eMaxDeviceType; ++d)
    {
        for (ULONG n = 0; n < MAX_TOPOLOGY_NODES; ++n)
        {
            m_MixerVolume[d][n][0] = 0;
            m_MixerVolume[d][n][1] = 0;
            m_MixerMute[d][n][0]   = 0;
            m_MixerMute[d][n][1]   = 0;
        }
    }

    InitializeListHead(&m_SubdeviceCache);

    // M9 (build 33): protects the list above (see the member comment).  It MUST be
    // initialised before the IPC thread below and before any endpoint is installed.
    KeInitializeSpinLock(&m_SubdeviceCacheLock);
    KeInitializeSpinLock(&m_EpFormatLock);

    // build 33: "nothing published yet" for the IpcStatus self-report.
    m_IpcStatusPublished    = FALSE;
    m_IpcStatusFingerprint  = 0;

    // build 51 (audit #6): zero the IPC telemetry before the IPC thread starts.
    m_IpcStatWakeTotal          = 0;
    m_IpcStatActiveWakes        = 0;
    m_IpcStatIntervalSumHns     = 0;
    m_IpcStatIntervalMaxHns     = 0;
    RtlZeroMemory(m_IpcStatHist, sizeof(m_IpcStatHist));
    m_IpcStatCopyCount          = 0;
    m_IpcStatCopySumHns         = 0;
    m_IpcStatCopyMaxHns         = 0;
    m_IpcStatLastPublishMs      = 0;

    // build 52/53: high-resolution timer wake telemetry + callback event pointer
    // (safe if Init fails early).
    m_IpcTimer                  = NULL;
    m_IpcTick                   = NULL;
    m_IpcTimerWakes             = 0;
    m_IpcTimerTimeouts          = 0;

    //
    // Get the PDO.
    //
    ntStatus = PcGetPhysicalDeviceObject(DeviceObject, &m_pPhysicalDeviceObject);
    IF_FAILED_ACTION_JUMP(
        ntStatus,
        DPF(D_ERROR, ("PcGetPhysicalDeviceObject failed, 0x%x", ntStatus)),
        Done);

    //
    // Create a WDF miniport to represent the adapter. Note that WDF miniports 
    // are NOT audio miniports. An audio adapter is associated with a single WDF
    // miniport. This driver uses WDF to simplify the handling of the Bluetooth
    // SCO HFP Bypass interface.
    //
    ntStatus = WdfDeviceMiniportCreate( WdfGetDriver(),
                                        WDF_NO_OBJECT_ATTRIBUTES,
                                        DeviceObject,           // FDO
                                        NULL,                   // Next device.
                                        NULL,                   // PDO
                                       &m_WdfDevice);
    IF_FAILED_ACTION_JUMP(
        ntStatus,
        DPF(D_ERROR, ("WdfDeviceMiniportCreate failed, 0x%x", ntStatus)),
        Done);

    // Initialize HW.
    // 
    m_pHW = new (POOL_FLAG_NON_PAGED, VIRTUALAUDIODRIVER_POOLTAG)  CVirtualAudioDriverHW;
    if (!m_pHW)
    {
        DPF(D_TERSE, ("Insufficient memory for Simple Audio Sample HW"));
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
    }
    IF_FAILED_JUMP(ntStatus, Done);
    
    m_pHW->MixerReset();

    //
    // Allocate the per-cable rings.  Since build 10 (v1.1.0) each cable has TWO
    // INDEPENDENT rings so Play N and Mic N never share a buffer:
    //   m_PlayRingN -> written by the Play N render stream, mirrored by the IPC
    //                  bridge (named section BaiZeRingN) for WDM-TO-VST to read
    //                  what is playing (loopback).
    //   m_MicRingN  -> written ONLY by the IPC bridge (section BaiZeMicN) from
    //                  VST-TO-WDM, read by the Mic N capture stream (virtual microphone).
    //
    ntStatus = m_PlayRing1.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);
    ntStatus = m_PlayRing2.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);
    ntStatus = m_PlayRing3.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);
    ntStatus = m_PlayRing4.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);

    ntStatus = m_MicRing1.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);
    ntStatus = m_MicRing2.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);
    ntStatus = m_MicRing3.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);
    ntStatus = m_MicRing4.Initialize(LOOPBACK_BUFFER_SIZE_BYTES);
    IF_FAILED_JUMP(ntStatus, Done);

    m_IpcThread = NULL;
    m_IpcScratch = NULL;                 // D2-3: owned here, allocated in InitIpcBridges
    RtlZeroMemory(m_Ipc, sizeof(m_Ipc));

    // IPC bridges (named-section mirror) + the copy thread.  Best-effort only:
    // if the plugin's named section can't be opened/mapped (e.g. an
    // object-namespace hiccup after a reboot), the IPC thread safely skips the
    // dead bridge (VdIpcCopy checks b->Shared) and WASAPI still works -- a
    // failure here must never fail device start.
    //
    // D1-10 (2026-10-02): the driver no longer CREATES the mirror sections (that
    // helper is gone -- see the note above VdIpcOpenExisting).  It only binds the
    // bridges here and the IPC system thread opens/maps the objects the plugin
    // created (VdIpcMapBridge).
    InitIpcBridges();

    KeInitializeEvent(&m_IpcStop, NotificationEvent, FALSE);

    // build 52/53: non-fatal; the tick event is allocated separately from the
    // adapter object so the DISPATCH_LEVEL timer callback never dereferences
    // CAdapterCommon memory.  If either allocation fails the IPC thread falls
    // back to the old tick-based KeWaitForSingleObject waits.
    m_IpcTick = (PKEVENT)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(KEVENT), 'kcTI');
    if (m_IpcTick != NULL)
    {
        KeInitializeEvent(m_IpcTick, NotificationEvent, FALSE);
        m_IpcTimer = ExAllocateTimer(VdIpcTimerCallback, m_IpcTick, EX_TIMER_HIGH_RESOLUTION);
    }
    if (m_IpcTimer == NULL)
    {
        DPF(D_ERROR, ("CAdapterCommon::Init: ExAllocateTimer/event failed -- IPC falls back to tick waits"));
        if (m_IpcTick != NULL)
        {
            ExFreePoolWithTag(m_IpcTick, 'kcTI');
            m_IpcTick = NULL;
        }
    }

    ntStatus = PsCreateSystemThread(&m_IpcThread, THREAD_ALL_ACCESS, NULL, NULL,
                                    NULL, VdIpcThreadProc, this);
    if (!NT_SUCCESS(ntStatus))
    {
        DPF(D_ERROR, ("CAdapterCommon::Init: PsCreateSystemThread(IPC): non-fatal, 0x%x", ntStatus));
        m_IpcThread = NULL;
        ntStatus = STATUS_SUCCESS;
    }
    UNREFERENCED_PARAMETER(DeviceObject);
Done:

    return ntStatus;
} // Init

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(void)
CAdapterCommon::MixerReset
( 
    void 
)
/*++

Routine Description:

  Reset mixer registers from registry.

Arguments:

Return Value:

  void

--*/
{
    PAGED_CODE();
    
    if (m_pHW)
    {
        m_pHW->MixerReset();
    }
} // MixerReset

//=============================================================================
/* Here are the definitions of the standard miniport events.

Event type  : eMINIPORT_IHV_DEFINED 
Parameter 1 : Defined and used by IHVs
Parameter 2 : Defined and used by IHVs
Parameter 3 : Defined and used by IHVs
Parameter 4 :Defined and used by IHVs

Event type: eMINIPORT_BUFFER_COMPLETE
Parameter 1: Current linear buffer position    
Parameter 2: the previous WaveRtBufferWritePosition that the drive received    
Parameter 3: Data length completed
Parameter 4:0

Event type: eMINIPORT_PIN_STATE
Parameter 1: Current linear buffer position    
Parameter 2: the previous WaveRtBufferWritePosition that the drive received        
Parameter 3: Pin State 0->KS_STOP, 1->KS_ACQUIRE, 2->KS_PAUSE, 3->KS_RUN 
Parameter 4:0

Event type: eMINIPORT_GET_STREAM_POS
Parameter 1: Current linear buffer position    
Parameter 2: the previous WaveRtBufferWritePosition that the drive received    
Parameter 3: 0
Parameter 4:0


Event type: eMINIPORT_SET_WAVERT_BUFFER_WRITE_POS
Parameter 1: Current linear buffer position    
Parameter 2: the previous WaveRtBufferWritePosition that the drive received    
Parameter 3: the arget WaveRtBufferWritePosition received from portcls
Parameter 4:0

Event type: eMINIPORT_GET_PRESENTATION_POS
Parameter 1: Current linear buffer position    
Parameter 2: the previous WaveRtBufferWritePosition that the drive received    
Parameter 3: Presentation position
Parameter 4:0

Event type: eMINIPORT_PROGRAM_DMA 
Parameter 1: Current linear buffer position    
Parameter 2: the previous WaveRtBufferWritePosition that the drive received    
Parameter 3: Starting  WaveRt buffer offset
Parameter 4: Data length

Event type: eMINIPORT_GLITCH_REPORT
Parameter 1: Current linear buffer position    
Parameter 2: the previous WaveRtBufferWritePosition that the drive received    
Parameter 3: major glitch code: 1:WaveRT buffer is underrun, 
                                2:decoder errors, 
                                3:receive the same wavert buffer two in a row in event driven mode
Parameter 4: minor code for the glitch cause

Event type: eMINIPORT_LAST_BUFFER_RENDERED
Parameter 1: Current linear buffer position    
Parameter 2: the very last WaveRtBufferWritePosition that the driver received    
Parameter 3: 0
Parameter 4: 0

*/
#pragma code_seg()
STDMETHODIMP
CAdapterCommon::WriteEtwEvent
( 
    _In_ EPcMiniportEngineEvent    miniportEventType,
    _In_ ULONGLONG  ullData1,
    _In_ ULONGLONG  ullData2,
    _In_ ULONGLONG  ullData3,
    _In_ ULONGLONG  ullData4
)
{
    NTSTATUS ntStatus = STATUS_SUCCESS;

    if (m_pPortClsEtwHelper)
    {
        ntStatus = m_pPortClsEtwHelper->MiniportWriteEtwEvent( miniportEventType, ullData1, ullData2, ullData3, ullData4) ;
    }
    return ntStatus;
} // WriteEtwEvent

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(void)
CAdapterCommon::SetEtwHelper
( 
    PPORTCLSETWHELPER _pPortClsEtwHelper
)
{
    PAGED_CODE();
    
    SAFE_RELEASE(m_pPortClsEtwHelper);

    m_pPortClsEtwHelper = _pPortClsEtwHelper;

    if (m_pPortClsEtwHelper)
    {
        m_pPortClsEtwHelper->AddRef();
    }
} // SetEtwHelper

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(PCLoopbackRingBuffer)
CAdapterCommon::GetLoopbackBuffer
(
    _In_ eDeviceType DeviceType
)
/*++

Routine Description:

  Returns the kernel ring buffer that belongs to the given endpoint.  Since
  build 10 (v1.1.0) Play and Mic do NOT share a buffer any more:
  - Render Play N -> m_PlayRingN : the audio the system/DAW plays on Play N.
                    Mirrored to user-mode (BaiZeRingN) so WDM-TO-VST can read
                    it (loopback); nothing kernel-side consumes it.
  - Capture Mic N -> m_MicRingN  : filled ONLY by the IPC bridge (BaiZeMicN)
                    from VST-TO-WDM.  Mic N is an independent virtual
                    microphone and is never a copy of Play N.
  Must remain non-paged (called at DISPATCH_LEVEL under spinlocks as well as PASSIVE_LEVEL).

Arguments:

  DeviceType - endpoint device type.

Return Value:

  Pointer to the endpoint's ring buffer, or NULL for invalid types.

--*/
{
    switch (DeviceType)
    {
        case ePlay1Device:
            return &m_PlayRing1;
        case eMic1Device:
            return &m_MicRing1;

        case ePlay2Device:
            return &m_PlayRing2;
        case eMic2Device:
            return &m_MicRing2;

        case ePlay3Device:
            return &m_PlayRing3;
        case eMic3Device:
            return &m_MicRing3;

        case ePlay4Device:
            return &m_PlayRing4;
        case eMic4Device:
            return &m_MicRing4;

        default:
            return NULL;
    }
} // GetLoopbackBuffer

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP
CAdapterCommon::NonDelegatingQueryInterface
( 
    _In_ REFIID                      Interface,
    _COM_Outptr_ PVOID *        Object 
)
/*++

Routine Description:

  QueryInterface routine for AdapterCommon

Arguments:

  Interface - 

  Object -

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    ASSERT(Object);

    if (IsEqualGUIDAligned(Interface, IID_IUnknown))
    {
        *Object = PVOID(PUNKNOWN(PADAPTERCOMMON(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IAdapterCommon))
    {
        *Object = PVOID(PADAPTERCOMMON(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IAdapterPowerManagement))
    {
        *Object = PVOID(PADAPTERPOWERMANAGEMENT(this));
    }
    else
    {
        *Object = NULL;
    }

    if (*Object)
    {
        PUNKNOWN(*Object)->AddRef();
        return STATUS_SUCCESS;
    }

    return STATUS_INVALID_PARAMETER;
} // NonDelegatingQueryInterface

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(void)
CAdapterCommon::SetWaveServiceGroup
( 
    _In_ PSERVICEGROUP            ServiceGroup 
)
/*++

Routine Description:


Arguments:

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::SetWaveServiceGroup]"));
    
    SAFE_RELEASE(m_pServiceGroupWave);

    m_pServiceGroupWave = ServiceGroup;

    if (m_pServiceGroupWave)
    {
        m_pServiceGroupWave->AddRef();
    }
} // SetWaveServiceGroup

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(BOOL)
CAdapterCommon::bDevSpecificRead()
/*++

Routine Description:

  Fetch Device Specific information.

Arguments:

  N/A

Return Value:

    BOOL - Device Specific info

--*/
{
    if (m_pHW)
    {
        return m_pHW->bGetDevSpecific();
    }

    return FALSE;
} // bDevSpecificRead

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::bDevSpecificWrite
(
    _In_  BOOL                    bDevSpecific
)
/*++

Routine Description:

  Store the new value in the Device Specific location.

Arguments:

  bDevSpecific - Value to store

Return Value:

  N/A.

--*/
{
    if (m_pHW)
    {
        m_pHW->bSetDevSpecific(bDevSpecific);
    }
} // DevSpecificWrite

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(INT)
CAdapterCommon::iDevSpecificRead()
/*++

Routine Description:

  Fetch Device Specific information.

Arguments:

  N/A

Return Value:

    INT - Device Specific info

--*/
{
    if (m_pHW)
    {
        return m_pHW->iGetDevSpecific();
    }

    return 0;
} // iDevSpecificRead

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::iDevSpecificWrite
(
    _In_  INT                    iDevSpecific
)
/*++

Routine Description:

  Store the new value in the Device Specific location.

Arguments:

  iDevSpecific - Value to store

Return Value:

  N/A.

--*/
{
    if (m_pHW)
    {
        m_pHW->iSetDevSpecific(iDevSpecific);
    }
} // iDevSpecificWrite

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(UINT)
CAdapterCommon::uiDevSpecificRead()
/*++

Routine Description:

  Fetch Device Specific information.

Arguments:

  N/A

Return Value:

    UINT - Device Specific info

--*/
{
    if (m_pHW)
    {
        return m_pHW->uiGetDevSpecific();
    }

    return 0;
} // uiDevSpecificRead

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::uiDevSpecificWrite
(
    _In_  UINT                    uiDevSpecific
)
/*++

Routine Description:

  Store the new value in the Device Specific location.

Arguments:

  uiDevSpecific - Value to store

Return Value:

  N/A.

--*/
{
    if (m_pHW)
    {
        m_pHW->uiSetDevSpecific(uiDevSpecific);
    }
} // uiDevSpecificWrite

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(BOOL)
CAdapterCommon::MixerMuteRead
(
    _In_  eDeviceType         DeviceType,
    _In_  ULONG               Index,
    _In_  ULONG               Channel
)
/*++

Routine Description:

  Store the new value in mixer register array.

Arguments:

  Index - node id

Return Value:

    BOOL - mixer mute setting for this node

--*/
{
    if (DeviceType >= eMaxDeviceType || Index >= MAX_TOPOLOGY_NODES)
    {
        return 0;
    }
    const ULONG ch = (Channel < 2) ? Channel : 0;
    return (m_MixerMute[DeviceType][Index][ch] != 0) ? TRUE : FALSE;
} // MixerMuteRead

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::MixerMuteWrite
(
    _In_  eDeviceType             DeviceType,
    _In_  ULONG                   Index,
    _In_  ULONG                   Channel,
    _In_  BOOL                    Value
)
/*++

Routine Description:

  Store the new value in mixer register array.

Arguments:

  Index - node id

  Value - new mute settings

Return Value:

  NT status code.

--*/
{
    if (DeviceType >= eMaxDeviceType || Index >= MAX_TOPOLOGY_NODES)
    {
        return;
    }
    const LONG v = Value ? 1 : 0;
    if (Channel == ALL_CHANNELS_ID || Channel >= 2)
    {
        m_MixerMute[DeviceType][Index][0] = v;
        m_MixerMute[DeviceType][Index][1] = v;
    }
    else
    {
        m_MixerMute[DeviceType][Index][Channel] = v;
    }
} // MixerMuteWrite

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(ULONG)
CAdapterCommon::MixerMuxRead() 
/*++

Routine Description:

  Return the mux selection

Arguments:

  Index - node id

  Value - new mute settings

Return Value:

  NT status code.

--*/
{
    if (m_pHW)
    {
        return m_pHW->GetMixerMux();
    }

    return 0;
} // MixerMuxRead

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::MixerMuxWrite
(
    _In_  ULONG                   Index
)
/*++

Routine Description:

  Store the new mux selection

Arguments:

  Index - node id

  Value - new mute settings

Return Value:

  NT status code.

--*/
{
    if (m_pHW)
    {
        m_pHW->SetMixerMux(Index);
    }
} // MixerMuxWrite

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(LONG)
CAdapterCommon::MixerVolumeRead
( 
    _In_  eDeviceType             DeviceType,
    _In_  ULONG                   Index,
    _In_  ULONG                   Channel
)
/*++

Routine Description:

  Return the value in mixer register array.

Arguments:

  Index - node id

  Channel = which channel

Return Value:

    Byte - mixer volume settings for this line

--*/
{
    if (DeviceType >= eMaxDeviceType || Index >= MAX_TOPOLOGY_NODES)
    {
        return 0;
    }
    const ULONG ch = (Channel < 2) ? Channel : 0;
    return m_MixerVolume[DeviceType][Index][ch];
} // MixerVolumeRead

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::MixerVolumeWrite
( 
    _In_  eDeviceType             DeviceType,
    _In_  ULONG                   Index,
    _In_  ULONG                   Channel,
    _In_  LONG                    Value
)
/*++

Routine Description:

  Store the new value in mixer register array.

Arguments:

  Index - node id

  Channel - which channel

  Value - new volume level

Return Value:

    void

--*/
{
    if (DeviceType >= eMaxDeviceType || Index >= MAX_TOPOLOGY_NODES)
    {
        return;
    }
    if (Channel == ALL_CHANNELS_ID || Channel >= 2)
    {
        m_MixerVolume[DeviceType][Index][0] = Value;
        m_MixerVolume[DeviceType][Index][1] = Value;
    }
    else
    {
        m_MixerVolume[DeviceType][Index][Channel] = Value;
    }
} // MixerVolumeWrite

//=============================================================================
// Capture (Mic) endpoint volume / mute -- build 11
//
// Called (PASSIVE_LEVEL) from the MIC topology miniport after a successful
// KSPROPERTY_AUDIO_VOLUMELEVEL / KSPROPERTY_AUDIO_MUTE SET.  The value is kept
// in non-paged memory that the Mic capture stream's timer DPC reads (see
// CMiniportWaveRTStream::ApplyCaptureVolume), so the endpoint volume slider
// really changes the recorded level.
//
// Note: only the *Mic* topology notifies here.  The adapter's "hardware" mixer
// store (m_pHW) is indexed by node id alone, so the Speaker topology's volume
// node (also id 0) would overwrite the Mic's value -- keeping our own copy
// avoids that collision.
//=============================================================================
static ULONG MicCableIndex(_In_ eDeviceType DeviceType)
{
    switch (DeviceType)
    {
        case eMic1Device: return 0;
        case eMic2Device: return 1;
        case eMic3Device: return 2;
        case eMic4Device: return 3;
        default:          return (ULONG)-1;
    }
}

// build 55: called from CMiniportWaveRTStream::SetState (non-paged code).
#pragma code_seg()
STDMETHODIMP_(VOID)
CAdapterCommon::AddMicCaptureRef
(
    _In_ eDeviceType DeviceType,
    _In_ LONG         Delta
)
{
    const ULONG idx = MicCableIndex(DeviceType);
    if (idx >= VIRTUAL_CABLE_COUNT)
    {
        return;
    }
    const LONG prev = InterlockedExchangeAdd((volatile LONG*)&m_MicCaptureCount[idx], Delta);
    LONG now = prev + Delta;
    if (now < 0)
    {
        InterlockedExchange((volatile LONG*)&m_MicCaptureCount[idx], 0);
    }
}

STDMETHODIMP_(BOOLEAN)
CAdapterCommon::IsMicCaptureActive
(
    _In_ ULONG CableIndex
)
{
    if (CableIndex >= VIRTUAL_CABLE_COUNT)
    {
        return FALSE;
    }
    return (InterlockedCompareExchange((volatile LONG*)&m_MicCaptureCount[CableIndex], 0, 0) > 0)
               ? TRUE : FALSE;
}

#pragma code_seg("PAGE")
STDMETHODIMP_(void)
CAdapterCommon::SetCaptureVolume
(
    _In_  eDeviceType             DeviceType,
    _In_  ULONG                   Channel,
    _In_  LONG                    VolumeValue
)
{
    PAGED_CODE();

    const ULONG idx = MicCableIndex(DeviceType);
    if (idx >= VIRTUAL_CABLE_COUNT)
    {
        return;
    }

    VdInitCaptureGainTable();
    const LONG gain = VdVolumeValueToQ16(VolumeValue);

    if (Channel == ALL_CHANNELS_ID || Channel >= 2)
    {
        m_CaptureGainQ16[idx][0] = gain;
        m_CaptureGainQ16[idx][1] = gain;
    }
    else
    {
        m_CaptureGainQ16[idx][Channel] = gain;
    }

    DPF(D_TERSE, ("[SetCaptureVolume] mic=%lu ch=%lu ks=%ld -> Q16 %ld", idx + 1, Channel, VolumeValue, gain));
} // SetCaptureVolume

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(void)
CAdapterCommon::SetCaptureMute
(
    _In_  eDeviceType             DeviceType,
    _In_  ULONG                   Channel,
    _In_  BOOL                    Mute
)
{
    PAGED_CODE();

    const ULONG idx = MicCableIndex(DeviceType);
    if (idx >= VIRTUAL_CABLE_COUNT)
    {
        return;
    }

    const LONG v = Mute ? 1 : 0;
    if (Channel == ALL_CHANNELS_ID || Channel >= 2)
    {
        m_CaptureMute[idx][0] = v;
        m_CaptureMute[idx][1] = v;
    }
    else
    {
        m_CaptureMute[idx][Channel] = v;
    }
    DPF(D_TERSE, ("[SetCaptureMute] mic=%lu ch=%lu mute=%ld", idx + 1, Channel, v));
} // SetCaptureMute

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(volatile LONG *)
CAdapterCommon::GetCaptureGainPtr(_In_ eDeviceType DeviceType)
{
    PAGED_CODE();
    const ULONG idx = MicCableIndex(DeviceType);
    return (idx < VIRTUAL_CABLE_COUNT) ? m_CaptureGainQ16[idx] : NULL;
} // GetCaptureGainPtr

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(volatile LONG *)
CAdapterCommon::GetCaptureMutePtr(_In_ eDeviceType DeviceType)
{
    PAGED_CODE();
    const ULONG idx = MicCableIndex(DeviceType);
    return (idx < VIRTUAL_CABLE_COUNT) ? m_CaptureMute[idx] : NULL;
} // GetCaptureMutePtr

//=============================================================================
// Endpoint format publication -- build 12
//
// Called from CMiniportWaveRTStream::Init (PASSIVE_LEVEL) with the format the
// endpoint's stream actually negotiated.  Two effects:
//   1. the cable's ring learns its frame size, so the overflow logic drops a
//      whole number of frames for ANY format (was hardcoded to 6);
//   2. the cable's IPC mirror header (VD_SHARED_RING) is updated and
//      FormatSerial is bumped, so the plugin converts to/from the right PCM
//      layout instead of assuming 48 kHz / 24-bit / 6-byte frames.
//
// Play N and Mic N own separate rings, so the two directions may run at
// completely different formats/rates at the same time.
//=============================================================================
// build 18: create the eight mirror sections (Init context) -- the MAPPING is
// done later, on the IPC system thread, by VdIpcMapBridge().  See the notes on
// VdIpcCreateBridge for why the two halves must run in different contexts.
//=============================================================================
VOID
CAdapterCommon::InitIpcBridges(void)
{
    PCLoopbackRingBuffer playRings[VIRTUAL_CABLE_COUNT] = { &m_PlayRing1, &m_PlayRing2, &m_PlayRing3, &m_PlayRing4 };
    PCLoopbackRingBuffer micRings[VIRTUAL_CABLE_COUNT]  = { &m_MicRing1,  &m_MicRing2,  &m_MicRing3,  &m_MicRing4  };

    // D2-3 (2026-10-02): ONE non-paged scratch for all eight bridges.
    if (m_IpcScratch == NULL)
    {
        m_IpcScratch = (BYTE*)ExAllocatePool2(POOL_FLAG_NON_PAGED, VD_IPC_MAX_COPY, 'pbVI');
        if (m_IpcScratch == NULL)
        {
            DPF(D_ERROR, ("CAdapterCommon::InitIpcBridges: shared IPC scratch allocation failed"));
            return;
        }
    }

    for (ULONG c = 0; c < VIRTUAL_CABLE_COUNT; ++c)
    {
        // Play ring bridge: mirrored to "Global\BaiZeRingN" (read by WDM-TO-VST).
        NTSTATUS status = VdIpcCreateBridge(&m_Ipc[c], playRings[c], c + 1, VD_RING_NAME_PREFIX,
                                            m_IpcName[c], m_IpcScratch);
        m_IpcCreateStatus[c] = (LONG)status;
        if (!NT_SUCCESS(status))
        {
            DPF(D_ERROR, ("CAdapterCommon::InitIpcBridges: play %lu failed 0x%x", c + 1, status));
        }

        // Mic ring bridge: mirrored to "Global\BaiZeMicN" (written by VST-TO-WDM).
        const ULONG micIndex = VIRTUAL_CABLE_COUNT + c;
        status = VdIpcCreateBridge(&m_Ipc[micIndex], micRings[c], c + 1,
                                   VD_MIC_RING_NAME_PREFIX, m_IpcName[micIndex], m_IpcScratch);
        m_IpcCreateStatus[micIndex] = (LONG)status;
        if (!NT_SUCCESS(status))
        {
            DPF(D_ERROR, ("CAdapterCommon::InitIpcBridges: mic %lu failed 0x%x", c + 1, status));
        }
    }
}

//=============================================================================
// build 18: map the already-created sections and publish the cached formats.
// Runs on the IPC system thread (System process context) -- see VdIpcMapBridge.
//=============================================================================
VOID
CAdapterCommon::MapIpcBridges(void)
{
    m_ActiveSessionMask = VdProbeActiveSessionMask();
    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        NTSTATUS status = VdIpcMapBridge(&m_Ipc[i], m_ActiveSessionMask);
        m_IpcMapStatus[i] = (LONG)status;
        if (!NT_SUCCESS(status))
        {
            DPF(D_ERROR, ("CAdapterCommon::MapIpcBridges: bridge %lu map failed 0x%x", i, status));
        }
    }

    // A stream may already have opened (and recorded its format) before the
    // mappings existed -- publish those formats now.
    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        PublishEndpointFormat(i);
    }

    // build 19: tell user mode what happened (see PublishIpcStatusToRegistry).
    PublishIpcStatusToRegistry();
}

//=============================================================================
// build 19: publish the per-bridge outcome to
//   HKLM\SYSTEM\CurrentControlSet\Services\BaiZeWdmDriver\Parameters\IpcStatus
// so the-IPC-diagnostic.bat can report exactly which step failed and with which NTSTATUS.
// Best effort only: a failure here must never affect the audio path.
//
// build 33: called from the bridge thread through PublishIpcStatusIfChanged() as
// well, so the value a human reads is the CURRENT state (see that function).
//=============================================================================
// build 33: cheap fingerprint of everything IpcStatus reports.  Computed and
// compared by the single IPC system thread, so no lock is needed; it reads only
// non-paged members (the two status arrays and the per-bridge mapping pointer).
LONG
CAdapterCommon::ComputeIpcStatusFingerprint(void)
{
    ULONG fp = 0;

    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        // bit i = "bridge i currently has a usable mapping" (the same value the
        // human-readable "mapped=0xNN" mask is built from).
        fp = (fp * 33u) ^ ((m_Ipc[i].Shared != NULL) ? (1u << i) : 0u);
        // plus both NTSTATUS arrays, so a FAILED retry -- which changes nothing
        // but the error code -- refreshes the report too.
        fp = (fp * 33u) ^ (ULONG)m_IpcCreateStatus[i];
        fp = (fp * 33u) ^ (ULONG)m_IpcMapStatus[i];
        // build 51 (audit #4): owner session / pid changes refresh IpcStatus.
        fp = (fp * 33u) ^ m_Ipc[i].OwnerSession;
        fp = (fp * 33u) ^ m_Ipc[i].OwnerPid;
    }

    return (LONG)fp;
}

// build 33 (IpcStatus self-report): re-publish ONLY when the reported state
// differs from the last published one.  Called from the bridge thread every retry
// round (~0.4 s) -- the registry write itself is a PASSIVE_LEVEL ZwSetValueKey
// that must not run on every 2 ms cycle, hence the cheap fingerprint first.
// PASSIVE_LEVEL only (it inherits the PAGE segment of MapIpcBridges above and may
// perform registry I/O): call it from the bridge thread, never from a DPC.
VOID
CAdapterCommon::PublishIpcStatusIfChanged(void)
{
    const LONG fp = ComputeIpcStatusFingerprint();

    if (m_IpcStatusPublished && fp == m_IpcStatusFingerprint)
    {
        return;                 // nothing changed -> no registry traffic
    }

    PublishIpcStatusToRegistry();
}

#pragma code_seg("PAGE")
VOID
CAdapterCommon::PublishIpcStatusToRegistry(void)
{
    PAGED_CODE();

    WCHAR text[512];
    text[0] = L'\0';

    // build 35: keep the self-report in step with the real build.  The old line
    // also printed a plugin version, but that was a compile-time constant on the
    // DRIVER side -- it could never say which plug-in build was actually
    // installed (it still read "1.2.12" while the VM had 1.2.12, and it would
    // have kept saying so for any later one).  Report the IPC layout generation
    // this driver speaks instead, which IS a property of the driver.
    // (The value is a plain REG_SZ with no pointers in it -- see D1-11 below.)
    RtlStringCchPrintfW(text, 512, L"build=%s ipclayout=%u", L"build61", 2);
    RtlStringCchCatW(text, 512, L" create=");
    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        WCHAR part[16];
        RtlStringCchPrintfW(part, 16, L"%s0x%08lx", (i == 0) ? L"" : L",", (ULONG)m_IpcCreateStatus[i]);
        RtlStringCchCatW(text, 512, part);
    }
    RtlStringCchCatW(text, 512, L" map=");
    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        WCHAR part[16];
        RtlStringCchPrintfW(part, 16, L"%s0x%08lx", (i == 0) ? L"" : L",", (ULONG)m_IpcMapStatus[i]);
        RtlStringCchCatW(text, 512, part);
    }
    // D1-11 (2026-10-02): this used to print the raw kernel pointers
    // ("shared=%p") of every bridge into an HKLM value that any local user can
    // read -- a free KASLR break.  Report a BOOLEAN mask instead: bit i is set
    // when bridge i has a usable mapping.  (Same diagnostic value, no address.)
    RtlStringCchCatW(text, 512, L" mapped=0x");
    {
        ULONG mappedMask = 0;
        for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
        {
            if (m_Ipc[i].Shared != NULL)
            {
                mappedMask |= (1UL << i);
            }
        }
        WCHAR part[16];
        RtlStringCchPrintfW(part, 16, L"%08lx", mappedMask);
        RtlStringCchCatW(text, 512, part);
    }
    RtlStringCchCatW(text, 512, L" ses=");
    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        WCHAR part[16];
        RtlStringCchPrintfW(part, 16, L"%s%lu", (i == 0) ? L"" : L",", m_Ipc[i].OwnerSession);
        RtlStringCchCatW(text, 512, part);
    }
    RtlStringCchCatW(text, 512, L" name1=");
    RtlStringCchCatW(text, 512, m_IpcName[0]);
    RtlStringCchCatW(text, 512, L" name5=");
    RtlStringCchCatW(text, 512, m_IpcName[4]);

    UNICODE_STRING keyName;
    RtlInitUnicodeString(&keyName,
        L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\BaiZeWdmDriver\\Parameters");

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &keyName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hKey = NULL;
    NTSTATUS status = ZwOpenKey(&hKey, KEY_SET_VALUE, &oa);
    if (!NT_SUCCESS(status))
    {
        ULONG disposition = 0;
        status = ZwCreateKey(&hKey, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, &disposition);
    }
    if (!NT_SUCCESS(status))
    {
        DPF(D_ERROR, ("PublishIpcStatusToRegistry: open/create failed 0x%x", status));
        // build 33: remember the state we just tried to report even though the
        // write failed, so a broken registry key cannot turn this into a retry on
        // every single bridge cycle (the next real state change tries again).
        m_IpcStatusFingerprint = ComputeIpcStatusFingerprint();
        m_IpcStatusPublished   = TRUE;
        return;
    }

    UNICODE_STRING valueName;
    RtlInitUnicodeString(&valueName, L"IpcStatus");

    size_t len = 0;
    if (NT_SUCCESS(RtlStringCchLengthW(text, 512, &len)))
    {
        ZwSetValueKey(hKey, &valueName, 0, REG_SZ, (PVOID)text,
                      (ULONG)((len + 1) * sizeof(WCHAR)));
    }
    ZwClose(hKey);

    // build 33: remember what we just reported so PublishIpcStatusIfChanged() can
    // tell a real state change from "nothing new to say".  Only the bridge thread
    // touches these two fields, so no interlocking is required.
    m_IpcStatusFingerprint = ComputeIpcStatusFingerprint();
    m_IpcStatusPublished   = TRUE;
}

//=============================================================================
// build 51 (audit #6): publish the IPC wake/copy/audio-error telemetry block to
// Parameters\IpcStats (REG_SZ).  Called by the IPC thread about every 10 s.
// Only that thread writes the telemetry fields; snapshots are read here on the
// same thread, so no locking is required.
//=============================================================================
#pragma code_seg("PAGE")
VOID
CAdapterCommon::PublishIpcStatsToRegistry(void)
{
    PAGED_CODE();

    WCHAR text[1024];
    text[0] = L'\0';

    const ULONGLONG active = m_IpcStatActiveWakes;
    const ULONGLONG avgUs = active ? ((m_IpcStatIntervalSumHns / active) / 10ULL) : 0;
    const ULONGLONG maxUs = m_IpcStatIntervalMaxHns / 10ULL;

    static const ULONG histBoundUs[14] =
    {
        500, 1000, 1500, 2000, 3000, 5000, 8000,
        10000, 15000, 20000, 30000, 50000, 100000, 999999
    };

    ULONGLONG p95Us = 0, p99Us = 0;
    if (active > 0)
    {
        const ULONGLONG need95 = (active * 95ULL + 99ULL) / 100ULL;
        const ULONGLONG need99 = (active * 99ULL + 99ULL) / 100ULL;
        ULONGLONG cum = 0;
        BOOLEAN got95 = FALSE, got99 = FALSE;
        for (ULONG k = 0; k < 14; ++k)
        {
            cum += m_IpcStatHist[k];
            if (!got95 && cum >= need95)
            {
                p95Us = histBoundUs[k];
                got95 = TRUE;
            }
            if (!got99 && cum >= need99)
            {
                p99Us = histBoundUs[k];
                got99 = TRUE;
            }
        }
        if (!got95) { p95Us = histBoundUs[13]; }
        if (!got99) { p99Us = histBoundUs[13]; }
    }

    const ULONGLONG copyAvgUs = m_IpcStatCopyCount
        ? ((m_IpcStatCopySumHns / m_IpcStatCopyCount) / 10ULL) : 0;
    const ULONGLONG copyMaxUs = m_IpcStatCopyMaxHns / 10ULL;

    // Ring overflow / underrun totals across all eight rings (4 Play + 4 Mic).
    PCLoopbackRingBuffer rings[VD_IPC_BRIDGE_COUNT] =
    {
        &m_PlayRing1, &m_PlayRing2, &m_PlayRing3, &m_PlayRing4,
        &m_MicRing1,  &m_MicRing2,  &m_MicRing3,  &m_MicRing4
    };
    ULONG ovfEvents = 0, undEvents = 0;
    ULONGLONG ovfBytes = 0, undBytes = 0;
    ULONG maxMicCushionMs = 0;
    for (ULONG i = 0; i < VD_IPC_BRIDGE_COUNT; ++i)
    {
        ULONG oe = 0, ue = 0;
        ULONGLONG ob = 0, ub = 0;
        rings[i]->GetAudioErrorStats(&oe, &ob, &ue, &ub);
        ovfEvents += oe;
        ovfBytes += ob;
        undEvents += ue;
        undBytes += ub;
        if (i >= VIRTUAL_CABLE_COUNT)
        {
            const ULONG cms = rings[i]->CushionTargetMs();
            if (cms > maxMicCushionMs)
            {
                maxMicCushionMs = cms;
            }
        }
    }

    RtlStringCchPrintfW(text, RTL_NUMBER_OF(text),
        L"wake=%I64u active=%I64u avg_us=%I64u max_us=%I64u p95_us=%I64u p99_us=%I64u hist=",
        m_IpcStatWakeTotal, active, avgUs, maxUs, p95Us, p99Us);
    for (ULONG k = 0; k < 14; ++k)
    {
        WCHAR part[32];
        RtlStringCchPrintfW(part, RTL_NUMBER_OF(part), L"%s%I64u",
                            (k == 0) ? L"" : L",", m_IpcStatHist[k]);
        RtlStringCchCatW(text, RTL_NUMBER_OF(text), part);
    }

    WCHAR tail[512];
    RtlStringCchPrintfW(tail, RTL_NUMBER_OF(tail),
        L" copy=%I64u copy_avg_us=%I64u copy_max_us=%I64u ovf=%lu ovf_bytes=%I64u und=%lu und_bytes=%I64u micms=%lu tmr=%d,%lu,%lu",
        m_IpcStatCopyCount, copyAvgUs, copyMaxUs,
        ovfEvents, ovfBytes, undEvents, undBytes, maxMicCushionMs,
        (m_IpcTimer != NULL) ? 1 : 0, m_IpcTimerWakes, m_IpcTimerTimeouts);
    RtlStringCchCatW(text, RTL_NUMBER_OF(text), tail);

    UNICODE_STRING keyName;
    RtlInitUnicodeString(&keyName,
        L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\BaiZeWdmDriver\\Parameters");
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &keyName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hKey = NULL;
    NTSTATUS status = ZwOpenKey(&hKey, KEY_SET_VALUE, &oa);
    if (!NT_SUCCESS(status))
    {
        ULONG disposition = 0;
        status = ZwCreateKey(&hKey, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, &disposition);
    }
    if (!NT_SUCCESS(status))
    {
        return;
    }

    UNICODE_STRING valueName;
    RtlInitUnicodeString(&valueName, L"IpcStats");
    size_t len = 0;
    if (NT_SUCCESS(RtlStringCchLengthW(text, RTL_NUMBER_OF(text), &len)))
    {
        ZwSetValueKey(hKey, &valueName, 0, REG_SZ, (PVOID)text,
                      (ULONG)((len + 1) * sizeof(WCHAR)));
    }
    ZwClose(hKey);
}

//=============================================================================
// build 17: publish one endpoint's negotiated format to the plugin.
//=============================================================================
#pragma code_seg()
VOID
CAdapterCommon::PublishEndpointFormat(_In_ ULONG BridgeIndex)
{
    if (BridgeIndex >= VD_IPC_BRIDGE_COUNT)
    {
        return;
    }
    // D1-12 (2026-10-02): M4 -- CONSUME this bridge's dirty bit atomically instead
    // of test-then-clear.  The old sequence was
    //
    //     if (m_EpFormatDirty[i] == 0) return;
    //     ... write the fields ...
    //     m_EpFormatDirty[i] = 0;                 // <-- unconditional
    //
    // with SetEndpointFormat (a stream opening on another CPU) setting the bit in
    // between.  That "set" was then wiped by the unconditional clear, so the new
    // format was NEVER published: the plugin kept decoding with the previous
    // block align (shifted 24-bit frames = noise) for the whole session.
    // InterlockedAnd takes exactly this bridge's bit away; a concurrent set either
    // lands before (we publish it now) or after (the next cycle sees the bit and
    // publishes again) -- never lost.  It also leaves the other bridges' bits
    // alone, which a whole-word InterlockedExchange here would have discarded.
    //
    // P1-2 (build 35): the consume must come LAST.  It used to happen before the
    // three "we cannot publish yet" exits below, so a format negotiated before the
    // mirror section existed (or before a stream had opened the endpoint) had its
    // dirty bit eaten with nothing published -- and nothing sets the bit again, so
    // that endpoint kept advertising the PREVIOUS format for the whole session
    // (a 96000/24 stream written into a header still saying 48000 = pitched
    // playback).  Test the cheap preconditions first, then take the bit.
    VD_IPC_BRIDGE* b = &m_Ipc[BridgeIndex];
    if (m_EpFormatValid[BridgeIndex] == 0)
    {
        return;                        // no stream has opened this endpoint yet
    }
    if (b->Shared == NULL)
    {
        return;                        // no mirror section (IPC unavailable)
    }

    // build 20: the mirror lives in the SYSTEM process's address space -- only
    // touch it from there (this is called from the IPC system thread).
    if (PsGetCurrentProcess() != PsInitialSystemProcess)
    {
        return;
    }

    const BOOLEAN wasDirty =
        (InterlockedAnd(&m_EpFormatDirtyMask, ~(1L << BridgeIndex)) & (1L << BridgeIndex)) != 0;
    if (!wasDirty)
    {
        return;                        // nothing new (called every bridge cycle)
    }

    ULONG sr, ch, bits, align, sub;
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_EpFormatLock, &oldIrql);
        sr    = m_EpFormat[BridgeIndex][0];
        ch    = m_EpFormat[BridgeIndex][1];
        bits  = m_EpFormat[BridgeIndex][2];
        align = m_EpFormat[BridgeIndex][3];
        sub   = m_EpFormat[BridgeIndex][4];
        KeReleaseSpinLock(&m_EpFormatLock, oldIrql);
    }

    // R-4: wrap all shared-header writes in SEH; drop the bridge on a fault.
    __try
    {
        // P2-12: proper even/odd seqlock around format fields so a concurrent reader
        // can never observe a torn mix of old and new SampleRate / BlockAlign.
        LONG curSerial = (LONG)b->Shared->FormatSerial;
        if ((curSerial & 1L) != 0)
        {
            // Recover if a previous header left an odd serial.
            InterlockedIncrement((volatile LONG*)&b->Shared->FormatSerial);
        }
        InterlockedIncrement((volatile LONG*)&b->Shared->FormatSerial);   // odd: write in progress

        b->Shared->SampleRate    = sr;
        b->Shared->Channels      = ch;
        b->Shared->BitsPerSample = bits;
        b->Shared->BlockAlign    = align;
        b->Shared->SubFormat     = sub;
        // build 51 (audit #4): keep the owner-session bits when publishing a format.
        b->Shared->Version       = VD_SHARED_VERSION_MAKE(b->OwnerSession);

        InterlockedIncrement((volatile LONG*)&b->Shared->FormatSerial);   // even: consistent
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        VdIpcDropSection(b);
    }
    // NOTE (D1-12): no "m_EpFormatDirty[BridgeIndex] = 0" here any more -- the
    // bit was already consumed atomically at the top of this function.
}

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::SetEndpointFormat
(
    _In_  eDeviceType     DeviceType,
    _In_  ULONG           SampleRate,
    _In_  ULONG           Channels,
    _In_  ULONG           BitsPerSample,
    _In_  ULONG           BlockAlign,
    _In_  ULONG           SubFormat
)
{
    //
    // build 12: validate before touching anything -- this runs from the endpoint
    // format negotiation path, and a bogus format must never reach the ring or
    // the shared mirror header (a bad block align would break every later copy).
    //
    if (SampleRate < 8000 || SampleRate > 768000)
    {
        DPF(D_TERSE, ("[SetEndpointFormat] rejected rate %lu", SampleRate));
        return;
    }
    // D1-2 (2026-10-02): tighten the same field rules the IPC mirror enforces:
    // Channels in {1,2}, BitsPerSample in {16,24,32}, and BlockAlign exactly
    // Channels * Bits/8.  Anything else is refused before it can reach the ring
    // or the shared header.
    const BOOLEAN channelsOk = (Channels == 1 || Channels == 2);
    const BOOLEAN bitsOk     = (BitsPerSample == 16 || BitsPerSample == 24 ||
                                BitsPerSample == 32);
    if (!channelsOk || !bitsOk)
    {
        DPF(D_TERSE, ("[SetEndpointFormat] rejected ch %lu / bits %lu", Channels, BitsPerSample));
        return;
    }

    // build 33 (L item): the frame size comes from the same macro the format
    // tables use (BZ_FRAME_BYTES in Filters/bzformats.h) instead of repeating the
    // "channels * bits/8" arithmetic here.
    const ULONG expectedAlign = BZ_FRAME_BYTES(Channels, BitsPerSample);
    if (BlockAlign == 0 || expectedAlign == 0 || BlockAlign != expectedAlign)
    {
        DPF(D_TERSE, ("[SetEndpointFormat] rejected align %lu (expected %lu)", BlockAlign, expectedAlign));
        return;
    }
    if (SubFormat != VD_SUBFORMAT_PCM && SubFormat != VD_SUBFORMAT_FLOAT)
    {
        return;
    }

    PCLoopbackRingBuffer ring = GetLoopbackBuffer(DeviceType);
    if (ring == NULL)
    {
        return;
    }

    ring->SetBlockAlign(BlockAlign);

    ULONG bridgeIndex;
    switch (DeviceType)
    {
        case ePlay1Device: bridgeIndex = 0;                     break;
        case ePlay2Device: bridgeIndex = 1;                     break;
        case ePlay3Device: bridgeIndex = 2;                     break;
        case ePlay4Device: bridgeIndex = 3;                     break;
        case eMic1Device:  bridgeIndex = VIRTUAL_CABLE_COUNT + 0; break;
        case eMic2Device:  bridgeIndex = VIRTUAL_CABLE_COUNT + 1; break;
        case eMic3Device:  bridgeIndex = VIRTUAL_CABLE_COUNT + 2; break;
        case eMic4Device:  bridgeIndex = VIRTUAL_CABLE_COUNT + 3; break;
        default:           return;
    }

    // build 17: cache the format first under spinlock so PublishEndpointFormat
    // never observes a torn mix of old and new fields.
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_EpFormatLock, &oldIrql);
        m_EpFormat[bridgeIndex][0] = SampleRate;
        m_EpFormat[bridgeIndex][1] = Channels;
        m_EpFormat[bridgeIndex][2] = BitsPerSample;
        m_EpFormat[bridgeIndex][3] = BlockAlign;
        m_EpFormat[bridgeIndex][4] = SubFormat;
        m_EpFormatValid[bridgeIndex] = 1;
        KeReleaseSpinLock(&m_EpFormatLock, oldIrql);
    }

    // build 20: only mark it dirty -- the actual write happens on the IPC system
    // thread (PublishEndpointFormat), because the mirror view lives in the SYSTEM
    // process's address space and must never be touched from arbitrary contexts
    // (a stream can be opened from any process).
    //
    // D1-12/D2-5 (2026-10-02): a single atomic OR into the shared bitmap.  The
    // bridge thread consumes bits with InterlockedAnd, so a format published on
    // another CPU can no longer be swallowed by an unconditional clear (M4), and
    // eight concurrent opens cost one RMW each instead of racing plain stores.
    InterlockedOr(&m_EpFormatDirtyMask, (LONG)(1UL << bridgeIndex));

    DPF(D_TERSE, ("[SetEndpointFormat] type=%d %lu Hz / %lu ch / %lu bit / align %lu / sub %lu",
                  (int)DeviceType, SampleRate, Channels, BitsPerSample, BlockAlign, SubFormat));
} // SetEndpointFormat

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(LONG)
CAdapterCommon::MixerPeakMeterRead
( 
    _In_  ULONG                   Index,
    _In_  ULONG                   Channel
)
/*++

Routine Description:

  Return the value in mixer register array.

Arguments:

  Index - node id

  Channel = which channel

Return Value:

    Byte - mixer sample peak meter settings for this line

--*/
{
    if (m_pHW)
    {
        return m_pHW->GetMixerPeakMeter(Index, Channel);
    }

    return 0;
} // MixerVolumeRead

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(void)
CAdapterCommon::PowerChangeState
( 
    _In_  POWER_STATE             NewState 
)
/*++

Routine Description:


Arguments:

  NewState - The requested, new power state for the device. 

Return Value:

    void

Note:
  From MSDN:

  To assist the driver, PortCls will pause any active audio streams prior to calling
  this method to place the device in a sleep state. After calling this method, PortCls
  will unpause active audio streams, to wake the device up. Miniports can opt for 
  additional notification by utilizing the IPowerNotify interface.

  The miniport driver must perform the requested change to the device's power state 
  before it returns from the PowerChangeState call. If the miniport driver needs to 
  save or restore any device state before a power-state change, the miniport driver 
  should support the IPowerNotify interface, which allows it to receive advance warning
  of any such change. Before returning from a successful PowerChangeState call, the 
  miniport driver should cache the new power state.

  While the miniport driver is in one of the sleep states (any state other than 
  PowerDeviceD0), it must avoid writing to the hardware. The miniport driver must cache
  any hardware accesses that need to be deferred until the device powers up again. If
  the power state is changing from one of the sleep states to PowerDeviceD0, the 
  miniport driver should perform any deferred hardware accesses after it has powered up
  the device. If the power state is changing from PowerDeviceD0 to a sleep state, the 
  miniport driver can perform any necessary hardware accesses during the PowerChangeState
  call before it powers down the device.

  While powered down, a miniport driver is never asked to create a miniport driver object
  or stream object. PortCls always places the device in the PowerDeviceD0 state before
  calling the miniport driver's NewStream method.
  
--*/
{
    DPF_ENTER(("[CAdapterCommon::PowerChangeState]"));

    // M9 (build 33): this runs in a NON-PAGED segment and used to walk
    // m_SubdeviceCache with no lock while the PAGE-segment Install/Remove paths
    // were inserting into / deleting from the very same list.  The walk now takes
    // m_SubdeviceCacheLock, and ONLY the walk: the collected interfaces are
    // AddRef'ed inside the critical section (a non-paged, inline IUnknown method)
    // and the actual transition is invoked after the lock is released, so a
    // miniport implementation that happens to live in pageable code can never be
    // entered at DISPATCH_LEVEL.  The AddRef also keeps the object alive across
    // that window, which is what makes the traversal safe against a concurrent
    // RemoveCachedSubdevice().
    //
    // Notify all registered miniports of a power state change
    #define VD_MAX_POWER_TARGETS 16      // 8 endpoints today; bound = no stack surprise
    PADAPTERPOWERMANAGEMENT targets[VD_MAX_POWER_TARGETS];
    ULONG  targetCount = 0;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_SubdeviceCacheLock, &oldIrql);

    PLIST_ENTRY le = NULL;
    for (le = m_SubdeviceCache.Flink; le != &m_SubdeviceCache; le = le->Flink)
    {
        MINIPAIR_UNKNOWN *pRecord = CONTAINING_RECORD(le, MINIPAIR_UNKNOWN, ListEntry);

        if (pRecord->PowerInterface != NULL && targetCount < VD_MAX_POWER_TARGETS)
        {
            pRecord->PowerInterface->AddRef();
            targets[targetCount++] = pRecord->PowerInterface;
        }
    }

    KeReleaseSpinLock(&m_SubdeviceCacheLock, oldIrql);

    for (ULONG i = 0; i < targetCount; ++i)
    {
        targets[i]->PowerChangeState(NewState);
        targets[i]->Release();
    }

    // is this actually a state change??
    //
    if (NewState.DeviceState != m_PowerState)
    {
        // switch on new state
        //
        switch (NewState.DeviceState)
        {
            case PowerDeviceD0:
            case PowerDeviceD1:
            case PowerDeviceD2:
            case PowerDeviceD3:
                m_PowerState = NewState.DeviceState;

                DPF
                ( 
                    D_VERBOSE, 
                    ("Entering D%u", ULONG(m_PowerState) - ULONG(PowerDeviceD0)) 
                );

                break;
    
            default:
            
                DPF(D_VERBOSE, ("Unknown Device Power State"));
                break;
        }
    }
} // PowerStateChange

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::QueryDeviceCapabilities
( 
    _Inout_updates_bytes_(sizeof(DEVICE_CAPABILITIES)) PDEVICE_CAPABILITIES    PowerDeviceCaps 
)
/*++

Routine Description:

    Called at startup to get the caps for the device.  This structure provides 
    the system with the mappings between system power state and device power 
    state.  This typically will not need modification by the driver.         

Arguments:

  PowerDeviceCaps - The device's capabilities. 

Return Value:

  NT status code.

--*/
{
    UNREFERENCED_PARAMETER(PowerDeviceCaps);

    DPF_ENTER(("[CAdapterCommon::QueryDeviceCapabilities]"));

    return (STATUS_SUCCESS);
} // QueryDeviceCapabilities

//=============================================================================
#pragma code_seg()
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::QueryPowerChangeState
( 
    _In_  POWER_STATE             NewStateQuery 
)
/*++

Routine Description:

  Query to see if the device can change to this power state 

Arguments:

  NewStateQuery - The requested, new power state for the device

Return Value:

  NT status code.

--*/
{
    NTSTATUS status = STATUS_SUCCESS;

    DPF_ENTER(("[CAdapterCommon::QueryPowerChangeState]"));

    // M9 (build 33): same treatment as PowerChangeState above -- snapshot the
    // interfaces under m_SubdeviceCacheLock (AddRef'ed, because the miniport
    // objects must survive the window), then query them with the lock RELEASED.
    // "query each miniport for it's power state, we're finished if even one indicates
    // it cannot go to this power state."
    #define VD_MAX_QUERY_TARGETS 16
    PADAPTERPOWERMANAGEMENT targets[VD_MAX_QUERY_TARGETS];
    ULONG  targetCount = 0;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_SubdeviceCacheLock, &oldIrql);

    PLIST_ENTRY le = NULL;
    for (le = m_SubdeviceCache.Flink; le != &m_SubdeviceCache; le = le->Flink)
    {
        MINIPAIR_UNKNOWN *pRecord = CONTAINING_RECORD(le, MINIPAIR_UNKNOWN, ListEntry);

        if (pRecord->PowerInterface != NULL && targetCount < VD_MAX_QUERY_TARGETS)
        {
            pRecord->PowerInterface->AddRef();
            targets[targetCount++] = pRecord->PowerInterface;
        }
    }

    KeReleaseSpinLock(&m_SubdeviceCacheLock, oldIrql);

    for (ULONG i = 0; i < targetCount && NT_SUCCESS(status); ++i)
    {
        status = targets[i]->QueryPowerChangeState(NewStateQuery);
    }

    // M9: balance the AddRefs -- done even when the loop bailed out early.
    for (ULONG i = 0; i < targetCount; ++i)
    {
        targets[i]->Release();
    }

    return status;
} // QueryPowerChangeState

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS
CAdapterCommon::CreateAudioInterfaceWithProperties
(
    _In_ PCWSTR ReferenceString,
    _In_opt_ PCWSTR TemplateReferenceString,
    _In_ ULONG cPropertyCount,
    _In_reads_opt_(cPropertyCount) const VIRTUALAUDIODRIVER_DEVPROPERTY *pProperties,
    _Out_ _At_(AudioSymbolicLinkName->Buffer, __drv_allocatesMem(Mem)) PUNICODE_STRING AudioSymbolicLinkName
)
/*++

Routine Description:

Create the audio interface (in disabled mode).

--*/
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::CreateAudioInterfaceWithProperties]"));

    NTSTATUS        ntStatus;
    UNICODE_STRING  referenceString;

    RtlInitUnicodeString(&referenceString, ReferenceString);

    //
    // Reset output value.
    //
    RtlZeroMemory(AudioSymbolicLinkName, sizeof(UNICODE_STRING));

    //
    // Register an audio interface if not already present.
    //
    ntStatus = IoRegisterDeviceInterface(
        GetPhysicalDeviceObject(),
        &KSCATEGORY_AUDIO,
        &referenceString,
        AudioSymbolicLinkName);

    IF_FAILED_ACTION_JUMP(
        ntStatus,
        DPF(D_ERROR, ("CreateAudioInterfaceWithProperties: IoRegisterDeviceInterface(KSCATEGORY_AUDIO): failed, 0x%x", ntStatus)),
        Done);

    //
    // Migrate optional device interface parameters from the template if it exists
    // This is done first, so that any additional parameters in pProperties will override the defaults.
    //
    if (NULL != TemplateReferenceString)
    {
        // Best-effort: copy template device-interface parameters.  If this
        // fails (e.g. a template registry path is missing after a reboot) the
        // endpoint must STILL be created -- the plugins pair endpoints by
        // association GUID, name and kernel reference string, with fallbacks.
        // Do NOT fail device start over an optional property copy.
        ntStatus = MigrateDeviceInterfaceTemplateParameters(AudioSymbolicLinkName, TemplateReferenceString);
        if (!NT_SUCCESS(ntStatus))
        {
            DPF(D_ERROR, ("CreateAudioInterfaceWithProperties: MigrateDeviceInterfaceTemplateParameters(...): non-fatal, 0x%x", ntStatus));
            ntStatus = STATUS_SUCCESS;
        }
    }

    //
    // Set properties on the interface (best-effort as well -- a failure here
    // must not prevent the endpoint from starting).
    //
    ntStatus = VirtualAudioDriverIoSetDeviceInterfacePropertyDataMultiple(AudioSymbolicLinkName, cPropertyCount, pProperties);
    if (!NT_SUCCESS(ntStatus))
    {
        DPF(D_ERROR, ("CreateAudioInterfaceWithProperties: VirtualAudioDriverIoSetDeviceInterfacePropertyDataMultiple(...): non-fatal, 0x%x", ntStatus));
        ntStatus = STATUS_SUCCESS;
    }

    //
    // All done.
    //
    ntStatus = STATUS_SUCCESS;

Done:
    if (!NT_SUCCESS(ntStatus))
    {
        RtlFreeUnicodeString(AudioSymbolicLinkName);
        RtlZeroMemory(AudioSymbolicLinkName, sizeof(UNICODE_STRING));
    }
    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::InstallSubdevice
( 
    _In_opt_        PIRP                                    Irp,
    _In_            PWSTR                                   Name,
    _In_opt_        PWSTR                                   TemplateName,
    _In_            REFGUID                                 PortClassId,
    _In_            REFGUID                                 MiniportClassId,
    _In_opt_        PFNCREATEMINIPORT                       MiniportCreate,
    _In_            ULONG                                   cPropertyCount,
    _In_reads_opt_(cPropertyCount) const VIRTUALAUDIODRIVER_DEVPROPERTY * pProperties,
    _In_opt_        PVOID                                   DeviceContext,
    _In_            PENDPOINT_MINIPAIR                      MiniportPair,
    _In_opt_        PRESOURCELIST                           ResourceList,
    _In_            REFGUID                                 PortInterfaceId,
    _Out_opt_       PUNKNOWN                              * OutPortInterface,
    _Out_opt_       PUNKNOWN                              * OutPortUnknown,
    _Out_opt_       PUNKNOWN                              * OutMiniportUnknown
)
{
/*++

Routine Description:

    This function creates and registers a subdevice consisting of a port       
    driver, a minport driver and a set of resources bound together.  It will   
    also optionally place a pointer to an interface on the port driver in a    
    specified location before initializing the port driver.  This is done so   
    that a common ISR can have access to the port driver during 
    initialization, when the ISR might fire.                                   

Arguments:

    Irp - pointer to the irp object.

    Name - name of the miniport. Passes to PcRegisterSubDevice
 
    PortClassId - port class id. Passed to PcNewPort.

    MiniportClassId - miniport class id. Passed to PcNewMiniport.

    MiniportCreate - pointer to a miniport creation function. If NULL, 
                     PcNewMiniport is used.
                     
    DeviceContext - deviceType specific.

    MiniportPair - endpoint configuration info.    

    ResourceList - pointer to the resource list.

    PortInterfaceId - GUID that represents the port interface.
       
    OutPortInterface - pointer to store the port interface

    OutPortUnknown - pointer to store the unknown port interface.

    OutMiniportUnknown - pointer to store the unknown miniport interface

Return Value:

    NT status code.

--*/
    PAGED_CODE();
    DPF_ENTER(("[InstallSubDevice %S]", Name));

    ASSERT(Name != NULL);
    ASSERT(m_pDeviceObject != NULL);

    NTSTATUS                    ntStatus;
    PPORT                       port            = NULL;
    PUNKNOWN                    miniport        = NULL;
    PADAPTERCOMMON              adapterCommon   = NULL;
    UNICODE_STRING              symbolicLink    = { 0 };

    adapterCommon = PADAPTERCOMMON(this);

    ntStatus = CreateAudioInterfaceWithProperties(Name, TemplateName, cPropertyCount, pProperties, &symbolicLink);
    if (NT_SUCCESS(ntStatus))
    {
        // Currently have no use for the symbolic link
        RtlFreeUnicodeString(&symbolicLink);

        // Create the port driver object
        //
        ntStatus = PcNewPort(&port, PortClassId);
    }

    // Create the miniport object
    //
    if (NT_SUCCESS(ntStatus))
    {
        if (MiniportCreate)
        {
            ntStatus = 
                MiniportCreate
                ( 
                    &miniport,
                    MiniportClassId,
                    NULL,
                    POOL_FLAG_NON_PAGED,
                    adapterCommon,
                    DeviceContext,
                    MiniportPair
                );
        }
        else
        {
            ntStatus = 
                PcNewMiniport
                (
                    (PMINIPORT *) &miniport, 
                    MiniportClassId
                );
        }
    }

    // Init the port driver and miniport in one go.
    //
    if (NT_SUCCESS(ntStatus))
    {
#pragma warning(push)
        // IPort::Init's annotation on ResourceList requires it to be non-NULL.  However,
        // for dynamic devices, we may no longer have the resource list and this should
        // still succeed.
        //
#pragma warning(disable:6387)
        ntStatus = 
            port->Init
            ( 
                m_pDeviceObject,
                Irp,
                miniport,
                adapterCommon,
                ResourceList 
            );
#pragma warning (pop)

        if (NT_SUCCESS(ntStatus))
        {
            // Register the subdevice (port/miniport combination).
            //
            ntStatus = 
                PcRegisterSubdevice
                ( 
                    m_pDeviceObject,
                    Name,
                    port 
                );
        }
    }

    // Deposit the port interfaces if it's needed.
    //
    if (NT_SUCCESS(ntStatus))
    {
        if (OutPortUnknown)
        {
            ntStatus = 
                port->QueryInterface
                ( 
                    IID_IUnknown,
                    (PVOID *)OutPortUnknown 
                );
        }

        if (OutPortInterface)
        {
            ntStatus = 
                port->QueryInterface
                ( 
                    PortInterfaceId,
                    (PVOID *) OutPortInterface 
                );
        }

        if (OutMiniportUnknown)
        {
            ntStatus = 
                miniport->QueryInterface
                ( 
                    IID_IUnknown,
                    (PVOID *)OutMiniportUnknown 
                );
        }

    }

    if (port)
    {
        port->Release();
    }

    if (miniport)
    {
        miniport->Release();
    }

    return ntStatus;
} // InstallSubDevice

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::UnregisterSubdevice
(
    _In_opt_   PUNKNOWN     UnknownPort
)
/*++

Routine Description:

  Unregisters and releases the specified subdevice.

Arguments:

  UnknownPort - Wave or topology port interface.

Return Value:

  NTSTATUS

--*/
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::UnregisterSubdevice]"));

    ASSERT(m_pDeviceObject != NULL);
    
    NTSTATUS                ntStatus            = STATUS_SUCCESS;
    PUNREGISTERSUBDEVICE    unregisterSubdevice = NULL;
    
    if (NULL == UnknownPort)
    {
        return ntStatus;
    }

    //
    // Get the IUnregisterSubdevice interface.
    //
    ntStatus = UnknownPort->QueryInterface( 
        IID_IUnregisterSubdevice,
        (PVOID *)&unregisterSubdevice);

    //
    // Unregister the port object.
    //
    if (NT_SUCCESS(ntStatus))
    {
        ntStatus = unregisterSubdevice->UnregisterSubdevice(
            m_pDeviceObject,
            UnknownPort);

        //
        // Release the IUnregisterSubdevice interface.
        //
        unregisterSubdevice->Release();
    }
    
    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::ConnectTopologies
(
    _In_ PUNKNOWN                   UnknownTopology,
    _In_ PUNKNOWN                   UnknownWave,
    _In_ PHYSICALCONNECTIONTABLE*   PhysicalConnections,
    _In_ ULONG                      PhysicalConnectionCount
)
/*++

Routine Description:

  Connects the bridge pins between the wave and mixer topologies.

Arguments:

Return Value:

  NTSTATUS

--*/
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::ConnectTopologies]"));
    
    ASSERT(m_pDeviceObject != NULL);
    
    NTSTATUS        ntStatus            = STATUS_SUCCESS;

    //
    // register wave <=> topology connections
    // This will connect bridge pins of wave and topology
    // miniports.
    //
    for (ULONG i = 0; i < PhysicalConnectionCount && NT_SUCCESS(ntStatus); i++)
    {
    
        switch(PhysicalConnections[i].eType)
        {
            case CONNECTIONTYPE_TOPOLOGY_OUTPUT:
                ntStatus =
                    PcRegisterPhysicalConnection
                    ( 
                        m_pDeviceObject,
                        UnknownTopology,
                        PhysicalConnections[i].ulTopology,
                        UnknownWave,
                        PhysicalConnections[i].ulWave
                    );
                if (!NT_SUCCESS(ntStatus))
                {
                    DPF(D_TERSE, ("ConnectTopologies: PcRegisterPhysicalConnection(render) failed, 0x%x", ntStatus));
                }
                break;
            case CONNECTIONTYPE_WAVE_OUTPUT:
                ntStatus =
                    PcRegisterPhysicalConnection
                    ( 
                        m_pDeviceObject,
                        UnknownWave,
                        PhysicalConnections[i].ulWave,
                        UnknownTopology,
                        PhysicalConnections[i].ulTopology
                    );
                if (!NT_SUCCESS(ntStatus))
                {
                    DPF(D_TERSE, ("ConnectTopologies: PcRegisterPhysicalConnection(capture) failed, 0x%x", ntStatus));
                }
                break;
        }
    }    

    //
    // Cleanup in case of error.
    //
    if (!NT_SUCCESS(ntStatus))
    {
        // disconnect all connections on error, ignore error code because not all
        // connections may have been made
        DisconnectTopologies(UnknownTopology, UnknownWave, PhysicalConnections, PhysicalConnectionCount);
    }

    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::DisconnectTopologies
(
    _In_ PUNKNOWN                   UnknownTopology,
    _In_ PUNKNOWN                   UnknownWave,
    _In_ PHYSICALCONNECTIONTABLE*   PhysicalConnections,
    _In_ ULONG                      PhysicalConnectionCount
)
/*++

Routine Description:

  Disconnects the bridge pins between the wave and mixer topologies.

Arguments:

Return Value:

  NTSTATUS

--*/
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::DisconnectTopologies]"));
    
    ASSERT(m_pDeviceObject != NULL);
    
    NTSTATUS                        ntStatus                        = STATUS_SUCCESS;
    NTSTATUS                        ntStatus2                       = STATUS_SUCCESS;
    PUNREGISTERPHYSICALCONNECTION   unregisterPhysicalConnection    = NULL;

    //
    // Get the IUnregisterPhysicalConnection interface
    //
    ntStatus = UnknownTopology->QueryInterface( 
        IID_IUnregisterPhysicalConnection,
        (PVOID *)&unregisterPhysicalConnection);
    
    if (NT_SUCCESS(ntStatus))
    { 
        for (ULONG i = 0; i < PhysicalConnectionCount; i++)
        {
            switch(PhysicalConnections[i].eType)
            {
                case CONNECTIONTYPE_TOPOLOGY_OUTPUT:
                    ntStatus =
                        unregisterPhysicalConnection->UnregisterPhysicalConnection(
                            m_pDeviceObject,
                            UnknownTopology,
                            PhysicalConnections[i].ulTopology,
                            UnknownWave,
                            PhysicalConnections[i].ulWave
                        );

                    if (!NT_SUCCESS(ntStatus))
                    {
                        DPF(D_TERSE, ("DisconnectTopologies: UnregisterPhysicalConnection(render) failed, 0x%x", ntStatus));
                    }
                    break;
                case CONNECTIONTYPE_WAVE_OUTPUT:
                    ntStatus2 =
                        unregisterPhysicalConnection->UnregisterPhysicalConnection(
                            m_pDeviceObject,
                            UnknownWave,
                            PhysicalConnections[i].ulWave,
                            UnknownTopology,
                            PhysicalConnections[i].ulTopology
                        );
                    if (!NT_SUCCESS(ntStatus2))
                    {
                        DPF(D_TERSE, ("DisconnectTopologies: UnregisterPhysicalConnection(capture) failed, 0x%x", ntStatus2));
                    }
                    break;
            }

            // cache and return the first error encountered, as it's likely the most relevent
            if (NT_SUCCESS(ntStatus))
            {
                ntStatus = ntStatus2;
            }
        }    
    }
    
    //
    // Release the IUnregisterPhysicalConnection interface.
    //
    SAFE_RELEASE(unregisterPhysicalConnection);

    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS
CAdapterCommon::GetCachedSubdevice
(
    _In_ PWSTR Name,
    _Out_opt_ PUNKNOWN *OutUnknownPort,
    _Out_opt_ PUNKNOWN *OutUnknownMiniport
)
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::GetCachedSubdevice]"));

    // search list, return interface to device if found, fail if not found
    PLIST_ENTRY le = NULL;
    BOOL bFound = FALSE;

    // M9 (build 33): the walk is now serialised against the non-paged power path
    // and against Install/RemoveSubdevice.  Only the walk and the AddRefs happen
    // under the lock (all non-paged); nothing here can block.
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_SubdeviceCacheLock, &oldIrql);

    for (le = m_SubdeviceCache.Flink; le != &m_SubdeviceCache && !bFound; le = le->Flink)
    {
        MINIPAIR_UNKNOWN *pRecord = CONTAINING_RECORD(le, MINIPAIR_UNKNOWN, ListEntry);

        if (0 == wcscmp(Name, pRecord->Name))
        {
            if (OutUnknownPort)
            {
                *OutUnknownPort = pRecord->PortInterface;
                (*OutUnknownPort)->AddRef();
            }

            if (OutUnknownMiniport)
            {
                *OutUnknownMiniport = pRecord->MiniportInterface;
                (*OutUnknownMiniport)->AddRef();
            }

            bFound = TRUE;
        }
    }

    KeReleaseSpinLock(&m_SubdeviceCacheLock, oldIrql);

    return bFound?STATUS_SUCCESS:STATUS_OBJECT_NAME_NOT_FOUND;
}



//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS
CAdapterCommon::CacheSubdevice
(
    _In_ PWSTR Name,
    _In_ PUNKNOWN UnknownPort,
    _In_ PUNKNOWN UnknownMiniport
)
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::CacheSubdevice]"));

    // add the item with this name/interface to the list
    NTSTATUS         ntStatus       = STATUS_SUCCESS;
    MINIPAIR_UNKNOWN *pNewSubdevice = NULL;

    pNewSubdevice = new(POOL_FLAG_NON_PAGED, MINADAPTER_POOLTAG) MINIPAIR_UNKNOWN;

    if (!pNewSubdevice)
    {
        DPF(D_TERSE, ("Insufficient memory to cache subdevice"));
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
    }

    if (NT_SUCCESS(ntStatus))
    {
        memset(pNewSubdevice, 0, sizeof(MINIPAIR_UNKNOWN));

        ntStatus = RtlStringCchCopyW(pNewSubdevice->Name, SIZEOF_ARRAY(pNewSubdevice->Name), Name);
    }

    if (NT_SUCCESS(ntStatus))
    {
        pNewSubdevice->PortInterface = UnknownPort;
        pNewSubdevice->PortInterface->AddRef();

        pNewSubdevice->MiniportInterface = UnknownMiniport;
        pNewSubdevice->MiniportInterface->AddRef();

        // cache the IAdapterPowerManagement interface (if available) from the filter. Some endpoints,
        // like FM and cellular, have their own power requirements that we must track. If this fails,
        // it just means this filter doesn't do power management.
        UnknownMiniport->QueryInterface(IID_IAdapterPowerManagement, (PVOID *)&(pNewSubdevice->PowerInterface));

        // M9 (build 33): insert under the spin lock (the power path walks this list
        // from a non-paged segment).  Prepared fully above, so the locked region is
        // one non-paged list operation.
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SubdeviceCacheLock, &oldIrql);
        InsertTailList(&m_SubdeviceCache, &pNewSubdevice->ListEntry);
        KeReleaseSpinLock(&m_SubdeviceCacheLock, oldIrql);
    }

    if (!NT_SUCCESS(ntStatus))
    {
        if (pNewSubdevice)
        {
            // M9 (build 33): this failure path used to just "delete" the record.
            // The two COM references taken above (and any PowerInterface the
            // QueryInterface handed out) were never released, so every failed
            // cache insert leaked two interface references AND the pool block.
            SAFE_RELEASE(pNewSubdevice->PortInterface);
            SAFE_RELEASE(pNewSubdevice->MiniportInterface);
            SAFE_RELEASE(pNewSubdevice->PowerInterface);
            delete pNewSubdevice;
            pNewSubdevice = NULL;
        }
    }

    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS
CAdapterCommon::RemoveCachedSubdevice
(
    _In_ PWSTR Name
)
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::RemoveCachedSubdevice]"));

    // search list, remove the entry from the list

    PLIST_ENTRY le = NULL;
    BOOL bRemoved = FALSE;
    MINIPAIR_UNKNOWN *pRecord = NULL;

    // M9 (build 33): unlink under the spin lock, release/delete AFTER it.  The lock
    // only guards the list itself -- SAFE_RELEASE calls into PortCls and must not
    // run at DISPATCH_LEVEL.
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_SubdeviceCacheLock, &oldIrql);

    for (le = m_SubdeviceCache.Flink; le != &m_SubdeviceCache && !bRemoved; le = le->Flink)
    {
        MINIPAIR_UNKNOWN *pCandidate = CONTAINING_RECORD(le, MINIPAIR_UNKNOWN, ListEntry);

        if (0 == wcscmp(Name, pCandidate->Name))
        {
            RemoveEntryList(le);
            pRecord = pCandidate;
            bRemoved = TRUE;
            break;
        }
    }

    KeReleaseSpinLock(&m_SubdeviceCacheLock, oldIrql);

    if (pRecord != NULL)
    {
        // M9: the walk above could not touch the interfaces while holding the lock,
        // so the references are dropped here, outside it.
        SAFE_RELEASE(pRecord->PortInterface);
        SAFE_RELEASE(pRecord->MiniportInterface);
        SAFE_RELEASE(pRecord->PowerInterface);
        memset(pRecord->Name, 0, sizeof(pRecord->Name));
        delete pRecord;
    }

    return bRemoved?STATUS_SUCCESS:STATUS_OBJECT_NAME_NOT_FOUND;
}

#pragma code_seg("PAGE")
VOID
CAdapterCommon::EmptySubdeviceCache()
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::EmptySubdeviceCache]"));

    // M9 (build 33): unlink one entry at a time under the lock and release it
    // outside, so the (potentially blocking) Release() calls never happen with the
    // spin lock held.
    for (;;)
    {
        MINIPAIR_UNKNOWN *pRecord = NULL;

        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SubdeviceCacheLock, &oldIrql);

        if (!IsListEmpty(&m_SubdeviceCache))
        {
            PLIST_ENTRY le = RemoveHeadList(&m_SubdeviceCache);
            pRecord = CONTAINING_RECORD(le, MINIPAIR_UNKNOWN, ListEntry);
        }

        KeReleaseSpinLock(&m_SubdeviceCacheLock, oldIrql);

        if (pRecord == NULL)
        {
            break;
        }

        SAFE_RELEASE(pRecord->PortInterface);
        SAFE_RELEASE(pRecord->MiniportInterface);
        SAFE_RELEASE(pRecord->PowerInterface);
        memset(pRecord->Name, 0, sizeof(pRecord->Name));

        delete pRecord;
    }
}

#pragma code_seg("PAGE")
VOID
CAdapterCommon::Cleanup()
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::Cleanup]"));
    EmptySubdeviceCache();
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::InstallEndpointFilters
(
    _In_opt_    PIRP                Irp, 
    _In_        PENDPOINT_MINIPAIR  MiniportPair,
    _In_opt_    PVOID               DeviceContext,
    _Out_opt_   PUNKNOWN *          UnknownTopology,
    _Out_opt_   PUNKNOWN *          UnknownWave,
    _Out_opt_   PUNKNOWN *          UnknownMiniportTopology,
    _Out_opt_   PUNKNOWN *          UnknownMiniportWave
)
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::InstallEndpointFilters]"));
    
    NTSTATUS            ntStatus            = STATUS_SUCCESS;
    PUNKNOWN            unknownTopology     = NULL;
    PUNKNOWN            unknownWave         = NULL;
    BOOL                bTopologyCreated    = FALSE;
    BOOL                bWaveCreated        = FALSE;
    PUNKNOWN            unknownMiniTopo     = NULL;
    PUNKNOWN            unknownMiniWave     = NULL;

    // Initialize output optional parameters if needed
    if (UnknownTopology)
    {
        *UnknownTopology = NULL;
    }

    if (UnknownWave)
    {
        *UnknownWave = NULL;
    }
  
    if (UnknownMiniportTopology)
    {
        *UnknownMiniportTopology = NULL;
    }

    if (UnknownMiniportWave)
    {
        *UnknownMiniportWave = NULL;
    }

    ntStatus = GetCachedSubdevice(MiniportPair->TopoName, &unknownTopology, &unknownMiniTopo);
    if (!NT_SUCCESS(ntStatus) || NULL == unknownTopology || NULL == unknownMiniTopo)
    {
        bTopologyCreated = TRUE;

        // Install Simple Audio Sample topology miniport for the render endpoint.
        //
        ntStatus = InstallSubdevice(Irp,
                                    MiniportPair->TopoName, // make sure this name matches with VIRTUALAUDIODRIVER.<TopoName>.szPname in the inf's [Strings] section
                                    MiniportPair->TemplateTopoName,
                                    CLSID_PortTopology,
                                    CLSID_PortTopology, 
                                    MiniportPair->TopoCreateCallback,
                                    MiniportPair->TopoInterfacePropertyCount,
                                    MiniportPair->TopoInterfaceProperties,
                                    DeviceContext,
                                    MiniportPair,
                                    NULL,
                                    IID_IPortTopology,
                                    NULL,
                                    &unknownTopology,
                                    &unknownMiniTopo
                                    );
        if (NT_SUCCESS(ntStatus))
        {
            ntStatus = CacheSubdevice(MiniportPair->TopoName, unknownTopology, unknownMiniTopo);
        }
    }

    // P1-1.6: do not overwrite an earlier failure (topology install/cache)
    // with the next step's status -- keep the first error and unwind.
    if (NT_SUCCESS(ntStatus))
    {
        ntStatus = GetCachedSubdevice(MiniportPair->WaveName, &unknownWave, &unknownMiniWave);
        if (!NT_SUCCESS(ntStatus) || NULL == unknownWave || NULL == unknownMiniWave)
        {
            bWaveCreated = TRUE;

            // Install Simple Audio Sample wave miniport for the render endpoint.
            //
            ntStatus = InstallSubdevice(Irp,
                                        MiniportPair->WaveName, // make sure this name matches with VIRTUALAUDIODRIVER.<WaveName>.szPname in the inf's [Strings] section
                                        MiniportPair->TemplateWaveName,
                                        CLSID_PortWaveRT,
                                        CLSID_PortWaveRT,   
                                        MiniportPair->WaveCreateCallback,
                                        MiniportPair->WaveInterfacePropertyCount,
                                        MiniportPair->WaveInterfaceProperties,
                                        DeviceContext,
                                        MiniportPair,
                                        NULL,
                                        IID_IPortWaveRT,
                                        NULL, 
                                        &unknownWave,
                                        &unknownMiniWave
                                        );

            if (NT_SUCCESS(ntStatus))
            {
                ntStatus = CacheSubdevice(MiniportPair->WaveName, unknownWave, unknownMiniWave);
            }
        }
    }

    if (NT_SUCCESS(ntStatus) && unknownTopology && unknownWave)
    {
        //
        // register wave <=> topology connections
        // This will connect bridge pins of wave and topology
        // miniports.
        //
        ntStatus = ConnectTopologies(
            unknownTopology,
            unknownWave,
            MiniportPair->PhysicalConnections,
            MiniportPair->PhysicalConnectionCount);
    }

    if (NT_SUCCESS(ntStatus))
    {
        //
        // Set output parameters.
        //
        if (UnknownTopology != NULL && unknownTopology != NULL)
        {
            unknownTopology->AddRef();
            *UnknownTopology = unknownTopology;
        }
        
        if (UnknownWave != NULL && unknownWave != NULL)
        {
            unknownWave->AddRef();
            *UnknownWave = unknownWave;
        }
        if (UnknownMiniportTopology != NULL && unknownMiniTopo != NULL)
        {
            unknownMiniTopo->AddRef();
            *UnknownMiniportTopology = unknownMiniTopo;
        }

        if (UnknownMiniportWave != NULL && unknownMiniWave != NULL)
        {
            unknownMiniWave->AddRef();
            *UnknownMiniportWave = unknownMiniWave;
        }

    }
    else
    {
        if (bTopologyCreated && unknownTopology != NULL)
        {
            UnregisterSubdevice(unknownTopology);
            RemoveCachedSubdevice(MiniportPair->TopoName);
        }
            
        if (bWaveCreated && unknownWave != NULL)
        {
            UnregisterSubdevice(unknownWave);
            RemoveCachedSubdevice(MiniportPair->WaveName);
        }
    }
   
    SAFE_RELEASE(unknownMiniTopo);
    SAFE_RELEASE(unknownTopology);
    SAFE_RELEASE(unknownMiniWave);
    SAFE_RELEASE(unknownWave);

    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::RemoveEndpointFilters
(
    _In_        PENDPOINT_MINIPAIR  MiniportPair,
    _In_opt_    PUNKNOWN            UnknownTopology,
    _In_opt_    PUNKNOWN            UnknownWave
)
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::RemoveEndpointFilters]"));
    
    NTSTATUS    ntStatus   = STATUS_SUCCESS;
    
    if (UnknownTopology != NULL && UnknownWave != NULL)
    {
        ntStatus = DisconnectTopologies(
            UnknownTopology,
            UnknownWave,
            MiniportPair->PhysicalConnections,
            MiniportPair->PhysicalConnectionCount);

        if (!NT_SUCCESS(ntStatus))
        {
            DPF(D_VERBOSE, ("RemoveEndpointFilters: DisconnectTopologies failed: 0x%x", ntStatus));
        }
    }

        
    RemoveCachedSubdevice(MiniportPair->WaveName);

    ntStatus = UnregisterSubdevice(UnknownWave);
    if (!NT_SUCCESS(ntStatus))
    {
        DPF(D_VERBOSE, ("RemoveEndpointFilters: UnregisterSubdevice(wave) failed: 0x%x", ntStatus));
    }

    RemoveCachedSubdevice(MiniportPair->TopoName);

    ntStatus = UnregisterSubdevice(UnknownTopology);
    if (!NT_SUCCESS(ntStatus))
    {
        DPF(D_VERBOSE, ("RemoveEndpointFilters: UnregisterSubdevice(topology) failed: 0x%x", ntStatus));
    }

    //
    // All Done.
    //
    ntStatus = STATUS_SUCCESS;
    
    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::GetFilters
(
    _In_        PENDPOINT_MINIPAIR  MiniportPair,
    _Out_opt_   PUNKNOWN *          UnknownTopologyPort,
    _Out_opt_   PUNKNOWN *          UnknownTopologyMiniport,
    _Out_opt_   PUNKNOWN *          UnknownWavePort,
    _Out_opt_   PUNKNOWN *          UnknownWaveMiniport
)
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::GetFilters]"));
    
    NTSTATUS    ntStatus   = STATUS_SUCCESS; 
    PUNKNOWN            unknownTopologyPort     = NULL;
    PUNKNOWN            unknownTopologyMiniport = NULL;
    PUNKNOWN            unknownWavePort         = NULL;
    PUNKNOWN            unknownWaveMiniport     = NULL;

    // if the client requested the topology filter, find it and return it
    if (UnknownTopologyPort != NULL || UnknownTopologyMiniport != NULL)
    {
        ntStatus = GetCachedSubdevice(MiniportPair->TopoName, &unknownTopologyPort, &unknownTopologyMiniport);
        if (NT_SUCCESS(ntStatus))
        {
            if (UnknownTopologyPort)
            {
                *UnknownTopologyPort = unknownTopologyPort;
            }

            if (UnknownTopologyMiniport)
            {
                *UnknownTopologyMiniport = unknownTopologyMiniport;
            }
        }
    }

    // if the client requested the wave filter, find it and return it
    if (NT_SUCCESS(ntStatus) && (UnknownWavePort != NULL || UnknownWaveMiniport != NULL))
    {
        ntStatus = GetCachedSubdevice(MiniportPair->WaveName, &unknownWavePort, &unknownWaveMiniport);
        if (NT_SUCCESS(ntStatus))
        {
            if (UnknownWavePort)
            {
                *UnknownWavePort = unknownWavePort;
            }

            if (UnknownWaveMiniport)
            {
                *UnknownWaveMiniport = unknownWaveMiniport;
            }
        }
    }

    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CAdapterCommon::SetIdlePowerManagement
(
  _In_  PENDPOINT_MINIPAIR  MiniportPair,
  _In_  BOOL bEnabled
)
{
    PAGED_CODE();
    DPF_ENTER(("[CAdapterCommon::SetIdlePowerManagement]"));

    NTSTATUS      ntStatus   = STATUS_SUCCESS; 
    IUnknown      *pUnknown = NULL;
    PPORTCLSPOWER pPortClsPower = NULL;
    // refcounting disable requests. Each miniport is responsible for calling this in pairs,
    // disable on the first request to disable, enable on the last request to enable.

    // make sure that we always call SetIdlePowerManagment using the IPortClsPower
    // from the requesting port, so we don't cache a reference to a port
    // indefinitely, preventing it from ever unloading.
    ntStatus = GetFilters(MiniportPair, NULL, NULL, &pUnknown, NULL);
    if (NT_SUCCESS(ntStatus))
    {
        ntStatus = 
            pUnknown->QueryInterface
            (
                IID_IPortClsPower,
                (PVOID*) &pPortClsPower
            );
    }

    if (NT_SUCCESS(ntStatus))
    {
        if (bEnabled)
        {
            for (;;)
            {
                LONG cur = InterlockedCompareExchange((volatile LONG*)&m_dwIdleRequests, 0, 0);
                if (cur <= 0)
                {
                    break;
                }
                if (InterlockedCompareExchange((volatile LONG*)&m_dwIdleRequests, cur - 1, cur) == cur)
                {
                    if (cur - 1 == 0)
                    {
                        pPortClsPower->SetIdlePowerManagement(m_pDeviceObject, TRUE);
                    }
                    break;
                }
            }
        }
        else
        {
            LONG prev = InterlockedIncrement((volatile LONG*)&m_dwIdleRequests) - 1;
            if (prev == 0)
            {
                pPortClsPower->SetIdlePowerManagement(m_pDeviceObject, FALSE);
            }
        }
    }

    SAFE_RELEASE(pUnknown);
    SAFE_RELEASE(pPortClsPower);

    return ntStatus;
}

#pragma code_seg("PAGE")
NTSTATUS
CopyRegistryValues(HANDLE _hSourceKey, HANDLE _hDestinationKey)
/*++

Routine Description:

  This method copies the registry values in _hSourceKey to _hDestinationKey.

Return Value:

  NT status code.

--*/
{
    NTSTATUS                    ntStatus = STATUS_SUCCESS;
    PKEY_VALUE_FULL_INFORMATION kvFullInfo = NULL;
    ULONG                       ulFullInfoLength = 0;
    ULONG                       ulFullInfoResultLength = 0;
    PWSTR                       pwstrKeyValueName = NULL;
    UNICODE_STRING              strKeyValueName;
    PAGED_CODE();
    // Allocate the KEY_VALUE_FULL_INFORMATION structure
    ulFullInfoLength = sizeof(KEY_VALUE_FULL_INFORMATION) + MAX_DEVICE_REG_KEY_LENGTH;
    kvFullInfo = (PKEY_VALUE_FULL_INFORMATION)ExAllocatePool2(POOL_FLAG_NON_PAGED, ulFullInfoLength, MINADAPTER_POOLTAG);
    IF_TRUE_ACTION_JUMP(kvFullInfo == NULL, ntStatus = STATUS_INSUFFICIENT_RESOURCES, Exit);

    // Iterate over each value and copy it to the destination
    for (UINT i = 0; NT_SUCCESS(ntStatus); i++)
    {
        // Enumerate the next value
        ntStatus = ZwEnumerateValueKey(_hSourceKey, i, KeyValueFullInformation, kvFullInfo, ulFullInfoLength, &ulFullInfoResultLength);

        // Jump out of this loop if there are no more values
        IF_TRUE_ACTION_JUMP(ntStatus == STATUS_NO_MORE_ENTRIES, ntStatus = STATUS_SUCCESS, Exit);

        // Handle incorrect buffer size
        if (ntStatus == STATUS_BUFFER_TOO_SMALL || ntStatus == STATUS_BUFFER_OVERFLOW)
        {
            // Free and re-allocate the KEY_VALUE_FULL_INFORMATION structure with the correct size
            ExFreePoolWithTag(kvFullInfo, MINADAPTER_POOLTAG);

            ulFullInfoLength = ulFullInfoResultLength;

            kvFullInfo = (PKEY_VALUE_FULL_INFORMATION)ExAllocatePool2(POOL_FLAG_NON_PAGED, ulFullInfoLength, MINADAPTER_POOLTAG);
            IF_TRUE_ACTION_JUMP(kvFullInfo == NULL, ntStatus = STATUS_INSUFFICIENT_RESOURCES, loop_exit);

            // Try to enumerate the current value again
            ntStatus = ZwEnumerateValueKey(_hSourceKey, i, KeyValueFullInformation, kvFullInfo, ulFullInfoLength, &ulFullInfoResultLength);

            // Jump out of this loop if there are no more values
            IF_TRUE_ACTION_JUMP(ntStatus == STATUS_NO_MORE_ENTRIES, ntStatus = STATUS_SUCCESS, Exit);
            IF_FAILED_JUMP(ntStatus, loop_exit);
        }
        else
        {
            IF_FAILED_JUMP(ntStatus, loop_exit);
        }

        // Allocate the key value name string
        pwstrKeyValueName = (PWSTR)ExAllocatePool2(POOL_FLAG_NON_PAGED, kvFullInfo->NameLength + sizeof(WCHAR)*2, MINADAPTER_POOLTAG);
        IF_TRUE_ACTION_JUMP(pwstrKeyValueName == NULL, ntStatus = STATUS_INSUFFICIENT_RESOURCES, loop_exit);

        // Copy the key value name from the full information struct
        RtlStringCbCopyNW(pwstrKeyValueName, kvFullInfo->NameLength + sizeof(WCHAR)*2, kvFullInfo->Name, kvFullInfo->NameLength);

        // Make sure the string is null terminated
        pwstrKeyValueName[(kvFullInfo->NameLength) / sizeof(WCHAR)] = 0;

        // Copy the key value name string to a UNICODE string
        RtlInitUnicodeString(&strKeyValueName, pwstrKeyValueName);

        // M14 (build 33): DataOffset/DataLength are read straight out of the
        // enumerated KEY_VALUE_FULL_INFORMATION -- i.e. whatever the source key
        // contains -- and the old code did
        //     ZwSetValueKey(..., (PVOID)((PUCHAR)kvFullInfo + DataOffset), DataLength)
        // with NO bound against the buffer that ZwEnumerateValueKey actually
        // filled.  A crafted value entry (offset/length past the allocation) made
        // the kernel read out of bounds and hand the bytes to the registry.
        // Clamp both fields to the part of the buffer the enumeration really
        // filled, and skip the value outright when the offset does not even land
        // inside it.
        const ULONG usedLength = min(ulFullInfoResultLength, ulFullInfoLength);
        const ULONG dataOffset = kvFullInfo->DataOffset;
        ULONG       dataLength = kvFullInfo->DataLength;

        if (dataOffset >= usedLength)
        {
            DPF(D_ERROR, ("CopyRegistryValues: DataOffset 0x%lx outside the %lu-byte information buffer -- value skipped",
                          dataOffset, usedLength));
            ntStatus = STATUS_SUCCESS;      // skip this value, keep enumerating
            goto loop_exit;
        }

        if (dataLength > usedLength - dataOffset)
        {
            DPF(D_ERROR, ("CopyRegistryValues: DataLength 0x%lx clamped to 0x%lx",
                          dataLength, usedLength - dataOffset));
            dataLength = usedLength - dataOffset;
        }

        // Write the key value from the source into the destination
        ntStatus = ZwSetValueKey(_hDestinationKey, &strKeyValueName, 0, kvFullInfo->Type, (PVOID)((PUCHAR)kvFullInfo + dataOffset), dataLength);
        IF_FAILED_JUMP(ntStatus, loop_exit);

    loop_exit:
        // Free the key value name string
        if (pwstrKeyValueName)
        {
            ExFreePoolWithTag(pwstrKeyValueName, MINADAPTER_POOLTAG);
            pwstrKeyValueName = NULL;
        }

        // Bail if anything failed
        IF_FAILED_JUMP(ntStatus, Exit);
    }

Exit:
    // Free the KEY_VALUE_FULL_INFORMATION structure
    if (kvFullInfo)
    {
        ExFreePoolWithTag(kvFullInfo, MINADAPTER_POOLTAG);
    }

    return ntStatus;
}

#pragma code_seg("PAGE")
NTSTATUS
CopyRegistryKey(HANDLE _hSourceKey, HANDLE _hDestinationKey, BOOL _bOverwrite = FALSE)
/*++

Routine Description:

  This method recursively copies the registry values in _hSourceKey to _hDestinationKey.
  Set _bOverwrite to indicate whether the first level values are copied or not.
  Normal use is to set false for the initial call, and then all sub paths will be copied.

Return Value:

  NT status code.

--*/
{
    NTSTATUS                ntStatus = STATUS_UNSUCCESSFUL;
    PKEY_BASIC_INFORMATION  kBasicInfo = NULL;
    ULONG                   ulBasicInfoLength = 0;
    ULONG                   ulBasicInfoResultLength = 0;
    ULONG                   ulDisposition = 0;
    PWSTR                   pwstrKeyName = NULL;
    UNICODE_STRING          strKeyName;
    OBJECT_ATTRIBUTES       hCurrentSourceKeyAttributes;
    OBJECT_ATTRIBUTES       hNewDestinationKeyAttributes;
    HANDLE                  hCurrentSourceKey = NULL;
    HANDLE                  hNewDestinationKey = NULL;
    PAGED_CODE();
    // Validate parameters
    IF_TRUE_ACTION_JUMP(_hSourceKey == nullptr, ntStatus = STATUS_INVALID_PARAMETER, Exit);
    IF_TRUE_ACTION_JUMP(_hDestinationKey == nullptr, ntStatus = STATUS_INVALID_PARAMETER, Exit);

    // Allocate the KEY_BASIC_INFORMATION structure
    ulBasicInfoLength = sizeof(KEY_BASIC_INFORMATION) + MAX_DEVICE_REG_KEY_LENGTH;
    kBasicInfo = (PKEY_BASIC_INFORMATION)ExAllocatePool2(POOL_FLAG_NON_PAGED, ulBasicInfoLength, MINADAPTER_POOLTAG);
    IF_TRUE_ACTION_JUMP(kBasicInfo == NULL, ntStatus = STATUS_INSUFFICIENT_RESOURCES, Exit);

    ntStatus = STATUS_SUCCESS;
    // Iterate over each key and copy it
    for (UINT i = 0; NT_SUCCESS(ntStatus); i++)
    {
        // Enumerate the next key
        ntStatus = ZwEnumerateKey(_hSourceKey, i, KeyBasicInformation, kBasicInfo, ulBasicInfoLength, &ulBasicInfoResultLength);

        // Jump out of this loop if there are no more keys
        IF_TRUE_ACTION_JUMP(ntStatus == STATUS_NO_MORE_ENTRIES, ntStatus = STATUS_SUCCESS, copy_values);

        // Handle incorrect buffer size
        if (ntStatus == STATUS_BUFFER_TOO_SMALL || ntStatus == STATUS_BUFFER_OVERFLOW)
        {
            // Free and re-allocate the KEY_BASIC_INFORMATION structure with the correct size.
            ExFreePoolWithTag(kBasicInfo, MINADAPTER_POOLTAG);
            ulBasicInfoLength = ulBasicInfoResultLength;
            kBasicInfo = (PKEY_BASIC_INFORMATION)ExAllocatePool2(POOL_FLAG_NON_PAGED, ulBasicInfoLength, MINADAPTER_POOLTAG);
            IF_TRUE_ACTION_JUMP(kBasicInfo == NULL, ntStatus = STATUS_INSUFFICIENT_RESOURCES, loop_exit);

            // Try to enumerate the current key again.
            ntStatus = ZwEnumerateKey(_hSourceKey, i, KeyBasicInformation, kBasicInfo, ulBasicInfoLength, &ulBasicInfoResultLength);

            // Jump out of this loop if there are no more keys
            IF_TRUE_ACTION_JUMP(ntStatus == STATUS_NO_MORE_ENTRIES, ntStatus = STATUS_SUCCESS, copy_values);
            IF_FAILED_JUMP(ntStatus, loop_exit);
        }
        else
        {
            IF_FAILED_JUMP(ntStatus, loop_exit);
        }

        // Allocate the key name string 
        pwstrKeyName = (PWSTR)ExAllocatePool2(POOL_FLAG_NON_PAGED, kBasicInfo->NameLength + sizeof(WCHAR), MINADAPTER_POOLTAG);
        IF_TRUE_ACTION_JUMP(pwstrKeyName == NULL, ntStatus = STATUS_INSUFFICIENT_RESOURCES, loop_exit);

        // Copy the key name from the basic information struct
        RtlStringCbCopyNW(pwstrKeyName, kBasicInfo->NameLength + sizeof(WCHAR), kBasicInfo->Name, kBasicInfo->NameLength);

        // Make sure the string is null terminated
        pwstrKeyName[(kBasicInfo->NameLength) / sizeof(WCHAR)] = 0;

        // Copy the key name string to a UNICODE string
        RtlInitUnicodeString(&strKeyName, pwstrKeyName);

        // Initialize attributes to open the currently enumerated source key
        InitializeObjectAttributes(&hCurrentSourceKeyAttributes, &strKeyName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, _hSourceKey, NULL);

        // Open the currently enumerated source key
        ntStatus = ZwOpenKey(&hCurrentSourceKey, KEY_READ, &hCurrentSourceKeyAttributes);
        IF_FAILED_JUMP(ntStatus, loop_exit);

        // Initialize attributes to create the new destination key
        InitializeObjectAttributes(&hNewDestinationKeyAttributes, &strKeyName, OBJ_KERNEL_HANDLE, _hDestinationKey, NULL);

        // Create the key at the destination
        ntStatus = ZwCreateKey(&hNewDestinationKey, KEY_WRITE, &hNewDestinationKeyAttributes, 0, NULL, REG_OPTION_NON_VOLATILE, &ulDisposition);
        IF_FAILED_JUMP(ntStatus, loop_exit);

        // Now copy the contents of the currently enumerated key to the destination
        ntStatus = CopyRegistryKey(hCurrentSourceKey, hNewDestinationKey, TRUE);
        IF_FAILED_JUMP(ntStatus, loop_exit);

    loop_exit:
        // Free the key name string
        if (pwstrKeyName)
        {
            ExFreePoolWithTag(pwstrKeyName, MINADAPTER_POOLTAG);
            pwstrKeyName = NULL;
        }

        // Close the current source key
        if (hCurrentSourceKey)
        {
            ZwClose(hCurrentSourceKey);
            hCurrentSourceKey = NULL;
        }

        // Close the new destination key
        if (hNewDestinationKey)
        {
            ZwClose(hNewDestinationKey);
            hNewDestinationKey = NULL;
        }

        // Bail if anything failed
        IF_FAILED_JUMP(ntStatus, Exit);
    }

copy_values:
    // Copy the values 
    if (_bOverwrite)
    {
        ntStatus = CopyRegistryValues(_hSourceKey, _hDestinationKey);
        IF_FAILED_JUMP(ntStatus, Exit);
    }

Exit:
    // Free the basic information structure
    if (kBasicInfo)
    {
        ExFreePoolWithTag(kBasicInfo, MINADAPTER_POOLTAG);
    }
    return ntStatus;
}

#pragma code_seg("PAGE")
NTSTATUS CAdapterCommon::MigrateDeviceInterfaceTemplateParameters
(
    _In_ PUNICODE_STRING    SymbolicLinkName,
    _In_opt_ PCWSTR         TemplateReferenceString
)
/*++

Routine Description:

  This method copies all of the properties from the template interface,
  which is specified in the inf, to the actual interface being used which
  may be dynamically generated at run time. This allows for a driver 
  to reuse a single inf entry for multiple audio endpoints. The primary 
  purpose for this is to allow for sideband audio endpoints to dynamically
  generate the reference string at run time, tied to the peripheral connected,
  while still having a simple static inf entry for setting up apo's or other 
  parameters.

  For example, if you have an interface in your inf defined with reference string
  "SpeakerWave". At runtime you could generate "SpeakerWave-1234ABCDE", and specify
  "SpeakerWave" as the template name. When "SpeakerWave-1234ABCDE" is installed
  we will copy all of the parameters that were specified in the inf for "SpeakerWave"
  over to "SpeakerWave-1234ABCDE". You simply need to specify "SpeakerWave" as the
  "TemplateName" in the ENDPOINT_MINIPAIRS.

  By default, the first level of registry keys are not copied. Only the 2nd level and
  deeper are copied. This way the friendly name and other PNP properties will not
  be modified, but the EP and FX properties will be copied.
  
Return Value:

  NT status code.

--*/

{
    NTSTATUS            ntStatus = STATUS_SUCCESS;
    HANDLE              hDeviceInterfaceParametersKey(NULL);
    HANDLE              hTemplateDeviceInterfaceParametersKey(NULL);
    UNICODE_STRING      TemplateSymbolicLinkName;
    UNICODE_STRING      referenceString;

    PAGED_CODE(); 

    RtlInitUnicodeString(&TemplateSymbolicLinkName, NULL);
    RtlInitUnicodeString(&referenceString, TemplateReferenceString);

    //
    // Register an audio interface if not already present for the template interface, so we can access
    // the registry path. If it's already registered, this simply returns the symbolic link name. 
    // No need to unregister it (there is no mechanism to), and we'll never make it active.
    //
    ntStatus = IoRegisterDeviceInterface(
        GetPhysicalDeviceObject(),
        &KSCATEGORY_AUDIO,
        &referenceString,
        &TemplateSymbolicLinkName);
    if (!NT_SUCCESS(ntStatus))
    {
        DPF(D_ERROR, ("MigrateDeviceInterfaceTemplateParameters: IoRegisterDeviceInterface(template): 0x%x", ntStatus));
        goto Exit;
    }

    // Open the template device interface's registry key path
    ntStatus = IoOpenDeviceInterfaceRegistryKey(&TemplateSymbolicLinkName, GENERIC_READ, &hTemplateDeviceInterfaceParametersKey);
    IF_FAILED_JUMP(ntStatus, Exit);

    // Open the new device interface's registry key path that we plan to activate
    ntStatus = IoOpenDeviceInterfaceRegistryKey(SymbolicLinkName, GENERIC_WRITE, &hDeviceInterfaceParametersKey);
    IF_FAILED_JUMP(ntStatus, Exit);

    // Copy the template device parameters key to the device interface key
    ntStatus = CopyRegistryKey(hTemplateDeviceInterfaceParametersKey, hDeviceInterfaceParametersKey);
    IF_FAILED_JUMP(ntStatus, Exit);

Exit:
    RtlFreeUnicodeString(&TemplateSymbolicLinkName);

    if (hTemplateDeviceInterfaceParametersKey)
    {
        ZwClose(hTemplateDeviceInterfaceParametersKey);
    }

    if (hDeviceInterfaceParametersKey)
    {
        ZwClose(hDeviceInterfaceParametersKey);
    }

    return ntStatus;
}
