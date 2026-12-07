#
# AVXDD.SYS + AVXCTL.EXE  (OpenWatcom wmake, Drv32 kit, MiniDDK)
#
OS2TK = E:\OS2TK45
%DDK = $(OS2TK)\miniddk
%DRV32KIT = $(OS2TK)\drv32\kit

!ifndef %WATCOM
!error WATCOM must be set in the environment.
!endif
WATCOM=$(%WATCOM)

!ifndef %DDK
!error DDK must be set in the environment.
!endif
DDK=$(%DDK)

!ifdef %DRV32KIT
DRV32KIT=$(%DRV32KIT)
!else
!error DRV32KIT must be set in the environment.
!endif

VENDOR=Andy Willis
VERSION=1.00

.ERASE
.SUFFIXES:
.SUFFIXES: .sys .exe .obj .asm .c .h .lib .map .sym

%PATH=$(DRV32KIT);$(DDK)\base\TOOLS;$(WATCOM)\BINP;$(WATCOM)\BINW;
%INCLUDE=.;$(DRV32KIT);$(WATCOM)\H;$(WATCOM)\H\OS2;$(DDK)\base\h;$(DDK)\base32\h;$(DDK)\base\inc;
%LIB=$(WATCOM)\lib386;$(WATCOM)\lib386\os2;$(DDK)\base32\LIB;$(OS2TK)\lib;

C32DRVFLAGS=-q -bt=os2 -6s -obilmr -s -ze -zl -zq -zfp -zgp -ms -wx -zp4 -za99
AFLAGS=-q -6p -bt=os2 -wx -d1
APPFLAGS=-q -bt=os2 -6s -bm -wx -s -ox -zp4 -zq

DRVOBJS=avxdd.obj avxcore.obj avxtrap.obj

all: avxdd.sys avxctl.exe

avxdd.obj: avxdd.c avxdd.h avxcore.h
  wcc386 $(C32DRVFLAGS) avxdd.c

avxcore.obj: avxcore.c avxcore.h
  wcc386 $(C32DRVFLAGS) avxcore.c

avxtrap.obj: avxtrap.asm
  wasm $(AFLAGS) avxtrap.asm

avxdd.sys: $(DRVOBJS) makefile $(DRV32KIT)\Drv32.lib
  @%create avxdd.lrf
  @%append avxdd.lrf name avxdd.sys
  @%append avxdd.lrf format os2 lx phys
  @%append avxdd.lrf option mixed1632,nostub,align=4
  @%append avxdd.lrf option quiet,map,int,verbose,caseexact,eliminate
  @%append avxdd.lrf option stack=0
  @%append avxdd.lrf sort global
  @AddToFile.cmd avxdd.lrf,option description,BLDLEVEL,$(VENDOR),$(VERSION),AVX enabler (c) %Y $(VENDOR)
  @%append avxdd.lrf segment _TEXT PRELOAD CONFORMING IOPL DYNAMIC
  @%append avxdd.lrf segment TYPE DATA SHARED
  @%append avxdd.lrf file $(DRV32KIT)\Drv32.lib(header)
  @%append avxdd.lrf file avxdd.obj
  @%append avxdd.lrf file avxcore.obj
  @%append avxdd.lrf file avxtrap.obj
  @%append avxdd.lrf library $(DRV32KIT)\Drv32.lib
  @%append avxdd.lrf library $(DDK)\base32\lib\kee.lib
  @%append avxdd.lrf library $(DDK)\base\lib\os2386p.lib
  @%append avxdd.lrf library $(OS2TK)\lib\os2386.lib
  wlink @avxdd.lrf
  @%erase avxdd.lrf

avxctl.exe: avxctl.c avxdd.h
  wcc386 $(APPFLAGS) avxctl.c
  wlink name avxctl.exe system os2v2 file avxctl.obj library $(OS2TK)\lib\os2386.lib option quiet

clean: .symbolic
  @if exist *.obj @del *.obj
  @if exist *.map @del *.map
  @if exist *.sys @del *.sys
  @if exist *.exe @del *.exe
