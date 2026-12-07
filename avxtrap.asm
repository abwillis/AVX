; avxtrap.asm - AVXDD #UD intercept for patched kernel FXSAVE/FXRSTOR sites,
;               plus privileged CPU primitives.
;
; Every patched site had its 0AEh opcode byte replaced by 0Bh, turning
; "0F AE /0|/1" into "0F 0B" (UD2).  The #UD handler:
;   - forwards anything that is not a patched ring-0 site to the original
;     #UD handler, unchanged;
;   - forwards to the original #NM handler if CR0.TS=1 (the original
;     instruction would have raised #NM at that address);
;   - if AVX has been enabled (g_fAvxOn) but this CPU still has
;     CR4.OSXSAVE=0 (a CPU brought online after INSTALL that uses an
;     already-hooked IDT), first enables OSXSAVE/XCR0 on this CPU.  A
;     non-site #UD is then retried instead of forwarded, so an AVX
;     instruction that faulted only because of the missing enable runs;
;     a genuinely invalid instruction faults again and is forwarded;
;   - otherwise executes the original FXSAVE/FXRSTOR with the interrupted
;     segment registers and effective address, advances EIP past the
;     original instruction, then saves or restores the upper state
;     (only when CR4.OSXSAVE=1 on this CPU): YMM0-7 bits 255:128, or with
;     g_fExt=1 (AVX-512) the AVX, opmask and ZMM_Hi256 XSAVE components.
;
; Raw opcode bytes are used for instructions that older assemblers may not
; accept (AVX, XGETBV/XSETBV, CR4, PAUSE, CMPXCHG8B).

        .686p
        .model  flat

AVX_MAX_SITES   equ 16

SITE_ADDR       equ 0
SITE_LEN        equ 4
SITE_OP         equ 5
SITE_SEG        equ 6
SITE_BASE       equ 7
SITE_INDEX      equ 8
SITE_SCALE      equ 9
SITE_DISP       equ 12
SITE_SIZE       equ 16

; frame offsets from EBX after: push ds / push es / pushad
F_EDI           equ 0
F_ESI           equ 4
F_EBP           equ 8
F_ESP           equ 12
F_EBX           equ 16
F_EDX           equ 20
F_ECX           equ 24
F_EAX           equ 28
F_ES            equ 32
F_DS            equ 36
F_EIP           equ 40
F_CS            equ 44
F_EFL           equ 48

        extrn   AvxCoreSave:near
        extrn   AvxCoreRestore:near

        public  g_OrigUd
        public  g_OrigNm
        public  g_SavedStk
        public  g_FlatDS
        public  g_FlatSS
        public  g_Lock
        public  g_PrivStackTop
        public  g_ulUdChains
        public  g_ulTsChains
        public  g_cSites
        public  g_Sites
        public  g_fAvxOn
        public  g_Xcr0
        public  g_ulRepairs
        public  g_fExt

        public  AvxUdHandler
        public  AvxCpuid
        public  AvxReadCr0
        public  AvxReadCr4
        public  AvxWriteCr4
        public  AvxXgetbv
        public  AvxXsetbv
        public  AvxWriteGate
        public  AvxPatchByte
        public  AvxSaveXmmLow
        public  AvxSaveYmmHi
        public  AvxRestoreYmmHi
        public  AvxVzeroupper
        public  AvxXsave
        public  AvxXsavec
        public  AvxXrstor
        public  AvxStmxcsr
        public  AvxExtInit

        .data
        align   4
g_OrigUd        dd 0                    ; offset   (far pointer for jmp fword)
                dd 0                    ; selector (low word used)
g_OrigNm        dd 0
                dd 0
g_SavedStk      dd 0                    ; ESP      (for lss)
                dd 0                    ; SS       (low word used)
g_FlatDS        dd 0
g_FlatSS        dd 0
g_Lock          dd 0
g_PrivStackTop  dd 0
g_ulUdChains    dd 0
g_ulTsChains    dd 0
g_cSites        dd 0
g_Sites         db AVX_MAX_SITES*SITE_SIZE dup (0)
g_fAvxOn        dd 0                    ; set by IoctlEnableCpu
g_Xcr0          dd 7                    ; XCR0 value to load (x87|SSE|AVX)
g_ulRepairs     dd 0
g_fExt          dd 0                    ; 1 = AVX-512 / XSAVE path (set at init)

        .code

;-----------------------------------------------------------------------------
; #UD (vector 6) handler.  Entered through the original gate type (interrupt
; or trap gate), from any privilege level, possibly on a 16-bit stack.
;-----------------------------------------------------------------------------
        align   4                       ; _TEXT is dword-aligned under .model flat
AvxUdHandler proc near
        push    ds
        push    es
        pushad

        ; EBX = usable 32-bit offset of the frame within SS
        mov     eax, ss
        lar     ecx, eax
        mov     ebx, esp
        test    ecx, 00400000h          ; SS.B
        jnz     short ud_sp32
        movzx   ebx, bx
ud_sp32:
        ; ---- late-CPU self-repair -------------------------------------
        ; EDI = 1 when this invocation enabled OSXSAVE on this CPU.
        ; EDI is otherwise unused below and is restored by popad.
        xor     edi, edi
        cmp     dword ptr cs:g_fAvxOn, 0
        je      short ud_norepair
        pushfd
        cli
        db      0Fh, 20h, 0E0h          ; mov eax, cr4
        test    eax, 00040000h          ; CR4.OSXSAVE already set?
        jnz     short ud_repair_skip
        or      eax, 00040000h
        db      0Fh, 22h, 0E0h          ; mov cr4, eax
        mov     eax, dword ptr cs:g_Xcr0
        xor     edx, edx
        xor     ecx, ecx
        db      0Fh, 01h, 0D1h          ; xsetbv  (XCR0 = EDX:EAX)
        db      0C5h, 0F8h, 77h         ; vzeroupper: no stale upper halves
        cmp     dword ptr cs:g_fExt, 0
        je      short ud_repair_nok
        db      0C5h, 0FCh, 47h, 0C0h   ; kxorw k0, k0, k0
        db      0C5h, 0F4h, 47h, 0C9h   ; kxorw k1, k1, k1
        db      0C5h, 0ECh, 47h, 0D2h   ; kxorw k2, k2, k2
        db      0C5h, 0E4h, 47h, 0DBh   ; kxorw k3, k3, k3
        db      0C5h, 0DCh, 47h, 0E4h   ; kxorw k4, k4, k4
        db      0C5h, 0D4h, 47h, 0EDh   ; kxorw k5, k5, k5
        db      0C5h, 0CCh, 47h, 0F6h   ; kxorw k6, k6, k6
        db      0C5h, 0C4h, 47h, 0FFh   ; kxorw k7, k7, k7
ud_repair_nok:
        push    ds                      ; keep the interrupted DS for the
        mov     eax, dword ptr cs:g_FlatDS ; site emulation below
        mov     ds, ax
        lock inc dword ptr ds:g_ulRepairs
        pop     ds
        inc     edi
ud_repair_skip:
        popfd
ud_norepair:
        test    dword ptr ss:[ebx+F_EFL], 00020000h     ; V86 -> not ours
        jnz     ud_chain
        test    byte ptr ss:[ebx+F_CS], 3               ; ring 3/2/1 -> not ours
        jnz     ud_chain

        mov     eax, ss:[ebx+F_EIP]
        mov     ecx, dword ptr cs:g_cSites
        mov     esi, offset g_Sites
ud_find:
        test    ecx, ecx
        jz      ud_chain
        cmp     eax, dword ptr cs:[esi+SITE_ADDR]
        je      short ud_found
        add     esi, SITE_SIZE
        dec     ecx
        jmp     short ud_find

ud_found:
        cli
        db      0Fh, 20h, 0C0h          ; mov eax, cr0
        test    al, 8                   ; CR0.TS
        jnz     ud_chain_nm

        ; effective address -> EDX
        mov     edx, dword ptr cs:[esi+SITE_DISP]
        movzx   ecx, byte ptr cs:[esi+SITE_BASE]
        cmp     ecx, 0FFh
        je      short ud_nobase
        neg     ecx
        add     ecx, 7                  ; pushad slot = (7 - reg) * 4
        add     edx, ss:[ebx+ecx*4]
ud_nobase:
        movzx   ecx, byte ptr cs:[esi+SITE_INDEX]
        cmp     ecx, 0FFh
        je      short ud_noindex
        neg     ecx
        add     ecx, 7
        mov     eax, ss:[ebx+ecx*4]
        mov     cl, byte ptr cs:[esi+SITE_SCALE]
        shl     eax, cl
        add     edx, eax
ud_noindex:
        ; resume after the original instruction
        movzx   eax, byte ptr cs:[esi+SITE_LEN]
        add     ss:[ebx+F_EIP], eax

        ; stub index = op*6 + seg
        movzx   eax, byte ptr cs:[esi+SITE_OP]
        movzx   ecx, byte ptr cs:[esi+SITE_SEG]
        lea     eax, [eax+eax*2]
        lea     eax, [ecx+eax*2]
        mov     ecx, dword ptr cs:ud_stubs[eax*4]
        mov     eax, edx
        call    ecx                     ; original FXSAVE/FXRSTOR, original segs

        db      0Fh, 20h, 0E1h          ; mov ecx, cr4
        test    ecx, 00040000h          ; CR4.OSXSAVE
        jz      ud_done

        mov     ecx, dword ptr cs:g_FlatDS
        mov     ds, cx
        mov     es, cx
ud_spin:
        lock bts dword ptr ds:g_Lock, 0
        jnc     short ud_locked
ud_wait:
        db      0F3h, 90h               ; pause
        test    dword ptr ds:g_Lock, 1
        jnz     short ud_wait
        jmp     short ud_spin
ud_locked:
        mov     dword ptr ds:g_SavedStk, esp
        mov     word ptr ds:g_SavedStk+4, ss
        mov     ecx, dword ptr ds:g_FlatSS
        mov     ss, cx
        mov     esp, dword ptr ds:g_PrivStackTop
        cld
        push    eax                     ; key = effective address
        cmp     byte ptr ds:[esi+SITE_OP], 0
        jne     short ud_rest
        call    AvxCoreSave
        jmp     short ud_called
ud_rest:
        call    AvxCoreRestore
ud_called:
        add     esp, 4
        lss     esp, fword ptr ds:g_SavedStk
        mov     dword ptr ds:g_Lock, 0
ud_done:
        popad
        pop     es
        pop     ds
        iretd

ud_chain:
        test    edi, edi                ; CPU repaired just now: retry the
        jnz     ud_done                 ; faulting instruction (EIP unchanged)
        mov     eax, dword ptr cs:g_FlatDS
        mov     ds, ax
        lock inc dword ptr ds:g_ulUdChains
        popad
        pop     es
        pop     ds
        jmp     fword ptr cs:g_OrigUd

ud_chain_nm:
        mov     eax, dword ptr cs:g_FlatDS
        mov     ds, ax
        lock inc dword ptr ds:g_ulTsChains
        popad
        pop     es
        pop     ds
        jmp     fword ptr cs:g_OrigNm
AvxUdHandler endp

        align   4
ud_stubs        dd offset fxs_es, offset fxs_cs, offset fxs_ss
                dd offset fxs_ds, offset fxs_fs, offset fxs_gs
                dd offset fxr_es, offset fxr_cs, offset fxr_ss
                dd offset fxr_ds, offset fxr_fs, offset fxr_gs

fxs_es:         db 26h, 0Fh, 0AEh, 00h  ; fxsave es:[eax]
                ret
fxs_cs:         db 2Eh, 0Fh, 0AEh, 00h  ; fxsave cs:[eax]
                ret
fxs_ss:         db 36h, 0Fh, 0AEh, 00h  ; fxsave ss:[eax]
                ret
fxs_ds:         db 3Eh, 0Fh, 0AEh, 00h  ; fxsave ds:[eax]
                ret
fxs_fs:         db 64h, 0Fh, 0AEh, 00h  ; fxsave fs:[eax]
                ret
fxs_gs:         db 65h, 0Fh, 0AEh, 00h  ; fxsave gs:[eax]
                ret
fxr_es:         db 26h, 0Fh, 0AEh, 08h  ; fxrstor es:[eax]
                ret
fxr_cs:         db 2Eh, 0Fh, 0AEh, 08h  ; fxrstor cs:[eax]
                ret
fxr_ss:         db 36h, 0Fh, 0AEh, 08h  ; fxrstor ss:[eax]
                ret
fxr_ds:         db 3Eh, 0Fh, 0AEh, 08h  ; fxrstor ds:[eax]
                ret
fxr_fs:         db 64h, 0Fh, 0AEh, 08h  ; fxrstor fs:[eax]
                ret
fxr_gs:         db 65h, 0Fh, 0AEh, 08h  ; fxrstor gs:[eax]
                ret

;-----------------------------------------------------------------------------
; Primitives, __syscall: args on stack, caller pops, EAX/ECX/EDX scratch.
;-----------------------------------------------------------------------------

; void AvxCpuid(ULONG leaf, ULONG sub, ULONG *pRegs4)
AvxCpuid proc near
        push    ebx
        push    edi
        mov     eax, [esp+12]
        mov     ecx, [esp+16]
        mov     edi, [esp+20]
        cpuid
        mov     [edi], eax
        mov     [edi+4], ebx
        mov     [edi+8], ecx
        mov     [edi+12], edx
        pop     edi
        pop     ebx
        ret
AvxCpuid endp

; ULONG AvxReadCr0(void)
AvxReadCr0 proc near
        db      0Fh, 20h, 0C0h          ; mov eax, cr0
        ret
AvxReadCr0 endp

; ULONG AvxReadCr4(void)
AvxReadCr4 proc near
        db      0Fh, 20h, 0E0h          ; mov eax, cr4
        ret
AvxReadCr4 endp

; void AvxWriteCr4(ULONG)
AvxWriteCr4 proc near
        mov     eax, [esp+4]
        db      0Fh, 22h, 0E0h          ; mov cr4, eax
        ret
AvxWriteCr4 endp

; ULONG AvxXgetbv(ULONG index)   returns low 32 bits
AvxXgetbv proc near
        mov     ecx, [esp+4]
        db      0Fh, 01h, 0D0h          ; xgetbv
        ret
AvxXgetbv endp

; void AvxXsetbv(ULONG index, ULONG lo, ULONG hi)
AvxXsetbv proc near
        mov     ecx, [esp+4]
        mov     eax, [esp+8]
        mov     edx, [esp+12]
        db      0Fh, 01h, 0D1h          ; xsetbv
        ret
AvxXsetbv endp

; void AvxWriteGate(void *pGate, ULONG lo, ULONG hi)
; Atomic 8-byte store (LOCK CMPXCHG8B) with CR0.WP cleared, interrupts off.
AvxWriteGate proc near
        push    ebx
        push    esi
        pushfd
        cli
        mov     esi, [esp+16]
        mov     ebx, [esp+20]
        mov     ecx, [esp+24]
        db      0Fh, 20h, 0C0h          ; mov eax, cr0
        push    eax
        and     eax, 0FFFEFFFFh         ; clear CR0.WP
        db      0Fh, 22h, 0C0h          ; mov cr0, eax
        mov     eax, [esi]
        mov     edx, [esi+4]
wg_retry:
        db      0F0h, 0Fh, 0C7h, 0Eh    ; lock cmpxchg8b [esi]
        jnz     short wg_retry
        pop     eax
        db      0Fh, 22h, 0C0h          ; mov cr0, eax (serializing)
        popfd
        pop     esi
        pop     ebx
        ret
AvxWriteGate endp

; void AvxPatchByte(void *p, ULONG b)
AvxPatchByte proc near
        pushfd
        cli
        mov     edx, [esp+8]
        mov     ecx, [esp+12]
        db      0Fh, 20h, 0C0h          ; mov eax, cr0
        push    eax
        and     eax, 0FFFEFFFFh
        db      0Fh, 22h, 0C0h          ; mov cr0, eax
        mov     byte ptr [edx], cl
        pop     eax
        db      0Fh, 22h, 0C0h          ; mov cr0, eax (serializing)
        popfd
        ret
AvxPatchByte endp

; void AvxSaveXmmLow(void *p128x8)        movdqu [eax+16*i], xmm_i
AvxSaveXmmLow proc near
        mov     eax, [esp+4]
        db      0F3h, 0Fh, 7Fh, 00h
        db      0F3h, 0Fh, 7Fh, 48h, 10h
        db      0F3h, 0Fh, 7Fh, 50h, 20h
        db      0F3h, 0Fh, 7Fh, 58h, 30h
        db      0F3h, 0Fh, 7Fh, 60h, 40h
        db      0F3h, 0Fh, 7Fh, 68h, 50h
        db      0F3h, 0Fh, 7Fh, 70h, 60h
        db      0F3h, 0Fh, 7Fh, 78h, 70h
        ret
AvxSaveXmmLow endp

; void AvxSaveYmmHi(void *p128x8)         vextractf128 [eax+16*i], ymm_i, 1
AvxSaveYmmHi proc near
        mov     eax, [esp+4]
        db      0C4h, 0E3h, 7Dh, 19h, 00h, 01h
        db      0C4h, 0E3h, 7Dh, 19h, 48h, 10h, 01h
        db      0C4h, 0E3h, 7Dh, 19h, 50h, 20h, 01h
        db      0C4h, 0E3h, 7Dh, 19h, 58h, 30h, 01h
        db      0C4h, 0E3h, 7Dh, 19h, 60h, 40h, 01h
        db      0C4h, 0E3h, 7Dh, 19h, 68h, 50h, 01h
        db      0C4h, 0E3h, 7Dh, 19h, 70h, 60h, 01h
        db      0C4h, 0E3h, 7Dh, 19h, 78h, 70h, 01h
        ret
AvxSaveYmmHi endp

; void AvxRestoreYmmHi(const void *p128x8) vinsertf128 ymm_i, ymm_i, [eax+16*i], 1
AvxRestoreYmmHi proc near
        mov     eax, [esp+4]
        db      0C4h, 0E3h, 7Dh, 18h, 00h, 01h
        db      0C4h, 0E3h, 75h, 18h, 48h, 10h, 01h
        db      0C4h, 0E3h, 6Dh, 18h, 50h, 20h, 01h
        db      0C4h, 0E3h, 65h, 18h, 58h, 30h, 01h
        db      0C4h, 0E3h, 5Dh, 18h, 60h, 40h, 01h
        db      0C4h, 0E3h, 55h, 18h, 68h, 50h, 01h
        db      0C4h, 0E3h, 4Dh, 18h, 70h, 60h, 01h
        db      0C4h, 0E3h, 45h, 18h, 78h, 70h, 01h
        ret
AvxRestoreYmmHi endp

; void AvxVzeroupper(void)
AvxVzeroupper proc near
        db      0C5h, 0F8h, 77h
        ret
AvxVzeroupper endp

;-----------------------------------------------------------------------------
; XSAVE-path primitives (AVX-512).  The area must be 64-byte aligned.
; The upper 32 bits of the mask (EDX) are always 0.
;-----------------------------------------------------------------------------

; void AvxXsave(void *pArea, ULONG mask)
AvxXsave proc near
        mov     ecx, [esp+4]
        mov     eax, [esp+8]
        xor     edx, edx
        db      0Fh, 0AEh, 21h          ; xsave [ecx]
        ret
AvxXsave endp

; void AvxXsavec(void *pArea, ULONG mask)
AvxXsavec proc near
        mov     ecx, [esp+4]
        mov     eax, [esp+8]
        xor     edx, edx
        db      0Fh, 0C7h, 21h          ; xsavec [ecx]
        ret
AvxXsavec endp

; void AvxXrstor(const void *pArea, ULONG mask)
AvxXrstor proc near
        mov     ecx, [esp+4]
        mov     eax, [esp+8]
        xor     edx, edx
        db      0Fh, 0AEh, 29h          ; xrstor [ecx]
        ret
AvxXrstor endp

; void AvxStmxcsr(void *p)
AvxStmxcsr proc near
        mov     ecx, [esp+4]
        db      0Fh, 0AEh, 19h          ; stmxcsr [ecx]
        ret
AvxStmxcsr endp

; void AvxExtInit(void)  upper vector state and k0-k7 to initial (zero)
AvxExtInit proc near
        db      0C5h, 0F8h, 77h         ; vzeroupper (zeroes bits above 127)
        db      0C5h, 0FCh, 47h, 0C0h   ; kxorw k0, k0, k0
        db      0C5h, 0F4h, 47h, 0C9h   ; kxorw k1, k1, k1
        db      0C5h, 0ECh, 47h, 0D2h   ; kxorw k2, k2, k2
        db      0C5h, 0E4h, 47h, 0DBh   ; kxorw k3, k3, k3
        db      0C5h, 0DCh, 47h, 0E4h   ; kxorw k4, k4, k4
        db      0C5h, 0D4h, 47h, 0EDh   ; kxorw k5, k5, k5
        db      0C5h, 0CCh, 47h, 0F6h   ; kxorw k6, k6, k6
        db      0C5h, 0C4h, 47h, 0FFh   ; kxorw k7, k7, k7
        ret
AvxExtInit endp

        end
