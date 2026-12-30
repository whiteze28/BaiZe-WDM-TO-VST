/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    bzformats.h

Abstract:

    Shared format table helpers for the virtual cable endpoints (build 12).

    The endpoints accept 24-bit and 32-bit integer PCM stereo at:
      Play: 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz
      Mic : 44.1 / 48 / 88.2 / 96 / 176.4 / 192 kHz (unlocked in build 49)
    The audio engine picks the FIRST entry of each endpoint's format list as the
    shared-mode default, so 48 kHz / 24-bit is deliberately listed first and
    keeps every existing setup behaving exactly as before.

    Because Play N and Mic N own independent rings (build 10), the two
    directions may run at different formats/rates at the same time.  The kernel
    never converts samples: it only copies bytes, the frame size travels with
    the stream (CLoopbackRingBuffer::SetBlockAlign) and the live format is
    published to the plugin through VD_SHARED_RING (FormatSerial + fields).

    Note on the GUIDs: the subtype cannot be passed through a macro parameter
    and handed to STATICGUIDOF() -- the argument would be expanded to
    __uuidof(...) before the token paste (that is a compile error:
    "STATIC___uuidof").  The two subtypes are therefore spelled out as plain
    GUID initializers below.

--*/

#ifndef _VIRTUALAUDIODRIVER_BZFORMATS_H_
#define _VIRTUALAUDIODRIVER_BZFORMATS_H_

// KSDATAFORMAT_SUBTYPE_PCM  = 00000001-0000-0010-8000-00AA00389B71
#define BZ_GUID_PCM                                                         \
    { 0x00000001, 0x0000, 0x0010,                                           \
      { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } }

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = 00000003-0000-0010-8000-00AA00389B71
#define BZ_GUID_FLOAT                                                       \
    { 0x00000003, 0x0000, 0x0010,                                           \
      { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } }

// Bytes per frame ("block align") of a PCM format.
//
// build 33 (L item): this used to be spelled out twice -- once here as
// "2 * (bits) / 8" and once in common.cpp as "Channels * (BitsPerSample / 8)"
// when the adapter validates the negotiated/forced format.  Both places now use
// THIS macro, so what the format table advertises and what the adapter accepts can
// no longer drift apart.  (The IPC copy loop itself does not hardcode anything: it
// uses CLoopbackRingBuffer::BlockAlign(), i.e. the negotiated value -- which, with
// this table, is always 6 = 24-bit stereo.)
#define BZ_FRAME_BYTES(channels, bits)  ((channels) * ((bits) / 8))

// One supported device format: stereo, WAVE_FORMAT_EXTENSIBLE.
#define BZ_FMT_ENTRY(rate, bits, subtypeInitializer)                        \
    {                                                                       \
        {                                                                   \
            sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE),                      \
            0,                                                              \
            0,                                                              \
            0,                                                              \
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),                          \
            subtypeInitializer,                                             \
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)               \
        },                                                                  \
        {                                                                   \
            {                                                               \
                WAVE_FORMAT_EXTENSIBLE,                  /* wFormatTag      */ \
                2,                                       /* nChannels       */ \
                (rate),                                  /* nSamplesPerSec  */ \
                (rate) * BZ_FRAME_BYTES(2, (bits)),      /* nAvgBytesPerSec */ \
                BZ_FRAME_BYTES(2, (bits)),               /* nBlockAlign     */ \
                (bits),                                  /* wBitsPerSample  */ \
                sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)         \
            },                                                              \
            (bits),                              /* wValidBitsPerSample     */ \
            KSAUDIO_SPEAKER_STEREO,              /* dwChannelMask           */ \
            subtypeInitializer                                              \
        }                                                                   \
    }

#define BZ_FMT_PCM(rate, bits)   BZ_FMT_ENTRY(rate, bits, BZ_GUID_PCM)
#define BZ_FMT_FLOAT(rate, bits) BZ_FMT_ENTRY(rate, bits, BZ_GUID_FLOAT)

// 24-bit and 32-bit integer PCM at each sample rate (build 43).
//
// NOTE (build 12 fix): 32-bit IEEE float entries are intentionally NOT listed.
// The data ranges must stay a single PCM range --
// exactly the structure that was proven to install cleanly -- and float would
// need a second KSDATARANGE_AUDIO in the pointer array, which changes how
// PortCls pairs the pin's attribute list.  Float is therefore not negotiable
// (a float request gets STATUS_NO_MATCH); 32-bit PCM is what "32bit" means.
#define BZ_FMT_AT_RATE(rate)                                                \
    BZ_FMT_PCM(rate, 24),                                                   \
    BZ_FMT_PCM(rate, 32)

// 48 kHz / 24-bit first = the preferred shared-mode default format; then
// 48 kHz / 32-bit and all remaining sample rates at 24-bit & 32-bit PCM.
#define BZ_FMT_LIST_DEFAULT_FIRST                                           \
    /* preferred default */                                                 \
    BZ_FMT_PCM(48000, 24),                                                  \
    BZ_FMT_PCM(48000, 32),                                                  \
    /* 44100 */                                                             \
    BZ_FMT_AT_RATE(44100),                                                  \
    /* 48000 */                                                             \
    /* 88200 */                                                             \
    BZ_FMT_AT_RATE(88200),                                                  \
    /* 96000 */                                                             \
    BZ_FMT_AT_RATE(96000),                                                  \
    /* 176400 */                                                            \
    BZ_FMT_AT_RATE(176400),                                                 \
    /* 192000 */                                                            \
    BZ_FMT_AT_RATE(192000)

// Capture pin formats: same 44.1..192 kHz / 24 & 32-bit integer PCM list as Play
// (48 kHz / 24-bit listed first; unlocked to 192 kHz in build 49).
#define BZ_MIC_FMT_LIST_DEFAULT_FIRST   BZ_FMT_LIST_DEFAULT_FIRST

// The lowest/highest sample rate offered by the RENDER data range.
#define BZ_MIN_SAMPLE_RATE      44100
#define BZ_MAX_SAMPLE_RATE      192000

// Highest sample rate offered by the CAPTURE data range (unlocked to 192 kHz in
// build 49; note Windows RAW mode picks the range ceiling until the installer or
// set_default_format_com sets the user-selected default rate/bit depth).
#define BZ_MIC_MAX_SAMPLE_RATE  192000

#endif // _VIRTUALAUDIODRIVER_BZFORMATS_H_
