/* avxctl.c - control utility for AVXDD.SYS
 *
 *   AVXCTL STATUS            driver state, kernel CRC, counters
 *   AVXCTL SURVEY            list FXSAVE/FXRSTOR candidates in the kernel
 *   AVXCTL INSTALL [NOONLINE] bring offline CPUs online, hook all CPUs,
 *                            patch sites, enable AVX on all CPUs
 *   AVXCTL CPUS              list processor ONLINE/OFFLINE status
 *   AVXCTL TEST [sec] [mig]  multi-thread YMM preservation test
 *   AVXCTL TEST512 [sec] [mig]  same with ZMM0-7 and k1-k7 (AVX-512F)
 *   AVXCTL TESTMIX [sec] [mig]  half YMM threads, half ZMM threads
 *
 * Build (OpenWatcom): wcl386 -bt=os2 -bm -6s -s avxctl.c
 * Needs DosQueryThreadAffinity/DosSetThreadAffinity in the import library
 * (OS/2 Toolkit 4.5 os2386.lib).
 */
#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_DOSDEVIOCTL
#define INCL_DOSSPINLOCK
#define INCL_NOPMAPI
#include "os2.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "process.h"
#include "avxdd.h"

#ifndef AFNTY_THREAD
typedef struct _MPAFFINITY { ULONG mask[2]; } MPAFFINITY, *PMPAFFINITY;
#define AFNTY_THREAD 0
#define AFNTY_SYSTEM 1
APIRET APIENTRY DosQueryThreadAffinity(ULONG scope, PMPAFFINITY pAffinityMask);
APIRET APIENTRY DosSetThreadAffinity(PMPAFFINITY pAffinityMask);
#endif

#ifndef PROC_ONLINE
#define PROC_OFFLINE 0x00000000
#define PROC_ONLINE  0x00000001
APIRET APIENTRY DosGetProcessorStatus(ULONG procid, PULONG status);
APIRET APIENTRY DosSetProcessorStatus(ULONG procid, ULONG status);
#endif

#define MAX_PROCID      64
#define ONLINE_WAIT_MS  2000

static HFILE g_hDev;

/* ---- ring-3 CPU helpers (raw bytes; no assembler AVX support needed) -- */
void Cpuid(ULONG leaf, ULONG sub, ULONG *r);
#pragma aux Cpuid = \
    "push ebx"          \
    "cpuid"             \
    "mov [esi], eax"    \
    "mov [esi+4], ebx"  \
    "mov [esi+8], ecx"  \
    "mov [esi+12], edx" \
    "pop ebx"           \
    parm [eax] [ecx] [esi] modify exact [eax ecx edx];

ULONG Xgetbv0(void);
#pragma aux Xgetbv0 = \
    "xor ecx, ecx" \
    0x0f 0x01 0xd0 \
    value [eax] modify exact [eax ecx edx];

ULONG RdtscLo(void);
#pragma aux RdtscLo = 0x0f 0x31 value [eax] modify exact [eax edx];

/* vmovdqu64 zmm0..7, [eax + 64*i] */
void ZmmLoad(const void *p);
#pragma aux ZmmLoad = \
    0x62 0xf1 0xfe 0x48 0x6f 0x00 \
    0x62 0xf1 0xfe 0x48 0x6f 0x48 0x01 \
    0x62 0xf1 0xfe 0x48 0x6f 0x50 0x02 \
    0x62 0xf1 0xfe 0x48 0x6f 0x58 0x03 \
    0x62 0xf1 0xfe 0x48 0x6f 0x60 0x04 \
    0x62 0xf1 0xfe 0x48 0x6f 0x68 0x05 \
    0x62 0xf1 0xfe 0x48 0x6f 0x70 0x06 \
    0x62 0xf1 0xfe 0x48 0x6f 0x78 0x07 \
    parm [eax] modify exact [];

/* vmovdqu64 [eax + 64*i], zmm0..7 */
void ZmmStore(void *p);
#pragma aux ZmmStore = \
    0x62 0xf1 0xfe 0x48 0x7f 0x00 \
    0x62 0xf1 0xfe 0x48 0x7f 0x48 0x01 \
    0x62 0xf1 0xfe 0x48 0x7f 0x50 0x02 \
    0x62 0xf1 0xfe 0x48 0x7f 0x58 0x03 \
    0x62 0xf1 0xfe 0x48 0x7f 0x60 0x04 \
    0x62 0xf1 0xfe 0x48 0x7f 0x68 0x05 \
    0x62 0xf1 0xfe 0x48 0x7f 0x70 0x06 \
    0x62 0xf1 0xfe 0x48 0x7f 0x78 0x07 \
    parm [eax] modify exact [];

/* kmovw k1..7, [eax + 512 + 2*i] */
void KLoad(const void *p);
#pragma aux KLoad = \
    0xc5 0xf8 0x90 0x88 0x02 0x02 0x00 0x00 \
    0xc5 0xf8 0x90 0x90 0x04 0x02 0x00 0x00 \
    0xc5 0xf8 0x90 0x98 0x06 0x02 0x00 0x00 \
    0xc5 0xf8 0x90 0xa0 0x08 0x02 0x00 0x00 \
    0xc5 0xf8 0x90 0xa8 0x0a 0x02 0x00 0x00 \
    0xc5 0xf8 0x90 0xb0 0x0c 0x02 0x00 0x00 \
    0xc5 0xf8 0x90 0xb8 0x0e 0x02 0x00 0x00 \
    parm [eax] modify exact [];

/* kmovw [eax + 512 + 2*i], k1..7 */
void KStore(void *p);
#pragma aux KStore = \
    0xc5 0xf8 0x91 0x88 0x02 0x02 0x00 0x00 \
    0xc5 0xf8 0x91 0x90 0x04 0x02 0x00 0x00 \
    0xc5 0xf8 0x91 0x98 0x06 0x02 0x00 0x00 \
    0xc5 0xf8 0x91 0xa0 0x08 0x02 0x00 0x00 \
    0xc5 0xf8 0x91 0xa8 0x0a 0x02 0x00 0x00 \
    0xc5 0xf8 0x91 0xb0 0x0c 0x02 0x00 0x00 \
    0xc5 0xf8 0x91 0xb8 0x0e 0x02 0x00 0x00 \
    parm [eax] modify exact [];

/* vmovdqu ymm0..7, [eax + 32*i] */
void YmmLoad(const void *p);
#pragma aux YmmLoad = \
    0xc5 0xfe 0x6f 0x00 \
    0xc5 0xfe 0x6f 0x48 0x20 \
    0xc5 0xfe 0x6f 0x50 0x40 \
    0xc5 0xfe 0x6f 0x58 0x60 \
    0xc5 0xfe 0x6f 0xa0 0x80 0x00 0x00 0x00 \
    0xc5 0xfe 0x6f 0xa8 0xa0 0x00 0x00 0x00 \
    0xc5 0xfe 0x6f 0xb0 0xc0 0x00 0x00 0x00 \
    0xc5 0xfe 0x6f 0xb8 0xe0 0x00 0x00 0x00 \
    parm [eax] modify exact [];

/* vmovdqu [eax + 32*i], ymm0..7 */
void YmmStore(void *p);
#pragma aux YmmStore = \
    0xc5 0xfe 0x7f 0x00 \
    0xc5 0xfe 0x7f 0x48 0x20 \
    0xc5 0xfe 0x7f 0x50 0x40 \
    0xc5 0xfe 0x7f 0x58 0x60 \
    0xc5 0xfe 0x7f 0xa0 0x80 0x00 0x00 0x00 \
    0xc5 0xfe 0x7f 0xa8 0xa0 0x00 0x00 0x00 \
    0xc5 0xfe 0x7f 0xb0 0xc0 0x00 0x00 0x00 \
    0xc5 0xfe 0x7f 0xb8 0xe0 0x00 0x00 0x00 \
    parm [eax] modify exact [];

/* ---------------------------------------------------------------------- */
static APIRET Ioctl(ULONG fn, void *p, ULONG cb)
{
    ULONG cbData = cb;
    return DosDevIOCtl(g_hDev, AVX_IOCTL_CAT, fn, NULL, 0, NULL, p, cb, &cbData);
}

static int OpenDev(void)
{
    ULONG ulAction;
    APIRET rc = DosOpen((PSZ)AVXDD_NAME, &g_hDev, &ulAction, 0, FILE_NORMAL,
                        OPEN_ACTION_OPEN_IF_EXISTS,
                        OPEN_SHARE_DENYNONE | OPEN_ACCESS_READWRITE, NULL);
    if (rc) printf("Cannot open %s, rc=%lu (driver not loaded?)\n", AVXDD_NAME, rc);
    return rc == 0;
}

static const char *ErrText(ULONG e)
{
    static const char *t[] = {
        "none", "CPU lacks FXSR/SSE/XSAVE/AVX", "kernel has not set CR4.OSFXSR",
        "kernel already enabled XSAVE (driver passive)", "driver CS/DS/SS not flat",
        "memory allocation failed", "kernel objects not found", "no /S: sites configured",
        "/K: CRC missing or does not match this kernel", "a /S: site does not decode or is ESP-based",
        "IDT gate 6 or 7 is not a 32-bit interrupt/trap gate",
        "IDT gates differ between CPUs", "too many IDTs", "not all CPUs hooked",
        "sites not patched", "site bytes changed since boot", "split cache line", "wrong state",
        "/512 given but AVX-512F/XCR0 bits 5-7 not supported (AVX only)",
        "CPUs differ in AVX/AVX-512/XSAVE features" };
    return e < sizeof(t) / sizeof(t[0]) ? t[e] : "?";
}

static int Query(AVXQUERY *q)
{
    APIRET rc = Ioctl(AVXF_QUERY, q, sizeof(*q));
    if (rc) printf("QUERY failed rc=%lu\n", rc);
    return rc == 0;
}

static void CmdStatus(void)
{
    AVXQUERY q;
    ULONG r[4];

    if (!Query(&q)) return;
    printf("AVXDD version %lx  state %08lx  last error %lu (%s)\n",
           q.ulVersion, q.ulState, q.ulLastError, ErrText(q.ulLastError));
    printf("  CPUID.1 ECX=%08lx EDX=%08lx  CPUID.7 EBX=%08lx  XCR0 supported=%08lx\n",
           q.ulCpuid1Ecx, q.ulCpuid1Edx, q.ulCpuid7Ebx, q.ulXcr0Supported);
    printf("  kernel C32 %08lx size %08lx  C16 %08lx size %08lx\n",
           q.ulKernC32, q.ulKernC32Size, q.ulKernC16, q.ulKernC16Size);
    printf("  kernel C32 CRC-32: %08lx   (use /K:%08lx)\n", q.ulKernCrc, q.ulKernCrc);
    printf("  survey candidates %lu, sites configured %lu, patched %lu\n",
           q.cSurvey, q.cSitesConfigured, q.cSitesPatched);
    printf("  IDTs hooked %lu, CPUs hooked %lu, CPUs enabled %lu\n",
           q.cIdtHooked, q.cCpusHooked, q.cCpusEnabled);
    printf("  saves %lu (init %lu)  restores %lu  hits %lu  miss %lu  mismatch %lu\n",
           q.Stats.ulSaves, q.Stats.ulSavesInit, q.Stats.ulRestores,
           q.Stats.ulRestoreHits, q.Stats.ulRestoreMiss, q.Stats.ulRestoreMismatch);
    printf("  evictions %lu  slots used %lu  TS->#NM %lu  foreign #UD %lu  late-CPU repairs %lu\n",
           q.Stats.ulEvictions, q.Stats.ulSlotsUsed, q.Stats.ulTsChains, q.Stats.ulUdChains,
           q.Stats.ulRepairs);

    if (q.ulVersion >= 0x00010002UL) {
        printf("  XCR0 target %08lx  ", q.ulXcr0Target);
        if (q.ulExtMask)
            printf("AVX-512 via %s, mask %08lx, area %lu bytes\n",
                   (q.ulState & AVXS_XSAVEC) ? "XSAVEC" : "XSAVE", q.ulExtMask, q.ulExtAreaSize);
        else
            printf("AVX only (VEXTRACTF128/VINSERTF128)\n");
        printf("  slots %lu x %lu bytes = %lu KB\n", q.cSlots, q.ulSlotSize,
               q.cSlots * q.ulSlotSize / 1024);
    } else {
        printf("  driver version %lx predates 1.2; extended fields not available\n", q.ulVersion);
    }

    Cpuid(1, 0, r);
    printf("  this CPU: CPUID.1 ECX.OSXSAVE=%lu", (r[2] >> 27) & 1);
    if (r[2] & (1UL << 27)) printf("  XCR0=%08lx", Xgetbv0());
    printf("\n");
}

static void CmdSurvey(void)
{
    static const char *seg[] = { "es", "cs", "ss", "ds", "fs", "gs" };
    AVXSURVEY sv;
    ULONG start = 0, i, k;

    do {
        memset(&sv, 0, sizeof(sv));
        sv.ulStart = start;
        if (Ioctl(AVXF_SURVEY, &sv, sizeof(sv))) { printf("SURVEY failed\n"); return; }
        for (i = 0; i < sv.cReturned; i++) {
            AVXSITEINFO *e = &sv.aSite[i];
            printf("%3lu %s+%06lx lin %08lx %-7s len %u %s%s  ",
                   start + i, e->ulObject ? "C16" : "C32", e->ulOffset, e->ulLinear,
                   e->ucOp ? "fxrstor" : "fxsave", e->ucLen, seg[e->ucSeg % 6],
                   e->ucFlags & 1 ? " ESP" : "");
            for (k = 0; k < 16; k++) printf(k == 4 ? "[%02x" : "%02x%s", e->aucBytes[k],
                                            k == 3 + e->ucLen ? "]" : "");
            printf("\n");
        }
        start += sv.cReturned;
    } while (sv.cReturned && start < sv.cTotal);
    printf("%lu candidates.  Bytes shown start 4 before the site; [..] marks the instruction.\n"
           "Only C32 sites that are the kernel's NPX context save/restore may be listed in /S:.\n",
           sv.cTotal);
}

/* ---- affinity ------------------------------------------------------- */
static int PinTo(ULONG cpu)
{
    MPAFFINITY a;
    a.mask[0] = cpu < 32 ? (1UL << cpu) : 0;
    a.mask[1] = cpu >= 32 ? (1UL << (cpu - 32)) : 0;
    if (DosSetThreadAffinity(&a)) return 0;
    DosSleep(1);               /* let the dispatcher move this thread */
    return 1;
}

static ULONG CpuList(ULONG *list)
{
    MPAFFINITY sys;
    ULONG n = 0, i;
    if (DosQueryThreadAffinity(AFNTY_SYSTEM, &sys)) return 0;
    for (i = 0; i < 64; i++)
        if (sys.mask[i / 32] & (1UL << (i % 32))) list[n++] = i;
    return n;
}

/* ---- processor ONLINE/OFFLINE --------------------------------------- */
/* DosGet/SetProcessorStatus number processors 1..n; the affinity mask
 * numbers them from bit 0.  Processor p is assumed to be mask bit p-1.
 * The assumption is checked after each CPU is brought online, and the
 * duplicate-APIC-ID check in RunPerCpu catches a wrong mapping. */
static int MaskHas(const MPAFFINITY *m, ULONG bit)
{
    return bit < 64 && (m->mask[bit / 32] & (1UL << (bit % 32))) != 0;
}

/* Returns the number of processors reported by DosGetProcessorStatus
 * (0 if the API fails for processor 1, e.g. uniprocessor kernel). */
static ULONG ProcCount(ULONG *aStatus)
{
    ULONG id, st;
    for (id = 1; id <= MAX_PROCID; id++) {
        st = PROC_OFFLINE;
        if (DosGetProcessorStatus(id, &st)) break;
        if (aStatus) aStatus[id - 1] = st;
    }
    return id - 1;
}

static void CmdCpus(void)
{
    ULONG st[MAX_PROCID], n, i;
    MPAFFINITY sys;

    n = ProcCount(st);
    if (!n) { printf("DosGetProcessorStatus(1) failed; no processor status available\n"); return; }
    if (DosQueryThreadAffinity(AFNTY_SYSTEM, &sys)) sys.mask[0] = sys.mask[1] = 0;
    for (i = 0; i < n; i++)
        printf("processor %2lu: %-7s  affinity bit %2lu %s\n", i + 1,
               st[i] == PROC_ONLINE ? "ONLINE" : "OFFLINE", i,
               MaskHas(&sys, i) ? "set" : "clear");
    printf("system affinity mask %08lx:%08lx\n", sys.mask[1], sys.mask[0]);
}

/* Bring every OFFLINE processor ONLINE and wait until it appears in the
 * system affinity mask.  Returns the number of processors still not
 * usable for INSTALL. */
static ULONG OnlineAll(void)
{
    ULONG st[MAX_PROCID], n, i, left = 0;

    n = ProcCount(st);
    if (!n) {
        printf("ONLINE: DosGetProcessorStatus not usable; using current affinity mask only\n");
        return 0;
    }
    for (i = 0; i < n; i++) {
        ULONG id = i + 1, waited = 0, now = PROC_OFFLINE;
        MPAFFINITY sys;
        APIRET rc;

        if (st[i] == PROC_ONLINE) continue;
        rc = DosSetProcessorStatus(id, PROC_ONLINE);
        if (rc) {
            printf("ONLINE processor %lu: DosSetProcessorStatus rc=%lu\n", id, rc);
            left++;
            continue;
        }
        for (;;) {
            if (!DosGetProcessorStatus(id, &now) && now == PROC_ONLINE &&
                !DosQueryThreadAffinity(AFNTY_SYSTEM, &sys) && MaskHas(&sys, i))
                break;
            if (waited >= ONLINE_WAIT_MS) break;
            DosSleep(50);
            waited += 50;
        }
        if (now != PROC_ONLINE) {
            printf("ONLINE processor %lu: still OFFLINE after %lu ms\n", id, waited);
            left++;
        } else if (!MaskHas(&sys, i)) {
            printf("ONLINE processor %lu: ONLINE but affinity bit %lu not set "
                   "(mask %08lx:%08lx); numbering assumption may be wrong\n",
                   id, i, sys.mask[1], sys.mask[0]);
            left++;
        } else {
            printf("ONLINE processor %lu: brought online (%lu ms)\n", id, waited);
        }
    }
    return left;
}

static int RunPerCpu(ULONG fn, const char *name, ULONG *cpus, ULONG n, ULONG *apic)
{
    ULONG i, j;
    for (i = 0; i < n; i++) {
        AVXCPUOP op;
        APIRET rc;
        if (!PinTo(cpus[i])) { printf("%s: cannot pin to CPU %lu\n", name, cpus[i]); return 0; }
        memset(&op, 0, sizeof(op));
        op.ulCpuIndex = cpus[i];
        rc = Ioctl(fn, &op, sizeof(op));
        if (rc || op.ulRc) {
            printf("%s CPU %lu: rc=%lu err=%lu (%s)\n", name, cpus[i], rc, op.ulRc, ErrText(op.ulRc));
            return 0;
        }
        for (j = 0; j < i; j++)
            if (apic[j] == op.ulApicId) {
                printf("%s: CPU %lu and %lu report the same APIC ID %lu; pinning failed\n",
                       name, cpus[j], cpus[i], op.ulApicId);
                return 0;
            }
        apic[i] = op.ulApicId;
        printf("%s CPU %lu: APIC %lu IDT %08lx CR4 %08lx XCR0 %08lx\n",
               name, cpus[i], op.ulApicId, op.ulIdtBase, op.ulCr4, op.ulXcr0);
    }
    return 1;
}

static void CmdInstall(int fOnline)
{
    ULONG cpus[64], apicH[64], apicE[64], n, i, nProc, nLeft = 0;
    MPAFFINITY save;
    AVXQUERY q;
    AVXPATCH pp;

    if (!Query(&q)) return;
    if (q.ulState & AVXS_KERNEL_XSAVE) { printf("Kernel already manages XSAVE; nothing to do.\n"); return; }
    if (!(q.ulState & AVXS_SITES_OK)) {
        printf("Sites not usable: %s\n", ErrText(q.ulLastError));
        return;
    }
    if (fOnline) nLeft = OnlineAll();
    n = CpuList(cpus);
    if (!n) { printf("DosQueryThreadAffinity failed\n"); return; }
    nProc = ProcCount(NULL);
    if (nLeft || (nProc && n < nProc))
        printf("warning: %lu of %lu processors usable; the others are not covered until\n"
               "         they come online (then: late-CPU repair, or run INSTALL again)\n",
               n, nProc);
    DosQueryThreadAffinity(AFNTY_THREAD, &save);

    if (RunPerCpu(AVXF_HOOKCPU, "HOOK", cpus, n, apicH)) {
        memset(&pp, 0, sizeof(pp));
        pp.cCpusExpected = n;
        if (Ioctl(AVXF_PATCH, &pp, sizeof(pp)) || pp.ulRc) {
            printf("PATCH failed: %lu (%s)\n", pp.ulRc, ErrText(pp.ulRc));
        } else {
            printf("PATCH: %lu sites\n", pp.cPatched);
            if (RunPerCpu(AVXF_ENABLECPU, "ENABLE", cpus, n, apicE)) {
                for (i = 0; i < n; i++)
                    if (apicH[i] != apicE[i])
                        printf("warning: CPU %lu APIC changed between HOOK and ENABLE\n", cpus[i]);
                printf("AVX enabled on %lu CPUs.\n", n);
            }
        }
    }
    DosSetThreadAffinity(&save);
}

/* ---- test ----------------------------------------------------------- */
#define TM_YMM  0
#define TM_ZMM  1
#define TM_MIX  2

/* ZMM buffer: 512 bytes zmm0-7, then k1-k7 as words at +514..+527 */
#define ZBUF_ULONGS 132
#define ZBUF_KOFF   514
#define ZBUF_BYTES  528

typedef struct { ULONG id; ULONG errors; ULONG rounds; int mode; } TARG;
static volatile ULONG g_fStop;
static int   g_fMigrate;
static ULONG g_cpus[64], g_ncpu;

static void Fill(ULONG *b, ULONG seed)
{
    int i;
    for (i = 0; i < 64; i++) { seed = seed * 1664525UL + 1013904223UL; b[i] = seed; }
}

static void ZFill(ULONG *b, ULONG seed)
{
    int i;
    for (i = 0; i < ZBUF_ULONGS; i++) { seed = seed * 1664525UL + 1013904223UL; b[i] = seed; }
}

static void ZTestThread(TARG *t)
{
    ULONG want[ZBUF_ULONGS + 16], got[ZBUF_ULONGS + 16], seed = t->id * 0x9E3779B1UL + 7;
    ULONG *w = (ULONG *)(((ULONG)want + 63) & ~63UL);
    ULONG *g = (ULONG *)(((ULONG)got + 63) & ~63UL);
    UCHAR *wb = (UCHAR *)w, *gb = (UCHAR *)g;
    ULONG r = 0;

    while (!g_fStop) {
        ULONG t0;
        ZFill(w, seed);
        memset(g, 0, ZBUF_BYTES);
        ZmmLoad(w);
        KLoad(w);
        if (g_fMigrate && g_ncpu > 1) PinTo(g_cpus[(t->id + r) % g_ncpu]);
        t0 = RdtscLo();
        while (RdtscLo() - t0 < 100000000UL) ;   /* get preempted */
        ZmmStore(g);
        KStore(g);
        if (memcmp(wb, gb, 512) || memcmp(wb + ZBUF_KOFF, gb + ZBUF_KOFF, ZBUF_BYTES - ZBUF_KOFF)) {
            int i;
            if (t->errors < 3) {
                for (i = 0; i < 8; i++) {
                    UCHAR *a = wb + 64 * i, *b = gb + 64 * i;
                    if (memcmp(a, b, 16))
                        printf("thread %lu round %lu: zmm%d bits 127:0 differ\n", t->id, r, i);
                    if (memcmp(a + 16, b + 16, 16))
                        printf("thread %lu round %lu: zmm%d bits 255:128 differ\n", t->id, r, i);
                    if (memcmp(a + 32, b + 32, 32))
                        printf("thread %lu round %lu: zmm%d bits 511:256 differ\n", t->id, r, i);
                }
                for (i = 1; i < 8; i++)
                    if (memcmp(wb + 512 + 2 * i, gb + 512 + 2 * i, 2))
                        printf("thread %lu round %lu: k%d differs\n", t->id, r, i);
            }
            t->errors++;
        }
        seed += 0x10001;
        r++;
    }
    t->rounds = r;
}

static void TestThread(void *pv)
{
    TARG *t = (TARG *)pv;
    ULONG want[64 + 8], got[64 + 8], seed = t->id * 0x9E3779B1UL + 1;
    ULONG *w = (ULONG *)(((ULONG)want + 31) & ~31UL);
    ULONG *g = (ULONG *)(((ULONG)got + 31) & ~31UL);
    ULONG r = 0;

    if (t->mode == TM_ZMM) { ZTestThread(t); return; }
    while (!g_fStop) {
        ULONG t0;
        Fill(w, seed);
        YmmLoad(w);
        if (g_fMigrate && g_ncpu > 1) {
            /* API call between load and check: only kernel-side clobbering
             * is expected here, DOSCALLS stubs do not use SSE/AVX. */
            PinTo(g_cpus[(t->id + r) % g_ncpu]);
        }
        t0 = RdtscLo();
        while (RdtscLo() - t0 < 100000000UL) ;   /* get preempted */
        YmmStore(g);
        if (memcmp(w, g, 256)) {
            int i;
            if (t->errors < 3)
                for (i = 0; i < 8; i++)
                    if (memcmp(w + i * 8, g + i * 8, 32))
                        printf("thread %lu round %lu: ymm%d %s half differs\n", t->id, r, i,
                               memcmp(w + i * 8, g + i * 8, 16) ? "low" : "high");
            t->errors++;
        }
        seed += 0x10001;
        r++;
    }
    t->rounds = r;
}

static void CmdTest(ULONG secs, int mode)
{
    ULONG r[4], i, nthr, err = 0, rounds = 0, errY = 0, errZ = 0;
    static TARG targ[130];
    AVXQUERY q0, q1;
    int tid[130];

    Cpuid(1, 0, r);
    if (!(r[2] & (1UL << 27)) || (Xgetbv0() & 6) != 6) {
        printf("AVX not enabled on this CPU (OSXSAVE=%lu)\n", (r[2] >> 27) & 1);
        return;
    }
    if (mode != TM_YMM) {
        Cpuid(7, 0, r);
        if (!(r[1] & (1UL << 16)) || (Xgetbv0() & 0xE6) != 0xE6) {
            printf("AVX-512 not enabled on this CPU (AVX512F=%lu XCR0=%08lx)\n",
                   (r[1] >> 16) & 1, Xgetbv0());
            return;
        }
    }
    g_ncpu = CpuList(g_cpus);
    nthr = (g_ncpu ? g_ncpu : 1) * 2 + 2;
    if (nthr > 130) nthr = 130;
    Query(&q0);
    g_fStop = 0;
    for (i = 0; i < nthr; i++) {
        targ[i].id = i;
        targ[i].errors = 0;
        targ[i].mode = (mode == TM_MIX) ? (int)(i & 1) : mode;
        tid[i] = _beginthread(TestThread, NULL, 65536, &targ[i]);
    }
    DosSleep(secs * 1000);
    g_fStop = 1;
    for (i = 0; i < nthr; i++) {
        TID t = (TID)tid[i];
        if (tid[i] > 0) DosWaitThread(&t, DCWW_WAIT);
        err += targ[i].errors;
        rounds += targ[i].rounds;
        if (targ[i].mode == TM_ZMM) errZ += targ[i].errors; else errY += targ[i].errors;
    }
    Query(&q1);
    printf("%lu threads (%s), %lu rounds, %lu errors%s\n", nthr,
           mode == TM_YMM ? "YMM" : mode == TM_ZMM ? "ZMM+k" : "mixed YMM/ZMM+k",
           rounds, err, g_fMigrate ? " (with forced migration)" : "");
    if (mode == TM_MIX) printf("  YMM-thread errors %lu, ZMM-thread errors %lu\n", errY, errZ);
    printf("driver: saves +%lu restores +%lu hits +%lu miss +%lu mismatch +%lu evict +%lu\n",
           q1.Stats.ulSaves - q0.Stats.ulSaves, q1.Stats.ulRestores - q0.Stats.ulRestores,
           q1.Stats.ulRestoreHits - q0.Stats.ulRestoreHits,
           q1.Stats.ulRestoreMiss - q0.Stats.ulRestoreMiss,
           q1.Stats.ulRestoreMismatch - q0.Stats.ulRestoreMismatch,
           q1.Stats.ulEvictions - q0.Stats.ulEvictions);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: AVXCTL STATUS | SURVEY | CPUS | INSTALL [NOONLINE] |\n"
               "              TEST | TEST512 | TESTMIX [seconds] [MIG]\n");
        return 1;
    }
    if (!OpenDev()) return 2;
    if (!stricmp(argv[1], "STATUS"))       CmdStatus();
    else if (!stricmp(argv[1], "SURVEY"))  CmdSurvey();
    else if (!stricmp(argv[1], "CPUS"))    CmdCpus();
    else if (!stricmp(argv[1], "INSTALL"))
        CmdInstall(!(argc > 2 && !stricmp(argv[2], "NOONLINE")));
    else if (!stricmp(argv[1], "TEST") || !stricmp(argv[1], "TEST512") ||
             !stricmp(argv[1], "TESTMIX")) {
        int mode = !stricmp(argv[1], "TEST") ? TM_YMM :
                   !stricmp(argv[1], "TEST512") ? TM_ZMM : TM_MIX;
        g_fMigrate = (argc > 3 && !stricmp(argv[3], "MIG"));
        CmdTest(argc > 2 ? strtoul(argv[2], NULL, 10) : 10, mode);
    } else printf("unknown command\n");
    DosClose(g_hDev);
    return 0;
}
