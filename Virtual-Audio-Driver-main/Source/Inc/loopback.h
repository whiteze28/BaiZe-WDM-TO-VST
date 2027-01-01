/*++

Copyright (c) Virtual Audio Driver project. All Rights Reserved.

Module Name:

    loopback.h

Abstract:

    Declaration of the per-cable loopback ring buffer.

    Each "virtual cable" is implemented as one CLoopbackRingBuffer:
      - The RENDER stream (BaiZe Play N) writes the PCM data the system/DAW
        plays into the ring buffer.
      - The CAPTURE stream (BaiZe Mic N) reads the ring buffer and presents it
        to any application that records the mic endpoint.

    Four instances are owned by the adapter (one per virtual cable, Cable 1..4).
    They are completely isolated from each other so no cross-talk is possible.

    The buffer is NONPAGED POOL so the render/capture timer DPCs (which run at
    DISPATCH_LEVEL) can access it safely.  Positions are absolute byte counts
    (ULONGLONG) masked for indexing.  A spin lock protects the positions.

    For the low-latency IPC transport, a SEPARATE NAMED shared section
    (\BaseNamedObjects\Global\BaiZeRingN) carries a user-mode mirror of the
    ring.  The driver copies ring <-> section at PASSIVE_LEVEL (a periodic work
    item) -- the DPCs never touch the pageable section.  The user-mode mirror
    header is VD_SHARED_RING.

    NOTE (verified empirically 2026-09-29, plugin 1.2.1 log): the section MUST be
    created as \BaseNamedObjects\Global\BaiZeRingN.  User-mode
    OpenFileMapping("Global\\BaiZeRingN") resolves to exactly that object, while
    a name WITHOUT the Global component (\BaseNamedObjects\BaiZeRingN) is a
    DIFFERENT object that user mode never finds (every IPC open then fails with
    ERROR_FILE_NOT_FOUND and the plugins silently fall back to WASAPI).  Do not
    "simplify" this path.

    On overflow the oldest data is dropped; on underrun the consumer is zero
    filled (silence).

--*/

#ifndef _VIRTUALAUDIODRIVER_LOOPBACK_H_
#define _VIRTUALAUDIODRIVER_LOOPBACK_H_

#include <ntddk.h>

// Pool tag used for ring buffer allocations.
#define LOOPBACK_POOLTAG 'pbCV'

// Default ring buffer size in bytes.  For 48000 Hz / 24-bit / stereo the data
// rate is 48000 * 2 * 3 = 288000 bytes/s, so 1 << 19 (~0.52 MB) holds about
// 1.8 seconds of audio.
#define LOOPBACK_BUFFER_SIZE_BYTES (1 << 19)

// Magic for the shared ring header ('WDSR').
#define VD_SHARED_MAGIC 0x52534457UL

// build 51 / plugin 1.2.34 (audit #4): explicit session binding claim.
// While the section is still fresh (Magic == 0) the plugin that created it
// CAS-claims the header to VD_SHARED_CLAIM_MAGIC, fills SampleRate=sessionId /
// Channels=pid / WritePos=GetTickCount64() and finally publishes SubFormat =
// VD_SHARED_CLAIM_READY.  The driver inspects all candidate sessions, validates
// claimed session == directory session, prefers an actively streaming section
// then the newest valid claim, and replaces the header with the real one where
// Version carries the owner session: Version = 2 | (session << 16).  An old
// plugin simply never claims (Magic stays 0); an old driver treats any
// non-VD_SHARED_MAGIC header as fresh and initialises it.
// **Must stay byte-identical to wdm-vst3-juce/vd_ipc.h.**
#define VD_SHARED_CLAIM_MAGIC            0x434C4D52UL
#define VD_SHARED_INIT_MAGIC             0x494E4954UL
#define VD_SHARED_CLAIM_READY            0x434C4149UL
#define VD_SHARED_VERSION_BASE           2UL
#define VD_SHARED_VERSION_SESSION_SHIFT  16
#define VD_SHARED_VERSION_SESSION(v)     (((ULONG)(v) >> VD_SHARED_VERSION_SESSION_SHIFT) & 0xFFFFUL)
#define VD_SHARED_VERSION_MAKE(sid)      (VD_SHARED_VERSION_BASE | (((ULONG)(sid) & 0xFFFFUL) << VD_SHARED_VERSION_SESSION_SHIFT))

// LEAF name prefixes for the per-cable user-mode mirror sections -- the DIRECTORY
// part is supplied by the candidate list in VdIpcCreateBridge, which tries
// \Sessions\1\BaseNamedObjects\, \Sessions\2\..., \BaseNamedObjects\ and
// \BaseNamedObjects\Global\ in turn (the last one being the historical name that
// worked while the format was fixed at 48 kHz).
//
// Namespace facts measured with diag_ns (Windows-wide behaviour):
//   Local\<name>  and  <name>       -> \Sessions\<mySession>\BaseNamedObjects\<name>
//   Global\<name>                   -> the machine-wide namespace
//   \Sessions\0\BaseNamedObjects    -> does not exist at all (0xC0000034)
// which is why the driver's creation context and the app's session must agree.
//
// build 10 (v1.1.0): every cable owns TWO independent rings --
//   * PLAY ring (name BaiZeRingN): written by the Play N render stream and
//     mirrored to user-mode (WDM-TO-VST reads what is playing = loopback).
//   * MIC ring  (name BaiZeMicN) : written ONLY by the IPC bridge on behalf of
//     VST-TO-WDM, read by the Mic N capture stream (virtual microphone).
#define VD_RING_NAME_PREFIX     L"BaiZeRing"
#define VD_MIC_RING_NAME_PREFIX L"BaiZeMic"

// The user-mode mirror header.  Sits at the start of the named section; the
// PCM mirror ring follows at offset sizeof(VD_SHARED_RING).
//
// build 12: Version 2 adds FormatSerial.  The format fields (SampleRate /
// Channels / BitsPerSample / BlockAlign) describe the format the attached
// endpoint stream is running RIGHT NOW; the driver bumps FormatSerial whenever
// they change so the plugin can re-adapt (it uses to assume 48k/24-bit/6 bytes).
// **Must stay byte-identical to wdm-vst3-juce/vd_ipc.h.**
typedef struct _VD_SHARED_RING
{
    ULONG  Magic;              // VD_SHARED_MAGIC
    ULONG  Version;            // 2
    ULONG  SampleRate;         // e.g. 48000
    ULONG  Channels;           // 2
    ULONG  BitsPerSample;      // 16 / 24 / 32
    ULONG  BlockAlign;         // bytes per frame (4 / 6 / 8)
    ULONG  RingSize;           // power of two, bytes
    ULONG  Flags;              // direction: Flags & VD_IPC_DIR_MASK (+ request bits)
    volatile LONGLONG WritePos; // absolute bytes written into the mirror
    volatile LONGLONG ReadPos;  // absolute bytes drained from the mirror
    volatile ULONG FormatSerial; // bumped on any format change
    ULONG  SubFormat;          // VD_SUBFORMAT_PCM / VD_SUBFORMAT_FLOAT
} VD_SHARED_RING, *PVD_SHARED_RING;

// VD_SHARED_RING::SubFormat values (build 12).
#define VD_SUBFORMAT_PCM    0
#define VD_SUBFORMAT_FLOAT  1   // 32-bit IEEE float

//=============================================================================
// VD_SHARED_RING::Flags layout -- build 33.
//
// The DIRECTION lives in the low two bits and MUST always be read as
// "Flags & VD_IPC_DIR_MASK": bit 31 is a REQUEST bit, and a raw "Flags =="
// comparison against VD_IPC_DIR_READ/WRITE would silently fail (or worse, treat
// a reset request as "no direction") as soon as the plugin raises it.
//
// reset request protocol, plugin 1.2.9+ (M4):
//   The plugin used to zero the shared WritePos/ReadPos by itself when the
//   endpoint format changed.  Those counters are the DRIVER's mirror cursors:
//   the bridge derives "new bytes" from them, so a unilateral reset looked like
//   up to a whole ring of stale audio and produced one noise burst followed by a
//   long silence.  Since 1.2.9 the plugin only *requests* the reset by setting
//   bit 31 (plus bumping FormatSerial) and leaves the counters alone; the driver
//   acknowledges it in VdIpcCopy() by clearing the bit and resetting the PAIR of
//   mirror cursors at a point where it knows both sides.
//   The struct layout is unchanged (the macro only documents the bit), so old
//   and new plugins see the same ring offset.
//=============================================================================
#define VD_IPC_DIR_NONE           0
#define VD_IPC_DIR_READ           1      // ring -> section (WDM-TO-VST reads)
#define VD_IPC_DIR_WRITE          2      // section -> ring (VST-TO-WDM writes)
#define VD_IPC_DIR_MASK           0x3UL  // direction = Flags & VD_IPC_DIR_MASK
#define VD_IPC_FLAG_RESET_REQUEST 0x80000000UL  // bit 31: 'please reset the pair'

// build 58 (adaptive Mic anti-jitter): bits 8..11 of Flags advertise the
// driver's current Mic capture cushion in 10 ms units (3..6 = 30..60 ms) so
// VST-TO-WDM can show the real adaptive latency.  Direction bits and bit 31
// are untouched by the CAS updates; old plugins mask Flags with DIR_MASK and
// ignore these bits, and old drivers leave them 0 so new plugins fall back.
#define VD_IPC_FLAG_CUSHION_SHIFT 8
#define VD_IPC_FLAG_CUSHION_MASK  (0xFUL << VD_IPC_FLAG_CUSHION_SHIFT)

// build 58: Mic capture jitter cushion.  The kernel Mic ring is prefilled to
// this watermark before a capture stream consumes audio, then adaptively
// deepened in 10 ms steps on real underruns (no growth while the producer is
// deliberately idle) up to the maximum.  This absorbs the observed 10-50 ms
// IPC-thread wake jitter instead of letting the capture DPC zero-fill holes.
#define LOOPBACK_MIC_CUSHION_MIN_MS       30UL
#define LOOPBACK_MIC_CUSHION_MAX_MS       60UL
#define LOOPBACK_MIC_CUSHION_STEP_MS      10UL
#define LOOPBACK_MIC_PRODUCER_ACTIVE_HNS  2000000ULL  // 200 ms in 100 ns units

// D1-10 (2026-10-02): VdCreateNamedRingSection() was REMOVED.  It created eight
// \BaseNamedObjects\...  sections with an "Everyone: SECTION_MAP_READ |
// SECTION_MAP_WRITE" DACL on every boot, i.e. the exact opposite of the
// "the plugin creates it, the driver opens it" contract this driver moved to in
// build 24, and it handed any local process a writable window into the kernel
// ring.  The driver now only ever OPENS (VdIpcOpenExisting) and never creates.
class CLoopbackRingBuffer
{
public:
    CLoopbackRingBuffer()
        : m_pBuffer(NULL),
          m_ulBufferSize(0),
          m_ulMask(0),
          m_ullWritePos(0),
          m_ullReadPos(0),
          m_ulBlockAlign(6),      // 24-bit stereo (the historical default)
          m_bInitialized(FALSE),
          m_ulOverflowEvents(0),
          m_ullOverflowDropBytes(0),
          m_ulUnderrunEvents(0),
          m_ullUnderrunZeroBytes(0),
          m_ulCushionMs(LOOPBACK_MIC_CUSHION_MIN_MS),
          m_bPrefilling(TRUE),
          m_ullLastWriteTime(0),
          m_ullPendingGrowTime(0),
          m_ullLastCushionDecay(0),
          m_ulCushionGrowEvents(0)
    {
        KeInitializeSpinLock(&m_SpinLock);
    }

    ~CLoopbackRingBuffer()
    {
        Cleanup();
    }

    // Allocate a NONPAGED pool ring.  Call at PASSIVE_LEVEL (adapter Init).
    NTSTATUS Initialize(_In_ ULONG BufferSizeBytes)
    {
        NTSTATUS ntStatus = STATUS_SUCCESS;

        if (m_bInitialized)
        {
            Cleanup();
        }

        // D1-8 (2026-10-02): the doubling loop used to be able to wrap.  With a
        // requested size > 0x80000000 the shift overflows to 0, the loop then
        // spins forever (or exits with size == 0 -> m_ulMask = 0xFFFFFFFF,
        // i.e. every ring index becomes the raw offset and the DPC writes at an
        // arbitrary address).  Reject anything that cannot be represented as a
        // positive power of two, and verify the result really is one.
        if (BufferSizeBytes == 0 || BufferSizeBytes > 0x80000000u)
        {
            return STATUS_INVALID_PARAMETER;
        }

        ULONG size = 1;
        while (size < BufferSizeBytes)
        {
            size <<= 1;
        }

        if (size == 0 || (size & (size - 1)) != 0 || size > 0x80000000u)
        {
            return STATUS_INVALID_PARAMETER;
        }

        m_pBuffer = (PBYTE)ExAllocatePool2(POOL_FLAG_NON_PAGED, size, LOOPBACK_POOLTAG);
        if (m_pBuffer == NULL)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlZeroMemory(m_pBuffer, size);

        m_ulBufferSize = size;
        m_ulMask = size - 1;
        m_ullWritePos = 0;
        m_ullReadPos = 0;
        m_ulOverflowEvents = 0;
        m_ullOverflowDropBytes = 0;
        m_ulUnderrunEvents = 0;
        m_ullUnderrunZeroBytes = 0;
        m_ulCushionMs = LOOPBACK_MIC_CUSHION_MIN_MS;
        m_bPrefilling = TRUE;
        m_ullLastWriteTime = 0;
        m_ullPendingGrowTime = 0;
        m_ullLastCushionDecay = 0;
        m_ulCushionGrowEvents = 0;
        m_bInitialized = TRUE;

        return ntStatus;
    }

    // Release the ring.  Call at PASSIVE_LEVEL (adapter teardown).
    VOID Cleanup()
    {
        if (m_pBuffer != NULL)
        {
            ExFreePoolWithTag(m_pBuffer, LOOPBACK_POOLTAG);
            m_pBuffer = NULL;
        }

        m_ulBufferSize = 0;
        m_ulMask = 0;
        m_bInitialized = FALSE;
    }

    BOOLEAN IsInitialized() const
    {
        return m_bInitialized;
    }

    // Bytes per frame of the stream that owns this ring (4 = 16-bit stereo,
    // 6 = 24-bit stereo, 8 = 32-bit/32-bit-float stereo).  Set at PASSIVE_LEVEL
    // from the attached stream's negotiated format; used by Write() to drop a
    // whole number of frames on overflow.  build 12: no longer hardcoded to 6.
    VOID SetBlockAlign(_In_ ULONG BlockAlign)
    {
        m_ulBlockAlign = (BlockAlign == 0) ? 1 : BlockAlign;
    }

    ULONG BlockAlign() const
    {
        return m_ulBlockAlign;
    }

    ULONG RingSize() const
    {
        // D1-1 (2026-10-02): report 0 while uninitialised.  The IPC bridge uses
        // this to size the section view, and m_ulBufferSize is only meaningful
        // after Initialize() succeeded -- reporting a bogus size here would let
        // the bridge map/index a window the ring does not actually own.
        return m_bInitialized ? m_ulBufferSize : 0;
    }

    // Drop all stored data and realign the positions to zero.  Used by the IPC
    // bridge when a plugin (re)connects in WRITE mode so stale audio from a
    // previous session is never replayed.  Call at PASSIVE_LEVEL.
    VOID Reset()
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);
        m_ullWritePos = 0;
        m_ullReadPos  = 0;
        // build 58: a fresh capture starts by rebuilding the adaptive cushion.
        m_bPrefilling = TRUE;
        m_ullLastWriteTime = 0;
        // P1-1.4: a stopped/reset capture starts again at the minimum 30 ms
        // cushion instead of keeping a deepened 40-60 ms latency forever.
        m_ulCushionMs = LOOPBACK_MIC_CUSHION_MIN_MS;
        m_ullPendingGrowTime = 0;
        m_ullLastCushionDecay = 0;
        KeReleaseSpinLock(&m_SpinLock, oldIrql);
    }

    // Producer side.  Called from the render stream's timer DPC (DISPATCH_LEVEL).
    VOID Write(
        _In_reads_bytes_(Bytes) PBYTE pData,
        _In_ ULONG Bytes
    )
    {
        if (!m_bInitialized || (Bytes == 0) || (pData == NULL))
        {
            return;
        }

        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);

        // Late writer: if the reader has lapped ahead (e.g. a capture stream
        // ran during a long silence), never write BEHIND the read head -- the
        // ring would wrap and the reader would decode garbage for a whole cycle.
        if (m_ullReadPos > m_ullWritePos)
        {
            m_ullWritePos = m_ullReadPos;
        }

        const ULONGLONG ullStored = m_ullWritePos - m_ullReadPos;
        ULONG           ulMask    = m_ulMask;

        if (Bytes > m_ulBufferSize)
        {
            Bytes = m_ulBufferSize;
        }

        if (ullStored + Bytes > m_ulBufferSize)
        {
            ULONGLONG ullOverflow = ullStored + Bytes - m_ulBufferSize;

            // Drop a whole number of frames (the frame size is the attached
            // stream's block align -- 6 for 24-bit stereo, 8 for 32-bit, ...)
            // so the reader never decodes shifted samples.
            const ULONG align = m_ulBlockAlign;
            if (ullOverflow % align != 0)
            {
                ullOverflow += align - (ullOverflow % align);
            }
            if (ullOverflow > ullStored)
            {
                ullOverflow = ullStored;
            }
            m_ullReadPos += ullOverflow;
            if (ullOverflow > 0)
            {
                m_ullOverflowDropBytes += ullOverflow;
                if (m_ulOverflowEvents != MAXULONG)
                {
                    m_ulOverflowEvents++;
                }
            }
        }

        const ULONG offset = (ULONG)(m_ullWritePos & ulMask);
        const ULONG first  = min(Bytes, m_ulBufferSize - offset);

        RtlCopyMemory(m_pBuffer + offset, pData, first);
        if (first < Bytes)
        {
            RtlCopyMemory(m_pBuffer, pData + first, Bytes - first);
        }

        m_ullWritePos += Bytes;
        // build 58: producer liveness for adaptive cushion growth.  Updated
        // under the ring spinlock from PASSIVE_LEVEL (IPC bridge write).
        m_ullLastWriteTime = KeQueryInterruptTime();

        KeReleaseSpinLock(&m_SpinLock, oldIrql);
    }

    // Current absolute write position (for the IPC bridge's incremental mirror).
    ULONGLONG WritePosition()
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);
        const ULONGLONG wp = m_ullWritePos;
        KeReleaseSpinLock(&m_SpinLock, oldIrql);
        return wp;
    }

    // Read the absolute byte range [from, to) WITHOUT consuming (does not touch
    // the read position).  Used by the IPC bridge to mirror ring->section.
    VOID ReadRange(
        _Out_writes_bytes_((ULONG)(to - from)) PBYTE pData,
        _In_ ULONGLONG from,
        _In_ ULONGLONG to
    )
    {
        if (!m_bInitialized || to <= from || pData == NULL)
        {
            return;
        }

        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);

        ULONG bytes = (ULONG)(to - from);
        if (bytes > m_ulBufferSize)
        {
            bytes = m_ulBufferSize;
        }

        const ULONG offset = (ULONG)(from & m_ulMask);
        const ULONG first  = min(bytes, m_ulBufferSize - offset);

        RtlCopyMemory(pData, m_pBuffer + offset, first);
        if (first < bytes)
        {
            RtlCopyMemory(pData + first, m_pBuffer, bytes - first);
        }

        KeReleaseSpinLock(&m_SpinLock, oldIrql);
    }

    // build 57 (OPT-1): combined "current write position + copy everything
    // available since `from`" under ONE spinlock acquisition.  The IPC bridge
    // used to call WritePosition() (lock #1), then ReadRange() (lock #2) per
    // 2 ms cycle, and VdIpcThreadProc's pre-scan took a third lock via
    // WritePosition().  Copying into `pData` (non-paged scratch) happens while
    // the ring lock is held, exactly like ReadRange did; the caller copies
    // from the scratch to the pageable mirror afterwards outside the lock.
    // If the producer has lapped the ring (new bytes > maxDistance or > ring
    // size), no bytes are copied and *outBytes stays 0 so the caller can
    // resync to the returned write position.
    ULONGLONG ReadAvailable(
        _In_ ULONGLONG from,
        _In_ ULONG frameAlign,
        _In_ ULONG maxBytes,
        _In_ ULONGLONG maxDistance,
        _Out_writes_bytes_(maxBytes) PBYTE pData,
        _Out_ ULONG* outBytes
    )
    {
        if (outBytes != NULL)
        {
            *outBytes = 0;
        }
        if (!m_bInitialized)
        {
            return 0;
        }

        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);
        const ULONGLONG wp = m_ullWritePos;
        if (pData != NULL && outBytes != NULL && maxBytes > 0 && wp > from)
        {
            const ULONGLONG newBytes = wp - from;
            if (newBytes <= maxDistance && newBytes <= m_ulBufferSize)
            {
                ULONG bytes = (ULONG)min(newBytes, (ULONGLONG)maxBytes);
                if (frameAlign > 1)
                {
                    bytes -= (bytes % frameAlign);
                }
                if (bytes > 0)
                {
                    const ULONG offset = (ULONG)(from & m_ulMask);
                    const ULONG first  = min(bytes, m_ulBufferSize - offset);
                    RtlCopyMemory(pData, m_pBuffer + offset, first);
                    if (first < bytes)
                    {
                        RtlCopyMemory(pData + first, m_pBuffer, bytes - first);
                    }
                    *outBytes = bytes;
                }
            }
        }
        KeReleaseSpinLock(&m_SpinLock, oldIrql);
        return wp;
    }

    // build 58: adaptive Mic capture read.  Unlike Read() below, this keeps a
    // target cushion in the ring: after a capture (re)start it holds incoming
    // audio and emits silence until the watermark is reached, and after a real
    // underrun (producer recently active) it deepens the target by 10 ms and
    // rebuilds the cushion instead of staying permanently at zero.  Only the
    // Mic capture path calls this; the Play ring keeps using ReadAvailable().
    // P1-1.4: a repeated write is required to confirm a mid-stream underrun, so
    // a DAW pause (no new writes after the ring drains) never grows the cushion;
    // long idle periods gradually decay it back to the 30 ms minimum.
    VOID ReadWithCushion(
        _Out_writes_bytes_(Bytes) PBYTE pData,
        _In_ ULONG Bytes,
        _In_ ULONG SampleRate,
        _In_ ULONG BlockAlign
    )
    {
        if (Bytes == 0 || pData == NULL)
        {
            return;
        }
        if (!m_bInitialized)
        {
            RtlZeroMemory(pData, Bytes);
            return;
        }

        const ULONG rate  = (SampleRate != 0) ? SampleRate : 48000;
        const ULONG align = (BlockAlign != 0) ? BlockAlign
                                              : ((m_ulBlockAlign != 0) ? m_ulBlockAlign : 6);

        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);

        const ULONGLONG now = KeQueryInterruptTime();

        // P1-1.4: evaluate a pending underrun candidate.  Only a producer write
        // shortly AFTER the underrun means the stream was still alive (real
        // scheduling jitter); a silent producer means the DAW stopped, so drop
        // the candidate without growing latency.
        if (m_ullPendingGrowTime != 0)
        {
            const BOOLEAN resumedSoon =
                (m_ullLastWriteTime > m_ullPendingGrowTime &&
                 (m_ullLastWriteTime - m_ullPendingGrowTime) <= LOOPBACK_MIC_PRODUCER_ACTIVE_HNS);
            if (resumedSoon)
            {
                if (m_ulCushionMs < LOOPBACK_MIC_CUSHION_MAX_MS)
                {
                    m_ulCushionMs += LOOPBACK_MIC_CUSHION_STEP_MS;
                    if (m_ulCushionMs > LOOPBACK_MIC_CUSHION_MAX_MS)
                    {
                        m_ulCushionMs = LOOPBACK_MIC_CUSHION_MAX_MS;
                    }
                    if (m_ulCushionGrowEvents != MAXULONG)
                    {
                        m_ulCushionGrowEvents++;
                    }
                }
                m_ullPendingGrowTime = 0;
            }
            else if (now > m_ullPendingGrowTime &&
                     (now - m_ullPendingGrowTime) > LOOPBACK_MIC_PRODUCER_ACTIVE_HNS)
            {
                m_ullPendingGrowTime = 0;
            }
        }

        // P1-1.4: after a long silent window (DAW stopped/paused), decay the
        // cushion one step per second back to the minimum 30 ms.
        const BOOLEAN longIdle =
            (m_ullLastWriteTime == 0) ||
            (now >= m_ullLastWriteTime &&
             (now - m_ullLastWriteTime) >= (LOOPBACK_MIC_PRODUCER_ACTIVE_HNS * 10ULL));
        if (longIdle)
        {
            if (m_ulCushionMs > LOOPBACK_MIC_CUSHION_MIN_MS)
            {
                if (m_ullLastCushionDecay == 0)
                {
                    m_ullLastCushionDecay = now;
                }
                else if (now >= m_ullLastCushionDecay &&
                         (now - m_ullLastCushionDecay) >= 10000000ULL)
                {
                    if (m_ulCushionMs > LOOPBACK_MIC_CUSHION_MIN_MS + LOOPBACK_MIC_CUSHION_STEP_MS)
                    {
                        m_ulCushionMs -= LOOPBACK_MIC_CUSHION_STEP_MS;
                    }
                    else
                    {
                        m_ulCushionMs = LOOPBACK_MIC_CUSHION_MIN_MS;
                    }
                    m_ullLastCushionDecay = now;
                }
            }
            else
            {
                m_ullLastCushionDecay = 0;
            }
        }
        else
        {
            m_ullLastCushionDecay = 0;
        }

        if (m_ullReadPos > m_ullWritePos)
        {
            m_ullReadPos = m_ullWritePos;
        }

        const ULONGLONG bytesPerSec = (ULONGLONG)rate * (ULONGLONG)align;
        ULONGLONG target = (bytesPerSec * (ULONGLONG)m_ulCushionMs) / 1000ULL;
        if (target > ((ULONGLONG)m_ulBufferSize / 2ULL))
        {
            target = (ULONGLONG)m_ulBufferSize / 2ULL;
        }

        const ULONGLONG stored = m_ullWritePos - m_ullReadPos;

        if (m_bPrefilling)
        {
            if (stored < target)
            {
                // Keep the arriving audio in the ring and let the capture
                // consumer hear silence until the cushion is rebuilt.
                RtlZeroMemory(pData, Bytes);
                KeReleaseSpinLock(&m_SpinLock, oldIrql);
                return;
            }
            m_bPrefilling = FALSE;
        }

        const ULONG toCopy = (ULONG)min((ULONGLONG)Bytes, stored);
        if (toCopy > 0)
        {
            const ULONG offset = (ULONG)(m_ullReadPos & m_ulMask);
            const ULONG first  = min(toCopy, m_ulBufferSize - offset);
            RtlCopyMemory(pData, m_pBuffer + offset, first);
            if (first < toCopy)
            {
                RtlCopyMemory(pData + first, m_pBuffer, toCopy - first);
            }
            m_ullReadPos += toCopy;
        }

        if (toCopy < Bytes)
        {
            RtlZeroMemory(pData + toCopy, Bytes - toCopy);
            m_ullUnderrunZeroBytes += (ULONGLONG)(Bytes - toCopy);
            if (m_ulUnderrunEvents != MAXULONG)
            {
                m_ulUnderrunEvents++;
            }

            // P1-1.4: remember the underrun candidate; growth is decided only
            // when the producer writes again shortly afterwards.
            const BOOLEAN producerActive =
                (m_ullLastWriteTime != 0 && now >= m_ullLastWriteTime &&
                 (now - m_ullLastWriteTime) <= LOOPBACK_MIC_PRODUCER_ACTIVE_HNS);
            if (producerActive && m_ullPendingGrowTime == 0)
            {
                m_ullPendingGrowTime = now;
            }
            m_bPrefilling = TRUE;
        }

        KeReleaseSpinLock(&m_SpinLock, oldIrql);
    }

    // Current adaptive cushion target in ms.  Lock-free read of the volatile
    // shadow (updated under m_SpinLock) so the 2 ms IPC cycle does not take the
    // ring spinlock just to publish the UI latency.
    ULONG CushionTargetMs() const
    {
        return (ULONG)m_ulCushionMs;
    }

    // Consumer side.  Called from the capture stream's timer DPC (DISPATCH_LEVEL).
    VOID Read(
        _Out_writes_bytes_(Bytes) PBYTE pData,
        _In_ ULONG Bytes
    )
    {
        if (!m_bInitialized || (Bytes == 0) || (pData == NULL))
        {
            return;
        }

        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);

        // Reader ahead of the writer (underrun from a late/silent producer):
        // realign to the write head so we zero-fill instead of reading garbage.
        if (m_ullReadPos > m_ullWritePos)
        {
            m_ullReadPos = m_ullWritePos;
        }

        const ULONGLONG ullStored = m_ullWritePos - m_ullReadPos;
        ULONG toCopy = (ULONG)min((ULONGLONG)Bytes, ullStored);

        if (toCopy > 0)
        {
            const ULONG offset = (ULONG)(m_ullReadPos & m_ulMask);
            const ULONG first  = min(toCopy, m_ulBufferSize - offset);

            RtlCopyMemory(pData, m_pBuffer + offset, first);
            if (first < toCopy)
            {
                RtlCopyMemory(pData + first, m_pBuffer, toCopy - first);
            }

            m_ullReadPos += toCopy;
        }

        if (toCopy < Bytes)
        {
            RtlZeroMemory(pData + toCopy, Bytes - toCopy);
            m_ullUnderrunZeroBytes += (ULONGLONG)(Bytes - toCopy);
            if (m_ulUnderrunEvents != MAXULONG)
            {
                m_ulUnderrunEvents++;
            }
        }

        KeReleaseSpinLock(&m_SpinLock, oldIrql);
    }

    // build 51 (audit #6): cumulative overflow / underrun telemetry.  Updated
    // under the ring spinlock from the DPCs; sampled at PASSIVE by the IPC
    // thread for the IpcStats registry report.
    VOID GetAudioErrorStats(
        _Out_opt_ ULONG*     OverflowEvents,
        _Out_opt_ ULONGLONG* OverflowBytes,
        _Out_opt_ ULONG*     UnderrunEvents,
        _Out_opt_ ULONGLONG* UnderrunBytes
    )
    {
        KIRQL oldIrql;
        KeAcquireSpinLock(&m_SpinLock, &oldIrql);
        if (OverflowEvents != NULL) { *OverflowEvents = m_ulOverflowEvents; }
        if (OverflowBytes  != NULL) { *OverflowBytes  = m_ullOverflowDropBytes; }
        if (UnderrunEvents != NULL) { *UnderrunEvents = m_ulUnderrunEvents; }
        if (UnderrunBytes  != NULL) { *UnderrunBytes  = m_ullUnderrunZeroBytes; }
        KeReleaseSpinLock(&m_SpinLock, oldIrql);
    }

private:
    PBYTE          m_pBuffer;     // Non-paged pool.
    ULONG          m_ulBufferSize;// Power of two, bytes.
    ULONG          m_ulMask;      // m_ulBufferSize - 1.
    ULONGLONG      m_ullWritePos; // Absolute bytes written.
    ULONGLONG      m_ullReadPos;  // Absolute bytes read.
    ULONG          m_ulBlockAlign;// Bytes per frame of the attached stream.
    KSPIN_LOCK     m_SpinLock;
    BOOLEAN        m_bInitialized;
    // build 51 (audit #6) audio error telemetry (guarded by m_SpinLock).
    ULONG          m_ulOverflowEvents;
    ULONGLONG      m_ullOverflowDropBytes;
    ULONG          m_ulUnderrunEvents;
    ULONGLONG      m_ullUnderrunZeroBytes;
    // build 58 adaptive Mic jitter cushion (writes guarded by m_SpinLock; the
    // volatile shadow is safe for lock-free reads by the IPC thread).
    volatile ULONG m_ulCushionMs;
    BOOLEAN        m_bPrefilling;
    ULONGLONG      m_ullLastWriteTime;      // 100 ns interrupt time of last Write
    ULONGLONG      m_ullPendingGrowTime;    // underrun candidate timestamp
    ULONGLONG      m_ullLastCushionDecay;   // long-idle decay pacing
    ULONG          m_ulCushionGrowEvents;
};

typedef CLoopbackRingBuffer *PCLoopbackRingBuffer;

#endif // _VIRTUALAUDIODRIVER_LOOPBACK_H_
