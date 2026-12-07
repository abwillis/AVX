/* avxdd.c - AVXDD.SYS: enables AVX (CR4.OSXSAVE + XCR0) on OS/2 and keeps
 * YMM0-7 bits 255:128 with each thread's FPU/SSE context by intercepting the
 * kernel's own FXSAVE/FXRSTOR instructions.
 *
 * Build: OpenWatcom + Drv32 kit + MiniDDK (see makefile).
 *
 * CONFIG.SYS:
 *   DEVICE=x:\path\AVXDD.SYS [/V] [/512] [/N:slots] [/K:crc32] [/S:off[,off...]]
 *     /512 also enable AVX-512 (XCR0=E7h) when every CPU supports it; the
 *          upper state is then kept with XSAVEC/XSAVE and XRSTOR
 *     /N:  slot count, decimal power of two 1024..16384
 *          (default 8192 AVX-only, 4096 with /512)
 *     /K:  CRC-32 of the kernel 32-bit code object, as shown by AVXCTL STATUS
 *     /S:  hex offsets of FXSAVE/FXRSTOR instructions inside that object,
 *          chosen from AVXCTL SURVEY after verification with the kernel
 *          debugger.  Sites are refused unless /K matches.
 *
 * Nothing is modified at load time.  AVXCTL INSTALL performs, in order:
 *   1. HOOKCPU on every CPU   (installs the #UD intercept in each IDT)
 *   2. PATCH once             (converts the listed sites to UD2)
 *   3. ENABLECPU on every CPU (CR4.OSXSAVE=1, XCR0=7, or E7h with /512)
 */
#include "Dev32lib.h"
#include "avxdd.h"
#include "avxcore.h"

char cDevName[] = AVXDD_NAME;

/* ---- avxtrap.asm --------------------------------------------------- */
extern void  __syscall AvxUdHandler(void);
extern void  __syscall AvxCpuid(ULONG ulLeaf, ULONG ulSub, ULONG *pRegs);
extern ULONG __syscall AvxReadCr0(void);
extern ULONG __syscall AvxReadCr4(void);
extern void  __syscall AvxWriteCr4(ULONG ulCr4);
extern void  __syscall AvxXsetbv(ULONG ulIndex, ULONG ulLo, ULONG ulHi);
extern void  __syscall AvxWriteGate(void *pGate, ULONG ulLo, ULONG ulHi);
extern void  __syscall AvxPatchByte(void *p, ULONG ulByte);

extern ULONG   g_OrigUd[2];
extern ULONG   g_OrigNm[2];
extern ULONG   g_FlatDS;
extern ULONG   g_FlatSS;
extern ULONG   g_PrivStackTop;
extern ULONG   g_ulUdChains;
extern ULONG   g_ulTsChains;
extern ULONG   g_cSites;
extern AVXSITE g_Sites[AVX_MAX_SITES];
extern ULONG   g_fAvxOn;
extern ULONG   g_Xcr0;
extern ULONG   g_ulRepairs;
#pragma aux g_OrigUd       "*"
#pragma aux g_OrigNm       "*"
#pragma aux g_FlatDS       "*"
#pragma aux g_FlatSS       "*"
#pragma aux g_PrivStackTop "*"
#pragma aux g_ulUdChains   "*"
#pragma aux g_ulTsChains   "*"
#pragma aux g_cSites       "*"
#pragma aux g_Sites        "*"
#pragma aux g_fAvxOn       "*"
#pragma aux g_Xcr0         "*"
#pragma aux g_ulRepairs    "*"

#define CR4_OSFXSR      0x00000200UL
#define CR4_OSXSAVE     0x00040000UL
#define XCR0_AVX_SET    0x00000007UL   /* x87 | SSE | AVX */
#define XCR0_512_SET    0x000000E7UL   /* + opmask | ZMM_Hi256 | Hi16_ZMM */
#define XMASK_EXT       0x00000064UL   /* AVX | opmask | ZMM_Hi256 (saved) */
#define PRIV_STACK_SIZE 0x4000UL
#define MAX_SURVEY      256

/* ---- driver state -------------------------------------------------- */
static ULONG       g_ulState;
static ULONG       g_ulLastError;
static ULONG       g_ulSiteError;
static int         g_fVerbose;
static ULONG       g_ulCpuid1Ecx, g_ulCpuid1Edx, g_ulCpuid7Ebx, g_ulXcr0Sup;
static ULONG       g_ulMaxLeaf;
static KERNELADR   g_Kadr;
static ULONG       g_ulKernCrc;
static ULONG       g_ulCfgCrc;
static int         g_fCfgCrc;
static ULONG       g_aulCfgOff[AVX_MAX_SITES];
static ULONG       g_cCfg;
static AVXSITE     g_aCfgSite[AVX_MAX_SITES];
static AVXSITEINFO g_aSurvey[MAX_SURVEY];
static ULONG       g_cSurvey;
static ULONG       g_aulIdt[AVX_MAX_IDT];
static ULONG       g_cIdt;
static ULONG       g_aulHooked[AVX_MAX_CPUS];
static ULONG       g_cHooked;
static ULONG       g_aulEnabled[AVX_MAX_CPUS];
static ULONG       g_cEnabled;
static ULONG       g_ulFlatCS;
static int         g_fWant512;
static ULONG       g_ulCfgSlotBits;
static ULONG       g_ulExtError;
static ULONG       g_ulExtArea;      /* XSAVE area bytes (ext path)       */
static ULONG       g_ulCpuSig;       /* feature signature of the init CPU */
static ULONG       g_ulCpuSigArea;   /* ... and its XSAVE area size        */
static int         g_iKadrRc;        /* FindKernelAddresses return value  */

/* ---------------------------------------------------------------------- */
static ULONG ApicId(void)
{
    ULONG r[4];
    if (g_ulMaxLeaf >= 0x0B) {
        AvxCpuid(0x0B, 0, r);
        if (r[1] != 0) return r[3];            /* x2APIC ID */
    }
    AvxCpuid(1, 0, r);
    return r[1] >> 24;                          /* initial APIC ID */
}

static int AddUnique(ULONG *a, ULONG *pc, ULONG max, ULONG v)
{
    ULONG i;
    for (i = 0; i < *pc; i++) if (a[i] == v) return 0;
    if (*pc >= max) return -1;
    a[(*pc)++] = v;
    return 1;
}

static int InList(const ULONG *a, ULONG c, ULONG v)
{
    ULONG i;
    for (i = 0; i < c; i++) if (a[i] == v) return 1;
    return 0;
}

/* Selector must be a GDT, present, base 0, 4 GB, 32-bit descriptor.
 * mode FLAT_CODE : execute, DPL 0
 * mode FLAT_DATA : data (any DPL)
 * mode FLAT_STACK: writable data, DPL 0, RPL 0 (loadable into SS at ring 0) */
#define FLAT_CODE   0
#define FLAT_DATA   1
#define FLAT_STACK  2
static int IsFlatSel(ULONG sel, int mode)
{
    UCHAR  gdtr[6];
    ULONG *d, lo, hi, base, limit, type, dpl;

    if (sel & 4) return 0;
    DevSGDT(gdtr);
    d = (ULONG *)(*(ULONG *)(gdtr + 2) + (sel & 0xFFF8));
    lo = d[0];
    hi = d[1];
    base  = (lo >> 16) | ((hi & 0xFF) << 16) | (hi & 0xFF000000UL);
    limit = (lo & 0xFFFF) | (hi & 0x000F0000UL);
    type  = (hi >> 8) & 0x1F;                   /* S + type */
    dpl   = (hi >> 13) & 3;
    if (base != 0 || limit != 0xFFFFF) return 0;
    if (!(hi & 0x00800000UL) || !(hi & 0x00400000UL) || !(hi & 0x8000)) return 0;
    switch (mode) {
    case FLAT_CODE:  return (type & 0x18) == 0x18 && dpl == 0;
    case FLAT_DATA:  return (type & 0x18) == 0x10;
    default:         return (type & 0x1A) == 0x12 && dpl == 0 && (sel & 3) == 0;
    }
}

static ULONG ParseHex(const char **pp)
{
    const char *p = *pp;
    ULONG v = 0;
    for (;;) {
        char c = *p;
        if (c >= '0' && c <= '9') v = (v << 4) | (ULONG)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (v << 4) | (ULONG)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (v << 4) | (ULONG)(c - 'A' + 10);
        else break;
        p++;
    }
    *pp = p;
    return v;
}

static void ParseArgs(const char *p)
{
    if (!p) return;
    while (*p) {
        if (*p++ != '/') continue;
        if (ArgCmp(p, "512")) {
            g_fWant512 = 1;
            p += 3;
        } else if (ArgCmp(p, "N:")) {
            ULONG v = 0, b;
            p += 2;
            while (*p >= '0' && *p <= '9') v = v * 10 + (ULONG)(*p++ - '0');
            for (b = AVX_SLOT_BITS_MIN; b <= AVX_SLOT_BITS_MAX; b++)
                if (v == (1UL << b)) g_ulCfgSlotBits = b;
            if (!g_ulCfgSlotBits) iprintf("AVXDD: /N:%lu ignored (power of two 1024..16384)\n", v);
        } else if (ArgCmp(p, "V")) {
            g_fVerbose = 1;
            p++;
        } else if (ArgCmp(p, "K:")) {
            p += 2;
            g_ulCfgCrc = ParseHex(&p);
            g_fCfgCrc = 1;
        } else if (ArgCmp(p, "S:")) {
            p += 2;
            for (;;) {
                ULONG v = ParseHex(&p);
                if (g_cCfg < AVX_MAX_SITES) g_aulCfgOff[g_cCfg++] = v;
                if (*p != ',') break;
                p++;
            }
        } else {
            iprintf("AVXDD: unknown switch /%s\n", p);
        }
    }
}

static void DetectCpu(void)
{
    ULONG r[4], cr4;

    AvxCpuid(0, 0, r);
    g_ulMaxLeaf = r[0];
    AvxCpuid(1, 0, r);
    g_ulCpuid1Ecx = r[2];
    g_ulCpuid1Edx = r[3];
    if (g_ulMaxLeaf >= 7) {
        AvxCpuid(7, 0, r);
        g_ulCpuid7Ebx = r[1];
    }
    if (g_ulMaxLeaf < 0x0D ||
        !(g_ulCpuid1Edx & (1UL << 24)) ||       /* FXSR  */
        !(g_ulCpuid1Edx & (1UL << 25)) ||       /* SSE   */
        !(g_ulCpuid1Ecx & (1UL << 26)) ||       /* XSAVE */
        !(g_ulCpuid1Ecx & (1UL << 28))) {       /* AVX   */
        g_ulLastError = AVXE_NOCPU;
        return;
    }
    AvxCpuid(0x0D, 0, r);
    g_ulXcr0Sup = r[0];
    if ((g_ulXcr0Sup & XCR0_AVX_SET) != XCR0_AVX_SET) {
        g_ulLastError = AVXE_NOCPU;
        return;
    }
    AvxCpuid(0x0D, 1, r);
    if (r[0] & 4) {
        g_fXinuse = 1;
        g_ulState |= AVXS_XINUSE;
    }
    g_ulState |= AVXS_CPU_OK;

    cr4 = AvxReadCr4();
    if (cr4 & CR4_OSXSAVE) {
        g_ulState |= AVXS_KERNEL_XSAVE;
        g_ulLastError = AVXE_KERNELXSAVE;
    }
    if (cr4 & CR4_OSFXSR) g_ulState |= AVXS_FXSR_ON;
    else if (!g_ulLastError) g_ulLastError = AVXE_NOFXSR;
}

static void DetectFlat(void)
{
    ULONG cs = DevGetCS(), ds = DevGetDS(), ss = DevGetSS();

    if (!IsFlatSel(cs, FLAT_CODE) || !IsFlatSel(ds, FLAT_DATA)) return;
    g_ulFlatCS = cs;
    g_FlatDS = ds;
    if (IsFlatSel(ss, FLAT_STACK))      g_FlatSS = ss;
    else if (IsFlatSel(ds, FLAT_STACK)) g_FlatSS = ds;
    else return;
    g_ulState |= AVXS_FLAT_OK;
}

/* Size of the XSAVE area for XMASK_EXT on the executing CPU, using the
 * compacted layout if fCompact, else the standard layout. 0 = unusable. */
static ULONG ExtAreaSize(int fCompact)
{
    static const ULONG aComp[3] = { 2, 5, 6 };
    ULONG r[4], cb, i, end;

    if (fCompact) {
        cb = 576;                                  /* legacy + header */
        for (i = 0; i < 3; i++) {
            AvxCpuid(0x0D, aComp[i], r);
            if (!r[0]) return 0;
            if (r[2] & 2) cb = AVX_ROUND64(cb);    /* 64-byte aligned component */
            cb += r[0];
        }
        return cb;
    }
    cb = 0;
    for (i = 0; i < 3; i++) {
        AvxCpuid(0x0D, aComp[i], r);
        if (!r[0] || !r[1]) return 0;
        end = r[1] + r[0];                         /* offset + size */
        if (end > cb) cb = end;
    }
    return cb;
}

/* Features that must be identical on every CPU.  *pArea receives the
 * XSAVE area size for the active layout (0 on the AVX-only path). */
static ULONG CpuSignature(ULONG *pArea)
{
    ULONG r[4], sig, maxl;

    AvxCpuid(0, 0, r);
    maxl = r[0];
    AvxCpuid(1, 0, r);
    sig = r[2] & ((1UL << 26) | (1UL << 28));           /* XSAVE, AVX */
    if (maxl >= 0x0D) {
        AvxCpuid(0x0D, 0, r);
        sig |= (r[0] & 0xE7UL) << 8;                    /* XCR0 supported */
        AvxCpuid(0x0D, 1, r);
        sig |= (r[0] & 6UL) << 16;                      /* XSAVEC, XINUSE */
    }
    if (maxl >= 7) {
        AvxCpuid(7, 0, r);
        if (r[1] & (1UL << 16)) sig |= 1UL << 30;       /* AVX512F */
    }
    *pArea = g_fExt ? ExtAreaSize(g_fXsavec) : 0;
    return sig;
}

static void DetectExt(void)
{
    ULONG r[4];

    if (!g_fWant512 || !(g_ulState & AVXS_CPU_OK) || (g_ulState & AVXS_KERNEL_XSAVE))
        return;
    if (g_ulMaxLeaf < 7 || !(g_ulCpuid7Ebx & (1UL << 16)) ||
        (g_ulXcr0Sup & XCR0_512_SET) != XCR0_512_SET) {
        g_ulExtError = AVXE_NO512;
        return;
    }
    AvxCpuid(0x0D, 1, r);
    g_fXsavec = (r[0] & 2) ? 1 : 0;
    g_ulExtArea = ExtAreaSize(g_fXsavec);
    if (!g_ulExtArea || g_ulExtArea > 4000) {
        g_ulExtError = AVXE_NO512;
        g_fXsavec = 0;
        return;
    }
    g_ulExtMask = XMASK_EXT;
    g_fExt = 1;
    g_ulState |= AVXS_AVX512;
    if (g_fXsavec) g_ulState |= AVXS_XSAVEC;
}

static int AllocMem(void)
{
    void *pLin, *pPhys = 0;
    ULONG cb, bits;

    bits = g_ulCfgSlotBits ? g_ulCfgSlotBits
                           : (g_fExt ? AVX_SLOT_BITS_EXT : AVX_SLOT_BITS_AVX);
    AvxCoreGeometry(bits, g_fExt ? g_ulExtArea : AVX_PAYLOAD_AVX);
    cb = AvxCoreTableBytes();

    if (KernVMAlloc(cb, VMDHA_FIXED, &pLin, &pPhys, 0)) return 0;
    if ((ULONG)pLin & 63) { KernVMFree(pLin); return 0; }  /* XSAVE needs 64 */
    memset(pLin, 0, cb);       /* also zeroes every XSAVE header */
    g_pSlots = (UCHAR *)pLin;

    pPhys = 0;
    if (KernVMAlloc(PRIV_STACK_SIZE, VMDHA_FIXED, &pLin, &pPhys, 0)) return 0;
    g_PrivStackTop = (ULONG)pLin + PRIV_STACK_SIZE - 16;
    g_ulState |= AVXS_MEM_OK;
    return 1;
}

static void SurveyObject(ULONG ulObj, ULONG ulBase, ULONG ulSize)
{
    const UCHAR *p = (const UCHAR *)ulBase;
    ULONG i;

    if (!ulBase || ulSize < 16) return;
    for (i = 4; i + 12 < ulSize && g_cSurvey < MAX_SURVEY; i++) {
        AVXSITE s;
        AVXSITEINFO *e;
        /* only report the prefixed form once */
        if (p[i] == 0x0F &&
            (p[i-1] == 0x26 || p[i-1] == 0x2E || p[i-1] == 0x36 ||
             p[i-1] == 0x3E || p[i-1] == 0x64 || p[i-1] == 0x65) &&
            AvxDecodeFx(p + i - 1, ulSize - i + 1, &s)) continue;
        if (!AvxDecodeFx(p + i, ulSize - i, &s)) continue;
        e = &g_aSurvey[g_cSurvey++];
        e->ulObject = ulObj;
        e->ulOffset = i;
        e->ulLinear = ulBase + i;
        e->ucOp = s.ucOp;
        e->ucLen = s.ucLen;
        e->ucSeg = s.ucSeg;
        e->ucFlags = (UCHAR)(s.ucBase == 4 ? 1 : 0);
        memcpy(e->aucBytes, p + i - 4, 16);
    }
}

static void ValidateSites(void)
{
    ULONG i, j;

    if (!g_cCfg) { g_ulSiteError = AVXE_NOSITES; return; }
    if (!g_fCfgCrc || g_ulCfgCrc != g_ulKernCrc) { g_ulSiteError = AVXE_BADCRC; return; }
    for (i = 0; i < g_cCfg; i++) {
        AVXSITE *s = &g_aCfgSite[i];
        ULONG off = g_aulCfgOff[i];
        if (off + 16 > g_Kadr.C32size ||
            !AvxDecodeFx((const UCHAR *)(g_Kadr.C32 + off), 16, s) ||
            s->ucBase == 4) {
            g_ulSiteError = AVXE_BADSITE;
            return;
        }
        s->ulAddr = g_Kadr.C32 + off;
        for (j = 0; j < i; j++)
            if (g_aCfgSite[j].ulAddr == s->ulAddr) { g_ulSiteError = AVXE_BADSITE; return; }
    }
    g_ulState |= AVXS_SITES_OK;
}

static void StrategyInit(REQPACKET *prp)
{
    UtSetDriverName(cDevName);
    ParseArgs(prp->init_in.szArgs);

    DetectCpu();
    DetectExt();
    g_ulCpuSig = CpuSignature(&g_ulCpuSigArea);
    DetectFlat();
    if (!(g_ulState & AVXS_FLAT_OK) && !g_ulLastError) g_ulLastError = AVXE_NOTFLAT;

    /* The return value of FindKernelAddresses is not documented in
     * Dev32lib.h and has been seen non-zero with C32/C16 filled in.  Accept
     * the result when the 32-bit code object is plausible; the CRC, survey
     * and /K: check all depend on it being right. */
    memset(&g_Kadr, 0, sizeof(g_Kadr));
    g_iKadrRc = FindKernelAddresses(&g_Kadr);
    if (g_Kadr.C32 && g_Kadr.C32size && g_Kadr.C32size < 0x01000000UL &&
        g_Kadr.C32 + g_Kadr.C32size > g_Kadr.C32) {
        g_ulState |= AVXS_KADR_OK;
        g_ulKernCrc = AvxCrc32((const UCHAR *)g_Kadr.C32, g_Kadr.C32size);
        SurveyObject(0, g_Kadr.C32, g_Kadr.C32size);
        SurveyObject(1, g_Kadr.C16, g_Kadr.C16size);
        ValidateSites();
    } else if (!g_ulLastError) {
        g_ulLastError = AVXE_NOKADR;
    }

    if ((g_ulState & AVXS_CPU_OK) && !(g_ulState & AVXS_KERNEL_XSAVE) &&
        (g_ulState & AVXS_FXSR_ON) && (g_ulState & AVXS_FLAT_OK)) {
        if (!AllocMem() && !g_ulLastError) g_ulLastError = AVXE_NOMEM;
    }

    iprintf("AVXDD: state %lx err %lu krnl crc %08lx, %lu candidate sites, %lu configured\n",
            g_ulState, g_ulLastError, g_ulKernCrc, g_cSurvey, g_cCfg);
    iprintf("AVXDD: FindKernelAddresses rc %d C32 %08lx/%lx C16 %08lx/%lx\n",
            g_iKadrRc, g_Kadr.C32, g_Kadr.C32size, g_Kadr.C16, g_Kadr.C16size);
    if (g_fVerbose && g_ulSiteError)
        iprintf("AVXDD: sites not usable, error %lu\n", g_ulSiteError);
    if (g_fExt)
        iprintf("AVXDD: AVX-512 via %s, area %lu bytes, %lu slots of %lu bytes\n",
                g_fXsavec ? "XSAVEC" : "XSAVE", g_ulExtArea, g_cSlots, g_cbSlot);
    else if (g_ulExtError)
        iprintf("AVXDD: /512 not supported on this CPU; AVX only\n");

    prp->usStatus = RPDONE;   /* stay resident so AVXCTL can report status */
}

/* ---------------------------------------------------------------------- */
#define READY_MASK (AVXS_CPU_OK | AVXS_FXSR_ON | AVXS_FLAT_OK | AVXS_MEM_OK)

static int Ready(void)
{
    return (g_ulState & READY_MASK) == READY_MASK && !(g_ulState & AVXS_KERNEL_XSAVE);
}

static int GateIs32(ULONG hi)
{
    ULONG t = (hi >> 8) & 0x1F;
    return (hi & 0x8000) && (t == 0x0E || t == 0x0F);   /* P, 32-bit int/trap */
}

static void IoctlHookCpu(AVXCPUOP *op)
{
    UCHAR  idtr[6];
    ULONG  fl, idt, *g6, *g7, newLo, newHi;
    ULONG  udOff, udSel, nmOff, nmSel;
    ULONG  h = (ULONG)AvxUdHandler;
    ULONG  area;

    op->ulRc = AVXE_NONE;
    if (!Ready()) { op->ulRc = AVXE_STATE; return; }
    if (CpuSignature(&area) != g_ulCpuSig || area != g_ulCpuSigArea) {
        op->ulApicId = ApicId();
        op->ulRc = AVXE_CPUDIFF;
        return;
    }

    fl = DevGetFlagsCli();
    DevSIDT(idtr);
    idt = *(ULONG *)(idtr + 2);
    op->ulIdtBase = idt;
    op->ulApicId = ApicId();
    g6 = (ULONG *)(idt + 6 * 8);
    g7 = (ULONG *)(idt + 7 * 8);
    newLo = (g_ulFlatCS << 16) | (h & 0xFFFF);

    if (!(g6[0] == newLo && (g6[1] & 0xFFFF0000UL) == (h & 0xFFFF0000UL))) {
        if (!GateIs32(g6[1]) || !GateIs32(g7[1])) {
            op->ulRc = AVXE_GATETYPE;
            goto out;
        }
        udOff = (g6[1] & 0xFFFF0000UL) | (g6[0] & 0xFFFF);
        udSel = g6[0] >> 16;
        nmOff = (g7[1] & 0xFFFF0000UL) | (g7[0] & 0xFFFF);
        nmSel = g7[0] >> 16;
        if (g_cIdt == 0) {
            g_OrigUd[0] = udOff; g_OrigUd[1] = udSel;
            g_OrigNm[0] = nmOff; g_OrigNm[1] = nmSel;
        } else if (g_OrigUd[0] != udOff || g_OrigUd[1] != udSel ||
                   g_OrigNm[0] != nmOff || g_OrigNm[1] != nmSel) {
            op->ulRc = AVXE_GATEDIFF;
            goto out;
        }
        if (AddUnique(g_aulIdt, &g_cIdt, AVX_MAX_IDT, idt) < 0) {
            op->ulRc = AVXE_TOOMANYIDT;
            goto out;
        }
        newHi = (h & 0xFFFF0000UL) | (g6[1] & 0xFFFF);  /* keep P/DPL/type */
        AvxWriteGate(g6, newLo, newHi);
    }
    AddUnique(g_aulHooked, &g_cHooked, AVX_MAX_CPUS, op->ulApicId);
out:
    op->ulCr4 = AvxReadCr4();
    DevPutFlags(fl);
}

static void IoctlPatch(AVXPATCH *pp)
{
    ULONG i;

    pp->ulRc = AVXE_NONE;
    pp->cPatched = g_cSites;
    if (g_ulState & AVXS_PATCHED) return;
    if (!Ready()) { pp->ulRc = AVXE_STATE; return; }
    if (!(g_ulState & AVXS_SITES_OK)) { pp->ulRc = g_ulSiteError; return; }
    if (g_cHooked == 0 || g_cHooked < pp->cCpusExpected) { pp->ulRc = AVXE_NOTHOOKED; return; }

    for (i = 0; i < g_cCfg; i++) {
        AVXSITE s;
        const UCHAR *p = (const UCHAR *)g_aCfgSite[i].ulAddr;
        if (!AvxDecodeFx(p, 16, &s) || s.ucLen != g_aCfgSite[i].ucLen) {
            pp->ulRc = AVXE_SITECHANGED;
            return;
        }
    }

    /* publish the site table before any site can trap */
    memcpy(g_Sites, g_aCfgSite, g_cCfg * sizeof(AVXSITE));
    g_cSites = g_cCfg;

    for (i = 0; i < g_cCfg; i++) {
        AVXSITE *s = &g_aCfgSite[i];
        AvxPatchByte((void *)(s->ulAddr + s->ucPatchOff), 0x0B);   /* 0F AE -> 0F 0B */
    }
    g_ulState |= AVXS_PATCHED;
    pp->cPatched = g_cSites;
}

static void IoctlEnableCpu(AVXCPUOP *op)
{
    UCHAR idtr[6];
    ULONG fl, cr4;

    op->ulRc = AVXE_NONE;
    if (!(g_ulState & AVXS_PATCHED)) { op->ulRc = AVXE_NOTPATCHED; return; }

    fl = DevGetFlagsCli();
    op->ulApicId = ApicId();
    DevSIDT(idtr);
    op->ulIdtBase = *(ULONG *)(idtr + 2);
    if (!InList(g_aulHooked, g_cHooked, op->ulApicId) ||
        !InList(g_aulIdt, g_cIdt, op->ulIdtBase)) {
        op->ulRc = AVXE_NOTHOOKED;
        goto out;
    }
    cr4 = AvxReadCr4();
    if (!(cr4 & CR4_OSXSAVE)) AvxWriteCr4(cr4 | CR4_OSXSAVE);
    g_Xcr0 = g_fExt ? XCR0_512_SET : XCR0_AVX_SET;
    AvxXsetbv(0, g_Xcr0, 0);
    if (g_fExt) AvxExtInit();            /* discard stale upper state, k0-k7 */
    else        AvxVzeroupper();         /* discard stale upper halves */
    AddUnique(g_aulEnabled, &g_cEnabled, AVX_MAX_CPUS, op->ulApicId);
    /* From now on the #UD handler enables any hooked CPU that still has
     * CR4.OSXSAVE=0 (CPUs brought online after INSTALL). */
    g_fAvxOn = 1;
out:
    op->ulCr4 = AvxReadCr4();
    op->ulXcr0 = (op->ulCr4 & CR4_OSXSAVE) ? AvxXgetbv(0) : 0;
    DevPutFlags(fl);
}

static void IoctlQuery(AVXQUERY *q)
{
    memset(q, 0, sizeof(*q));
    q->ulVersion        = AVXDD_VERSION;
    q->ulState          = g_ulState;
    q->ulLastError      = g_ulLastError ? g_ulLastError :
                          g_ulSiteError ? g_ulSiteError : g_ulExtError;
    q->ulCpuid1Ecx      = g_ulCpuid1Ecx;
    q->ulCpuid1Edx      = g_ulCpuid1Edx;
    q->ulCpuid7Ebx      = g_ulCpuid7Ebx;
    q->ulXcr0Supported  = g_ulXcr0Sup;
    q->ulKernC32        = g_Kadr.C32;
    q->ulKernC32Size    = g_Kadr.C32size;
    q->ulKernC16        = g_Kadr.C16;
    q->ulKernC16Size    = g_Kadr.C16size;
    q->ulKernCrc        = g_ulKernCrc;
    q->cSitesConfigured = g_cCfg;
    q->cSitesPatched    = (g_ulState & AVXS_PATCHED) ? g_cSites : 0;
    q->cIdtHooked       = g_cIdt;
    q->cCpusHooked      = g_cHooked;
    q->cCpusEnabled     = g_cEnabled;
    q->cSurvey          = g_cSurvey;
    q->Stats.ulSaves            = g_Core.ulSaves;
    q->Stats.ulSavesInit        = g_Core.ulSavesInit;
    q->Stats.ulRestores         = g_Core.ulRestores;
    q->Stats.ulRestoreHits      = g_Core.ulRestoreHits;
    q->Stats.ulRestoreMiss      = g_Core.ulRestoreMiss;
    q->Stats.ulRestoreMismatch  = g_Core.ulRestoreMismatch;
    q->Stats.ulEvictions        = g_Core.ulEvictions;
    q->Stats.ulSlotsUsed        = g_Core.ulSlotsUsed;
    q->Stats.ulTsChains         = g_ulTsChains;
    q->Stats.ulUdChains         = g_ulUdChains;
    q->Stats.ulRepairs          = g_ulRepairs;
    q->ulXcr0Target     = g_fExt ? XCR0_512_SET : XCR0_AVX_SET;
    q->ulExtMask        = g_fExt ? g_ulExtMask : 0;
    q->ulExtAreaSize    = g_fExt ? g_ulExtArea : 0;
    q->ulSlotSize       = g_cbSlot;
    q->cSlots           = g_cSlots;
}

static void IoctlSurvey(AVXSURVEY *sv)
{
    ULONG i, n = 0;
    for (i = sv->ulStart; i < g_cSurvey && n < AVX_SURVEY_BATCH; i++, n++)
        sv->aSite[n] = g_aSurvey[i];
    sv->cTotal = g_cSurvey;
    sv->cReturned = n;
}

static void StrategyIoctl(REQPACKET *prp)
{
    void *pv;
    USHORT cb = prp->ioctl.usDataLen;

    if (prp->ioctl.bCategory != AVX_IOCTL_CAT) {
        prp->usStatus |= RPERR | RPERR_BADCOMMAND;
        return;
    }
    pv = prp->ioctl.pvData;     /* Far16 -> flat conversion by the compiler */

    switch (prp->ioctl.bFunction) {
    case AVXF_QUERY: {
        AVXQUERY q;     /* older AVXCTL builds pass a shorter buffer */
        if (cb < 3 * sizeof(ULONG)) break;
        IoctlQuery(&q);
        memcpy(pv, &q, cb < sizeof(q) ? cb : sizeof(q));
        return;
    }
    case AVXF_SURVEY:
        if (cb < sizeof(AVXSURVEY)) break;
        IoctlSurvey((AVXSURVEY *)pv);
        return;
    case AVXF_HOOKCPU:
        if (cb < sizeof(AVXCPUOP)) break;
        IoctlHookCpu((AVXCPUOP *)pv);
        return;
    case AVXF_PATCH:
        if (cb < sizeof(AVXPATCH)) break;
        IoctlPatch((AVXPATCH *)pv);
        return;
    case AVXF_ENABLECPU:
        if (cb < sizeof(AVXCPUOP)) break;
        IoctlEnableCpu((AVXCPUOP *)pv);
        return;
    }
    prp->usStatus |= RPERR | RPERR_BADCOMMAND;
}

void StrategyHandler(REQPACKET *prp)
{
    prp->usStatus = RPDONE;

    switch (prp->bCommand) {
    case STRATEGY_INIT:
        StrategyInit(prp);
        break;
    case STRATEGY_OPEN:
    case STRATEGY_CLOSE:
    case STRATEGY_DEINSTALL:
    case STRATEGY_INITCOMPLETE:
    case STRATEGY_SAVERESTORE:
        break;
    case STRATEGY_GENIOCTL:
        StrategyIoctl(prp);
        break;
    default:
        prp->usStatus = RPDONE | RPERR | RPERR_GENERAL;
        break;
    }
}
