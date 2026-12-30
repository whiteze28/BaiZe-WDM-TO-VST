/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    speakertoptable.h

Abstract:

    Declaration of topology tables.
--*/

#ifndef _VIRTUALAUDIODRIVER_SPEAKERTOPTABLE_H_
#define _VIRTUALAUDIODRIVER_SPEAKERTOPTABLE_H_

// Permanent bridge-pin Name GUIDs registered via HKR\MediaCategories in the INF
// so the Windows Sound "Levels" tab displays "BaiZe Play 1..4" even if the user
// renames the outer endpoint device.
DEFINE_GUIDSTRUCT("7B1A2E01-4D8C-4F10-9A01-000000000001", BAIZE_PLAY1_PIN_NAME);
#define BAIZE_PLAY1_PIN_NAME DEFINE_GUIDNAMED(BAIZE_PLAY1_PIN_NAME)

DEFINE_GUIDSTRUCT("7B1A2E01-4D8C-4F10-9A01-000000000002", BAIZE_PLAY2_PIN_NAME);
#define BAIZE_PLAY2_PIN_NAME DEFINE_GUIDNAMED(BAIZE_PLAY2_PIN_NAME)

DEFINE_GUIDSTRUCT("7B1A2E01-4D8C-4F10-9A01-000000000003", BAIZE_PLAY3_PIN_NAME);
#define BAIZE_PLAY3_PIN_NAME DEFINE_GUIDNAMED(BAIZE_PLAY3_PIN_NAME)

DEFINE_GUIDSTRUCT("7B1A2E01-4D8C-4F10-9A01-000000000004", BAIZE_PLAY4_PIN_NAME);
#define BAIZE_PLAY4_PIN_NAME DEFINE_GUIDNAMED(BAIZE_PLAY4_PIN_NAME)

//=============================================================================
static
KSDATARANGE SpeakerTopoPinDataRangesBridge[] =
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
PKSDATARANGE SpeakerTopoPinDataRangePointersBridge[] =
{
  &SpeakerTopoPinDataRangesBridge[0]
};

//=============================================================================
static
PCPROPERTY_ITEM SpeakerPropertiesVolume[] =
{
    {
    &KSPROPSETID_Audio,
    KSPROPERTY_AUDIO_VOLUMELEVEL,
    KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT,
    PropertyHandler_SpeakerTopology
    }
};

DEFINE_PCAUTOMATION_TABLE_PROP(AutomationSpeakerVolume, SpeakerPropertiesVolume);

//=============================================================================
static
PCPROPERTY_ITEM SpeakerPropertiesMute[] =
{
  {
    &KSPROPSETID_Audio,
    KSPROPERTY_AUDIO_MUTE,
    KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT,
    PropertyHandler_SpeakerTopology
  }
};

DEFINE_PCAUTOMATION_TABLE_PROP(AutomationSpeakerMute, SpeakerPropertiesMute);

//=============================================================================
static
PCNODE_DESCRIPTOR SpeakerTopologyNodes[] =
{
    // KSNODE_TOPO_VOLUME
    {
      0,                              // Flags
      &AutomationSpeakerVolume,     // AutomationTable
      &KSNODETYPE_VOLUME,             // Type
      &KSAUDFNAME_MASTER_VOLUME         // Name
    },
    // KSNODE_TOPO_MUTE
    {
      0,                              // Flags
      &AutomationSpeakerMute,       // AutomationTable
      &KSNODETYPE_MUTE,               // Type
      &KSAUDFNAME_MASTER_MUTE            // Name
    }
};

C_ASSERT(KSNODE_TOPO_VOLUME == 0);
C_ASSERT(KSNODE_TOPO_MUTE == 1);

static
PCCONNECTION_DESCRIPTOR SpeakerTopoMiniportConnections[] =
{
    //  FromNode,                 FromPin,                    ToNode,                 ToPin
    {   PCFILTER_NODE,            KSPIN_TOPO_WAVEOUT_SOURCE,    KSNODE_TOPO_VOLUME,     1 },
    {   KSNODE_TOPO_VOLUME,       0,                          KSNODE_TOPO_MUTE,       1 },
    {   KSNODE_TOPO_MUTE,         0,                          PCFILTER_NODE,          KSPIN_TOPO_LINEOUT_DEST }
};

// AutomationTable is NULL (no KSPROPERTY_JACK_DESCRIPTION) so Windows reports
// "No jack information available" instead of "Front Panel".
#define DECLARE_BAIZE_SPEAKER_TOPO(N, PinNameGuid)                              \
static PCPIN_DESCRIPTOR Play##N##TopoMiniportPins[] =                           \
{                                                                               \
  {                                                                             \
    0, 0, 0, NULL,                                                              \
    {                                                                           \
      0, NULL, 0, NULL,                                                         \
      SIZEOF_ARRAY(SpeakerTopoPinDataRangePointersBridge),                      \
      SpeakerTopoPinDataRangePointersBridge,                                    \
      KSPIN_DATAFLOW_IN,                                                        \
      KSPIN_COMMUNICATION_NONE,                                                 \
      &KSCATEGORY_AUDIO,                                                        \
      NULL,                                                                     \
      0                                                                         \
    }                                                                           \
  },                                                                            \
  {                                                                             \
    0, 0, 0, NULL,                                                              \
    {                                                                           \
      0, NULL, 0, NULL,                                                         \
      SIZEOF_ARRAY(SpeakerTopoPinDataRangePointersBridge),                      \
      SpeakerTopoPinDataRangePointersBridge,                                    \
      KSPIN_DATAFLOW_OUT,                                                       \
      KSPIN_COMMUNICATION_NONE,                                                 \
      &KSNODETYPE_SPEAKER,                                                      \
      &(PinNameGuid),                                                           \
      0                                                                         \
    }                                                                           \
  }                                                                             \
};                                                                              \
static PCFILTER_DESCRIPTOR Play##N##TopoMiniportFilterDescriptor =              \
{                                                                               \
  0,                                                                            \
  NULL,                                                                         \
  sizeof(PCPIN_DESCRIPTOR),                                                     \
  SIZEOF_ARRAY(Play##N##TopoMiniportPins),                                      \
  Play##N##TopoMiniportPins,                                                    \
  sizeof(PCNODE_DESCRIPTOR),                                                    \
  SIZEOF_ARRAY(SpeakerTopologyNodes),                                           \
  SpeakerTopologyNodes,                                                         \
  SIZEOF_ARRAY(SpeakerTopoMiniportConnections),                                 \
  SpeakerTopoMiniportConnections,                                               \
  0,                                                                            \
  NULL                                                                          \
}

DECLARE_BAIZE_SPEAKER_TOPO(1, BAIZE_PLAY1_PIN_NAME);
DECLARE_BAIZE_SPEAKER_TOPO(2, BAIZE_PLAY2_PIN_NAME);
DECLARE_BAIZE_SPEAKER_TOPO(3, BAIZE_PLAY3_PIN_NAME);
DECLARE_BAIZE_SPEAKER_TOPO(4, BAIZE_PLAY4_PIN_NAME);

#endif // _VIRTUALAUDIODRIVER_SPEAKERTOPTABLE_H_
