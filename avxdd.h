/* avxdd.h - AVXDD$ IOCtl interface (shared by AVXDD.SYS and AVXCTL.EXE)
 *
 * Category 0x92, data packet only (no parameter packet).
 * All structures are 4-byte aligned and contain only 32-bit fields.
 */
#ifndef AVXDD_H
#define AVXDD_H

#define AVXDD_NAME          "AVXDD$"
#define AVXDD_VERSION       0x00010002UL      /* 1.2 */

#define AVX_IOCTL_CAT       0x92
#define AVXF_QUERY          0x40   /* AVXQUERY   out                         */
#define AVXF_SURVEY         0x41   /* AVXSURVEY  in: ulStart  out: entries   */
#define AVXF_HOOKCPU        0x42   /* AVXCPUOP   run on each CPU (pinned)    */
#define AVXF_PATCH          0x43   /* AVXPATCH   once, after all CPUs hooked */
#define AVXF_ENABLECPU      0x44   /* AVXCPUOP   run on each CPU (pinned)    */

/* ulState bits (AVXQUERY.ulState) */
#define AVXS_CPU_OK         0x00000001UL  /* CPU has FXSR, XSAVE, AVX, XCR0 x87|SSE|AVX */
#define AVXS_FXSR_ON        0x00000002UL  /* kernel already set CR4.OSFXSR              */
#define AVXS_KERNEL_XSAVE   0x00000004UL  /* CR4.OSXSAVE already set at init: kernel
                                             manages XSAVE itself; driver stays passive */
#define AVXS_FLAT_OK        0x00000008UL  /* driver CS/DS are flat 4 GB, base 0         */
#define AVXS_MEM_OK         0x00000010UL  /* slot table and private stack allocated     */
#define AVXS_KADR_OK        0x00000020UL  /* kernel object addresses located            */
#define AVXS_SITES_OK       0x00000040UL  /* /S: sites decoded and /K: CRC matched      */
#define AVXS_PATCHED        0x00000080UL  /* kernel sites patched                       */
#define AVXS_XINUSE         0x00000100UL  /* XGETBV(ECX=1) supported                    */
#define AVXS_AVX512         0x00000200UL  /* /512 requested and supported: XCR0=E7h,
                                             upper state kept with XSAVE[C]/XRSTOR      */
#define AVXS_XSAVEC         0x00000400UL  /* compacted format (XSAVEC) in use           */

/* lastError codes */
#define AVXE_NONE           0
#define AVXE_NOCPU          1
#define AVXE_NOFXSR         2
#define AVXE_KERNELXSAVE    3
#define AVXE_NOTFLAT        4
#define AVXE_NOMEM          5
#define AVXE_NOKADR         6
#define AVXE_NOSITES        7
#define AVXE_BADCRC         8
#define AVXE_BADSITE        9
#define AVXE_GATETYPE       10
#define AVXE_GATEDIFF       11
#define AVXE_TOOMANYIDT     12
#define AVXE_NOTHOOKED      13
#define AVXE_NOTPATCHED     14
#define AVXE_SITECHANGED    15
#define AVXE_SPLITLINE      16
#define AVXE_STATE          17
#define AVXE_NO512          18
#define AVXE_CPUDIFF        19

#define AVX_MAX_SITES       16
#define AVX_MAX_IDT         64
#define AVX_MAX_CPUS        64
#define AVX_SURVEY_BATCH    32

typedef struct _AVXSTATS {
    unsigned long ulSaves;          /* FXSAVE sites executed with OSXSAVE on     */
    unsigned long ulSavesInit;      /* ... of which YMM_Hi was in init state     */
    unsigned long ulRestores;       /* FXRSTOR sites executed with OSXSAVE on    */
    unsigned long ulRestoreHits;    /* YMM_Hi restored from slot                 */
    unsigned long ulRestoreMiss;    /* no slot: upper halves zeroed              */
    unsigned long ulRestoreMismatch;/* slot found, XMM image differed: zeroed    */
    unsigned long ulEvictions;      /* live slot overwritten (possible data loss)*/
    unsigned long ulSlotsUsed;      /* slots currently holding upper state       */
    unsigned long ulTsChains;       /* site hit with CR0.TS=1, forwarded to #NM  */
    unsigned long ulUdChains;       /* foreign #UD forwarded to original handler */
    unsigned long ulRepairs;        /* CPUs enabled late by the #UD handler      */
} AVXSTATS;

typedef struct _AVXQUERY {
    unsigned long ulVersion;
    unsigned long ulState;
    unsigned long ulLastError;
    unsigned long ulCpuid1Ecx;
    unsigned long ulCpuid1Edx;
    unsigned long ulCpuid7Ebx;
    unsigned long ulXcr0Supported;  /* CPUID.(EAX=0Dh,ECX=0).EAX                 */
    unsigned long ulKernC32;        /* kernel 32-bit code object, linear         */
    unsigned long ulKernC32Size;
    unsigned long ulKernC16;
    unsigned long ulKernC16Size;
    unsigned long ulKernCrc;        /* CRC-32 of the 32-bit code object at init  */
    unsigned long cSitesConfigured;
    unsigned long cSitesPatched;
    unsigned long cIdtHooked;
    unsigned long cCpusHooked;
    unsigned long cCpusEnabled;
    unsigned long cSurvey;          /* survey candidates found at init           */
    AVXSTATS      Stats;
    /* version 1.2 and later; a shorter buffer receives only the prefix   */
    unsigned long ulXcr0Target;     /* XCR0 loaded by ENABLE / late repair       */
    unsigned long ulExtMask;        /* XSAVE mask used for slots (0 = AVX-only)  */
    unsigned long ulExtAreaSize;    /* bytes of XSAVE area per slot              */
    unsigned long ulSlotSize;       /* bytes per slot including header           */
    unsigned long cSlots;           /* slots in the table                        */
} AVXQUERY;

#define AVXQUERY_V11_SIZE   (sizeof(AVXQUERY) - 5 * sizeof(unsigned long))

typedef struct _AVXSITEINFO {
    unsigned long ulObject;         /* 0 = 32-bit code object, 1 = 16-bit        */
    unsigned long ulOffset;         /* offset within that object                 */
    unsigned long ulLinear;
    unsigned char ucOp;             /* 0 = FXSAVE, 1 = FXRSTOR                   */
    unsigned char ucLen;            /* instruction length                        */
    unsigned char ucSeg;            /* 0 ES,1 CS,2 SS,3 DS,4 FS,5 GS             */
    unsigned char ucFlags;          /* 1 = ESP-based (not patchable)             */
    unsigned char aucBytes[16];     /* bytes starting 4 before the site          */
} AVXSITEINFO;

typedef struct _AVXSURVEY {
    unsigned long ulStart;          /* in                                         */
    unsigned long cTotal;           /* out                                        */
    unsigned long cReturned;        /* out                                        */
    AVXSITEINFO   aSite[AVX_SURVEY_BATCH];
} AVXSURVEY;

typedef struct _AVXCPUOP {
    unsigned long ulCpuIndex;       /* in: logical CPU number used by AVXCTL      */
    unsigned long ulRc;             /* out: AVXE_*                                */
    unsigned long ulApicId;         /* out: initial APIC ID of executing CPU      */
    unsigned long ulIdtBase;        /* out                                        */
    unsigned long ulXcr0;           /* out: XCR0 after operation                  */
    unsigned long ulCr4;            /* out: CR4 after operation                   */
} AVXCPUOP;

typedef struct _AVXPATCH {
    unsigned long cCpusExpected;    /* in                                          */
    unsigned long ulRc;             /* out                                         */
    unsigned long cPatched;         /* out                                         */
} AVXPATCH;

#endif
