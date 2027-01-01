/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    Common.h

Abstract:
    
    CAdapterCommon class declaration.
--*/

#ifndef _VIRTUALAUDIODRIVER_COMMON_H_
#define _VIRTUALAUDIODRIVER_COMMON_H_

#include "loopback.h"

#define HNSTIME_PER_MILLISECOND 10000

//=============================================================================
// Macros
//=============================================================================

#define UNREFERENCED_VAR(status) \
    status = status 

//-------------------------------------------------------------------------
// Description:
//
// jump to the given label.
//
// Parameters:
//
//      label - [in] label to jump if condition is met
//
#define JUMP(label)                                             \
        goto label;  

//-------------------------------------------------------------------------
// Description:
//
// If the condition evaluates to TRUE, jump to the given label.
//
// Parameters:
//
//      condition - [in] Code that fits in if statement
//      label - [in] label to jump if condition is met
//
#define IF_TRUE_JUMP(condition, label)                          \
    if (condition)                                               \
    {                                                           \
        goto label;                                             \
    }

//-------------------------------------------------------------------------
// Description:
//
// If the condition evaluates to TRUE, perform the given statement
// then jump to the given label.
//
// Parameters:
//
//      condition - [in] Code that fits in if statement
//      action - [in] action to perform in body of if statement
//      label - [in] label to jump if condition is met
//
#define IF_TRUE_ACTION_JUMP(condition, action, label)           \
    if (condition)                                               \
    {                                                           \
        action;                                                 \
        goto label;                                             \
    }
    
//-------------------------------------------------------------------------
// Description:
//
// If the ntStatus is not NT_SUCCESS, perform the given statement then jump to
// the given label.
//
// Parameters:
//
//      ntStatus - [in] Value to check
//      action - [in] action to perform in body of if statement
//      label - [in] label to jump if condition is met
//
#define IF_FAILED_ACTION_JUMP(ntStatus, action, label)          \
        if (!NT_SUCCESS(ntStatus))                              \
        {                                                       \
            action;                                             \
            goto label;                                         \
        }
    
//-------------------------------------------------------------------------
// Description:
//
// If the ntStatus passed is not NT_SUCCESS, jump to the given label.
//
// Parameters:
//
//      ntStatus - [in] Value to check
//      label - [in] label to jump if condition is met
//
#define IF_FAILED_JUMP(ntStatus, label)                         \
    if (!NT_SUCCESS(ntStatus))                                   \
    {                                                           \
        goto label;                                             \
    }

// D1-13 (2026-10-02): every parameter is parenthesised.  Without this,
// "SAFE_RELEASE(a ? b : c)" or an argument with a comma/side effect silently did
// the wrong thing.
#define SAFE_RELEASE(p) { if ((p) != NULL) { (p)->Release(); (p) = nullptr; } }
#define SAFE_DELETE_PTR_WITH_TAG(ptr, tag) { if ((ptr) != NULL) { ExFreePoolWithTag((ptr), (tag)); (ptr) = NULL; } }

// JACKDESC_RGB(r, g, b)
#define JACKDESC_RGB(r, g, b) \
    ((COLORREF)(((r) << 16) | ((g) << 8) | (b)))

// Min/Max defines.
#define MIN(x, y) ((x) < (y) ? (x) : (y))
#define MAX(x, y) ((x) > (y) ? (x) : (y))

// P0-5: operator new/delete (NewDelete.cpp) allocate and free with
// VIRTUALAUDIODRIVER_POOLTAG.  Keep every object pool tag identical to that
// single tag so Driver Verifier pool tracking (0xC4/0xC2) never sees a
// mismatched allocate/free tag.
#define MINWAVERT_POOLTAG           VIRTUALAUDIODRIVER_POOLTAG
#define MINTOPORT_POOLTAG           VIRTUALAUDIODRIVER_POOLTAG
#define MINADAPTER_POOLTAG          VIRTUALAUDIODRIVER_POOLTAG

typedef enum
{
    // Four fully independent virtual cable pairs.  Each cable exposes one
    // render endpoint ("BaiZe Play N") and one capture endpoint ("BaiZe Mic N")
    // that share a single kernel ring buffer: audio rendered to Play N is
    // looped back to Mic N, and the four pairs are completely isolated.
    ePlay1Device,           // Cable 1 render  -> "BaiZe Play 1" (waveplay1)
    eMic1Device,            // Cable 1 capture -> "BaiZe Mic 1"  (wavemic1)
    ePlay2Device,           // Cable 2 render  -> "BaiZe Play 2" (waveplay2)
    eMic2Device,            // Cable 2 capture -> "BaiZe Mic 2"  (wavemic2)
    ePlay3Device,           // Cable 3 render  -> "BaiZe Play 3" (waveplay3)
    eMic3Device,            // Cable 3 capture -> "BaiZe Mic 3"  (wavemic3)
    ePlay4Device,           // Cable 4 render  -> "BaiZe Play 4" (waveplay4)
    eMic4Device,            // Cable 4 capture -> "BaiZe Mic 4"  (wavemic4)

    eMaxDeviceType,
} eDeviceType;

//
// Number of independent virtual cables instantiated by this driver.
//
#define VIRTUAL_CABLE_COUNT 4

//
// Signal processing modes and default formats structs.
//
typedef struct _MODE_AND_DEFAULT_FORMAT {
    GUID            Mode;
    KSDATAFORMAT*   DefaultFormat;
} MODE_AND_DEFAULT_FORMAT, *PMODE_AND_DEFAULT_FORMAT;

//
// Enumeration of the various types of pins implemented in this driver.
//
typedef enum
{
    NoPin,
    BridgePin,
    SystemRenderPin,
    SystemCapturePin,
} PINTYPE;

//
// PIN_DEVICE_FORMATS_AND_MODES
//
//  Used to specify a pin's type (e.g. system, offload, etc.), formats, and
//  modes. Conceptually serves similar purpose as the PCPIN_DESCRIPTOR to
//  define a pin, but is more specific to driver implementation.
//
//  Arrays of these structures follow the same order as the filter's
//  pin descriptor array so that KS pin IDs can serve as an index.
//
typedef struct _PIN_DEVICE_FORMATS_AND_MODES
{
    PINTYPE                             PinType;

    KSDATAFORMAT_WAVEFORMATEXTENSIBLE * WaveFormats;
    ULONG                               WaveFormatsCount;
    
    MODE_AND_DEFAULT_FORMAT *           ModeAndDefaultFormat;
    ULONG                               ModeAndDefaultFormatCount;

} PIN_DEVICE_FORMATS_AND_MODES, *PPIN_DEVICE_FORMATS_AND_MODES;

// forward declaration.
typedef struct _ENDPOINT_MINIPAIR *PENDPOINT_MINIPAIR;

// both wave & topology miniport create function prototypes have this form:
typedef HRESULT (*PFNCREATEMINIPORT)(
    _Out_           PUNKNOWN                              * Unknown,
    _In_            REFCLSID,
    _In_opt_        PUNKNOWN                                UnknownOuter,
    _In_            POOL_FLAGS                              PoolFlags, 
    _In_            PUNKNOWN                                UnknownAdapter,
    _In_opt_        PVOID                                   DeviceContext,
    _In_            PENDPOINT_MINIPAIR                      MiniportPair
);

//=============================================================================
//
//=============================================================================
typedef struct _VIRTUALAUDIODRIVER_DEVPROPERTY {
    const DEVPROPKEY   *PropertyKey;
    DEVPROPTYPE Type;
    ULONG BufferSize;
    __field_bcount_opt(BufferSize) PVOID Buffer;
} VIRTUALAUDIODRIVER_DEVPROPERTY, PVIRTUALAUDIODRIVER_DEVPROPERTY;

#define ENDPOINT_NO_FLAGS                       0x00000000
#define ENDPOINT_CELLULAR_PROVIDER1             0x00000008
#define ENDPOINT_CELLULAR_PROVIDER2             0x00000010

//
// Endpoint miniport pair (wave/topology) descriptor.
//
typedef struct _ENDPOINT_MINIPAIR 
{
    eDeviceType                     DeviceType;

    // Topology miniport.
    PWSTR                           TopoName;               // make sure this or the template name matches with VIRTUALAUDIODRIVER.<TopoName>.szPname in the inf's [Strings] section
    PWSTR                           TemplateTopoName;       // optional template name
    PFNCREATEMINIPORT               TopoCreateCallback;
    PCFILTER_DESCRIPTOR*            TopoDescriptor;
    ULONG                           TopoInterfacePropertyCount;
    const VIRTUALAUDIODRIVER_DEVPROPERTY*       TopoInterfaceProperties;

    // Wave RT miniport.
    PWSTR                           WaveName;               // make sure this or the template name matches with VIRTUALAUDIODRIVER.<WaveName>.szPname in the inf's [Strings] section
    PWSTR                           TemplateWaveName;       // optional template name
    PFNCREATEMINIPORT               WaveCreateCallback;
    PCFILTER_DESCRIPTOR*            WaveDescriptor;
    ULONG                           WaveInterfacePropertyCount;
    const VIRTUALAUDIODRIVER_DEVPROPERTY*       WaveInterfaceProperties;

    USHORT                          DeviceMaxChannels;
    PIN_DEVICE_FORMATS_AND_MODES*   PinDeviceFormatsAndModes;
    ULONG                           PinDeviceFormatsAndModesCount;

    // Miniport physical connections.
    PHYSICALCONNECTIONTABLE*        PhysicalConnections;
    ULONG                           PhysicalConnectionCount;

    // General endpoint flags (one of more ENDPOINT_<flag-type>, see above)
    ULONG                           DeviceFlags;
} ENDPOINT_MINIPAIR;

//=============================================================================
// Defines
//=============================================================================

DEFINE_GUID(IID_IAdapterCommon,
0x7eda2950, 0xbf9f, 0x11d0, 0x87, 0x1f, 0x0, 0xa0, 0xc9, 0x11, 0xb5, 0x44);

//=============================================================================
// Interfaces
//=============================================================================

///////////////////////////////////////////////////////////////////////////////
// IAdapterCommon
//
DECLARE_INTERFACE_(IAdapterCommon, IUnknown)
{
    STDMETHOD_(NTSTATUS,        Init) 
    ( 
        THIS_
        _In_  PDEVICE_OBJECT      DeviceObject 
    ) PURE;

    STDMETHOD_(PDEVICE_OBJECT,  GetDeviceObject)
    (
        THIS
    ) PURE;
    
    STDMETHOD_(PDEVICE_OBJECT,  GetPhysicalDeviceObject)
    (
        THIS
    ) PURE;

    STDMETHOD_(WDFDEVICE,       GetWdfDevice)
    (
        THIS
    ) PURE;

    STDMETHOD_(VOID,            SetWaveServiceGroup) 
    ( 
        THIS_
        _In_ PSERVICEGROUP        ServiceGroup 
    ) PURE;

    STDMETHOD_(BOOL,            bDevSpecificRead)
    (
        THIS_
    ) PURE;

    STDMETHOD_(VOID,            bDevSpecificWrite)
    (
        THIS_
        _In_  BOOL                bDevSpecific
    );

    STDMETHOD_(INT,             iDevSpecificRead)
    (
        THIS_
    ) PURE;

    STDMETHOD_(VOID,            iDevSpecificWrite)
    (
        THIS_
        _In_  INT                 iDevSpecific
    );

    STDMETHOD_(UINT,            uiDevSpecificRead)
    (
        THIS_
    ) PURE;

    STDMETHOD_(VOID,            uiDevSpecificWrite)
    (
        THIS_
        _In_  UINT                uiDevSpecific
    );

    STDMETHOD_(BOOL,            MixerMuteRead)
    (
        THIS_
        _In_  eDeviceType         DeviceType,
        _In_  ULONG               Index,
        _In_  ULONG               Channel
    ) PURE;

    STDMETHOD_(VOID,            MixerMuteWrite)
    (
        THIS_
        _In_  eDeviceType         DeviceType,
        _In_  ULONG               Index,
        _In_  ULONG               Channel,
        _In_  BOOL                Value
    );

    STDMETHOD_(ULONG,           MixerMuxRead)
    (
        THIS
    );

    STDMETHOD_(VOID,            MixerMuxWrite)
    (
        THIS_
        _In_  ULONG               Index
    );

    STDMETHOD_(LONG,            MixerVolumeRead) 
    ( 
        THIS_
        _In_  eDeviceType         DeviceType,
        _In_  ULONG               Index,
        _In_  ULONG               Channel
    ) PURE;

    STDMETHOD_(VOID,            MixerVolumeWrite) 
    ( 
        THIS_
        _In_  eDeviceType         DeviceType,
        _In_  ULONG               Index,
        _In_  ULONG               Channel,
        _In_  LONG                Value 
    ) PURE;
    
    STDMETHOD_(LONG,            MixerPeakMeterRead) 
    ( 
        THIS_
        _In_  ULONG               Index,
        _In_  ULONG               Channel
    ) PURE;

    STDMETHOD_(VOID,            MixerReset) 
    ( 
        THIS 
    ) PURE;

    STDMETHOD_(NTSTATUS,        WriteEtwEvent) 
    ( 
        THIS_ 
        _In_ EPcMiniportEngineEvent    miniportEventType,
        _In_ ULONGLONG  ullData1,
        _In_ ULONGLONG  ullData2,
        _In_ ULONGLONG  ullData3,
        _In_ ULONGLONG  ullData4
    ) PURE;

    STDMETHOD_(VOID,            SetEtwHelper)
    (
        THIS_
        PPORTCLSETWHELPER _pPortClsEtwHelper
    ) PURE;

    // Returns the kernel ring of the given endpoint.  Since build 10 Play and
    // Mic own separate rings: Play N -> PLAY ring (loopback source, mirrored to
    // "Global\\BaiZeRingN"), Mic N -> MIC ring (virtual microphone, fed only by the IPC
    // bridge from VST-TO-WDM via "Global\\BaiZeMicN").
    STDMETHOD_(PCLoopbackRingBuffer, GetLoopbackBuffer)
    (
        THIS_
        _In_ eDeviceType DeviceType
    ) PURE;

    //
    // Capture (Mic) endpoint volume / mute -- build 11.
    //
    // The Mic topology exposes a KS volume node and a KS mute node
    // (KSNODE_TOPO_VOLUME / KSNODE_TOPO_MUTE); Windows and the apps write the
    // endpoint level into them.  Before build 11 those SET requests only updated
    // the adapter's "hardware" store and nothing applied the value to the audio,
    // so the slider (sound panel / TTvoice-chat / ...) had no audible effect.
    // VolumeValue is the raw KS value in 1/65536 dB (0 = 0 dB, -96*65536 = -96 dB).
    //
    STDMETHOD_(void, SetCaptureVolume)
    (
        THIS_
        _In_ eDeviceType DeviceType,
        _In_ ULONG Channel,          // channel index or ALL_CHANNELS_ID
        _In_ LONG  VolumeValue       // KS units: 1/65536 dB
    ) PURE;

    STDMETHOD_(void, SetCaptureMute)
    (
        THIS_
        _In_ eDeviceType DeviceType,
        _In_ ULONG Channel,
        _In_ BOOL  Mute
    ) PURE;

    // Non-paged gain/mute mirrors the capture DPC reads (Q16: 65536 = 0 dB).
    STDMETHOD_(volatile LONG *, GetCaptureGainPtr) (THIS_ _In_ eDeviceType DeviceType) PURE;
    STDMETHOD_(volatile LONG *, GetCaptureMutePtr) (THIS_ _In_ eDeviceType DeviceType) PURE;

    // build 55: number of RUNNING capture streams per Mic cable (0-based cable
    // index 0..3).  The IPC bridge drops VST-TO-WDM audio into the Mic ring only
    // while an application is actually recording; otherwise it discards the
    // mirror backlog instead of overflowing the 512 KB ring forever.
    STDMETHOD_(VOID, AddMicCaptureRef)
    (
        THIS_
        _In_ eDeviceType DeviceType,
        _In_ LONG         Delta
    ) PURE;
    STDMETHOD_(BOOLEAN, IsMicCaptureActive)
    (
        THIS_
        _In_ ULONG CableIndex
    ) PURE;

    //
    // Endpoint format notification -- build 12.
    //
    // Called from CMiniportWaveRTStream::Init at PASSIVE_LEVEL with the format
    // the endpoint's stream actually negotiated (44.1..192 kHz, 16/24/32-bit PCM
    // or 32-bit float -- see the wave tables).  The adapter
    //   * sets the ring's frame size (block align) so the ring drops whole
    //     frames on overflow for any format, and
    //   * publishes the format into the cable's IPC mirror header
    //     (VD_SHARED_RING) and bumps FormatSerial, so the plugin adapts instead
    //     of assuming 48 kHz / 24-bit / 6-byte frames.
    //
    STDMETHOD_(void, SetEndpointFormat)
    (
        THIS_
        _In_ eDeviceType DeviceType,
        _In_ ULONG SampleRate,
        _In_ ULONG Channels,
        _In_ ULONG BitsPerSample,
        _In_ ULONG BlockAlign,
        _In_ ULONG SubFormat        // VD_SUBFORMAT_PCM / VD_SUBFORMAT_FLOAT
    ) PURE;
    
    STDMETHOD_(NTSTATUS,        InstallSubdevice)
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

    STDMETHOD_(NTSTATUS,        UnregisterSubdevice)
    (
        THIS_
        _In_opt_   PUNKNOWN     UnknownPort
    );

    STDMETHOD_(NTSTATUS,        ConnectTopologies)
    (
        THIS_
        _In_ PUNKNOWN                   UnknownTopology,
        _In_ PUNKNOWN                   UnknownWave,
        _In_ PHYSICALCONNECTIONTABLE*   PhysicalConnections,
        _In_ ULONG                      PhysicalConnectionCount
    );

    STDMETHOD_(NTSTATUS,        DisconnectTopologies)
    (
        THIS_
        _In_ PUNKNOWN                   UnknownTopology,
        _In_ PUNKNOWN                   UnknownWave,
        _In_ PHYSICALCONNECTIONTABLE*   PhysicalConnections,
        _In_ ULONG                      PhysicalConnectionCount
    );

    STDMETHOD_(NTSTATUS,        InstallEndpointFilters)
    (
        THIS_
        _In_opt_    PIRP                Irp, 
        _In_        PENDPOINT_MINIPAIR  MiniportPair,
        _In_opt_    PVOID               DeviceContext,
        _Out_opt_   PUNKNOWN *          UnknownTopology,
        _Out_opt_   PUNKNOWN *          UnknownWave,
        _Out_opt_   PUNKNOWN *          UnknownMiniportTopology,
        _Out_opt_   PUNKNOWN *          UnknownMiniportWave
    );

    STDMETHOD_(NTSTATUS,        RemoveEndpointFilters)
    (
        THIS_
        _In_        PENDPOINT_MINIPAIR  MiniportPair,
        _In_opt_    PUNKNOWN            UnknownTopology,
        _In_opt_    PUNKNOWN            UnknownWave
    );

    STDMETHOD_(NTSTATUS,        GetFilters)
    (
        THIS_
        _In_        PENDPOINT_MINIPAIR  MiniportPair,
        _Out_opt_   PUNKNOWN            *UnknownTopologyPort,
        _Out_opt_   PUNKNOWN            *UnknownTopologyMiniport,
        _Out_opt_   PUNKNOWN            *UnknownWavePort,
        _Out_opt_   PUNKNOWN            *UnknownWaveMiniport
    );

    STDMETHOD_(NTSTATUS,        SetIdlePowerManagement)
    (
        THIS_
        _In_        PENDPOINT_MINIPAIR  MiniportPair,
        _In_        BOOL                bEnable
    );

    STDMETHOD_(VOID, Cleanup)();

};

typedef IAdapterCommon *PADAPTERCOMMON;

//=============================================================================
// Function Prototypes
//=============================================================================
NTSTATUS
NewAdapterCommon
( 
    _Out_       PUNKNOWN *              Unknown,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN                UnknownOuter,
    _In_        POOL_FLAGS              PoolFlags
);

#endif  //_VIRTUALAUDIODRIVER_COMMON_H_
