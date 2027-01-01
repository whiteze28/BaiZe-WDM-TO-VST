/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    minwavertstream.h

Abstract:

    Definition of wavert miniport class.
--*/

#ifndef _VIRTUALAUDIODRIVER_MINWAVERTSTREAM_H_
#define _VIRTUALAUDIODRIVER_MINWAVERTSTREAM_H_

#include "ToneGenerator.h"
#include "loopback.h"

//
// Structure to store notifications events in a protected list
//
typedef struct _NotificationListEntry
{
    LIST_ENTRY  ListEntry;
    PKEVENT     NotificationEvent;
} NotificationListEntry;

EXT_CALLBACK   TimerNotifyRT;

//=============================================================================
// Referenced Forward
//=============================================================================
class CMiniportWaveRT;
typedef CMiniportWaveRT *PCMiniportWaveRT;

//=============================================================================
// Classes
//=============================================================================
///////////////////////////////////////////////////////////////////////////////
// CMiniportWaveRTStream 
// 
class CMiniportWaveRTStream : 
    public IDrmAudioStream,
    public IMiniportWaveRTStreamNotification,
    public IMiniportWaveRTInputStream,
    public IMiniportWaveRTOutputStream,
    public CUnknown
{
protected:
    PPORTWAVERTSTREAM           m_pPortStream;
    LIST_ENTRY                  m_NotificationList;
    PEX_TIMER                   m_pNotificationTimer;
    ULONG                       m_ulNotificationIntervalMs;
    ULONGLONG                   m_ullNotificationIntervalHns;
    ULONG                       m_ulCurrentWritePosition;
    LONG                        m_IsCurrentWritePositionUpdated;
    
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMiniportWaveRTStream);
    ~CMiniportWaveRTStream();

    IMP_IMiniportWaveRTStream;
    IMP_IMiniportWaveRTStreamNotification;
    IMP_IMiniportWaveRTInputStream;
    IMP_IMiniportWaveRTOutputStream;
    IMP_IMiniportWaveRT;
    IMP_IDrmAudioStream;

    NTSTATUS                    Init
    ( 
        _In_  PCMiniportWaveRT    Miniport,
        _In_  PPORTWAVERTSTREAM   Stream,
        _In_  ULONG               Channel,
        _In_  BOOLEAN             Capture,
        _In_  PKSDATAFORMAT       DataFormat,
        _In_  GUID                SignalProcessingMode
    );

    // Friends
    friend class                CMiniportWaveRT;
    friend EXT_CALLBACK         TimerNotifyRT;
protected:
    CMiniportWaveRT*            m_pMiniport;
    ULONG                       m_ulPin;
    BOOLEAN                     m_bCapture;
    BOOLEAN                     m_bCaptureRefHeld;   // build 55: AdapterCommon Mic capture RUN ref held
    BOOLEAN                     m_bUnregisterStream;
    ULONG                       m_ulDmaBufferSize;
    BYTE*                       m_pDmaBuffer;
    ULONG                       m_ulNotificationsPerBuffer;
    KSSTATE                     m_KsState;
    PKTIMER                     m_pTimer;
    // D1-13 (2026-10-02): PRKDPC m_pDpc was removed -- it was allocated in Init()
    // and freed in the destructor but never initialized, armed or referenced.
    ULONGLONG                   m_ullPlayPosition;
    ULONGLONG                   m_ullWritePosition;
    ULONGLONG                   m_ullLinearPosition;
    ULONGLONG                   m_ullPresentationPosition;
    ULONG                       m_ulLastOsReadPacket;
    ULONG                       m_ulLastOsWritePacket;
    LONGLONG                    m_llPacketCounter;
    ULONGLONG                   m_ullDmaTimeStamp;
    LARGE_INTEGER               m_ullPerformanceCounterFrequency;
    ULONGLONG                   m_hnsElapsedTimeCarryForward;
    ULONGLONG                   m_ullLastDPCTimeStamp;
    ULONGLONG                   m_hnsDPCTimeCarryForward;
    ULONG                       m_byteDisplacementCarryForward;
    ULONG                       m_ulDmaMovementRate;
    BOOL                        m_bLfxEnabled;
    PBOOL                       m_pbMuted;
    PLONG                       m_plVolumeLevel;
    PLONG                       m_plPeakMeter;
    PWAVEFORMATEXTENSIBLE       m_pWfExt;
    BOOLEAN                     m_bFloatFormat;
    ULONG                       m_ulContentId;
    ToneGenerator               m_ToneGenerator;
    PCLoopbackRingBuffer        m_pLoopbackBuffer;      // Per-cable ring (render Play writes / capture Mic reads).
    EX_RUNDOWN_REF              m_StreamRundown;
    BOOLEAN                     m_bRundownInitialized;

    __forceinline BOOLEAN TryAcquireRundown()
    {
        return (m_bRundownInitialized && ExAcquireRundownProtection(&m_StreamRundown)) ? TRUE : FALSE;
    }

    __forceinline VOID ReleaseRundown()
    {
        if (m_bRundownInitialized)
        {
            ExReleaseRundownProtection(&m_StreamRundown);
        }
    }

    // Mic endpoint volume/mute mirrors owned by the adapter common (non-paged;
    // read from the capture DPC).  Q16 gain, 65536 = 0 dB. (build 11)
    volatile LONG *             m_pCaptureGain;
    volatile LONG *             m_pCaptureMute;
    GUID                        m_SignalProcessingMode;
    BOOLEAN                     m_bEoSReceived;
    BOOLEAN                     m_bLastBufferRendered;
    // M8 (build 33): sub-frame remainder of the capture position.  UpdatePosition
    // advances the DMA/linear positions by WHOLE frames only (so the DMA offset can
    // never end up mid-frame); the leftover bytes are carried here and added to the
    // next round, so the long-term byte rate still matches the elapsed time.
    ULONG                       m_ulCaptureFrameResidual;
    ULONG                       m_ulRenderFrameResidual;
    KSPIN_LOCK                  m_PositionSpinLock;
    KSPIN_LOCK                  m_NotificationListLock;
    // P1-1.5: deferred endpoint format publication (set in Init, published only
    // after all allocations + StreamCreated succeed).
    BOOLEAN                     m_bHavePendingFormat;
    ULONG                       m_pendingSubFormat;
    ULONG                       m_pendingRate;
    ULONG                       m_pendingChannels;
    ULONG                       m_pendingBits;
    ULONG                       m_pendingBlockAlign;
    // Member variable as config params for tone generator
    ULONG                       m_ulHostCaptureToneFrequency;
    // If abs(m_dwHostCaptureToneAmplitude) + abs(m_dwHostCaptureToneDCValue) > 100
    // m_dwHostCaptureToneDCValue will be compensated to make the sum equal to 100
    DWORD                       m_dwHostCaptureToneAmplitude;   // must be between -100 to 100
    DWORD                       m_dwLoopbackCaptureToneAmplitude; // must be between -100 to 100
    DWORD                       m_dwHostCaptureToneDCOffset;   // must be between -100 to 100
    DWORD                       m_dwLoopbackCaptureToneDCOffset; // must be between -100 to 100
    DWORD                       m_dwHostCaptureToneInitialPhase;   // must be between -31416 to 31416
    DWORD                       m_dwLoopbackCaptureToneInitialPhase; // must be between -31416 to 31416
    // Member variable as config params for tone generator

public:

    //presentation
    NTSTATUS GetPresentationPosition
    (
        _Out_  KSAUDIO_PRESENTATION_POSITION *_pPresentationPosition
    );
        
    ULONG GetCurrentWaveRTWritePosition() 
    {
        return m_ulCurrentWritePosition;
    };

    // To support simple underrun validation.
    BOOL IsCurrentWaveRTWritePositionUpdated() 
    {
        return InterlockedExchange(&m_IsCurrentWritePositionUpdated, 0) ? TRUE : FALSE;
    };

    GUID GetSignalProcessingMode()
    {
        return m_SignalProcessingMode;
    }
    
private:

    //
    // Helper functions.
    //
    
#pragma code_seg()

    // D1-13 (2026-10-02): WriteBytes() / ReadBytes() were deleted.  Grep
    // confirmed zero call sites -- the live paths are WriteLoopback/ReadLoopback
    // below (ReadBytes also called m_SaveData.WriteData, which nothing uses).
    // NOTE: WriteBytes/ReadBytes deliberately have no declaration here any more.

    // Loopback helpers: the render stream feeds the cable's PLAY ring and the
    // capture stream pulls from the cable's MIC ring (build 10: they are two
    // independent rings).
    VOID WriteLoopback
    (
        _In_ ULONG ByteDisplacement
    );

    // M8 (build 33): returns the number of bytes ACTUALLY consumed from the ring
    // (a whole number of frames).  UpdatePosition must advance the positions by
    // exactly this value -- see the note in the implementation.
    ULONG ReadLoopback
    (
        _In_ ULONG ByteDisplacement
    );

    // Applies the Mic endpoint's volume/mute (KS volume+mute nodes) to PCM that
    // was just read out of the MIC ring.  Runs in the timer DPC at
    // DISPATCH_LEVEL: integer-only, non-paged memory only.  (build 11)
    VOID ApplyCaptureVolume
    (
        _Inout_updates_bytes_(Bytes) PBYTE pData,
        _In_ ULONG Bytes
    );
    
    VOID UpdatePosition
    (
        _In_ LARGE_INTEGER ilQPC
    );
    
    NTSTATUS SetCurrentWritePositionInternal
    (
        _In_  ULONG ulCurrentWritePosition
    );
    
    NTSTATUS GetPositions
    (
        _Out_opt_  ULONGLONG *      _pullLinearBufferPosition, 
        _Out_opt_  ULONGLONG *      _pullPresentationPosition, 
        _Out_opt_  LARGE_INTEGER *  _pliQPCTime
    );

    NTSTATUS ReadRegistrySettings();

    VOID FlushNotificationList();
    
};
typedef CMiniportWaveRTStream *PCMiniportWaveRTStream;
#endif // _VIRTUALAUDIODRIVER_MINWAVERTSTREAM_H_

