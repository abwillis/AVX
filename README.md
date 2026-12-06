A complete driver set is below: AVXDD.SYS, AVXCTL.EXE, and a makefile. It turns on AVX for applications on every CPU. It also keeps the upper halves of YMM0–7 with each thread's own FPU/SSE state when the kernel switches threads. One step has to be done on your system first. OS/2 has no context-switch hook a driver can use, so the driver takes over the kernel's own FXSAVE/FXRSTOR instructions. Their locations depend on the kernel build, so you confirm them once with the kernel debugger and give them to the driver in CONFIG.SYS. Nothing here has been compiled or run on OS/2.

How it works
Announcing AVX. Applications treat AVX as usable when CR4.OSXSAVE is set and XCR0 bits 1–2 are set; they see these through CPUID.1:ECX bit 27 and XGETBV. The driver sets CR4.OSXSAVE and XCR0=7 on each CPU. AVXCTL runs on one CPU at a time using DosSetThreadAffinity, which is the same per-CPU method as your 2007 idlehlt tool. The MiniDDK's mi.h defines no OSXSAVE bit, only OSFXSR and OSXMMEXCPT, so the driver defines its own constants.
Saving the registers on a thread switch. FXSAVE saves only the low 128 bits of each register. Old-style SSE instructions, including FXRSTOR, leave the upper 128 bits unchanged. So the upper halves of whichever thread last used them stay in the CPU until something saves them.
The driver changes the opcode byte of each FXSAVE/FXRSTOR you list from 0AEh to 0Bh, which makes it UD2 (an invalid-instruction trap).
Its #UD handler runs the original instruction exactly, using the interrupted code's addresses and segment registers.
It then saves or restores YMM0–7 bits 255:128 in a table keyed by the save-buffer address.
On a restore, the stored copy of XMM0–7 must match the registers just loaded. If it doesn't, or nothing is stored, the upper halves are zeroed.
Why key on the buffer address. The toolkit shows a per-thread NPX buffer pointer in the thread control block, but its offset differs between versions. There is no layout for Warp 4.5 or the SMP kernel.
Why not just hook #NM. That breaks on SMP. If thread A's upper halves are still in CPU 0 (for example, CPU 0 has gone idle) and A then runs on CPU 1, a driver can't get them back without its own IPI mechanism. A kernel that reloads FPU state immediately on a switch never raises #NM at all. Intercepting the kernel's own save and restore points works whether the kernel saves lazily, eagerly, or via IPI.
Load order is enforced. Hook the #UD gate on every CPU, then patch the instructions once, then enable AVX on every CPU. Patching is refused unless every CPU has been hooked, and AVX is never enabled before patching.
Bring-up procedure
Build with wmake (needs WATCOM, DDK and DRV32KIT set). AVXCTL needs DosQueryThreadAffinity and DosSetThreadAffinity in the import library. The fallback values AFNTY_THREAD=0 and AFNTY_SYSTEM=1 come from the toolkit's bsedos.inc.
Add DEVICE=x:\path\AVXDD.SYS with no options and reboot. Run AVXCTL STATUS to get the kernel CRC, then AVXCTL SURVEY to list the candidate instructions.
In the kernel debugger, disassemble around each C32 candidate. Drop any that aren't real instruction boundaries. List every real FXSAVE/FXRSTOR, not only the context-switch ones:
An unlisted save leaves a stale stored copy behind.
An unlisted restore leaves another thread's upper halves in the registers.
Extra real instructions are harmless.
Change the line to DEVICE=...AVXDD.SYS /K:crc /S:off1,off2,... and reboot. Then run AVXCTL INSTALL, AVXCTL TEST 30, and AVXCTL TEST 30 MIG (the MIG option forces threads to move between CPUs).
Check AVXCTL STATUS. Both the evictions count and the TEST error count should be 0.
What was tested and what wasn't

No OS/2 compiler or OS/2 system is available here, so nothing was compiled, linked or run on OS/2. What was checked:

Opcode bytes. Every hand-coded instruction (VEX, XGETBV/XSETBV, CR0/CR4 moves, CMPXCHG8B, FXSAVE/FXRSTOR) was assembled with GNU as and compared with objdump.
Address decoder. Checked against 13 assembled FXSAVE/FXRSTOR forms: plain register, EBP/ESP base, scaled index, 32-bit offset, and segment prefixes. All decoded correctly.
Save table. Simulated on Linux with 4 CPUs, 40 and 4,000 threads, a mix of lazy and eager kernel saves, and threads moving between CPUs. There were 0 errors over 2–6 million operations, with the XINUSE shortcut both on and off.
C syntax. avxdd.c, avxcore.c and avxctl.c were syntax-checked against stub headers.

These points are assumptions that only a run on your system will settle:

FindKernelAddresses (it is in Drv32.lib, which has no source) returns the kernel's 32-bit code object in C32/C32size.
The kernel's 32-bit code runs in a base-0 code segment, so the trapped EIP equals the patched linear address.
The kernel's NPX save and restore use 32-bit-code FXSAVE/FXRSTOR. If the survey shows they live only in C16, this version can't patch them.
Watcom __syscall names are undecorated, and #pragma aux name "*" sets exact names for data.
An IOCtl runs on the CPU AVXCTL pinned itself to. INSTALL rejects duplicate APIC IDs to catch a failed pin.
Known limitations
Suspend/resume: CR4 and XCR0 aren't restored after ACPI suspend/resume. Run INSTALL again after resume; until then, AVX programs will trap.
CPU coverage: INSTALL brings OFFLINE processors ONLINE first (skip with INSTALL NOONLINE). A CPU that comes online later and uses an already-hooked IDT is enabled by the #UD handler on its first #UD or patched-site trap (STATUS: late-CPU repairs). A CPU with its own, unhooked IDT still needs INSTALL to be run again.
Upper-half leak: a brand-new thread can briefly see another thread's YMM upper halves until it writes them. Correct programs are unaffected, but it is a data leak between processes.
Table overflow: the 8,192-entry table can evict a live entry under heavy load. The STATUS evictions counter shows this.
AVX-512: off by default. With /512 on the DEVICE= line (and AVX512F plus XCR0 bits 5-7 supported on every CPU), ENABLE loads XCR0=E7h and the upper state (AVX, opmask, ZMM_Hi256) is kept with XSAVEC (or XSAVE) and XRSTOR instead of VEXTRACTF128/VINSERTF128. ZMM16-31 are not reachable from 32-bit code and are not saved. Slots grow to about 1.4-1.9 KB; /N:slots (power of two 1024..16384) sets the table size (default 4096 with /512, 8192 without). Verify with AVXCTL TEST512 and AVXCTL TESTMIX, with and without MIG. The upper-state leak to a brand-new thread now also covers ZMM bits 511:256 and k0-k7.
Patching while running: sites are patched while the system runs. Each patch is a single-byte change, but on other CPUs it is not fully synchronized.
NMI deadlock (theoretical): an NMI that reaches a patched site while that CPU holds the driver's lock would deadlock.
