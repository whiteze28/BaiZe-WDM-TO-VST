/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    micarray1toptable.h

Abstract:

    Declaration of topology tables for the mic array.

--*/

#ifndef _VIRTUALAUDIODRIVER_MICARRAY1TOPTABLE_H_
#define _VIRTUALAUDIODRIVER_MICARRAY1TOPTABLE_H_

// Permanent bridge-pin Name GUIDs registered via HKR\MediaCategories in the INF
// so the Windows Sound "Levels" tab displays "BaiZe Mic 1..4" even if the user
// renames the outer endpoint device.
DEFINE_GUIDSTRUCT("7B1A2E02-4D8C-4F10-9A02-000000000001", BAIZE_MIC1_PIN_NAME);
#define BAIZE_MIC1_PIN_NAME DEFINE_GUIDNAMED(BAIZE_MIC1_PIN_NAME)

DEFINE_GUIDSTRUCT("7B1A2E02-4D8C-4F10-9A02-000000000002", BAIZE_MIC2_PIN_NAME);
#define BAIZE_MIC2_PIN_NAME DEFINE_GUIDNAMED(BAIZE_MIC2_PIN_NAME)

DEFINE_GUIDSTRUCT("7B1A2E02-4D8C-4F10-9A02-000000000003", BAIZE_MIC3_PIN_NAME);
#define BAIZE_MIC3_PIN_NAME DEFINE_GUIDNAMED(BAIZE_MIC3_PIN_NAME)

DEFINE_GUIDSTRUCT("7B1A2E02-4D8C-4F10-9A02-000000000004", BAIZE_MIC4_PIN_NAME);
#define BAIZE_MIC4_PIN_NAME DEFINE_GUIDNAMED(BAIZE_MIC4_PIN_NAME)

//=============================================================================
static
KSDATARANGE MicArray1TopoPinDataRangesBridge[] =
{
 {
   sizeof(KSDATARANGE),
   0,
   0,
   0,
   STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
   STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
   STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
 }
};

//=============================================================================
static
PKSDATARANGE MicArray1TopoPinDataRangePointersBridge[] =
{
  &MicArray1TopoPinDataRangesBridge[0]
};

//=============================================================================
static
PCPROPERTY_ITEM MicArray1PropertiesVolume[] =
{
    {
    &KSPROPSETID_Audio,
    KSPROPERTY_AUDIO_VOLUMELEVEL,
    KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT,
    PropertyHandler_MicArrayTopology
    }
};

DEFINE_PCAUTOMATION_TABLE_PROP(AutomationMicArray1Volume, MicArray1PropertiesVolume);

//=============================================================================
static
PCPROPERTY_ITEM MicArray1PropertiesMute[] =
{
  {
    &KSPROPSETID_Audio,
    KSPROPERTY_AUDIO_MUTE,
    KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT,
    PropertyHandler_MicArrayTopology
  }
};

DEFINE_PCAUTOMATION_TABLE_PROP(AutomationMicArray1Mute, MicArray1PropertiesMute);

//=============================================================================
static
PCNODE_DESCRIPTOR MicArray1TopologyNodes[] =
{
    // KSNODE_TOPO_VOLUME
    {
      0,                              // Flags
      &AutomationMicArray1Volume,     // AutomationTable
      &KSNODETYPE_VOLUME,             // Type
      &KSAUDFNAME_MIC_VOLUME          // Name
    },
    // KSNODE_TOPO_MUTE
    {
      0,                              // Flags
      &AutomationMicArray1Mute,       // AutomationTable
      &KSNODETYPE_MUTE,               // Type
      &KSAUDFNAME_MIC_MUTE            // Name
    }
};

C_ASSERT(KSNODE_TOPO_VOLUME == 0);
C_ASSERT(KSNODE_TOPO_MUTE == 1);

static
PCCONNECTION_DESCRIPTOR MicArray1TopoMiniportConnections[] =
{
    //  FromNode,                 FromPin,                    ToNode,                 ToPin
    {   PCFILTER_NODE,            KSPIN_TOPO_MIC_ELEMENTS,    KSNODE_TOPO_VOLUME,     1 },
    {   KSNODE_TOPO_VOLUME,       0,                          KSNODE_TOPO_MUTE,       1 },
    {   KSNODE_TOPO_MUTE,         0,                          PCFILTER_NODE,          KSPIN_TOPO_BRIDGE }
};

// Virtual line-level connector (with PKEY_AudioEndpoint_FormFactor = 0x2 in INF
// for the line/RCA icon) and AutomationTable = NULL so Windows reports
// "No jack information available" instead of "Front Panel".
#define DECLARE_BAIZE_MIC_TOPO(N, PinNameGuid)                                  \
static PCPIN_DESCRIPTOR Mic##N##TopoMiniportPins[] =                            \
{                                                                               \
    {                                                                           \
      0, 0, 0, NULL,                                                            \
      {                                                                         \
        0, NULL, 0, NULL,                                                       \
        SIZEOF_ARRAY(MicArray1TopoPinDataRangePointersBridge),                  \
        MicArray1TopoPinDataRangePointersBridge,                                \
        KSPIN_DATAFLOW_IN,                                                      \
        KSPIN_COMMUNICATION_NONE,                                               \
        &KSNODETYPE_LINE_CONNECTOR,                                             \
        &(PinNameGuid),                                                         \
        0                                                                       \
      }                                                                         \
    },                                                                          \
    {                                                                           \
      0, 0, 0, NULL,                                                            \
      {                                                                         \
        0, NULL, 0, NULL,                                                       \
        SIZEOF_ARRAY(MicArray1TopoPinDataRangePointersBridge),                  \
        MicArray1TopoPinDataRangePointersBridge,                                \
        KSPIN_DATAFLOW_OUT,                                                     \
        KSPIN_COMMUNICATION_NONE,                                               \
        &KSCATEGORY_AUDIO,                                                      \
        NULL,                                                                   \
        0                                                                       \
      }                                                                         \
    }                                                                           \
};                                                                              \
static PCFILTER_DESCRIPTOR Mic##N##TopoMiniportFilterDescriptor =               \
{                                                                               \
  0,                                                                            \
  NULL,                                                                         \
  sizeof(PCPIN_DESCRIPTOR),                                                     \
  SIZEOF_ARRAY(Mic##N##TopoMiniportPins),                                       \
  Mic##N##TopoMiniportPins,                                                     \
  sizeof(PCNODE_DESCRIPTOR),                                                    \
  SIZEOF_ARRAY(MicArray1TopologyNodes),                                         \
  MicArray1TopologyNodes,                                                       \
  SIZEOF_ARRAY(MicArray1TopoMiniportConnections),                               \
  MicArray1TopoMiniportConnections,                                             \
  0,                                                                            \
  NULL                                                                          \
}

DECLARE_BAIZE_MIC_TOPO(1, BAIZE_MIC1_PIN_NAME);
DECLARE_BAIZE_MIC_TOPO(2, BAIZE_MIC2_PIN_NAME);
DECLARE_BAIZE_MIC_TOPO(3, BAIZE_MIC3_PIN_NAME);
DECLARE_BAIZE_MIC_TOPO(4, BAIZE_MIC4_PIN_NAME);

#endif // _VIRTUALAUDIODRIVER_MICARRAY1TOPTABLE_H_
