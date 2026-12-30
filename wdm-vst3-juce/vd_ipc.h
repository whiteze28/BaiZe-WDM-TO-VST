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
