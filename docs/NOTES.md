# GVX port – engineering notes

## Media
* GVX 2.1 (600E68551, media 2.1j, 1995-07) – complete ISO.
* GVX 2.3.3 (1999-04-22) – ISO dump on bitsavers is **truncated** (387 MB of 452 MB).
  The lost tail holds `*/installdir.*/XIST/{Doc,dsscripts,gvscripts,install_scripts,messages,system}`
  for all languages plus the whole `Francais/installdir.SunOS`.  All 94 missing
  English/Solaris files are present on GVX 2.3.2 (1998-07-21); the 123 intact 2.3.3 XIST
  files are byte-identical to 2.3.2, so 2.3.2 is used to fill the gap.
* PCR 3.4 / 4.4 sources (bitsavers PARC/PCR) used as reference for the runtime.

## Installer (XIST) flow – re-enacted by `tools/mockinstall.py`
`start`/`installgvx` → `xist` (csh initiator) → `xistgui`/`ipmain` (GUI) → `IPinstall.csh`
→ `gvconfig.common` (addids: xwssysu/xwssysg = 26784, timezone) →
`inst_expand_dependencies | inst_lookup_modules` (moduledepends/moduleparams) →
`installdriver` → `createdir.common` (dir skeleton, /XSoft→/opt/XSoft link, License,
`test.o` → `system/timestamp.tmp` = `time ^ 0x032F4F75`) → per file
`prescript; cp -p; chown; chgrp; chmod; postscript` → `copylicensefile.csh`,
systemversion language, standalone `U` boot switch, USEL WorkstationProfile swap.
2.3.3 is a *Partial/Both* upgrade (requires 2.1), uses `sharedxwsS26`/`gvx2.6`/`etcxnsS26`
on Solaris 2.6.  We emulate **Solaris 2.6 (uname -r 5.6)**.
Full install = every menu item of every family; only exclusive choice is the local
printer engine (and GVDS print-service engine): **HP LaserJet III** (PCL5).

## Runtime layout
`startgvx` (csh) → `/opt/XSoft/bin/gvx` (initiator, setuid, dynamic SPARC ELF) →
`XWSScript` → `$XWS_TOPDIR/system/bin/GVXPackage -vp N <pcrargs> -- -@`

## GVXPackage (2.6 build, Feb 24 1998)
* ELF32 SPARC, *dynamic*, but libc is linked statically; only 18 PLT imports
  (libxnet sockets).  .text 0x59370..0xb05d50 (11.2 MB, ~2.88 M insns), 42 266 symbols.
* Traps: `ta 8` syscalls (≈90 distinct Solaris syscalls), `ta 3` flush windows,
  `ta 2` div0, `ta 0x20/0x21` get/set cc, `ta 0x27` gethrestime, one `tvc`.
* Data tables live inside .text (libm) → code discovery must be recursive, not linear.
* PCR = Xerox Portable Common Runtime 4.x: threads switched with `ta 3` + `%sp/%i7`
  rewrite + `ret/restore` (XR_setjmp/XR_longjmp/XR_Jump3/5); virtual processors and IOPs
  are forked Unix processes sharing SysV shm; preemption = SIGALRM tick → SIGUSR1 to VPs,
  handler calls XR_Switch *inside* the handler; optional mprotect-based virtual dirty bits.
* Apps in newAppls are NS-file containers (records magic 0x17EE) embedding SPARC ELF
  relocatables loaded by PCR's incremental loader (XR_IncrementalLoadELF).

## Translation strategy (static, no emulator)
* Each guest function region → C function `uint32_t F(cpu*, entry_pc)`; branches → goto;
  `call` → native C call, then continue only if returned PC equals the continuation
  (pc+8, or pc+12 for struct-return `unimp`), else propagate PC upward. This makes
  longjmp / thread switches / setcontext correct without native stack magic.
* Register windows: real SPARC semantics (spill/fill to the guest stack, `ta 3` flush).
* Guest memory: 4 GB reservation, big-endian accessors; fork() works natively;
  SysV shm attached at guest addresses.
* Signals: host handler marks pending; guest delivery at safe points with a synthesized
  Solaris siginfo/ucontext; return via setcontext.
