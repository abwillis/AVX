/* avxcore.h - portable core of AVXDD: FXSAVE/FXRSTOR decoder, CRC-32,
 * and the YMM_Hi128 slot table.  No OS/2 dependencies so the logic can be
 * unit-tested off-target.
 */
#ifndef AVXCORE_H
#define AVXCORE_H

#ifdef AVX_HOSTTEST
#include "stdint.h"
typedef uint32_t ULONG;
typedef int32_t  LONG;
typedef uint8_t  UCHAR;
#define AVXCALL
#else
#define AVXCALL __syscall
#endif

#define AVXOP_SAVE      0
#define AVXOP_RESTORE   1

#define AVXREG_NONE     0xFF

/* Layout must match the SITE_* equates in avxtrap.asm (16 bytes). */
typedef struct _AVXSITE {
    ULONG ulAddr;      /* +0  linear address of first byte (prefix incl.)  */
    UCHAR ucLen;       /* +4  instruction length                           */
    UCHAR ucOp;        /* +5  AVXOP_*                                      */
    UCHAR ucSeg;       /* +6  0 ES,1 CS,2 SS,3 DS,4 FS,5 GS                */
    UCHAR ucBase;      /* +7  base register 0..7 or AVXREG_NONE            */
    UCHAR ucIndex;     /* +8  index register 0..7 or AVXREG_NONE           */
    UCHAR ucScale;     /* +9  shift count 0..3                             */
    UCHAR ucPatchOff;  /* +10 offset of the 0AEh byte                      */
    UCHAR ucPad;       /* +11                                              */
    LONG  lDisp;       /* +12 displacement                                 */
} AVXSITE;

/* Decode a 32-bit-addressing FXSAVE/FXRSTOR m512 at p.  Returns the
 * instruction length (>0) or 0 if the bytes are not a supported form.
 * Accepted: optional one segment-override prefix, 0F AE /0 or /1, mod != 3.
 */
int AvxDecodeFx(const UCHAR *p, ULONG cbAvail, AVXSITE *pSite);

ULONG AvxCrc32(const UCHAR *p, ULONG cb);

/* Slot table ------------------------------------------------------------
 * Slots are g_cbSlot bytes (a multiple of 64) in a page-aligned table:
 *   +0    AVXSLOTHDR (64 bytes)
 *   +64   XMM0-7 at save time (validation copy, 128 bytes)
 *   +192  payload, 64-byte aligned:
 *           AVX-only path : YMM0-7 bits 255:128 (128 bytes)
 *           XSAVE path    : XSAVE/XSAVEC area for mask g_ulExtMask
 */
#define AVX_SLOT_BITS_AVX   13          /* default, AVX-only path        */
#define AVX_SLOT_BITS_EXT   12          /* default, XSAVE path           */
#define AVX_SLOT_BITS_MIN   10
#define AVX_SLOT_BITS_MAX   14
#define AVX_PROBE_MAX   16
#define AVX_KEY_EMPTY   0UL
#define AVX_KEY_TOMB    1UL

#define AVX_SLOT_HDR    64
#define AVX_SLOT_PAYLOAD_OFF 192
#define AVX_PAYLOAD_AVX 128

typedef struct _AVXSLOTHDR {
    ULONG ulKey;          /* +0  FXSAVE image address (hash key)           */
    ULONG ulSeq;          /* +4  save sequence, used for eviction          */
    ULONG aulPad[14];     /* +8  pad to 64 bytes                           */
} AVXSLOTHDR;

#define SLOT_LO(s)      ((UCHAR *)(s) + AVX_SLOT_HDR)
#define SLOT_EXT(s)     ((UCHAR *)(s) + AVX_SLOT_PAYLOAD_OFF)
#define AVX_ROUND64(x)  (((x) + 63UL) & ~63UL)

/* Register access primitives, provided by avxtrap.asm on target and by the
 * test harness on the host. */
void  AVXCALL AvxSaveXmmLow(void *p128);
void  AVXCALL AvxSaveYmmHi(void *p128);
void  AVXCALL AvxRestoreYmmHi(const void *p128);
void  AVXCALL AvxVzeroupper(void);
ULONG AVXCALL AvxXgetbv(ULONG ulIndex);
void  AVXCALL AvxXsave(void *pArea, ULONG ulMask);       /* p 64-aligned */
void  AVXCALL AvxXsavec(void *pArea, ULONG ulMask);
void  AVXCALL AvxXrstor(const void *pArea, ULONG ulMask);
void  AVXCALL AvxStmxcsr(void *p);
void  AVXCALL AvxExtInit(void);   /* VZEROUPPER + KXORW k0..k7          */

typedef struct _AVXCORESTATS {
    ULONG ulSaves, ulSavesInit, ulRestores, ulRestoreHits, ulRestoreMiss;
    ULONG ulRestoreMismatch, ulEvictions, ulSlotsUsed;
} AVXCORESTATS;

extern UCHAR       *g_pSlots;      /* g_cSlots * g_cbSlot bytes, resident   */
extern ULONG        g_cbSlot;      /* bytes per slot                        */
extern ULONG        g_ulSlotBits;  /* log2(g_cSlots)                        */
extern ULONG        g_cSlots;
extern ULONG        g_fXinuse;     /* XGETBV(1) usable                      */
extern ULONG        g_fXsavec;     /* compacted format                      */
extern ULONG        g_ulExtMask;   /* XSAVE mask (AVX|opmask|ZMM_Hi256)     */
extern AVXCORESTATS g_Core;

/* g_fExt is defined in avxtrap.asm (the late-CPU repair reads it). */
extern ULONG        g_fExt;        /* 1 = XSAVE path (AVX-512) active       */
#ifndef AVX_HOSTTEST
#pragma aux g_fExt "*"
#endif

/* Configure the table geometry (before allocation).  cbPayload is the
 * payload size (128 for AVX-only, XSAVE area size otherwise). */
void  AvxCoreGeometry(ULONG ulSlotBits, ULONG cbPayload);
ULONG AvxCoreTableBytes(void);

/* Called by the #UD handler with the global lock held, interrupts
 * disabled, on the driver's private flat stack. */
void AVXCALL AvxCoreSave(ULONG ulKey);
void AVXCALL AvxCoreRestore(ULONG ulKey);

#endif
