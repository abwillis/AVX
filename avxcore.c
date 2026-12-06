/* avxcore.c - portable core of AVXDD (see avxcore.h) */
#ifndef AVX_HOSTTEST
#include "Dev32lib.h"
#endif
#include "avxcore.h"

UCHAR       *g_pSlots;
ULONG        g_cbSlot;
ULONG        g_ulSlotBits;
ULONG        g_cSlots;
ULONG        g_fXinuse;
ULONG        g_fXsavec;
ULONG        g_ulExtMask;
AVXCORESTATS g_Core;

static ULONG g_ulSeq;
static UCHAR g_aScratch[128];

/* ---------------------------------------------------------------------- */
/* Decoder                                                                 */
/* ---------------------------------------------------------------------- */

static int SegFromPrefix(UCHAR b)
{
    switch (b) {
    case 0x26: return 0;  /* ES */
    case 0x2E: return 1;  /* CS */
    case 0x36: return 2;  /* SS */
    case 0x3E: return 3;  /* DS */
    case 0x64: return 4;  /* FS */
    case 0x65: return 5;  /* GS */
    }
    return -1;
}

int AvxDecodeFx(const UCHAR *p, ULONG cbAvail, AVXSITE *s)
{
    ULONG n = 0;
    int   seg = -1;
    UCHAR modrm, mod, reg, rm;
    int   fDisp32 = 0;

    if (cbAvail < 3) return 0;
    seg = SegFromPrefix(p[0]);
    if (seg >= 0) n = 1;

    if (cbAvail < n + 3) return 0;
    if (p[n] != 0x0F || p[n + 1] != 0xAE) return 0;
    s->ucPatchOff = (UCHAR)(n + 1);
    modrm = p[n + 2];
    mod = (UCHAR)(modrm >> 6);
    reg = (UCHAR)((modrm >> 3) & 7);
    rm  = (UCHAR)(modrm & 7);
    if (mod == 3 || reg > 1) return 0;
    s->ucOp = reg;            /* /0 = FXSAVE, /1 = FXRSTOR */
    n += 3;

    s->ucBase = AVXREG_NONE;
    s->ucIndex = AVXREG_NONE;
    s->ucScale = 0;
    s->lDisp = 0;

    if (rm == 4) {
        UCHAR sib, ss, idx, b;
        if (cbAvail < n + 1) return 0;
        sib = p[n++];
        ss  = (UCHAR)(sib >> 6);
        idx = (UCHAR)((sib >> 3) & 7);
        b   = (UCHAR)(sib & 7);
        if (idx != 4) { s->ucIndex = idx; s->ucScale = ss; }
        if (b == 5 && mod == 0) fDisp32 = 1;
        else s->ucBase = b;
    } else if (rm == 5 && mod == 0) {
        fDisp32 = 1;
    } else {
        s->ucBase = rm;
    }

    if (mod == 1) {
        if (cbAvail < n + 1) return 0;
        s->lDisp = (LONG)(signed char)p[n];
        n += 1;
    } else if (mod == 2 || fDisp32) {
        if (cbAvail < n + 4) return 0;
        s->lDisp = (LONG)((ULONG)p[n] | ((ULONG)p[n+1] << 8) |
                          ((ULONG)p[n+2] << 16) | ((ULONG)p[n+3] << 24));
        n += 4;
    }

    if (seg < 0) seg = (s->ucBase == 4 || s->ucBase == 5) ? 2 : 3;
    s->ucSeg = (UCHAR)seg;
    s->ucLen = (UCHAR)n;
    s->ucPad = 0;
    return (int)n;
}

/* ---------------------------------------------------------------------- */
/* CRC-32 (IEEE, reflected), bitwise: init-time only                       */
/* ---------------------------------------------------------------------- */
ULONG AvxCrc32(const UCHAR *p, ULONG cb)
{
    ULONG crc = 0xFFFFFFFFUL;
    while (cb--) {
        int k;
        crc ^= *p++;
        for (k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1)));
    }
    return ~crc;
}

/* ---------------------------------------------------------------------- */
/* Slot table                                                              */
/* ---------------------------------------------------------------------- */
void AvxCoreGeometry(ULONG ulSlotBits, ULONG cbPayload)
{
    g_ulSlotBits = ulSlotBits;
    g_cSlots = 1UL << ulSlotBits;
    g_cbSlot = AVX_SLOT_PAYLOAD_OFF + AVX_ROUND64(cbPayload);
}

ULONG AvxCoreTableBytes(void)
{
    return g_cSlots * g_cbSlot;
}

#define SLOT(i)  ((AVXSLOTHDR *)(g_pSlots + ((i) & (g_cSlots - 1)) * g_cbSlot))

static ULONG Hash(ULONG key)
{
    return ((key >> 4) * 0x9E3779B1UL) >> (32 - g_ulSlotBits);
}

static AVXSLOTHDR *Find(ULONG key)
{
    ULONG h = Hash(key), i;
    for (i = 0; i < AVX_PROBE_MAX; i++) {
        AVXSLOTHDR *s = SLOT(h + i);
        if (s->ulKey == key) return s;
        if (s->ulKey == AVX_KEY_EMPTY) return 0;
    }
    return 0;
}

static AVXSLOTHDR *FindOrAlloc(ULONG key)
{
    ULONG h = Hash(key), i;
    AVXSLOTHDR *pFree = 0, *pOld = 0;

    for (i = 0; i < AVX_PROBE_MAX; i++) {
        AVXSLOTHDR *s = SLOT(h + i);
        if (s->ulKey == key) return s;
        if (s->ulKey == AVX_KEY_EMPTY) {
            if (!pFree) pFree = s;
            break;
        }
        if (s->ulKey == AVX_KEY_TOMB) {
            if (!pFree) pFree = s;
            continue;
        }
        if (!pOld || (LONG)(s->ulSeq - pOld->ulSeq) < 0) pOld = s;
    }
    if (pFree) {
        pFree->ulKey = key;
        g_Core.ulSlotsUsed++;
        return pFree;
    }
    /* window full of live entries: evict the least recently saved */
    g_Core.ulEvictions++;
    pOld->ulKey = key;
    return pOld;
}

static void Drop(AVXSLOTHDR *s)
{
    s->ulKey = AVX_KEY_TOMB;
    g_Core.ulSlotsUsed--;
}

static int Same128x8(const UCHAR *a, const UCHAR *b)
{
    const ULONG *x = (const ULONG *)a, *y = (const ULONG *)b;
    int i;
    for (i = 0; i < 32; i++) if (x[i] != y[i]) return 0;
    return 1;
}

/* Bring the upper state to its initial configuration. */
static void InitUpper(void)
{
    if (g_fExt) AvxExtInit();      /* YMM/ZMM upper bits and k0-k7 */
    else        AvxVzeroupper();
}

/* Kernel just executed FXSAVE to ulKey.  XMM0-7 and the upper state are
 * still live in the registers. */
void AVXCALL AvxCoreSave(ULONG ulKey)
{
    AVXSLOTHDR *s;
    ULONG ulInUse = g_fExt ? g_ulExtMask : 4UL;

    g_Core.ulSaves++;
    if (ulKey < 16) return;

    if (g_fXinuse && !(AvxXgetbv(1) & ulInUse)) {
        /* every tracked component is in its initial state */
        g_Core.ulSavesInit++;
        s = Find(ulKey);
        if (s) Drop(s);
        return;
    }
    s = FindOrAlloc(ulKey);
    AvxSaveXmmLow(SLOT_LO(s));
    if (!g_fExt)        AvxSaveYmmHi(SLOT_EXT(s));
    else if (g_fXsavec) AvxXsavec(SLOT_EXT(s), g_ulExtMask);
    else                AvxXsave(SLOT_EXT(s), g_ulExtMask);
    s->ulSeq = ++g_ulSeq;
}

/* Kernel just executed FXRSTOR from ulKey.  XMM0-7 hold the restored image;
 * the upper state still holds whatever the previous owner left there. */
void AVXCALL AvxCoreRestore(ULONG ulKey)
{
    AVXSLOTHDR *s;

    g_Core.ulRestores++;
    s = (ulKey < 16) ? 0 : Find(ulKey);
    if (!s) {
        g_Core.ulRestoreMiss++;
        InitUpper();
        return;
    }
    AvxSaveXmmLow(g_aScratch);
    if (!Same128x8(g_aScratch, SLOT_LO(s))) {
        g_Core.ulRestoreMismatch++;
        Drop(s);
        InitUpper();
        return;
    }
    if (!g_fExt) {
        AvxRestoreYmmHi(SLOT_EXT(s));
    } else {
        /* Standard-format XRSTOR with RFBM[1]=0, RFBM[2]=1 still loads
         * MXCSR from the area: make it reload the current value. */
        if (!g_fXsavec) AvxStmxcsr(SLOT_EXT(s) + 24);
        AvxXrstor(SLOT_EXT(s), g_ulExtMask);
    }
    g_Core.ulRestoreHits++;
}
