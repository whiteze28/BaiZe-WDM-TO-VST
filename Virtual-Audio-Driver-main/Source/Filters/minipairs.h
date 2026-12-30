/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    minipairs.h

Abstract:

    Local audio endpoint filter definitions.

    This driver instantiates FOUR independent virtual cables.  Each cable has a
    render endpoint ("BaiZe Play N") and a capture endpoint ("BaiZe Mic N").
    Since build 10 (v1.1.0) the two endpoints own SEPARATE kernel rings
    (CLoopbackRingBuffer, owned by the adapter common object) and are therefore
    completely independent:
      * "BaiZe Play N" writes the cable's PLAY ring.  User-mode (WDM-TO-VST,
        via the named mirror "Global\\BaiZeRingN") reads it as the loopback source.
      * "BaiZe Mic N" reads the cable's MIC ring, which is filled ONLY by the
        IPC bridge from VST-TO-WDM ("Global\\BaiZeMicN") = virtual microphone.
    Play N's audio never reaches Mic N, so Play N and Mic N can be used at the
    same time by different applications without conflicting.  The four cables
    are completely isolated from each other.

--*/

#ifndef _VIRTUALAUDIODRIVER_MINIPAIRS_H_
#define _VIRTUALAUDIODRIVER_MINIPAIRS_H_

#include "speakertopo.h"
#include "speakertoptable.h"
#include "speakerwavtable.h"

#include "micarraytopo.h"
#include "micarray1toptable.h"
#include "micarraywavtable.h"


NTSTATUS
CreateMiniportWaveRTVirtualAudioDriver
(
    _Out_       PUNKNOWN *,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN,
    _In_        POOL_FLAGS,
    _In_        PUNKNOWN,
    _In_opt_    PVOID,
    _In_        PENDPOINT_MINIPAIR
);

NTSTATUS
CreateMiniportTopologyVirtualAudioDriver
(
    _Out_       PUNKNOWN *,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN,
    _In_        POOL_FLAGS,
    _In_        PUNKNOWN,
    _In_opt_    PVOID,
    _In_        PENDPOINT_MINIPAIR
);

//
// Render miniports.
//

/*********************************************************************
* Topology/Wave bridge connection for speaker (internal)             *
*                                                                    *
*              +------+                +------+                      *
*              | Wave |                | Topo |                      *
*              |      |                |      |                      *
* System   --->|0    1|--------------->|0    1|---> Line Out         *
*              |      |                |      |                      *
*              +------+                +------+                      *
*********************************************************************/
static
PHYSICALCONNECTIONTABLE SpeakerTopologyPhysicalConnections[] =
{
    {
        KSPIN_TOPO_WAVEOUT_SOURCE,  // TopologyIn
        KSPIN_WAVE_RENDER3_SOURCE,   // WaveOut
        CONNECTIONTYPE_WAVE_OUTPUT
    }
};

/*********************************************************************
* Virtual Cable 1 - render ("BaiZe Play 1")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Play1Miniports =
{
    ePlay1Device,
    L"TopologyPlay1",                                       // matches KSNAME_TopologyPlay1 in the inf
    NULL,                                                   // optional template name
    CreateMiniportTopologyVirtualAudioDriver,
    &Play1TopoMiniportFilterDescriptor,
    0, NULL,     // Interface properties
    L"WavePlay1",                                           // matches KSNAME_WavePlay1 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &SpeakerWaveMiniportFilterDescriptor,
    0,
    NULL,     // Interface properties
    SPEAKER_DEVICE_MAX_CHANNELS,
    SpeakerPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(SpeakerPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

/*********************************************************************
* Virtual Cable 2 - render ("BaiZe Play 2")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Play2Miniports =
{
    ePlay2Device,
    L"TopologyPlay2",                                       // matches KSNAME_TopologyPlay2 in the inf
    NULL,                                                   // optional template name
    CreateMiniportTopologyVirtualAudioDriver,
    &Play2TopoMiniportFilterDescriptor,
    0, NULL,     // Interface properties
    L"WavePlay2",                                           // matches KSNAME_WavePlay2 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &SpeakerWaveMiniportFilterDescriptor,
    0,
    NULL,     // Interface properties
    SPEAKER_DEVICE_MAX_CHANNELS,
    SpeakerPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(SpeakerPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

/*********************************************************************
* Virtual Cable 3 - render ("BaiZe Play 3")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Play3Miniports =
{
    ePlay3Device,
    L"TopologyPlay3",                                       // matches KSNAME_TopologyPlay3 in the inf
    NULL,                                                   // optional template name
    CreateMiniportTopologyVirtualAudioDriver,
    &Play3TopoMiniportFilterDescriptor,
    0, NULL,     // Interface properties
    L"WavePlay3",                                           // matches KSNAME_WavePlay3 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &SpeakerWaveMiniportFilterDescriptor,
    0,
    NULL,     // Interface properties
    SPEAKER_DEVICE_MAX_CHANNELS,
    SpeakerPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(SpeakerPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

/*********************************************************************
* Virtual Cable 4 - render ("BaiZe Play 4")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Play4Miniports =
{
    ePlay4Device,
    L"TopologyPlay4",                                       // matches KSNAME_TopologyPlay4 in the inf
    NULL,                                                   // optional template name
    CreateMiniportTopologyVirtualAudioDriver,
    &Play4TopoMiniportFilterDescriptor,
    0, NULL,     // Interface properties
    L"WavePlay4",                                           // matches KSNAME_WavePlay4 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &SpeakerWaveMiniportFilterDescriptor,
    0,
    NULL,     // Interface properties
    SPEAKER_DEVICE_MAX_CHANNELS,
    SpeakerPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(SpeakerPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

//
// Capture miniports.
//

/*********************************************************************
* Topology/Wave bridge connection for mic array  1 (front)           *
*                                                                    *
*              +------+    +------+                                  *
*              | Topo |    | Wave |                                  *
*              |      |    |      |                                  *
*  Mic in  --->|0    1|===>|0    1|---> Capture Host Pin             *
*              |      |    |      |                                  *
*              +------+    +------+                                  *
*********************************************************************/
static
PHYSICALCONNECTIONTABLE MicArray1TopologyPhysicalConnections[] =
{
    {
        KSPIN_TOPO_BRIDGE,          // TopologyOut
        KSPIN_WAVE_BRIDGE,          // WaveIn
        CONNECTIONTYPE_TOPOLOGY_OUTPUT
    }
};

/*********************************************************************
* Virtual Cable 1 - capture ("BaiZe Mic 1")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Mic1Miniports =
{
    eMic1Device,
    L"TopologyMic1",                                        // matches KSNAME_TopologyMic1 in the inf
    NULL,                                                   // optional template name
    CreateMicArrayMiniportTopology,
    &Mic1TopoMiniportFilterDescriptor,
    0, NULL,             // Interface properties
    L"WaveMic1",                                            // matches KSNAME_WaveMic1 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &MicArrayWaveMiniportFilterDescriptor,
    0,
    NULL,             // Interface properties
    MICARRAY_DEVICE_MAX_CHANNELS,
    MicArrayPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(MicArrayPinDeviceFormatsAndModes),
    MicArray1TopologyPhysicalConnections,
    SIZEOF_ARRAY(MicArray1TopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

/*********************************************************************
* Virtual Cable 2 - capture ("BaiZe Mic 2")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Mic2Miniports =
{
    eMic2Device,
    L"TopologyMic2",                                        // matches KSNAME_TopologyMic2 in the inf
    NULL,                                                   // optional template name
    CreateMicArrayMiniportTopology,
    &Mic2TopoMiniportFilterDescriptor,
    0, NULL,             // Interface properties
    L"WaveMic2",                                            // matches KSNAME_WaveMic2 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &MicArrayWaveMiniportFilterDescriptor,
    0,
    NULL,             // Interface properties
    MICARRAY_DEVICE_MAX_CHANNELS,
    MicArrayPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(MicArrayPinDeviceFormatsAndModes),
    MicArray1TopologyPhysicalConnections,
    SIZEOF_ARRAY(MicArray1TopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

/*********************************************************************
* Virtual Cable 3 - capture ("BaiZe Mic 3")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Mic3Miniports =
{
    eMic3Device,
    L"TopologyMic3",                                        // matches KSNAME_TopologyMic3 in the inf
    NULL,                                                   // optional template name
    CreateMicArrayMiniportTopology,
    &Mic3TopoMiniportFilterDescriptor,
    0, NULL,             // Interface properties
    L"WaveMic3",                                            // matches KSNAME_WaveMic3 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &MicArrayWaveMiniportFilterDescriptor,
    0,
    NULL,             // Interface properties
    MICARRAY_DEVICE_MAX_CHANNELS,
    MicArrayPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(MicArrayPinDeviceFormatsAndModes),
    MicArray1TopologyPhysicalConnections,
    SIZEOF_ARRAY(MicArray1TopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

/*********************************************************************
* Virtual Cable 4 - capture ("BaiZe Mic 4")                          *
*********************************************************************/
static
ENDPOINT_MINIPAIR Mic4Miniports =
{
    eMic4Device,
    L"TopologyMic4",                                        // matches KSNAME_TopologyMic4 in the inf
    NULL,                                                   // optional template name
    CreateMicArrayMiniportTopology,
    &Mic4TopoMiniportFilterDescriptor,
    0, NULL,             // Interface properties
    L"WaveMic4",                                            // matches KSNAME_WaveMic4 in the inf
    NULL,                                                   // optional template name
    CreateMiniportWaveRTVirtualAudioDriver,
    &MicArrayWaveMiniportFilterDescriptor,
    0,
    NULL,             // Interface properties
    MICARRAY_DEVICE_MAX_CHANNELS,
    MicArrayPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(MicArrayPinDeviceFormatsAndModes),
    MicArray1TopologyPhysicalConnections,
    SIZEOF_ARRAY(MicArray1TopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};


//=============================================================================
//
// Render miniport pairs.
//
static
PENDPOINT_MINIPAIR  g_RenderEndpoints[] =
{
    &Play1Miniports,
    &Play2Miniports,
    &Play3Miniports,
    &Play4Miniports,
};

#define g_cRenderEndpoints  (SIZEOF_ARRAY(g_RenderEndpoints))

//=============================================================================
//
// Capture miniport pairs.
//
static
PENDPOINT_MINIPAIR  g_CaptureEndpoints[] =
{
    &Mic1Miniports,
    &Mic2Miniports,
    &Mic3Miniports,
    &Mic4Miniports,
};

#define g_cCaptureEndpoints (SIZEOF_ARRAY(g_CaptureEndpoints))

//=============================================================================
//
// Total miniports = # endpoints * 2 (topology + wave).
// 8 endpoints (4 Play + 4 Mic) * 2 = 16.
//
#define g_MaxMiniports  ((g_cRenderEndpoints + g_cCaptureEndpoints) * 2)

#endif // _VIRTUALAUDIODRIVER_MINIPAIRS_H_
