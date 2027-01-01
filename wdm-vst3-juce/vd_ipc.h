//------------------------------------------------------------------------------
// vd_ipc.h - shared definitions for the IPC shared-ring transport.
//
// User-mode copy of the driver's VD_SHARED_RING header.  Must stay
// byte-for-byte identical to Source/Inc/loopback.h in the driver (natural
// alignment, no packing).
//
// The plugin creates TWO named sections per cable (build 24+ / plugin 1.2.7+):
//   PLAY ring  "Local\BaiZeRingN"  (WDM-TO-VST reads = 内录)
//   MIC  ring  "Local\BaiZeMicN"   (VST-TO-WDM writes = 麦克风)
// The driver opens them from its IPC system thread (VdIpcOpenExisting).  The
// two rings are independent, so Play N and Mic N never share a buffer.
//------------------------------------------------------------------------------
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Magic for the shared ring header ('WDSR').
#define VD_SHARED_MAGIC 0x52534457UL

// 1.2.34 / driver build 51 (audit #4): explicit session binding claim.  Must be
// byte-identical to Source/Inc/loopback.h.  Before a fresh section's header is
// initialised the creating plugin publishes a claim (session/pid/tick) so the
// driver can pick the right session when several sessions hold same-named
// sections; the driver replaces it with the real header and stores the owner
// session in Version = 2 | (session << 16).
#define VD_SHARED_CLAIM_MAGIC            0x434C4D52UL
#define VD_SHARED_INIT_MAGIC             0x494E4954UL
#define VD_SHARED_CLAIM_READY            0x434C4149UL
#define VD_SHARED_VERSION_BASE           2UL
#define VD_SHARED_VERSION_SESSION_SHIFT  16
#define VD_SHARED_VERSION_SESSION(v)     (((ULONG)(v) >> VD_SHARED_VERSION_SESSION_SHIFT) & 0xFFFFUL)
#define VD_SHARED_VERSION_MAKE(sid)      (VD_SHARED_VERSION_BASE | (((ULONG)(sid) & 0xFFFFUL) << VD_SHARED_VERSION_SESSION_SHIFT))

// Direction flags the plugin writes into VD_SHARED_RING::Flags.  The driver's
// bridge thread copies accordingly.  The direction occupies the low bits; the
// upper bits are request bits that never change the direction value itself.
#define VD_IPC_DIR_NONE    0
#define VD_IPC_DIR_READ    1      // ring -> section (WDM-TO-VST reads)
#define VD_IPC_DIR_WRITE   2      // section -> ring (VST-TO-WDM writes)
#define VD_IPC_DIR_MASK    0x3UL  // direction = Flags & VD_IPC_DIR_MASK

// 1.2.9 (M4): the plugin must NOT touch the shared byte counters any more.
//
// The render side used to zero WritePos/ReadPos whenever the endpoint format
// changed.  Those counters are the DRIVER's ring/Mirror cursors; the driver
// derives "new bytes" from (WritePos - its own last ring position), so a
// unilateral reset made it see a bogus delta (up to one whole ring of stale
// bytes replayed at once = the "one burst of noise"), after which its cursors
// had to catch up again (the "long silence afterwards").
//
// The plugin now only *requests* a reset through this bit in Flags and leaves
// both counters and FormatSerial alone; the driver polls Flags every 2 ms in
// VdIpcCopy(), clears bit 31, and resets WritePos/ReadPos as a PAIR.
#define VD_IPC_FLAG_RESET_REQUEST 0x80000000UL   // bit 31: 'please reset the pair'

// build 58: bits 8..11 of Flags carry the driver's adaptive Mic cushion in
// 10 ms units (3..6 = 30..60 ms); old plugins/drivers ignore or leave 0.
#define VD_IPC_FLAG_CUSHION_SHIFT 8
#define VD_IPC_FLAG_CUSHION_MASK  (0xFUL << VD_IPC_FLAG_CUSHION_SHIFT)

// VD_SHARED_RING::SubFormat values (build 12).
#define VD_SUBFORMAT_PCM    0
#define VD_SUBFORMAT_FLOAT  1     // 32-bit IEEE float

// Version 2 adds FormatSerial + SubFormat: since driver build 12 the endpoints
// accept 44.1..192 kHz with 16/24/32-bit PCM or 32-bit float, so the plugin must
// take the real format from this header instead of assuming 48k/24-bit/6 bytes.
// The driver updates the format fields and then bumps FormatSerial; read the
// serial, then the fields, then the serial again to detect a torn update.
typedef struct _VD_SHARED_RING
{
    ULONG  Magic;               // VD_SHARED_MAGIC
    ULONG  Version;             // 2
    ULONG  SampleRate;          // format of the attached endpoint stream
    ULONG  Channels;            // 2
    ULONG  BitsPerSample;       // 16 / 24 / 32
    ULONG  BlockAlign;          // bytes per frame (4 / 6 / 8)
    ULONG  RingSize;            // power of two, bytes
    ULONG  Flags;               // VD_IPC_DIR_* in the low bits, request bits above
    volatile LONGLONG WritePos; // absolute bytes written
    volatile LONGLONG ReadPos;  // absolute bytes read (kernel Mic only)
    volatile ULONG FormatSerial;// bumped whenever the format fields change
    ULONG  SubFormat;           // VD_SUBFORMAT_PCM / VD_SUBFORMAT_FLOAT
} VD_SHARED_RING;
