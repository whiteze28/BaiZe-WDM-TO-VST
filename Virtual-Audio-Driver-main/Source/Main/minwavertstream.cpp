#include "definitions.h"
#include <limits.h>
#include <ks.h>
#include "endpoints.h"
#include "minwavert.h"
#include "minwavertstream.h"
#define MINWAVERTSTREAM_POOLTAG 'SRWM'

extern DWORD g_DisableToneGenerator;

#pragma warning (disable : 4127)

//=============================================================================
// CMiniportWaveRTStream
//=============================================================================

//=============================================================================
#pragma code_seg("PAGE")
CMiniportWaveRTStream::~CMiniportWaveRTStream
( 
    void 
)
/*++

Routine Description:

  Destructor for wavertstream 

Arguments:

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    // P2-9: Unregister from miniport and drain any active rundown (e.g.
    // PowerChangeState pausing streams on D3) BEFORE cancelling the timer or
    // freeing buffers.
    if (NULL != m_pMiniport)
    {
        if (m_bUnregisterStream)
        {
            m_pMiniport->StreamClosed(m_ulPin, this);
            m_bUnregisterStream = FALSE;
        }
    }

    if (m_bRundownInitialized)
    {
        ExWaitForRundownProtectionRelease(&m_StreamRundown);
        m_bRundownInitialized = FALSE;
    }

    if (m_bCaptureRefHeld && m_pMiniport != NULL)
    {
        m_pMiniport->GetAdapterCommObj()->AddMicCaptureRef(m_pMiniport->GetDeviceType(), -1);
        m_bCaptureRefHeld = FALSE;
    }

    // D1-9 (2026-10-02): TEAR DOWN THE TIMER BEFORE RELEASING MINIPORT / BUFFERS.
    if (m_pNotificationTimer)
    {
        ExDeleteTimer
        (
            m_pNotificationTimer,
            TRUE, // Cancel the timer if it is currently set.
            TRUE, // Wait for the timer to finish expiring and for any callback to a ExTimerCallback routine to finish.
            NULL
         );
        m_pNotificationTimer = NULL;
    }

    // Since we just cancelled the notification timer, wait for all queued
    // DPCs to complete before we free anything the callback touches.
    //
    KeFlushQueuedDpcs();

    FlushNotificationList();

    if (NULL != m_pMiniport)
    {
        m_pMiniport->Release();
        m_pMiniport = NULL;
    }

    if (m_pTimer)
    {
        ExFreePoolWithTag( m_pTimer, MINWAVERTSTREAM_POOLTAG );
        m_pTimer = NULL;
    }

    if (m_pbMuted)
    {
        ExFreePoolWithTag( m_pbMuted, MINWAVERTSTREAM_POOLTAG );
        m_pbMuted = NULL;
    }

    if (m_plVolumeLevel)
    {
        ExFreePoolWithTag( m_plVolumeLevel, MINWAVERTSTREAM_POOLTAG );
        m_plVolumeLevel = NULL;
    }

    if (m_plPeakMeter)
    {
        ExFreePoolWithTag( m_plPeakMeter, MINWAVERTSTREAM_POOLTAG );
        m_plPeakMeter = NULL;
    }

    if (m_pWfExt)
    {
        ExFreePoolWithTag( m_pWfExt, MINWAVERTSTREAM_POOLTAG );
        m_pWfExt = NULL;
    }

    // D1-13 (2026-10-02): m_pDpc was allocated in Init() and only ever freed --
    // it was never armed or referenced anywhere else, i.e. pure dead weight in
    // non-paged pool.  The allocation and this free are both gone.

    DPF_ENTER(("[CMiniportWaveRTStream::~CMiniportWaveRTStream]"));
} // ~CMiniportWaveRTStream

//=============================================================================
#pragma code_seg("PAGE")

NTSTATUS CMiniportWaveRTStream::ReadRegistrySettings()
{
    PAGED_CODE();

    NTSTATUS                    ntStatus;
    PDRIVER_OBJECT              DriverObject;
    HANDLE                      DriverKey;
    RTL_QUERY_REGISTRY_TABLE    paramTable[] = {
        // QueryRoutine     Flags                                               Name                            EntryContext                            DefaultType                                                     DefaultData                                 DefaultLength
        { NULL,   RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK, L"HostCaptureToneFrequency",        &m_ulHostCaptureToneFrequency,          (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,  &m_ulHostCaptureToneFrequency,              sizeof(DWORD) },
        { NULL,   RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK, L"HostCaptureToneAmplitude",        &m_dwHostCaptureToneAmplitude,          (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,  &m_dwHostCaptureToneAmplitude,              sizeof(DWORD) },
        { NULL,   RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK, L"HostCaptureToneDCOffset",         &m_dwHostCaptureToneDCOffset,           (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,  &m_dwHostCaptureToneDCOffset,               sizeof(DWORD) },
        { NULL,   RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK, L"HostCaptureToneInitialPhase",     &m_dwHostCaptureToneInitialPhase,       (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,  &m_dwHostCaptureToneInitialPhase,           sizeof(DWORD) },
        { NULL,   0,                                                        NULL,                               NULL,                                   0,                                                              NULL,                                       0 }
    };

    DriverObject = WdfDriverWdmGetDriverObject(WdfGetDriver());
    DriverKey = NULL;
    ntStatus = IoOpenDriverRegistryKey(DriverObject, 
                                 DriverRegKeyParameters,
                                 KEY_READ,
                                 0,
                                 &DriverKey);

    if (!NT_SUCCESS(ntStatus))
    {
        return ntStatus;
    }

    ntStatus = RtlQueryRegistryValues(RTL_REGISTRY_HANDLE,
                                  (PCWSTR) DriverKey,
                                  &paramTable[0],
                                  NULL,
                                  NULL);

    if (!NT_SUCCESS(ntStatus)) 
    {
        DPF(D_VERBOSE, ("RtlQueryRegistryValues failed, using default values, 0x%x", ntStatus));
        //
        // Don't return error because we will operate with default values.
        //
    }

    if (DriverKey)
    {
        ZwClose(DriverKey);
    }

    return ntStatus;
}

NTSTATUS
CMiniportWaveRTStream::Init
( 
    _In_ PCMiniportWaveRT           Miniport_,
    _In_ PPORTWAVERTSTREAM          PortStream_,
    _In_ ULONG                      Pin_,
    _In_ BOOLEAN                    Capture_,
    _In_ PKSDATAFORMAT              DataFormat_,
    _In_ GUID                       SignalProcessingMode
)
/*++

Routine Description:

  Initializes the stream object.

Arguments:

  Miniport_ -

  Pin_ -

  DataFormat -

  SignalProcessingMode - The driver uses the signalProcessingMode to configure
    driver and/or hardware specific signal processing to be applied to this new
    stream.

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    PWAVEFORMATEX pWfEx = NULL;
    NTSTATUS ntStatus = STATUS_SUCCESS;

    m_pMiniport = NULL;
    m_ulPin = 0;
    m_bUnregisterStream = FALSE;
    m_bRundownInitialized = FALSE;
    ExInitializeRundownProtection(&m_StreamRundown);
    m_bRundownInitialized = TRUE;
    m_bCapture = FALSE;
    m_bCaptureRefHeld = FALSE;
    m_pLoopbackBuffer = NULL;
    m_pCaptureGain = NULL;
    m_pCaptureMute = NULL;
    m_bHavePendingFormat = FALSE;
    m_pendingSubFormat = 0;
    m_pendingRate = 0;
    m_pendingChannels = 0;
    m_pendingBits = 0;
    m_pendingBlockAlign = 0;
    m_ulDmaBufferSize = 0;
    m_pDmaBuffer = NULL;
    m_ulNotificationsPerBuffer = 0;
    m_KsState = KSSTATE_STOP;
    m_pTimer = NULL;
    m_llPacketCounter = 0;
    m_ullPlayPosition = 0;
    m_ullWritePosition = 0;
    m_ullDmaTimeStamp = 0;
    m_hnsElapsedTimeCarryForward = 0;
    m_ullLastDPCTimeStamp = 0;
    m_hnsDPCTimeCarryForward = 0;
    m_ulDmaMovementRate = 0;
    m_byteDisplacementCarryForward = 0;
    m_bLfxEnabled = FALSE;
    m_pbMuted = NULL;
    m_plVolumeLevel = NULL;
    m_plPeakMeter = NULL;
    m_pWfExt = NULL;
    m_ullLinearPosition = 0;
    m_ullPresentationPosition = 0;
    m_ulContentId = 0;
    m_ulCurrentWritePosition = 0;
    m_ulLastOsReadPacket = ULONG_MAX;
    m_ulLastOsWritePacket = ULONG_MAX;
    m_IsCurrentWritePositionUpdated = 0;
    m_SignalProcessingMode = SignalProcessingMode;
    m_bEoSReceived = FALSE;
    m_bLastBufferRendered = FALSE;

    m_ulHostCaptureToneFrequency = IsEqualGUID(SignalProcessingMode, AUDIO_SIGNALPROCESSINGMODE_RAW) ? 1000 : 2000;
    m_dwHostCaptureToneAmplitude = 50;
    m_dwHostCaptureToneDCOffset = 0;
    m_dwHostCaptureToneInitialPhase = 0;

    // M8 (build 33): no sub-frame remainder yet.
    m_ulCaptureFrameResidual = 0;
    m_ulRenderFrameResidual  = 0;
    m_bFloatFormat           = FALSE;

    m_pPortStream = PortStream_;
    InitializeListHead(&m_NotificationList);
    m_ulNotificationIntervalMs = 0;
    m_ullNotificationIntervalHns = 0;

    // Initialize the spinlocks to synchronize position updates and notification list access
    KeInitializeSpinLock(&m_PositionSpinLock);
    KeInitializeSpinLock(&m_NotificationListLock);

    m_pNotificationTimer = ExAllocateTimer(
         TimerNotifyRT,
         this,
         EX_TIMER_HIGH_RESOLUTION
    );
    if (!m_pNotificationTimer)
    {
        // M11 (build 33): every failure below funnels through the single unwind
        // block at "Done:" instead of returning straight out, so nothing that has
        // already been allocated stays in non-paged pool until the stream object is
        // destroyed (and the miniport reference always gets dropped).
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }

    //=========================================================================
    // D1-6 (2026-10-02): nAvgBytesPerSec is CALLER-SUPPLIED and used as a
    // divisor (m_ulDmaMovementRate -> "RequestedSize_ * 1000 / m_ulDmaMovementRate"
    // in AllocateBufferWithNotification, and the same field in GetPresentationPosition).
    // IsFormatSupported() never compared it, so a user-mode caller could hand the
    // stream a WAVEFORMATEX with nAvgBytesPerSec == 0 and divide by zero inside
    // the kernel.  Refuse the format here, and additionally in IsFormatSupported /
    // DataRangeIntersection so the bad value is rejected before a stream exists.
    //
    // D1-7 (2026-10-02): DataFormat_ is also walked as KSDATAFORMAT + WAVEFORMATEX,
    // so check its declared size first.
    //=========================================================================
    if (DataFormat_ == NULL ||
        DataFormat_->FormatSize < sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEX))
    {
        DPF(D_ERROR, ("CMiniportWaveRTStream::Init: format too small (%lu)",
                      (DataFormat_ == NULL) ? 0UL : DataFormat_->FormatSize));
        ntStatus = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    pWfEx = GetWaveFormatEx(DataFormat_);
    if (NULL == pWfEx) 
    { 
        ntStatus = STATUS_UNSUCCESSFUL;
        goto Done;
    }

    if (pWfEx->nAvgBytesPerSec == 0 ||
        pWfEx->nBlockAlign == 0 ||
        pWfEx->nSamplesPerSec == 0)
    {
        DPF(D_ERROR, ("CMiniportWaveRTStream::Init: zero rate/align (avg %lu, align %lu, rate %lu)",
                      pWfEx->nAvgBytesPerSec, pWfEx->nBlockAlign, pWfEx->nSamplesPerSec));
        ntStatus = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    // A WAVEFORMATEX whose own declared cbSize runs past the buffer we were
    // given would make the "sizeof(WAVEFORMATEX) + cbSize" copy below read OOB.
    if (sizeof(WAVEFORMATEX) + (ULONG)pWfEx->cbSize >
        (ULONG)DataFormat_->FormatSize - (ULONG)sizeof(KSDATAFORMAT))
    {
        DPF(D_ERROR, ("CMiniportWaveRTStream::Init: cbSize %u overruns format (%lu)",
                      pWfEx->cbSize, DataFormat_->FormatSize));
        ntStatus = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    m_pMiniport = reinterpret_cast<CMiniportWaveRT*>(Miniport_);
    if (m_pMiniport == NULL)
    {
        ntStatus = STATUS_INVALID_PARAMETER;
        goto Done;
    }
    m_pMiniport->AddRef();
    if (!NT_SUCCESS(ntStatus))
    {
        goto Done;
    }
    m_ulPin = Pin_;
    m_bCapture = Capture_;
    m_ulDmaMovementRate = pWfEx->nAvgBytesPerSec;

    //
    // Resolve this endpoint's kernel ring (build 10: Play and Mic own separate
    // rings -- the render Play stream writes the cable's PLAY ring, the capture
    // Mic stream reads the cable's MIC ring).
    //
    m_pLoopbackBuffer = m_pMiniport->GetAdapterCommObj()->GetLoopbackBuffer(m_pMiniport->GetDeviceType());
    if (m_pLoopbackBuffer == NULL)
    {
        ntStatus = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    //
    // Capture volume/mute mirrors (build 11 / build 44 per-cable): resolved at
    // PASSIVE_LEVEL here and only dereferenced afterwards from the timer DPC.
    //
    m_pCaptureGain = m_pMiniport->GetAdapterCommObj()->GetCaptureGainPtr(m_pMiniport->GetDeviceType());
    m_pCaptureMute = m_pMiniport->GetAdapterCommObj()->GetCaptureMutePtr(m_pMiniport->GetDeviceType());

    //
    // Publish the negotiated format (build 12; endpoints offer 24-bit PCM since
    // build 30: Play 44.1..192 kHz, Mic 44.1..48 kHz).  The ring learns its
    // frame size and the plugin learns the real format through the IPC header.
    //
    {
        ULONG subFormat = VD_SUBFORMAT_PCM;
        if (pWfEx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            pWfEx->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)))
        {
            const PWAVEFORMATEXTENSIBLE pwfex = (PWAVEFORMATEXTENSIBLE)pWfEx;
            if (IsEqualGUIDAligned(pwfex->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
            {
                subFormat = VD_SUBFORMAT_FLOAT;
            }
        }
        m_bFloatFormat = (subFormat == VD_SUBFORMAT_FLOAT) ? TRUE : FALSE;
        m_pendingSubFormat = subFormat;
        m_pendingRate = pWfEx->nSamplesPerSec;
        m_pendingChannels = pWfEx->nChannels;
        m_pendingBits = pWfEx->wBitsPerSample;
        m_pendingBlockAlign = pWfEx->nBlockAlign;
        m_bHavePendingFormat = TRUE;
    }

    // D1-13 (2026-10-02): the m_pDpc allocation that used to be here is gone --
    // the KDPC was allocated, never initialized or queued, and only freed again.
    // (The "sizeof(WAVEFORMATEX) + cbSize" bound was already validated above, so
    // this copy cannot read past DataFormat_.)

    m_pWfExt = (PWAVEFORMATEXTENSIBLE)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WAVEFORMATEX) + pWfEx->cbSize, MINWAVERTSTREAM_POOLTAG);
    if (m_pWfExt == NULL)
    {
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }
    RtlCopyMemory(m_pWfExt, pWfEx, sizeof(WAVEFORMATEX) + pWfEx->cbSize);

    // D1-7 (2026-10-02): reject a channel count we cannot size the per-channel
    // arrays for.  Without this, nChannels == 0 allocated 0-byte buffers and the
    // DPC then indexed them; a wild value overflowed "nChannels * sizeof(...)".
    if (pWfEx->nChannels == 0 || pWfEx->nChannels > 2)
    {
        DPF(D_ERROR, ("CMiniportWaveRTStream::Init: bad channel count %u", pWfEx->nChannels));
        ntStatus = STATUS_INVALID_PARAMETER;
        goto Done;
    }

    m_pbMuted = (PBOOL)ExAllocatePool2(POOL_FLAG_NON_PAGED, m_pWfExt->Format.nChannels * sizeof(BOOL), MINWAVERTSTREAM_POOLTAG);
    if (m_pbMuted == NULL)
    {
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }

    m_plVolumeLevel = (PLONG)ExAllocatePool2(POOL_FLAG_NON_PAGED, m_pWfExt->Format.nChannels * sizeof(LONG), MINWAVERTSTREAM_POOLTAG);
    if (m_plVolumeLevel == NULL)
    {
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }

    m_plPeakMeter = (PLONG)ExAllocatePool2(POOL_FLAG_NON_PAGED, m_pWfExt->Format.nChannels * sizeof(LONG), MINWAVERTSTREAM_POOLTAG);
    if (m_plPeakMeter == NULL)
    {
        ntStatus = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }

    if (m_bCapture && g_DisableToneGenerator == 0)
    {
        ReadRegistrySettings();
        DWORD toneFrequency = 0;
        DWORD toneAmplitude = 0;
        DWORD toneDCOffset = 0;
        DWORD toneInitialPhase = 0;

        double toneAmplitudeDouble = 0;
        double toneDCOffsetDouble = 0;
        double toneInitialPhaseDouble = 0;

        toneFrequency = m_ulHostCaptureToneFrequency;
        toneAmplitude = m_dwHostCaptureToneAmplitude;
        toneDCOffset = m_dwHostCaptureToneDCOffset;
        toneInitialPhase = m_dwHostCaptureToneInitialPhase;

        if (labs(toneAmplitude) > 100)
        {
            toneAmplitude = toneAmplitude > 0 ? 100 : -100;
        }

        if (labs(toneDCOffset) > 100)
        {
            toneDCOffset = toneDCOffset > 0 ? 100 : -100;
        }

        DWORD abssum = labs(toneAmplitude) + labs(toneDCOffset);

        if (abssum > 100)
        {
            toneAmplitudeDouble = ((double)toneAmplitude) / abssum;
            toneDCOffsetDouble = ((double)toneDCOffset) / abssum;
        }
        else
        {
            toneAmplitudeDouble = ((double)toneAmplitude) / 100.0;
            toneDCOffsetDouble = ((double)toneDCOffset) / 100.0;
        }

        if (labs(toneInitialPhase) > 31416)
        {
            toneInitialPhase = toneInitialPhase > 0 ? 31416 : -31416;
        }

        toneInitialPhaseDouble = (double)toneInitialPhase / 10000;

        ntStatus = m_ToneGenerator.Init(toneFrequency, toneAmplitudeDouble, toneDCOffsetDouble, toneInitialPhaseDouble, m_pWfExt);

        if (!NT_SUCCESS(ntStatus))
        {
            goto Done;
        }
    }

    //
    // Register this stream.
    //
    ntStatus = m_pMiniport->StreamCreated(m_ulPin, this);
    if (NT_SUCCESS(ntStatus))
    {
        m_bUnregisterStream = TRUE;
    }

    // P1-1.5: publish the negotiated format only after every allocation and the
    // stream registration succeeded; a failed Init must not leave a dirty /
    // valid format cached in the adapter.
    if (NT_SUCCESS(ntStatus) && m_bHavePendingFormat)
    {
        m_pMiniport->GetAdapterCommObj()->SetEndpointFormat(
            m_pMiniport->GetDeviceType(),
            m_pendingRate,
            m_pendingChannels,
            m_pendingBits,
            m_pendingBlockAlign,
            m_pendingSubFormat);
        m_bHavePendingFormat = FALSE;
    }

Done:
    //=========================================================================
    // M11 (build 33): ONE unwind block for every failure above.  The early
    // returns used to leave each already-allocated non-paged buffer (and, after
    // the AddRef, the miniport reference) allocated until the stream object was
    // destroyed by the caller -- non-paged pool held for no reason, and a
    // miniport kept alive by a stream that never started.
    //
    // Every pointer is NULLed, so the destructor (which is still the normal
    // teardown path for a successfully created stream) cannot double free, and
    // m_bUnregisterStream stays FALSE while StreamCreated has not succeeded, so
    // the destructor will not call StreamClosed for a stream that never
    // registered.
    //=========================================================================
    if (!NT_SUCCESS(ntStatus))
    {
        if (m_pNotificationTimer != NULL)
        {
            ExDeleteTimer(m_pNotificationTimer, TRUE, TRUE, NULL);
            m_pNotificationTimer = NULL;
        }

        if (m_pbMuted != NULL)
        {
            ExFreePoolWithTag(m_pbMuted, MINWAVERTSTREAM_POOLTAG);
            m_pbMuted = NULL;
        }

        if (m_plVolumeLevel != NULL)
        {
            ExFreePoolWithTag(m_plVolumeLevel, MINWAVERTSTREAM_POOLTAG);
            m_plVolumeLevel = NULL;
        }

        if (m_plPeakMeter != NULL)
        {
            ExFreePoolWithTag(m_plPeakMeter, MINWAVERTSTREAM_POOLTAG);
            m_plPeakMeter = NULL;
        }

        if (m_pWfExt != NULL)
        {
            ExFreePoolWithTag(m_pWfExt, MINWAVERTSTREAM_POOLTAG);
            m_pWfExt = NULL;
        }

        if (m_pMiniport != NULL)
        {
            m_pMiniport->Release();
            m_pMiniport = NULL;
        }

        DPF(D_ERROR, ("CMiniportWaveRTStream::Init failed 0x%x -- resources unwound", ntStatus));
    }

    return ntStatus;
} // Init

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::NonDelegatingQueryInterface
( 
    _In_ REFIID  Interface,
    _COM_Outptr_ PVOID * Object 
)
/*++

Routine Description:

  QueryInterface

Arguments:

  Interface - GUID

  Object - interface pointer to be returned

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    ASSERT(Object);

    if (IsEqualGUIDAligned(Interface, IID_IUnknown))
    {
        *Object = PVOID(PUNKNOWN(PMINIPORTWAVERTSTREAM(this)));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStream))
    {
        *Object = PVOID(PMINIPORTWAVERTSTREAM(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStreamNotification))
    {
        *Object = PVOID(PMINIPORTWAVERTSTREAMNOTIFICATION(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTInputStream) && (this->m_bCapture))
    {
        // This interface is supported only on capture streams
        *Object = PVOID(PMINIPORTWAVERTINPUTSTREAM(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTOutputStream))
    {
        // This interface is supported only on host render streams
        *Object = PVOID(PMINIPORTWAVERTOUTPUTSTREAM(this));
    }
    else if (IsEqualGUIDAligned(Interface, IID_IDrmAudioStream))
    {
        *Object = (PVOID)(IDrmAudioStream*)this;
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
NTSTATUS CMiniportWaveRTStream::AllocateBufferWithNotification
(
    _In_    ULONG               NotificationCount_,
    _In_    ULONG               RequestedSize_,
    _Out_   PMDL                *AudioBufferMdl_,
    _Out_   ULONG               *ActualSize_,
    _Out_   ULONG               *OffsetFromFirstPage_,
    _Out_   MEMORY_CACHING_TYPE *CacheType_
)
{
    PAGED_CODE();

    ULONG ulBufferDurationMs = 0;

    if (0 == RequestedSize_)
    {
        return STATUS_UNSUCCESSFUL;
    }

    RequestedSize_ -= RequestedSize_ % (m_pWfExt->Format.nBlockAlign);
    if (RequestedSize_ < m_pWfExt->Format.nBlockAlign)
    {
        return STATUS_UNSUCCESSFUL;
    }

    if ((NotificationCount_ == 0) || (RequestedSize_ % NotificationCount_ != 0))
    {
        return STATUS_INVALID_PARAMETER;
    }

    PHYSICAL_ADDRESS highAddress;
    highAddress.HighPart = 0;
    highAddress.LowPart = MAXULONG;

    PMDL pBufferMdl = m_pPortStream->AllocatePagesForMdl (highAddress, RequestedSize_);

    if (NULL == pBufferMdl)
    {
        return STATUS_UNSUCCESSFUL;
    }

    // From MSDN: 
    // "Since the Windows audio stack does not support a mechanism to express memory access 
    //  alignment requirements for buffers, audio drivers must select a caching type for mapped
    //  memory buffers that does not impose platform-specific alignment requirements. In other 
    //  words, the caching type used by the audio driver for mapped memory buffers, must not make 
    //  assumptions about the memory alignment requirements for any specific platform.
    //
    //  This method maps the physical memory pages in the MDL into kernel-mode virtual memory. 
    //  Typically, the miniport driver calls this method if it requires software access to the 
    //  scatter-gather list for an audio buffer. In this case, the storage for the scatter-gather 
    //  list must have been allocated by the IPortWaveRTStream::AllocatePagesForMdl or 
    //  IPortWaveRTStream::AllocateContiguousPagesForMdl method. 
    //
    //  A WaveRT miniport driver should not require software access to the audio buffer itself."
    //   
    m_pDmaBuffer = (BYTE*)m_pPortStream->MapAllocatedPages(pBufferMdl, MmCached);

    if (m_pDmaBuffer == NULL)
    {
        m_pPortStream->FreePagesFromMdl(pBufferMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(m_pDmaBuffer, RequestedSize_);

    m_ulNotificationsPerBuffer = NotificationCount_;
    m_ulDmaBufferSize = RequestedSize_;
    const ULONGLONG ullBufferDurationHns =
        ((ULONGLONG)RequestedSize_ * 10000000ULL) / (ULONGLONG)m_ulDmaMovementRate;
    m_ullNotificationIntervalHns = ullBufferDurationHns / (ULONGLONG)NotificationCount_;
    if (m_ullNotificationIntervalHns < 10000ULL)
    {
        m_ullNotificationIntervalHns = 10000ULL;
    }
    ulBufferDurationMs = (ULONG)(ullBufferDurationHns / 10000ULL);
    m_ulNotificationIntervalMs = (ULONG)(m_ullNotificationIntervalHns / 10000ULL);
    if (m_ulNotificationIntervalMs == 0)
    {
        m_ulNotificationIntervalMs = 1;
    }

    *AudioBufferMdl_ = pBufferMdl;
    *ActualSize_ = RequestedSize_;
    *OffsetFromFirstPage_ = 0;
    *CacheType_ = MmCached;

    return STATUS_SUCCESS;
}

//=============================================================================
#pragma code_seg()
VOID CMiniportWaveRTStream::FreeBufferWithNotification
(
    _In_        PMDL    Mdl_,
    _In_        ULONG   Size_
)
{
    UNREFERENCED_PARAMETER(Size_);

    PVOID pDmaToUnmap = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    pDmaToUnmap = m_pDmaBuffer;
    m_pDmaBuffer = NULL;
    m_ulDmaBufferSize = 0;
    m_ulNotificationsPerBuffer = 0;
    // P0-6: clear the notification intervals too, so a later polling-mode
    // allocation/SetState(RUN) cannot read a stale 1 ms interval and start the
    // high-resolution timer by mistake.
    m_ulNotificationIntervalMs = 0;
    m_ullNotificationIntervalHns = 0;
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

    if (Mdl_ != NULL)
    {
        if (pDmaToUnmap != NULL)
        {
            m_pPortStream->UnmapAllocatedPages(pDmaToUnmap, Mdl_);
        }
        
        m_pPortStream->FreePagesFromMdl(Mdl_);
    }

    return;
}

//=============================================================================
// P1-12: non-paged because both methods acquire m_NotificationListLock
// (DISPATCH_LEVEL), shared with TimerNotifyRT.
#pragma code_seg()
NTSTATUS CMiniportWaveRTStream::RegisterNotificationEvent
(
    _In_ PKEVENT NotificationEvent_
)
{
    if (NULL == NotificationEvent_)
    {
        return STATUS_INVALID_PARAMETER;
    }

    NotificationListEntry *nleNew = (NotificationListEntry*)ExAllocatePool2( 
        POOL_FLAG_NON_PAGED,
        sizeof(NotificationListEntry),
        MINWAVERTSTREAM_POOLTAG);
    if (NULL == nleNew)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    nleNew->NotificationEvent = NotificationEvent_;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_NotificationListLock, &oldIrql);

    // Fail if the notification event already exists in our list.
    if (!IsListEmpty(&m_NotificationList))
    {
        PLIST_ENTRY leCurrent = m_NotificationList.Flink;
        while (leCurrent != &m_NotificationList)
        {
            NotificationListEntry* nleCurrent = CONTAINING_RECORD( leCurrent, NotificationListEntry, ListEntry);
            if (nleCurrent->NotificationEvent == NotificationEvent_)
            {
                KeReleaseSpinLock(&m_NotificationListLock, oldIrql);
                ExFreePoolWithTag( nleNew, MINWAVERTSTREAM_POOLTAG );
                return STATUS_UNSUCCESSFUL;
            }

            leCurrent = leCurrent->Flink;
        }
    }

    ObReferenceObject(NotificationEvent_);
    InsertTailList(&m_NotificationList, &(nleNew->ListEntry));
    KeReleaseSpinLock(&m_NotificationListLock, oldIrql);
    
    return STATUS_SUCCESS;
}

//=============================================================================
#pragma code_seg()
NTSTATUS CMiniportWaveRTStream::UnregisterNotificationEvent
(
    _In_ PKEVENT NotificationEvent_
)
{
    NotificationListEntry* nleFound = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_NotificationListLock, &oldIrql);

    if (!IsListEmpty(&m_NotificationList))
    {
        PLIST_ENTRY leCurrent = m_NotificationList.Flink;
        while (leCurrent != &m_NotificationList)
        {
            NotificationListEntry* nleCurrent = CONTAINING_RECORD( leCurrent, NotificationListEntry, ListEntry);
            if (nleCurrent->NotificationEvent == NotificationEvent_)
            {
                RemoveEntryList( leCurrent );
                nleFound = nleCurrent;
                break;
            }

            leCurrent = leCurrent->Flink;
        }
    }

    KeReleaseSpinLock(&m_NotificationListLock, oldIrql);

    if (nleFound != NULL)
    {
        if (nleFound->NotificationEvent != NULL)
        {
            ObDereferenceObject(nleFound->NotificationEvent);
            nleFound->NotificationEvent = NULL;
        }
        ExFreePoolWithTag( nleFound, MINWAVERTSTREAM_POOLTAG );
        return STATUS_SUCCESS;
    }

    return STATUS_NOT_FOUND;
}

//=============================================================================
#pragma code_seg()
VOID CMiniportWaveRTStream::FlushNotificationList()
{
    LIST_ENTRY freeList;
    InitializeListHead(&freeList);

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_NotificationListLock, &oldIrql);
    while (!IsListEmpty(&m_NotificationList))
    {
        PLIST_ENTRY leCurrent = RemoveHeadList(&m_NotificationList);
        InsertTailList(&freeList, leCurrent);
    }
    KeReleaseSpinLock(&m_NotificationListLock, oldIrql);

    while (!IsListEmpty(&freeList))
    {
        PLIST_ENTRY leCurrent = RemoveHeadList(&freeList);
        NotificationListEntry* nle = CONTAINING_RECORD(leCurrent, NotificationListEntry, ListEntry);
        if (nle->NotificationEvent != NULL)
        {
            ObDereferenceObject(nle->NotificationEvent);
            nle->NotificationEvent = NULL;
        }
        ExFreePoolWithTag(nle, MINWAVERTSTREAM_POOLTAG);
    }
}


//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS CMiniportWaveRTStream::GetClockRegister
(
    _Out_ PKSRTAUDIO_HWREGISTER Register_
)
{
    UNREFERENCED_PARAMETER(Register_);

    PAGED_CODE();

    return STATUS_NOT_IMPLEMENTED;
}

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS CMiniportWaveRTStream::GetPositionRegister
(
    _Out_ PKSRTAUDIO_HWREGISTER Register_
)
{
    UNREFERENCED_PARAMETER(Register_);

    PAGED_CODE();

    return STATUS_NOT_IMPLEMENTED;
}

//=============================================================================
#pragma code_seg("PAGE")
VOID CMiniportWaveRTStream::GetHWLatency
(
    _Out_ PKSRTAUDIO_HWLATENCY  Latency_
)
{
    PAGED_CODE();

    ASSERT(Latency_);

    Latency_->ChipsetDelay = 0;
    Latency_->CodecDelay = 0;
    Latency_->FifoSize = 0;
}

//=============================================================================
#pragma code_seg()
VOID CMiniportWaveRTStream::FreeAudioBuffer
(
_In_opt_    PMDL        Mdl_,
_In_        ULONG       Size_
)
{
    UNREFERENCED_PARAMETER(Size_);

    PVOID pDmaToUnmap = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    pDmaToUnmap = m_pDmaBuffer;
    m_pDmaBuffer = NULL;
    m_ulDmaBufferSize = 0;
    m_ulNotificationsPerBuffer = 0;
    m_ulNotificationIntervalMs = 0;
    m_ullNotificationIntervalHns = 0;
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

    if (Mdl_ != NULL)
    {
        if (pDmaToUnmap != NULL)
        {
            m_pPortStream->UnmapAllocatedPages(pDmaToUnmap, Mdl_);
        }

        m_pPortStream->FreePagesFromMdl(Mdl_);
    }
}

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS CMiniportWaveRTStream::AllocateAudioBuffer
(
_In_    ULONG                   RequestedSize_,
_Out_   PMDL                   *AudioBufferMdl_,
_Out_   ULONG                  *ActualSize_,
_Out_   ULONG                  *OffsetFromFirstPage_,
_Out_   MEMORY_CACHING_TYPE    *CacheType_
)
{
    PAGED_CODE();

    if ((0 == RequestedSize_) || (RequestedSize_ < m_pWfExt->Format.nBlockAlign))
    {
        return STATUS_UNSUCCESSFUL;
    }

    RequestedSize_ -= RequestedSize_ % (m_pWfExt->Format.nBlockAlign);

    PHYSICAL_ADDRESS highAddress;
    highAddress.HighPart = 0;
    highAddress.LowPart = MAXULONG;

    PMDL pBufferMdl = m_pPortStream->AllocatePagesForMdl(highAddress, RequestedSize_);

    if (NULL == pBufferMdl)
    {
        return STATUS_UNSUCCESSFUL;
    }

    // From MSDN: 
    // "Since the Windows audio stack does not support a mechanism to express memory access 
    //  alignment requirements for buffers, audio drivers must select a caching type for mapped
    //  memory buffers that does not impose platform-specific alignment requirements. In other 
    //  words, the caching type used by the audio driver for mapped memory buffers, must not make 
    //  assumptions about the memory alignment requirements for any specific platform.
    //
    //  This method maps the physical memory pages in the MDL into kernel-mode virtual memory. 
    //  Typically, the miniport driver calls this method if it requires software access to the 
    //  scatter-gather list for an audio buffer. In this case, the storage for the scatter-gather 
    //  list must have been allocated by the IPortWaveRTStream::AllocatePagesForMdl or 
    //  IPortWaveRTStream::AllocateContiguousPagesForMdl method. 
    //
    //  A WaveRT miniport driver should not require software access to the audio buffer itself."
    //   
    m_pDmaBuffer = (BYTE*)m_pPortStream->MapAllocatedPages(pBufferMdl, MmCached);

    if (m_pDmaBuffer == NULL)
    {
        m_pPortStream->FreePagesFromMdl(pBufferMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(m_pDmaBuffer, RequestedSize_);

    m_ulDmaBufferSize = RequestedSize_;
    m_ulNotificationsPerBuffer = 0;

    *AudioBufferMdl_ = pBufferMdl;
    *ActualSize_ = RequestedSize_;
    *OffsetFromFirstPage_ = 0;
    *CacheType_ = MmCached;

    return STATUS_SUCCESS;
}

//=============================================================================
#pragma code_seg()
NTSTATUS CMiniportWaveRTStream::GetPosition
(
    _Out_   KSAUDIO_POSITION    *Position_
)
{
    NTSTATUS ntStatus;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);

    if (m_KsState == KSSTATE_RUN)
    {
        //
        // Get the current time and update position.
        //
        LARGE_INTEGER ilQPC = KeQueryPerformanceCounter(NULL);
        UpdatePosition(ilQPC);
    }

    Position_->PlayOffset = m_ullPlayPosition;
    Position_->WriteOffset = m_ullWritePosition;

    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

    ntStatus = STATUS_SUCCESS;
    
    return ntStatus;
}

//=============================================================================
// CMiniportWaveRTStream::GetReadPacket
//
//  Returns information about the next packet for the OS to read.
//
// Return value
//
//  Returns STATUS_DEVICE_NOT_READY if no new packets are available.
//
// IRQL - PASSIVE_LEVEL
//
// Remarks
//  Although called at passive level, this routine is non-paged code because
//  it is called in the streaming path where page faults should be avoided.
//
// ISSUE-2014/10/4 Will this work correctly across pause/play?
#pragma code_seg()
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CMiniportWaveRTStream::GetReadPacket
(
    _Out_ ULONG* PacketNumber,
    _Out_ DWORD* Flags,
    _Out_ ULONG64* PerformanceCounterValue,
    _Out_ BOOL* MoreData
)
{
    ULONG availablePacketNumber;
    ULONG droppedPackets;

    // The call must be from event driven mode
    if (m_ulNotificationsPerBuffer == 0)
    {
        return STATUS_NOT_SUPPORTED;
    }

    *Flags = 0;

    if (m_KsState < KSSTATE_PAUSE)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);

    LONGLONG packetCounter = m_llPacketCounter;
    ULONGLONG ullLinearPosition = m_ullLinearPosition;
    ULONGLONG hnsElapsedTimeCarryForward = m_hnsElapsedTimeCarryForward;
    ULONGLONG ullDmaTimeStamp = m_ullDmaTimeStamp;
    // P0-6: snapshot the DMA divisor under the same lock FreeBufferWithNotification
    // clears it in, so the arithmetic below can never divide by zero.
    const ULONG notificationsPerBuffer = m_ulNotificationsPerBuffer;
    const ULONG dmaBufferSize = m_ulDmaBufferSize;

    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

    if (notificationsPerBuffer == 0 || dmaBufferSize == 0)
    {
        return STATUS_NOT_SUPPORTED;
    }

    // The 0-based number of the last completed packet
    // FUTURE-2014/10/27 Update to allow different numbers of packets per WaveRT buffer
    availablePacketNumber = LODWORD(packetCounter - 1);  // Note this might be ULONG_MAX if called during the first packet

    // If no new packets are available...
    if (availablePacketNumber == m_ulLastOsReadPacket)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    // If more than one packet has transferred since the last packet read by
    // the OS, then those were dropped. That is, a glitch occurred.
    droppedPackets = availablePacketNumber - m_ulLastOsReadPacket - 1;
    if (droppedPackets > 0)
    {
        // Trace a glitch
    }

    // Return next packet number to be read
    *PacketNumber = availablePacketNumber;

    // Compute and return timestamp corresponding to the end of the available packet. In a real hardware
    // driver, the timestamp would be computed in a driver and hardware specific manner. In this sample
    // driver, it is extrapolated from the sample driver's internal simulated position correlation
    // [m_ullLinearPosition @ m_ullDmaTimeStamp] and the sample's internal 64-bit packet counter, subtracting
    // 1 from the packet counter to compute the time at the start of that last completed packet.
    ULONGLONG linearPositionOfAvailablePacket = (ULONGLONG)packetCounter * (dmaBufferSize / notificationsPerBuffer);
    // Need to divide by (1000 * 10000 because m_ulDmaMovementRate is average bytes per sec
    ULONGLONG carryForwardBytes = (hnsElapsedTimeCarryForward * m_ulDmaMovementRate) / 10000000ULL;
    ULONGLONG curLinearWithCarry = ullLinearPosition + carryForwardBytes;
    ULONGLONG deltaLinearPosition = (curLinearWithCarry > linearPositionOfAvailablePacket)
        ? (curLinearWithCarry - linearPositionOfAvailablePacket)
        : 0;
    ULONGLONG deltaTimeInHns = deltaLinearPosition * 10000000ULL / m_ulDmaMovementRate;
    ULONGLONG timeOfAvailablePacketInHns = (ullDmaTimeStamp > deltaTimeInHns)
        ? (ullDmaTimeStamp - deltaTimeInHns)
        : 0;
    // P1-1.1: avoid hns * QPC-frequency overflow (~51.2 h at 10 MHz QPC) by
    // splitting into whole seconds and a sub-second remainder.
    const ULONGLONG qpcFreq = m_ullPerformanceCounterFrequency.QuadPart;
    ULONGLONG timeOfAvailablePacketInQpc =
        (timeOfAvailablePacketInHns / 10000000ULL) * qpcFreq +
        ((timeOfAvailablePacketInHns % 10000000ULL) * qpcFreq) / 10000000ULL;

    *PerformanceCounterValue = timeOfAvailablePacketInQpc;

    // No flags are defined yet
    *Flags = 0;

    // This sample does not internally buffer data so there is never more data
    // than revealed by the results from this routine.
    *MoreData = FALSE;

    // Update the last packet read by the OS
    m_ulLastOsReadPacket = availablePacketNumber;

    return STATUS_SUCCESS;
}

#pragma code_seg()
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CMiniportWaveRTStream::SetWritePacket
(
    _In_ ULONG      PacketNumber,
    _In_ DWORD      Flags,
    _In_ ULONG      EosPacketLength
)
{
    UNREFERENCED_PARAMETER(EosPacketLength);
    NTSTATUS ntStatus;

    // The call must be from event driven mode
    if (m_ulNotificationsPerBuffer == 0)
    {
        return STATUS_NOT_SUPPORTED;
    }

    ULONG oldLastOsWritePacket = m_ulLastOsWritePacket;

    // This function should not be called once EoS has been set.
    if (m_bEoSReceived)
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    // 1-based count of completed packets, 0-based packet number of current packet
    LONGLONG currentPacket = m_llPacketCounter;
    // P0-6: snapshot the DMA divisor under the lock (see GetReadPacket).
    const ULONG notificationsPerBuffer = m_ulNotificationsPerBuffer;
    const ULONG dmaBufferSize = m_ulDmaBufferSize;
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

    if (notificationsPerBuffer == 0 || dmaBufferSize == 0)
    {
        return STATUS_NOT_SUPPORTED;
    }

    // If not running, the current packet hasn't actually started transfering so OS should be writing
    // to the current packet. If running, then the current packing is already transfering to hardware
    // so the OS should write the packet after the current packet.
    ULONG expectedPacket = LODWORD(currentPacket);
    if (m_KsState == KSSTATE_RUN)
    {
        expectedPacket++;
    }

    // Check if OS PacketNumber is behind or too far ahead of current packet
    LONG deltaFromExpectedPacket = PacketNumber - expectedPacket;   // Modulo arithemetic
    if (deltaFromExpectedPacket < 0)
    {
        return STATUS_DATA_LATE_ERROR;
    }
    else if (deltaFromExpectedPacket > 0)
    {
        return STATUS_DATA_OVERRUN;
    }

    ULONG packetSize = (dmaBufferSize / notificationsPerBuffer);
    ULONG packetIndex = PacketNumber % notificationsPerBuffer;
    ULONG ulCurrentWritePosition = packetIndex * packetSize;

    // Check if EOS flag was passed
    if (Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM)
    {
        return STATUS_INVALID_PARAMETER;
    }
    else
    {
        m_ulLastOsWritePacket = PacketNumber;

        // This function sets the current write position to the specified byte in the DMA buffer.
        // Will check if the write position is smaller than the DMA buffer size.
        // Will not return an error when the passed in parameter is 0.
        // Will also check if this function was called with the same write position(in event mode only)
        // Underruning will also be checked via timer mechanism
        //
        // M6 (build 33): do NOT wrap this call in m_PositionSpinLock.  The function
        // emits ETW (via IAdapterCommon::WriteEtwEvent -> PortCls
        // IPortClsEtwHelper::MiniportWriteEtwEvent) and PortCls does not document
        // that DDI as non-paged; calling it at DISPATCH_LEVEL could fault on pageable
        // code.  SetCurrentWritePositionInternal now takes the lock itself for the
        // state update only, and writes its ETW events after releasing it.
        ntStatus = SetCurrentWritePositionInternal(ulCurrentWritePosition);
    }

    if (!NT_SUCCESS(ntStatus))
    {
        m_ulLastOsWritePacket = oldLastOsWritePacket;
    }

    return ntStatus;
}

//=============================================================================
#pragma code_seg()
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CMiniportWaveRTStream::GetOutputStreamPresentationPosition
(
    _Out_ KSAUDIO_PRESENTATION_POSITION *pPresentationPosition
)
{
    ASSERT (pPresentationPosition);
    
    // The call must be from event driven mode
    if(m_ulNotificationsPerBuffer == 0)
    {
        return STATUS_NOT_SUPPORTED;
    }
    
    return GetPresentationPosition(pPresentationPosition);
}

//=============================================================================
#pragma code_seg()
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS CMiniportWaveRTStream::GetPacketCount
(
    _Out_ ULONG *pPacketCount
)
{
    ASSERT(pPacketCount);

    // The call must be from event driven mode
    if(m_ulNotificationsPerBuffer == 0)
    {
        return STATUS_NOT_SUPPORTED;
    }
    
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);

    if (m_KsState == KSSTATE_RUN)
    {
        // Get the current time and update simulated position.
        LARGE_INTEGER ilQPC = KeQueryPerformanceCounter(NULL);
        UpdatePosition(ilQPC);
    }

    *pPacketCount = LODWORD(m_llPacketCounter);
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

    return STATUS_SUCCESS;
}

//linear and presentation positions
#pragma code_seg()
NTSTATUS CMiniportWaveRTStream::GetPositions(
    _Out_opt_  ULONGLONG* _pullLinearBufferPosition,
    _Out_opt_  ULONGLONG* _pullPresentationPosition,
    _Out_opt_  LARGE_INTEGER* _pliQPCTime
)
{
    DPF_ENTER(("[CMiniportWaveRTStream::GetPositions]"));

    NTSTATUS        ntStatus;
    LARGE_INTEGER   ilQPC;
    KIRQL           oldIrql;

    // Update *_pullLinearBufferPosition with the the number of bytes fetched from waveRT ever since a stream got set into RUN
    // state.
    // Once the stream is set to STOP state, any further read on this call would return zero.

    //
    // Get the current time and update position.
    //
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
    ilQPC = KeQueryPerformanceCounter(NULL);
    if (m_KsState == KSSTATE_RUN)
    {
        UpdatePosition(ilQPC);
    }
    if (_pullLinearBufferPosition)
    {
        *_pullLinearBufferPosition = m_ullLinearPosition;
    }
    if (_pullPresentationPosition)
    {
        *_pullPresentationPosition = m_ullPresentationPosition;
    }
    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
    if (_pliQPCTime)
    {
        *_pliQPCTime = ilQPC;
    }

    ntStatus = STATUS_SUCCESS;

    return ntStatus;
}

NTSTATUS CMiniportWaveRTStream::GetPresentationPosition(_Out_  KSAUDIO_PRESENTATION_POSITION* _pPresentationPosition)
{
    ASSERT(_pPresentationPosition);
    LARGE_INTEGER timeStamp;

    DPF_ENTER(("[CMiniportWaveRTStream::GetPresentationPosition]"));

    ULONGLONG ullLinearPosition = { 0 };
    ULONGLONG ullPresentationPosition = { 0 };
    NTSTATUS status = STATUS_SUCCESS;

    status = GetPositions(&ullLinearPosition, &ullPresentationPosition, &timeStamp);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    _pPresentationPosition->u64PositionInBlocks = ullPresentationPosition * m_pWfExt->Format.nSamplesPerSec / m_pWfExt->Format.nAvgBytesPerSec;
    _pPresentationPosition->u64QPCPosition = (UINT64)timeStamp.QuadPart;

    return STATUS_SUCCESS;
}

#pragma code_seg()
NTSTATUS CMiniportWaveRTStream::SetCurrentWritePositionInternal(_In_  ULONG _ulCurrentWritePosition)
{
    DPF_ENTER(("[CMiniportWaveRTStream::SetCurrentWritePositionInternal]"));

    ASSERT(m_bEoSReceived == FALSE);

    if (m_bEoSReceived)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (_ulCurrentWritePosition > m_ulDmaBufferSize)
    {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    PADAPTERCOMMON pAdapterComm = m_pMiniport->GetAdapterCommObj();

    //
    // M6 (build 33): ETW must not be emitted while m_PositionSpinLock is held.
    //
    // PortCls' IPortClsEtwHelper::MiniportWriteEtwEvent is not documented in
    // portcls.h (nor in the WDK headers) as non-paged, and KeAcquireSpinLock raises
    // IRQL to DISPATCH_LEVEL -- calling a pageable routine at DISPATCH_LEVEL is a
    // bugcheck (PAGE_FAULT_IN_NONPAGED_AREA / IRQL_NOT_LESS_OR_EQUAL).  Since the
    // paging property cannot be PROVEN from the available headers, the conservative
    // reading applies: collect what the events need under the lock, emit them after
    // it is released (the exact pattern D2-6 already uses in TimerNotifyRT).
    //
    // The lock is now taken HERE, for the state update only.
    //
    ULONGLONG etwLinearPosition = 0;
    ULONG     etwPreviousWritePosition = 0;
    ULONG     etwGlitchCode = 0;      // 0 = no glitch event, else the major code
    BOOLEAN   etwSetWritePosition = FALSE;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);

    //Event type: eMINIPORT_SET_WAVERT_BUFFER_WRITE_POSITION
    //Parameter 1: Current linear buffer position    
    //Parameter 2: Previous WaveRtBufferWritePosition that the driver received    
    //Parameter 3: Target WaveRtBufferWritePosition received from portcls
    //Parameter 4: 0
    etwSetWritePosition      = TRUE;
    etwLinearPosition        = m_ullLinearPosition;   // "current linear buffer position"
    etwPreviousWritePosition = m_ulCurrentWritePosition;

//
// Check for eMINIPORT_GLITCH_REPORT - Same WaveRT buffer write during event driven mode.
//
    if (m_ulNotificationIntervalMs > 0 && m_ulCurrentWritePosition == _ulCurrentWritePosition)
    {
        //Event type: eMINIPORT_GLITCH_REPORT
        //Parameter 1: Current linear buffer position 
        //Parameter 2: Previous WaveRtBufferWritePosition that the driver received 
        //Parameter 3: Major glitch code: 3: Received same WaveRT buffer twice in a row during event driven mode
        //Parameter 4: Minor code for the glitch cause
        etwGlitchCode = 3; // received same WaveRT buffer twice in a row during event driven mode
    }

    m_ulCurrentWritePosition = _ulCurrentWritePosition;
    InterlockedExchange(&m_IsCurrentWritePositionUpdated, 1);

    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);

    // --- outside m_PositionSpinLock: the ETW events ---
    if (etwSetWritePosition)
    {
        pAdapterComm->WriteEtwEvent(eMINIPORT_SET_WAVERT_BUFFER_WRITE_POSITION,
            etwLinearPosition,
            etwPreviousWritePosition,
            _ulCurrentWritePosition, // this is new write position
            0); // always zero
    }

    if (etwGlitchCode != 0)
    {
        pAdapterComm->WriteEtwEvent(eMINIPORT_GLITCH_REPORT,
            etwLinearPosition,
            etwPreviousWritePosition,
            etwGlitchCode,
            _ulCurrentWritePosition);
    }

    return STATUS_SUCCESS;
}

//=============================================================================
#pragma code_seg()
NTSTATUS CMiniportWaveRTStream::SetState
(
    _In_    KSSTATE State_
)
{
    NTSTATUS        ntStatus        = STATUS_SUCCESS;
    KIRQL oldIrql;

    // Spew an event for a pin state change request from portcls
    //Event type: eMINIPORT_PIN_STATE

    // build 55: any state other than RUN means no application is consuming the
    // Mic ring.  Release the active-capture reference so the IPC bridge stops
    // filling m_MicRingN (and drops authoring data into the mirror).
    if (State_ != KSSTATE_RUN && m_bCapture && m_bCaptureRefHeld && m_pMiniport != NULL)
    {
        m_pMiniport->GetAdapterCommObj()->AddMicCaptureRef(m_pMiniport->GetDeviceType(), -1);
        m_bCaptureRefHeld = FALSE;
    }

    switch (State_)
    {
        case KSSTATE_STOP:
            // P0-4: cancel the 1 ms high-resolution timer and flush queued DPCs
            // BEFORE resetting state or letting FreeBufferWithNotification free
            // the DMA buffer (otherwise a RUN -> STOP transition hits % 0 -> 0x7A
            // or unmapped buffer -> 0x50).  Must happen outside m_PositionSpinLock.
            if (m_ulNotificationIntervalMs > 0 && m_pNotificationTimer != NULL)
            {
                ExCancelTimer(m_pNotificationTimer, NULL);
                KeFlushQueuedDpcs();
            }
            if (m_KsState == KSSTATE_ACQUIRE)
            {
                // Acquire stream resources
            }
            KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
            // Reset DMA
            m_llPacketCounter = 0;
            m_ullPlayPosition = 0;
            m_ullWritePosition = 0;
            m_ullLinearPosition = 0;
            m_ullPresentationPosition = 0;
            // M8 (build 33): the carried sub-frame remainder belongs to the stream
            // that just stopped -- a new RUN starts from a frame-aligned offset.
            m_ulCaptureFrameResidual = 0;
            m_ulRenderFrameResidual  = 0;
            m_hnsElapsedTimeCarryForward = 0;
            m_hnsDPCTimeCarryForward = 0;
            m_byteDisplacementCarryForward = 0;
            
            // Reset OS read/write positions
            m_ulLastOsReadPacket = ULONG_MAX;
            m_ulCurrentWritePosition = 0;
            m_ulLastOsWritePacket = ULONG_MAX;
            m_bEoSReceived = FALSE;
            m_bLastBufferRendered = FALSE;
            m_KsState = State_;

            KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
            // build 55: a stopped Mic stream discards its leftover ring data.
            if (m_bCapture && m_pLoopbackBuffer != NULL)
            {
                m_pLoopbackBuffer->Reset();
            }
            break;

        case KSSTATE_ACQUIRE:
            if (m_KsState == KSSTATE_STOP)
            {
                // Acquire stream resources
            }
            KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
            m_KsState = State_;
            KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
            break;
            
        case KSSTATE_PAUSE:

            if (m_KsState > KSSTATE_PAUSE)
            {
                //
                // Run -> Pause
                //

                // Pause DMA
                if (m_ulNotificationIntervalMs > 0)
                {
                    ExCancelTimer(m_pNotificationTimer, NULL);
                    KeFlushQueuedDpcs(); 

                    // If pin is transitioning from RUN, save the time since last buffer completion event was sent 
                    // so if the pin goes to RUN state again we can send the buffer completion event at correct time.
                    KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
                    if (m_ullLastDPCTimeStamp > 0)
                    {
                        LARGE_INTEGER qpc;
                        LARGE_INTEGER qpcFrequency;
                        LONGLONG  hnsCurrentTime;

                        qpc = KeQueryPerformanceCounter(&qpcFrequency);

                        // Convert ticks to 100ns units.
                        hnsCurrentTime = KSCONVERT_PERFORMANCE_TIME(m_ullPerformanceCounterFrequency.QuadPart, qpc);
                        m_hnsDPCTimeCarryForward = hnsCurrentTime - m_ullLastDPCTimeStamp + m_hnsDPCTimeCarryForward;
                    }
                    KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
                }
            }
            // This call updates the linear buffer and presentation positions while m_KsState is still RUN.
            GetPositions(NULL, NULL, NULL);
            KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
            m_KsState = State_;
            KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
            break;

        case KSSTATE_RUN:
            // build 55: every (re)start of a Mic capture stream begins with an
            // EMPTY ring.  Drop any history accumulated before recording started
            // and tell the IPC bridge that a consumer is now present.
            if (m_bCapture && m_pLoopbackBuffer != NULL)
            {
                m_pLoopbackBuffer->Reset();
            }
            if (m_bCapture && !m_bCaptureRefHeld && m_pMiniport != NULL)
            {
                m_pMiniport->GetAdapterCommObj()->AddMicCaptureRef(m_pMiniport->GetDeviceType(), +1);
                m_bCaptureRefHeld = TRUE;
            }
            // Start DMA
            {
                LARGE_INTEGER ullPerfCounterTemp;
                KeAcquireSpinLock(&m_PositionSpinLock, &oldIrql);
                ullPerfCounterTemp = KeQueryPerformanceCounter(&m_ullPerformanceCounterFrequency);
                m_ullLastDPCTimeStamp = m_ullDmaTimeStamp = KSCONVERT_PERFORMANCE_TIME(m_ullPerformanceCounterFrequency.QuadPart, ullPerfCounterTemp);
                m_KsState = State_;
                KeReleaseSpinLock(&m_PositionSpinLock, oldIrql);
            }

            if (m_ulNotificationIntervalMs > 0)
            {
                // R-1: never schedule at exactly intervalHns -- a high-resolution
                // timer can fire a few hundred microseconds early and
                // TimerNotifyRT's >= interval check would then skip a full period.
                // Use half the notification interval capped at 4 ms (floor 1 ms)
                // so the next tick recovers any early/late jitter in <= 4 ms.
                ULONGLONG intervalHns = m_ullNotificationIntervalHns;
                if (intervalHns < HNSTIME_PER_MILLISECOND)
                {
                    intervalHns = HNSTIME_PER_MILLISECOND;
                }
                ULONGLONG periodHns = intervalHns / 2ULL;
                if (periodHns > 4ULL * HNSTIME_PER_MILLISECOND)
                {
                    periodHns = 4ULL * HNSTIME_PER_MILLISECOND;
                }
                if (periodHns < HNSTIME_PER_MILLISECOND)
                {
                    periodHns = HNSTIME_PER_MILLISECOND;
                }
                ExSetTimer
                (
                    m_pNotificationTimer,
                    -(LONGLONG)periodHns,
                    (LONGLONG)periodHns,
                    NULL
                 );
            }

            break;
    }

    return ntStatus;
}

//=============================================================================
#pragma code_seg("PAGE")
NTSTATUS CMiniportWaveRTStream::SetFormat
(
    _In_    KSDATAFORMAT    *DataFormat_
)
{
    UNREFERENCED_PARAMETER(DataFormat_);

    PAGED_CODE();

    //if (!m_fCapture && !g_DoNotCreateDataFiles)
    //{
    //    ntStatus = m_SaveData.SetDataFormat(Format);
    //}

    return STATUS_NOT_SUPPORTED;
}

#pragma code_seg()

//=============================================================================
#pragma code_seg()
VOID CMiniportWaveRTStream::UpdatePosition
(
    _In_ LARGE_INTEGER ilQPC
)
{
    if (m_pDmaBuffer == NULL || m_ulDmaBufferSize == 0)
    {
        return;
    }

    // Convert ticks to 100ns units.
    LONGLONG  hnsCurrentTime = KSCONVERT_PERFORMANCE_TIME(m_ullPerformanceCounterFrequency.QuadPart, ilQPC);
    
    // Calculate the time elapsed since the last call to GetPosition() or since the
    // DMA engine started.  Note that the division by 10000 to convert to milliseconds
    // may cause us to lose some of the time, so we will carry the remainder forward 
    // to the next GetPosition() call.
    //
    ULONGLONG hnsElapsed = (hnsCurrentTime > (LONGLONG)m_ullDmaTimeStamp)
                               ? (ULONGLONG)(hnsCurrentTime - m_ullDmaTimeStamp + m_hnsElapsedTimeCarryForward)
                               : (ULONGLONG)m_hnsElapsedTimeCarryForward;
    ULONGLONG TimeElapsedInMS = hnsElapsed / 10000ULL;
    
    // Carry forward the remainder of this division so we don't fall behind with our position too much.
    //
    m_hnsElapsedTimeCarryForward = hnsElapsed % 10000ULL;
    
    // Calculate how many bytes in the DMA buffer would have been processed in the elapsed
    // time.  Use 64-bit arithmetic so high rates (e.g. 192 kHz / 32-bit) cannot overflow
    // 32-bit ULONG on multi-second pauses.

    const ULONGLONG totalBytes =
        ((ULONGLONG)m_ulDmaMovementRate * TimeElapsedInMS) + (ULONGLONG)m_byteDisplacementCarryForward;
    ULONGLONG disp64 = totalBytes / 1000ULL;
    m_byteDisplacementCarryForward = (ULONG)(totalBytes % 1000ULL);
    if (disp64 > (ULONGLONG)m_ulDmaBufferSize)
    {
        // build 55: clamp to ONE DMA buffer period.  Clamping to 2x made a
        // long system stall copy the same DMA ring twice inside one DPC (and
        // double-advance the capture/loopback position).
        disp64 = (ULONGLONG)m_ulDmaBufferSize;
    }
    ULONG ByteDisplacement = (ULONG)disp64;

    // build 54: presentation position is advanced with the CONSUMED (aligned,
    // EoS-clamped) byte count below, the same amount by which the DMA/linear
    // positions advance.  Advancing it earlier with the raw time-based value
    // made it drift whenever frame alignment or EoS trimmed the transfer.

    // M8 (build 33): how many bytes were really moved into / out of the DMA buffer.
    // For the render direction WriteLoopback always consumes the whole amount; the
    // capture direction can consume less (it copies whole frames only), and the
    // positions below must follow the CONSUMED amount -- see the long note in
    // ReadLoopback.
    ULONG consumed = ByteDisplacement;

    if (m_bCapture)
    {
        //
        // Loopback capture: pull PCM from the virtual cable's ring buffer.
        // Any underrun is zero filled (silence) by the ring buffer.
        //
        // M8 (build 33): frame-align the request and carry the sub-frame remainder
        // to the next round.  The DMA buffer size is always a whole number of
        // frames (AllocateBufferWithNotification / AllocateAudioBuffer clamp
        // RequestedSize_ to nBlockAlign) and the linear position therefore stays
        // frame aligned, so every round below really does consume 'want' bytes.
        {
            const ULONG frameAlign = (m_pWfExt != NULL && m_pWfExt->Format.nBlockAlign != 0)
                                         ? m_pWfExt->Format.nBlockAlign
                                         : 6;
            const ULONG want = ByteDisplacement + m_ulCaptureFrameResidual;
            const ULONG aligned = want - (want % frameAlign);

            m_ulCaptureFrameResidual = want - aligned;
            consumed = ReadLoopback(aligned);

            // Anything ReadLoopback could not take (only possible if it ran out of
            // room for a whole frame at the very end of the DMA buffer) is carried
            // into the next round as well, so no byte of the captured stream is
            // ever lost.
            m_ulCaptureFrameResidual += (aligned - consumed);
        }
    }
    else
    {

        if (m_bEoSReceived)
        {
            // since EoS flag is set, we'll need to make sure not to read data beyond EOS position.
            // If driver's current position is less than EoS position, then make sure not to read data beyond EoS.
            if (m_ullWritePosition <= m_ulCurrentWritePosition)
            {
                ByteDisplacement = min(ByteDisplacement, m_ulCurrentWritePosition - (ULONG)m_ullWritePosition);
            }
            // If our current position is ahead of EoS position and we'll wrap around after new position then adjust
            // new position if it crosses EoS.
            else if ((m_ullWritePosition + ByteDisplacement) % m_ulDmaBufferSize < m_ullWritePosition)
            {
                if ((m_ullWritePosition + ByteDisplacement) % m_ulDmaBufferSize > m_ulCurrentWritePosition)
                {
                    ByteDisplacement = ByteDisplacement - (((ULONG)m_ullWritePosition + ByteDisplacement) % m_ulDmaBufferSize - m_ulCurrentWritePosition);
                }
            }
        }

        // If the last packet was rendered(read in the sample driver's case), send out an etw event.
        if (m_bEoSReceived && !m_bLastBufferRendered
            && (m_ullWritePosition + ByteDisplacement) % m_ulDmaBufferSize == m_ulCurrentWritePosition)
        {
            m_bLastBufferRendered = TRUE;
        }

        //
        // Loopback render: frame-align writes just like the capture side so
        // 44.1 kHz / 24-bit sub-frame remainders never write partial frames.
        //
        {
            const ULONG frameAlign = (m_pWfExt != NULL && m_pWfExt->Format.nBlockAlign != 0)
                                         ? m_pWfExt->Format.nBlockAlign
                                         : 6;
            const ULONG want = ByteDisplacement + m_ulRenderFrameResidual;
            const ULONG aligned = want - (want % frameAlign);
            m_ulRenderFrameResidual = want - aligned;
            WriteLoopback(aligned);
            consumed = aligned;
        }
    }
    
    // Increment the DMA position by the number of bytes displaced since the last
    // call to UpdatePosition() and ensure we properly wrap at buffer length.
    //
    // M8 (build 33): 'consumed', NOT the time-based ByteDisplacement.  Advancing by
    // an amount the copy loop did not actually move made the reported position drift
    // away from the real DMA offset: the next ReadLoopback() started at a buffer
    // offset that no longer matched the ring read pointer, and -- because the
    // leftover was never retried -- the capture DMA periodically kept stale bytes
    // ("long-term periodic misalignment").  Consuming exactly what is reported keeps
    // "how much was consumed" and "how far the position moved" identical and keeps
    // the offset frame aligned.
    //
    m_ullPlayPosition = m_ullWritePosition =
        (m_ullWritePosition + consumed) % m_ulDmaBufferSize;
    
    // m_ullDmaTimeStamp is updated in both GetPostion and GetLinearPosition calls
    // so m_ullLinearPosition needs to be updated accordingly here
    //
    m_ullPresentationPosition += consumed;
    m_ullLinearPosition += consumed;
    
    // Update the DMA time stamp for the next call to GetPosition()
    //
    m_ullDmaTimeStamp = hnsCurrentTime;
}

//=============================================================================
// D1-13 (2026-10-02): CMiniportWaveRTStream::WriteBytes() and ::ReadBytes() were
// DELETED here.  Grep over the whole tree confirmed they had no call sites
// (UpdatePosition/SetState drive WriteLoopback/ReadLoopback instead), and
// ReadBytes only reached CSaveData, which nothing else uses.  Dead code in the
// audio stream path is pure audit surface.
//=============================================================================

//=============================================================================
#pragma code_seg()
VOID CMiniportWaveRTStream::WriteLoopback
(
    _In_ ULONG ByteDisplacement
)
/*++

Routine Description:

This function reads the render DMA buffer (audio the system/DAW played to the
virtual Speaker) and copies it into the virtual cable's kernel ring buffer.
The matching Mic endpoint pulls from that ring buffer, so the audio appears on
the Mic automatically.  Called from the render stream's timer DPC.

--*/
{
    if (m_pDmaBuffer == NULL || m_ulDmaBufferSize == 0 || m_pLoopbackBuffer == NULL)
    {
        return;
    }

    ULONG bufferOffset = (ULONG)(m_ullLinearPosition % m_ulDmaBufferSize);

    // Normally this will loop no more than once for a single wrap, but if
    // many bytes have been displaced then this may loop many times.
    while (ByteDisplacement > 0)
    {
        ULONG runWrite = min(ByteDisplacement, m_ulDmaBufferSize - bufferOffset);
        m_pLoopbackBuffer->Write(m_pDmaBuffer + bufferOffset, runWrite);
        bufferOffset = (bufferOffset + runWrite) % m_ulDmaBufferSize;
        ByteDisplacement -= runWrite;
    }
}

//=============================================================================
#pragma code_seg()
ULONG CMiniportWaveRTStream::ReadLoopback
(
    _In_ ULONG ByteDisplacement
)
/*++

Routine Description:

Reads the virtual cable's kernel ring buffer and writes the PCM directly into
the capture DMA buffer.  The Mic carries exactly what was rendered to the
cable's Play endpoint (kernel loopback).  Any underrun is filled with silence.
Called from the capture stream's timer DPC.

M8 (build 33): the function now RETURNS the number of bytes it really consumed,
and the caller (UpdatePosition) advances the DMA/linear positions by that same
number -- "consume what you report".

The old version broke out of the copy loop as soon as fewer than one whole frame
were left before the end of the DMA buffer ("run == 0"), while UpdatePosition went
on to advance m_ullLinearPosition / the play+write positions by the FULL time-based
ByteDisplacement.  The skipped bytes were never retried, m_ullLinearPosition %
m_ulDmaBufferSize (the DMA write offset used by the NEXT callback) no longer
matched the ring read pointer, and at any rate whose per-tick byte count is not a
whole number of frames (44.1 kHz family: 44100*6 = 264600 B/s -> 264/265 bytes per
1 ms tick) the frame-align remainder fired regularly, i.e. the capture stream kept
writing frame-shifted data once per DMA buffer wrap = the "long-term periodic
misalignment" this fixes.

--*/
{
    if (m_pDmaBuffer == NULL || m_ulDmaBufferSize == 0 || m_pLoopbackBuffer == NULL)
    {
        return 0;
    }

    ULONG      sampleRate = 48000;
    if (m_pWfExt != NULL && m_pWfExt->Format.nSamplesPerSec != 0)
    {
        sampleRate = m_pWfExt->Format.nSamplesPerSec;
    }

    ULONG consumed = 0;
    ULONG bufferOffset = (ULONG)(m_ullLinearPosition % m_ulDmaBufferSize);
    const ULONG blockAlign = (m_pWfExt != NULL && m_pWfExt->Format.nBlockAlign != 0)
                                 ? m_pWfExt->Format.nBlockAlign
                                 : 6;

    // Normally this will loop no more than once for a single wrap, but if
    // many bytes have been displaced then this may loop many times.
    while (consumed < ByteDisplacement)
    {
        ULONG run = min(ByteDisplacement - consumed, m_ulDmaBufferSize - bufferOffset);
        run -= (run % blockAlign);   // frame-align (build 12: any block align)
        if (run == 0)
        {
            // Fewer than one whole frame fits before the end of the DMA buffer.
            // The caller carries the remainder (m_ulCaptureFrameResidual), so these
            // bytes are retried on the next callback instead of being skipped while
            // the positions move on without them (that was the M8 bug).
            break;
        }

        // Copy the cable's ring straight into the capture DMA.  build 58:
        // ReadWithCushion prefills an adaptive jitter cushion (30..60 ms) and
        // zero-fills only while the producer is genuinely behind, absorbing
        // IPC-thread scheduling spikes instead of letting them become audible
        // dropouts on the Mic endpoint.
        m_pLoopbackBuffer->ReadWithCushion(m_pDmaBuffer + bufferOffset, run,
                                           sampleRate, blockAlign);

        // Apply the Mic endpoint's volume/mute (build 11).  Without this the
        // KS volume node only stored a number and the slider did nothing.
        ApplyCaptureVolume(m_pDmaBuffer + bufferOffset, run);

        bufferOffset = (bufferOffset + run) % m_ulDmaBufferSize;
        consumed += run;
    }

    // M8 (build 33): report what was really consumed -- UpdatePosition advances the
    // DMA/linear positions by exactly this value.
    return consumed;
}

//=============================================================================
// build 12: scale an IEEE-754 single by a Q16 gain WITHOUT touching the FPU.
//
// ApplyCaptureVolume runs in the WaveRT notification DPC (DISPATCH_LEVEL) where
// floating point is illegal -- the interrupted thread owns the FPU state, so an
// FP instruction can raise #NM and bugcheck the machine.  The scale is therefore
// done on the float's bit pattern: the value is  significand * 2^(exp-150), and
// multiplying the 24-bit significand by the Q16 gain in 64-bit integer math
// gives the exact product, which we then renormalise back into IEEE-754.
// (Underflow is flushed to zero; overflow saturates to the largest finite value.)
//=============================================================================
static
float VdScaleFloatQ16
(
    _In_ float Value,
    _In_ LONG  GainQ16
)
{
    ULONG bits;
    RtlCopyMemory(&bits, &Value, sizeof(bits));

    const ULONG sign = bits & 0x80000000u;
    const ULONG exp  = (bits >> 23) & 0xFFu;
    const ULONG mant = bits & 0x7FFFFFu;

    // 0 dB, zero, denormal-zero, infinity or NaN: leave untouched.
    if (GainQ16 == 65536 || exp == 0xFFu || (exp == 0 && mant == 0))
    {
        return Value;
    }

    // Fully attenuated -> signed zero.
    if (GainQ16 <= 0)
    {
        const ULONG zero = sign;
        float result;
        RtlCopyMemory(&result, &zero, sizeof(result));
        return result;
    }

    // significand * gain (handles IEEE 754 subnormals cleanly without a phantom hidden bit).
    const ULONGLONG sig = (exp == 0) ? (ULONGLONG)mant : (ULONGLONG)(mant | 0x800000u);
    const LONG baseExp  = (exp == 0) ? 1 : (LONG)exp;
    const ULONGLONG product = sig * (ULONGLONG)GainQ16;

    // Position of the product's most significant bit.
    ULONG msb = 0;
    for (ULONGLONG t = product; t > 1; t >>= 1)
    {
        ++msb;
    }

    // value * gain = normalized * 2^(baseExp + msb - 189); rebuild the biased exponent (189 - 150 = 39).
    LONG newExp = baseExp + (LONG)msb - 39;

    ULONGLONG normalized = (msb >= 23) ? (product >> (msb - 23))
                                       : (product << (23 - msb));

    if (newExp >= 0xFF)
    {
        // Overflow: saturate to the largest finite magnitude.
        const ULONG maxBits = sign | 0x7F7FFFFFu;
        float result;
        RtlCopyMemory(&result, &maxBits, sizeof(result));
        return result;
    }
    if (newExp <= 0)
    {
        const ULONG zero = sign;
        float result;
        RtlCopyMemory(&result, &zero, sizeof(result));
        return result;
    }

    const ULONG out = sign | ((ULONG)newExp << 23) | ((ULONG)normalized & 0x7FFFFFu);

    float result;
    RtlCopyMemory(&result, &out, sizeof(result));
    return result;
}

//=============================================================================
#pragma code_seg()
VOID CMiniportWaveRTStream::ApplyCaptureVolume
(
    _Inout_updates_bytes_(Bytes) PBYTE pData,
    _In_ ULONG Bytes
)
/*++

Routine Description:

  Applies the Mic endpoint's volume (KS volume node, Q16 gain cached in the
  adapter) and mute to the PCM just read out of the MIC ring.  Called from the
  capture stream's timer DPC (DISPATCH_LEVEL), so it must be integer-only and
  touch non-paged memory exclusively.

  build 12: handles every format the endpoints accept --
  16/24/32-bit integer PCM (2 channels) and 32-bit IEEE float.

--*/
{
    if (pData == NULL || Bytes == 0 || m_pCaptureGain == NULL || m_pWfExt == NULL)
    {
        return;
    }

    const ULONG bits       = m_pWfExt->Format.wBitsPerSample;
    const ULONG channels   = m_pWfExt->Format.nChannels;
    const ULONG blockAlign = m_pWfExt->Format.nBlockAlign;
    if (channels == 0 || blockAlign == 0 || channels > 2)
    {
        return;                              // only stereo/mono layouts supported
    }

    const ULONG frames = Bytes / blockAlign;
    if (frames == 0)
    {
        return;
    }

    const BOOLEAN isFloat = m_bFloatFormat;

    // P1-1.5: mute is per channel (index 0 = left/ch0, 1 = right/ch1).
    const LONG mute0 = (m_pCaptureMute != NULL) ? m_pCaptureMute[0] : 0;
    const LONG mute1 = (m_pCaptureMute != NULL) ? m_pCaptureMute[1] : 0;
    if (mute0 != 0 && (channels == 1 || mute1 != 0))
    {
        RtlZeroMemory(pData, frames * blockAlign);
        return;
    }

    const LONG gain0 = (mute0 != 0) ? 0 : m_pCaptureGain[0];
    const LONG gain1 = (channels > 1)
                           ? ((mute1 != 0) ? 0 : m_pCaptureGain[1])
                           : gain0;
    if (gain0 == 65536 && gain1 == 65536)
    {
        return;                              // 0 dB -- nothing to do
    }

    for (ULONG i = 0; i < frames; ++i)
    {
        PBYTE p = pData + (SIZE_T)i * blockAlign;

        for (ULONG ch = 0; ch < channels; ++ch)
        {
            const LONG gain = (ch == 0) ? gain0 : gain1;

            if (isFloat && bits == 32)
            {
                // Integer-only (see VdScaleFloatQ16): no FPU in the DPC.
                float f;
                RtlCopyMemory(&f, p, sizeof(float));
                f = VdScaleFloatQ16(f, gain);
                RtlCopyMemory(p, &f, sizeof(float));
                p += sizeof(float);
            }
            else if (bits == 16)
            {
                SHORT s;
                RtlCopyMemory(&s, p, sizeof(SHORT));
                LONGLONG v = ((LONGLONG)s * gain) >> 16;
                if (v > 32767) v = 32767;
                else if (v < -32768) v = -32768;
                s = (SHORT)v;
                RtlCopyMemory(p, &s, sizeof(SHORT));
                p += sizeof(SHORT);
            }
            else if (bits == 24)
            {
                LONG s = (LONG)((ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16));
                if (s & 0x800000)
                {
                    s |= (LONG)0xFF000000;   // sign-extend 24 -> 32 bit
                }

                LONGLONG v = ((LONGLONG)s * gain) >> 16;
                if (v > 8388607) v = 8388607;
                else if (v < -8388608) v = -8388608;

                const ULONG u = (ULONG)(v & 0xFFFFFF);
                p[0] = (BYTE)(u & 0xFF);
                p[1] = (BYTE)((u >> 8) & 0xFF);
                p[2] = (BYTE)((u >> 16) & 0xFF);
                p += 3;
            }
            else if (bits == 32)
            {
                LONG s;
                RtlCopyMemory(&s, p, sizeof(LONG));
                LONGLONG v = ((LONGLONG)s * gain) >> 16;
                if (v > 2147483647LL) v = 2147483647LL;
                else if (v < -2147483648LL) v = -2147483648LL;
                s = (LONG)v;
                RtlCopyMemory(p, &s, sizeof(LONG));
                p += sizeof(LONG);
            }
            else
            {
                return;                      // unsupported depth -- leave untouched
            }
        }
    }
}

//=============================================================================
#pragma code_seg("PAGE")
STDMETHODIMP_(NTSTATUS) 
CMiniportWaveRTStream::SetContentId
(
    _In_  ULONG                   contentId,
    _In_  PCDRMRIGHTS             drmRights
)
/*++

Routine Description:

  Sets DRM content Id for this stream. Also updates the Mixed content Id.

Arguments:

  contentId - new content id

  drmRights - rights for this stream.

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    DPF_ENTER(("[CMiniportWaveRT::SetContentId]"));

    NTSTATUS    ntStatus;
    ULONG       ulOldContentId = m_ulContentId;

    m_ulContentId = contentId;

    //
    // Miniport should create a mixed DrmRights.
    //
    ntStatus = m_pMiniport->UpdateDrmRights();

    //
    // Restore the previous content Id on failure.
    //
    if (!NT_SUCCESS(ntStatus))
    {
        m_ulContentId = ulOldContentId;
    }
    UNREFERENCED_PARAMETER(drmRights);

    //
    // From MSDN:
    //
    // This sample doesn't forward protected content, but if your driver uses 
    // lower layer drivers or a different stack to properly work, please see the 
    // following info from MSDN:
    //
    // "Before allowing protected content to flow through a data path, the system
    // verifies that the data path is secure. To do so, the system authenticates
    // each module in the data path beginning at the upstream end of the data path
    // and moving downstream. As each module is authenticated, that module gives
    // the system information about the next module in the data path so that it
    // can also be authenticated. To be successfully authenticated, a module's 
    // binary file must be signed as DRM-compliant.
    //
    // Two adjacent modules in the data path can communicate with each other in 
    // one of several ways. If the upstream module calls the downstream module 
    // through IoCallDriver, the downstream module is part of a WDM driver. In 
    // this case, the upstream module calls the DrmForwardContentToDeviceObject
    // function to provide the system with the device object representing the 
    // downstream module. (If the two modules communicate through the downstream
    // module's COM interface or content handlers, the upstream module calls 
    // DrmForwardContentToInterface or DrmAddContentHandlers instead.)
    //
    // DrmForwardContentToDeviceObject performs the same function as 
    // PcForwardContentToDeviceObject and IDrmPort2::ForwardContentToDeviceObject." 
    //
    // Other supported DRM DDIs for down-level module validation are: 
    // DrmForwardContentToInterfaces and DrmAddContentHandlers.
    //
    // For more information, see MSDN's DRM Functions and Interfaces.
    //

    return ntStatus;
} // SetContentId

//=============================================================================
#pragma code_seg()
void
TimerNotifyRT
(
    _In_      PEX_TIMER    Timer,
    _In_opt_  PVOID        DeferredContext
)
{
    LARGE_INTEGER qpc;
    LARGE_INTEGER qpcFrequency;
    BOOL bufferCompleted = FALSE;

    // D2-6 (2026-10-02): work collected under m_PositionSpinLock and performed
    // after it is released.
    PADAPTERCOMMON pAdapterComm = NULL;
    BOOL           etwUnderrun = FALSE;
    ULONGLONG      etwLinearPosition = 0;
    ULONG          etwWritePosition = 0;

    BOOL           shouldSignalEvents = FALSE;

    UNREFERENCED_PARAMETER(Timer);

    _IRQL_limited_to_(DISPATCH_LEVEL);

    CMiniportWaveRTStream* _this = (CMiniportWaveRTStream*)DeferredContext;
    
    if (NULL == _this)
    {
        return;
    }

    KIRQL oldIrql;
    ULONGLONG completedPackets = 1;
    KeAcquireSpinLock(&_this->m_PositionSpinLock, &oldIrql);

    qpc = KeQueryPerformanceCounter(&qpcFrequency);

    // Convert ticks to 100ns units.
    LONGLONG  hnsCurrentTime = KSCONVERT_PERFORMANCE_TIME(_this->m_ullPerformanceCounterFrequency.QuadPart, qpc);

    // Clamp carried remainder to [0, intervalHns) so a host stall never builds multi-interval catch-up debt.
    LONGLONG elapsedSigned = hnsCurrentTime - _this->m_ullLastDPCTimeStamp + _this->m_hnsDPCTimeCarryForward;
    ULONGLONG intervalHns  = (_this->m_ullNotificationIntervalHns > 0)
                                 ? _this->m_ullNotificationIntervalHns
                                 : ((ULONGLONG)_this->m_ulNotificationIntervalMs * 10000ULL);

    if (elapsedSigned >= 0)
    {
        ULONGLONG elapsedHns = (ULONGLONG)elapsedSigned;
        if (intervalHns == 0)
        {
            _this->m_hnsDPCTimeCarryForward = 0;
            _this->m_ullLastDPCTimeStamp = hnsCurrentTime;
            bufferCompleted = TRUE;
        }
        else if (elapsedHns >= intervalHns)
        {
            _this->m_hnsDPCTimeCarryForward = (LONGLONG)(elapsedHns % intervalHns);
            _this->m_ullLastDPCTimeStamp = hnsCurrentTime;
            bufferCompleted = TRUE;
            // P1-1.3: a delayed DPC can cover several notification intervals;
            // advance the packet counter by the same number of whole periods
            // (capped to one DMA buffer period, matching UpdatePosition's clamp).
            completedPackets = elapsedHns / intervalHns;
            if (completedPackets == 0)
            {
                completedPackets = 1;
            }
            ULONGLONG maxPackets = (_this->m_ulNotificationsPerBuffer > 0)
                                       ? (ULONGLONG)_this->m_ulNotificationsPerBuffer
                                       : 1ULL;
            if (completedPackets > maxPackets)
            {
                completedPackets = maxPackets;
            }
        }
        else if (intervalHns >= 10000ULL &&
                 elapsedHns + 10000ULL >= intervalHns)
        {
            // R-1: tolerate a timer firing up to 1 ms early; keep the small
            // negative remainder so the next wake still lands on schedule.
            _this->m_hnsDPCTimeCarryForward = (LONGLONG)elapsedHns - (LONGLONG)intervalHns;
            _this->m_ullLastDPCTimeStamp = hnsCurrentTime;
            bufferCompleted = TRUE;
            completedPackets = 1;
        }
    }
    else
    {
        _this->m_hnsDPCTimeCarryForward = 0;
        _this->m_ullLastDPCTimeStamp = hnsCurrentTime;
    }

    if (!bufferCompleted && !_this->m_bEoSReceived)
    {
        goto End;
    }

    // P0-4: only advance positions and packet counters while actually in RUN.
    if (_this->m_KsState != KSSTATE_RUN)
    {
        goto End;
    }

    _this->UpdatePosition(qpc);

    if (!_this->m_bEoSReceived)
    {
        _this->m_llPacketCounter += (LONGLONG)completedPackets;
    }
    
    pAdapterComm = _this->m_pMiniport->GetAdapterCommObj();

    // D2-6 (2026-10-02): collect what has to happen, then do the expensive work
    // OUTSIDE the position spinlock.
    //
    // Simple buffer underrun detection.
    if (!_this->IsCurrentWaveRTWritePositionUpdated() && !_this->m_bEoSReceived)
    {
        etwUnderrun = TRUE;
        etwLinearPosition = _this->m_ullLinearPosition;
        etwWritePosition = _this->GetCurrentWaveRTWritePosition();
    }

    // Send buffer completion event if either of the following is true
    // 1. Driver consumed a complete buffer for this stream
    // 2. Driver consumed a partial buffer containing EoS for this stream
    if (bufferCompleted || _this->m_bLastBufferRendered)
    {
        shouldSignalEvents = TRUE;
    }

    if (_this->m_bLastBufferRendered)
    {
        // NOTE: ExCancelTimer deliberately STAYS under the lock.  It is a cheap,
        // non-blocking call, and keeping it in the same critical section as the
        // "m_bLastBufferRendered" decision and the timer teardown in the
        // destructor avoids a rearm/cancel ordering race -- the destructor's
        // ExDeleteTimer(..., Wait=TRUE) + KeFlushQueuedDpcs() is the fence.
        ExCancelTimer(_this->m_pNotificationTimer, NULL);
    }

End:
    KeReleaseSpinLock(&_this->m_PositionSpinLock, oldIrql);

    // K-BSOD-1: signal all registered events directly inside m_NotificationListLock (outside m_PositionSpinLock).
    if (shouldSignalEvents)
    {
        KIRQL listIrql;
        KeAcquireSpinLock(&_this->m_NotificationListLock, &listIrql);
        if (!IsListEmpty(&_this->m_NotificationList))
        {
            PLIST_ENTRY leCurrent = _this->m_NotificationList.Flink;
            while (leCurrent != &_this->m_NotificationList)
            {
                NotificationListEntry* nleCurrent = CONTAINING_RECORD( leCurrent, NotificationListEntry, ListEntry);
                if (nleCurrent->NotificationEvent != NULL)
                {
                    KeSetEvent(nleCurrent->NotificationEvent, 0, FALSE);
                }
                leCurrent = leCurrent->Flink;
            }
        }
        KeReleaseSpinLock(&_this->m_NotificationListLock, listIrql);
    }

    // --- outside the spinlock: ETW reporting ---
    //
    // M6 (build 33) VERIFICATION for this DPC path: the ETW write below really is
    // OUTSIDE m_PositionSpinLock (released above at "End:"), which is the only thing
    // that matters here -- PortCls' MiniportWriteEtwEvent has no documented paging
    // guarantee, so it must never be reached at DISPATCH_LEVEL while this driver
    // holds a spin lock.  The call still happens at DISPATCH_LEVEL (the DPC's own
    // IRQL, which the DDI does support -- it exists precisely for glitch reporting
    // from the audio DPC), just not under the lock.  D2-6 established this pattern;
    // build 33 removed the last ETW-under-lock case in
    // SetCurrentWritePositionInternal (see the note there).
    if (etwUnderrun && pAdapterComm != NULL)
    {
        //Event type: eMINIPORT_GLITCH_REPORT
        //Parameter 1: Current linear buffer position 
        //Parameter 2: Previous WaveRtBufferWritePosition that the driver received 
        //Parameter 3: Major glitch code: 1:WaveRT buffer is underrun
        //Parameter 4: Minor code for the glitch cause
        pAdapterComm->WriteEtwEvent(eMINIPORT_GLITCH_REPORT,
                                    etwLinearPosition,
                                    etwWritePosition,
                                    1,      // WaveRT buffer is underrun
                                    0);
    }

    return;
}
//=============================================================================

