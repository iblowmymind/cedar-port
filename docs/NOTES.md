# GVX port – engineering notes

## Media
* GVX 2.1 (600E68551, media 2.1j, 1995-07) – complete ISO.
* GVX 2.3.3 (1999-04-22) – ISO dump on bitsavers is **truncated** (387 MB of 452 MB).
  The lost tail holds `*/installdir.*/XIST/{Doc,dsscripts,gvscripts,install_scripts,messages,system}`
  for all languages plus the whole `Francais/installdir.SunOS`: 94 English/Solaris XIST
  files (installer scripts, messages, help), no payload.  `tools/mockinstall.py` re-enacts
  those scripts itself, so they are not needed; the one decision it used to read from one
  (`install_scripts/install_bwsdata.csh` removing `bwsdata/StandardSNI.Icons` on a 2.2+
  upgrade) is built in.  (They are on GVX 2.3.2, 1998-07-21, whose 123 XIST files present
  on both CDs are byte-identical to 2.3.3's; that CD is no longer used.)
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

## Licensing (FLEXlm 2.x client inside gvx.initiator)

* `gvx.initiator` is GVX's license broker.  `LicenseBrokerInitialization` sets up the
  vendor code (`LMcode`) and calls `lm_init`; GVXPackage asks it for features over the
  command channel and `do_checkout` calls `lm_checkout(feature, 1.0, 1, 0, &LMcode, 0x4000)`.
* The supplied `license.dat` has only uncounted (`0`), permanent (`1-jan-0`), hostid `ANY`
  FEATURE lines and no SERVER/DAEMON lines: FLEXlm validates them locally from the file.
  No lmgrd/xsoft_lmd is started and no socket is opened (verified: 53/53 features check
  out, zero socket/connect syscalls).  CRLF line endings in the file are fine.
* Grace: if `lm_checkout` fails, `timeStamp()` accepts it anyway while
  `time() < installationTime + 6 days` (installationTime = timestamp.tmp XOR 0x32f4f75).
  Before the fixes below *every* checkout failed, so GVX silently ran on that grace period.
* Bugs found and fixed:
  1. runtime stdio: FLEXlm rewinds the license file behind stdio's back (`lseek` on
     `fp->_file`, then clears `_IOEOF|_IOERR` in `fp->_flag`).  Guest FILE flags now mirror
     the host stream and a guest-side clear resynchronises it (`LM_NOFEATURE` before).
  2. runtime scanf: numeric conversions consumed whole words, so `"%d-%[^-]-%d"` failed
     on `1-jan-0` (`LM_BADDATE` before).
  3. Y2K in FLEXlm `l_date`: 2-digit expiry years were taken as 19xx.  sparc2c replaces
     it (OVERRIDES) with a native version that windows 00-69 -> 20xx (permanent licenses
     were not affected).  `l_start_ok` compares against `tm_year` and is Y2K-safe.
* Logging: every broker checkout and any use of the grace fallback is written to
  gvxport.log (`license: ...`).  Test harness without starting GVX:
  `GVX_PRECALL_EXIT=1 GVX_PRECALL='environ_init("/opt/XSoft/GVX/bin/gvx.initiator");LicenseBrokerInitialization();do_checkout("GVX_Write")' /opt/XSoft/GVX/bin/gvx.initiator`

## Runtime debugging aids

* `GVX_BREAK=sym|0xaddr,...` - backtrace at translated safe points; `GVX_BREAK_PEEK="o0:0+8;0xADDR:off:off"`
  follows pointer chains / dumps words at each hit; `GVX_BREAK_STR` filters on a string in %o0.
* `GVX_WATCH=0xaddr,...` - data watchpoints checked at every safe point (logs value changes + backtrace).
* `GVX_PRECALL="fn(args);..."` (+ `GVX_PRECALL_EXIT=1`) - call guest functions before the entry point.
* `GVX_TRACE=signals` logs every delivery/setcontext with %o0/%sp and armed depth; EFAULTs are always logged.
* `tools/restartgvx.sh TAG` restarts GVX (old logs kept as *.TAG); all GVX_* knobs pass through rungvx.sh.

## statvfs on large disks

GVX's NS volume (`VolumeOpsImpl.ReservePages`) computes bytes as blocks * frsize in 32 bits.  On a
multi-GB host disk that wraps and, depending on current usage, reports "volume full" (Uncaught error
from ReservePages while creating files).  statvfs/statfs now report at most 2 GB total/free.

## Keyboard (MappableKeysImpl.InitKeyMappings)

GVX picks a `bwsdata/*Keyboard.data` file (Star key -> raw X keycode) from, in order:
`$XR_KEYBOARD`, the workstation profile `[System] KeyboardFile`, or X keycode probing
(`XKeysymToKeycode(Return)`: 0x60 Sun type3/4/5, 0x33 IBM PC-101 (AIX), 0x3a SGI, 0xbd Molokini).
On X.Org (evdev keycodes, Return = 36) nothing matches, no key mappings are loaded, the soft-key
count stays 0 and `KeyboardKeyImpl.InitLabelArray` writes before a zero-sized allocation,
destroying the neighbouring heap zone header (later `VM.WriteProtectFault` at address 4 in
`XR_MonitorEntry` from `FreeNormalNode`).  Fix: `tools/mkkeyboard.py` derives
`LinuxPC101Keyboard.data` from `IBMUS101Keyboard.data` via XKB key names
(`ibm(rs6k-101)` -> `evdev`), and activate.sh adds a block to the gvx wrapper that sets
`XR_KEYBOARD` when the X server reports Return at keycode 36.

## Milestone: logon screen

With the XNS STREAMS host running (tools/activate.sh starts it), GVX boots through PCR/Cedar,
loads ~133 application modules natively and shows the Logon Option Sheet.  Also on screen: the
GVDS "Server Log" saying the Genesis file is missing in /xws/svc/SYS (run SDS init_genesis).
Fixes on the way there: blocking STREAMS waits must ignore O_NONBLOCK (PCR sets it on every
descriptor); XNS descriptors must fstat as S_IFCHR (PCR classifies channels by fstat); the module
cache must be (re)filled after newAppls install (tools/modport.py scan).

## Status notes (Dec 4, afternoon)

- XNS userland complete: native TLI library (runtime/rt_tli.c), I_FDINSERT in xnskernel,
  named stream-head queues (courmux's dispmod inspects its neighbour's mi_idname),
  xnsup at activation (xnsstart + tihelper, domain Home, organization Xerox), init_genesis.
- The loopback Ethernet carries an XNS time server station (xnskernel/main.c,
  le_time_server): xnstime and GlobalView's TimeServer expect one on every network.
  Clock-set requests from xnstime are logged to logs/date.log, never applied.
- Display: GlobalView's raster code assumes Sun's default colormap (white = pixel 0,
  black = 1) and cannot initialise 24-bit screens; the gvx wrapper nests an 8-bit Xephyr
  screen when the display does not match.  Test display: Xvfb -blackpixel 1 -whitepixel 0.
- Keyboard: Star key names are layout positions; the PC file takes its typing block and
  LayoutID 33 from SunType5Keyboard.data (tools/mkkeyboard.py).  Non-typing keys use
  gvx-port's modern layout: F1-F10 are the Type 5 soft keys, F11/F12 OPEN/PROPS,
  Escape STOP, and the editing cluster is AGAIN/SAME/COPY over DELETE/FIND/MOVE.
- Desktop reached: log on (Admin), Workspace created, Directory/Loader open; ~160 modules
  run, including printing (Imaging Basics needed libm's __rint/__huge_val, supplied by
  tools/mksunlib.py as Solaris archives PCR searches).
- Clearinghouse initialization (Initialize Network) crashes: AddNewOrg gets a NIL org
  sorter (CHNameToAddrMapper globalframe+0x34, set by an init process, NoName_Q8052)
  during CHServerColdStart.  The partially initialised MCH volume made every boot crash;
  it is kept in /home/user/MCH.failed-chs-init-* and the Genesis file was reset.
- Intermittent startup crashes: e.g. select() in CirioNubWaitDescriptorReady: after
  poll() fails with EINTR, ___errno() is interrupted at its entry by SIGALRM, PCR switches
  threads, resumes it at the entry with o0 = -1, and select then dereferences -1.  The
  runtime keeps a ring of recent signal deliveries/setcontexts and dumps it on faults at
  wild addresses ("recent signal activity" in gvxport.log).

## Loader check (Dec 4, 14:40)

The Application Loader, opened from a desktop copy of the Loader icon and checked on
every page (plus the rows page-down skips).  All applications are RUNNING with Auto Run;
Document Viewer is IDLE by design (the read-only counterpart of the Document Editor).
Licensing (gvxport.log, gvx.initiator): 19 of 20 checkouts succeed from license.dat with
no grace period; GVX_DBAW (GV Database Access) is not in the supplied license.dat (it has
DocuTeam_DBAW, a different product), so that one feature runs under the 6-day grace period.

## Typing into documents: window manager focus (Dec 4, 16:00)
Keys typed into an open document (Edit mode) used to go nowhere.  Cause: GVX windows are
"globally active" X clients (WM_HINTS input False + WM_TAKE_FOCUS).  On a click, TIP's
SetInputFocus (TIPMatchImpl) calls XSetInputFocus(toplevel, None, click time) and TIP's key
focus follows the X focus.  mwm's default `enforceKeyFocus: True` puts the X focus back
on its own frame window about 300 ms later.  TIP then falls back to a focus window that
has no TIP table, so MatchActions gets a NIL table for every key and no notifier runs.
Clicks still worked because mouse events are matched against the window under the
pointer.  The Installation Guide says the same thing: "tell Motif not to grab the input
focus" (`Mwm.startupKeyFocus: False`).  testdisplay.sh and the nested display started by
the gvx wrapper now run
`mwm -xrm 'Mwm*enforceKeyFocus: False' -xrm 'Mwm*startupKeyFocus: False'`.  If you run
GVX under your own mwm, put both resources in ~/.Xdefaults.  With these settings, typing,
Return, shifted characters, `:` and `\` all work in documents.  In the default screen
font, `.` and `:` are drawn with a one-pixel tail; `,` and `;` have a diagonal one.

## Clearinghouse / Initialize Network (Dec 4, 17:10)
Initialize Network (Install First Clearinghouse) used to crash in AddNewOrg on a NIL org
sorter.  The cause was the install, not the code: the mock install re-enacted XIST with
"XNS: no".  For that answer XIST appends boot switch `U` (standalone) to
DefaultStartupSW.data, and `U` makes CHNameToAddrMapper skip Init, so its cache and sorter
are never built.  The install is now networked (xns:yesCell, domain Home, organization
Xerox).  activate.sh removes `U`; set GVX_STANDALONE=yes, or run mockinstall --standalone,
to get a standalone workstation.  Three more pieces were needed:
- xnsstart -r (first argument) enables XNS routing.  `init_genesis` writes
  `IsGenesis:TRUE` only on a router, and only before GVX runs, since GVX changes the router
  state; a Genesis file with an empty network number is regenerated.
  GVX_XNS_ROUTER=no turns routing off.
- xnskernel's loopback `le` delivers broadcast frames to the sending stream as well, as
  Solaris' le driver does.  Without that, the Clearinghouse never hears its own clients'
  expanding-ring broadcasts (PEX socket 20, client type 2), and Initialize Network retries
  them forever.
- Initialize Network is slow here (about 20 minutes, with the screen not repainting).
  Wait until the sheet turns read-only, then restart XNS and GVX (the "reboot UNIX" step).
  After the restart, the Clearinghouse log says "Clearinghouse Service functions are now
  available".  The logon `Admin` / administrator password then authenticates against the
  Clearinghouse (Admin:Home:Xerox), and Directory > Network lists the Xerox organization.  Before the Clearinghouse exists, the logon
  falls back to the local workstation account.

## Intermittent startup crashes: window after a synchronous fault (Dec 4, 17:45)
The crashes at different places (`select` returning through `___errno` with o0 -1,
XR_SetThreadReady with l1 0 after a call, a guest SIGSEGV in ObjAllocImpl.MarkInterval)
had one cause.  A synchronous fault in translated code, typically a GC
write-protection fault, is delivered to PCR's guest handler, and that handler resumes
through `setcontext()`.  rt_setcontext rebuilds the context in the window the
handler called it from, one window deeper (w0-16).  The host then retries the faulting
instruction, but the translated function keeps using its own window pointer w0.  With
overlapping windows, w0's outs then held the context's ins: %sp became %fp, so the next
`save` overwrote the caller's register save area.  The caller later refilled garbage
locals, and o0..o7 were wrong.  host_handler now moves the rebuilt window back to w0
(memmove 24 words; wtop = w0) before the retry.  Asynchronous delivery at POLL points
was already correct because POLL reloads `w` from C->w.
The crash ring dump also records native depth, armed contexts and a native backtrace.
That fix was real but not the main cause: the harness still saw 4 failures in 11 boots.
The main cause was in sigsuspend(2).  PCR's idle thread waits in sigsuspend.  When its
SIGALRM/SIGUSR1 handler switched to another thread, by setcontext() of that thread's
armed context, rt_deliver_signals returned that thread's pc with the CPU already holding
its registers.  sol_sigsuspend ignored this and returned EINTR.  The sigsuspend stub
then put -1 into the *other* thread's %o0 and `retl`ed through its %o7.  The thread
resumed at o7+8 with o0 = -1, which is exactly every crash signature: `select` at adccfc
(o7 adccf4), XR_SetThreadReady at 6e7d8 (o7 6e7d0), and so on.  sigsuspend now
continues at the redirected pc and leaves the signal mask as the resumed context
restored it.  Crash-rate harness, 12 boots each: before 4 failures in 11, after 0 in 12.

## 24-bit (TrueColor) displays without Xephyr: x8proxy (Dec 4, 19:45)
x8proxy (x8proxy/x8proxy.c) is an X protocol proxy that gives GlobalView an 8-bit
PseudoColor screen with Sun's colormap (white 0, black 1) on any TrueColor display.
GlobalView's windows are ordinary windows on the desktop, managed by the user's window
manager (tested on Xvfb at depth 24 with mwm).
- Setup: root depth 8; one PseudoColor visual that reuses the server's root visual id;
  pixmap formats 1 and 8; max request length cut so that PutImage still fits at 32 bpp.
- Colormaps live in the proxy (Alloc*/Store*/QueryColors).  A request handled locally
  goes upstream as NoOperation or GetInputFocus, so sequence numbers stay aligned, and
  its reply is replaced.
- Pixels in window attributes and GCs are translated, including the GC defaults (0/1).
  GXxor ink becomes white^ink, so inverted selections stay black/white.  Plane masks
  become all ones.
- Depth-8 pixmaps and images are expanded through the colormap; GetImage maps back to
  cells.
- MIT-SHM, BIG-REQUESTS, RENDER, Composite and GLX are hidden.
The gvx wrapper sources native/gvx-display.sh, which starts the proxy when $DISPLAY is not
already a Sun-style 8-bit screen (GVX_DISPLAY_MODE=proxy|xephyr|no).  The proxy's socket
is mode 0777 because gvx.initiator runs as xwssysu, and DISPLAY is unix:N because
gvx.initiator insists on host:N.  Separately, startgvx used to rewrite any local ":N"
to unix:0; activation now patches it to keep the display number.

## Printing

Two working paths, both ending in a PDF at the job's paper size that is saved on the Desktop
before the host's print dialog is shown (macOS: active Desktop and PDFKit print panel; Linux:
XDG Desktop and GTK print dialog when python3-gi/Poppler are there).  The Desktop copy stays
in place whether printing succeeds or not (`GVX_PRINT_ACTION=save|dialog|none`,
`GVX_PRINT_DIR`).

* **Local Printing (main path).** The HP LaserJet III print manager (`--printer` in
  mockinstall picks another PCL engine) writes PCL to `/dev/bpp0`; the runtime opens
  `/tmp/.gvx-printer/bpp0` (a FIFO, `GVX_PRINTER_DEV`) instead and answers the bpp ioctls.
  `tools/gvx-printd.py` (started by the gvx wrapper, as the desktop user) cuts the stream into
  jobs and renders them with `tools/pcl2pdf.py` (raster, compression 0-3/9, soft fonts, rules,
  page size/orientation, `&l0H`/`&aG` ejects).  GlobalView images every page itself at 300 dpi
  with its own Interpress fonts, so output matches the screen.  Printer fonts go into the
  Local Printer's FNT folder (Printer File Directory > FNT > Edit Directory > copy fonts from
  the CD's InterpressPrinterFonts through the Window to UNIX File System > Save Directory).
  Paper: Printing System Administration > Display: Printer Media > Tray 1 medium (US Letter,
  A4, Legal, ...); the Printing sheet's "Print on" then offers it.  Tested: Letter and A4.
* **UNIX Printing (secondary).** GlobalView lists printers from lpsched's
  `/var/spool/lp/system/pstatus` and `/etc/lp/printers/*/comment` (runtime remaps both into
  `/opt/XSoft/GVX/lp/`, kept in step with the host's CUPS queues by `gvx-printers.sh`, plus a
  virtual `GlobalView_PDF`), writes ^D-framed PostScript to /tmp and runs
  `sh -c "LC_ALL=C;export LC_ALL;/usr/bin/lp -c -d<printer> -n1 <file>"`.  execve rewrites
  `/usr/bin/lp`, `/usr/bin/cancel` and `lpstat` inside `sh -c` to the native shims.
  `tools/gvx-lp.py` embeds the Xerox Type 1 fonts the job names (XeroxModern-000, ...;
  copied by mockinstall from the 2.1 CD's PostScriptPrinterFonts, which carry a vendor header
  before the PFB segments) so no interpreter substitutes Courier, then either hands the job to
  the host's `lp` or converts it with Ghostscript to PDF and drops it in
  `/tmp/.gvx-printer/jobs/` for gvx-printd (GlobalView runs lp as xwssysu).  Paper Size
  Default = Letter (`GVX_PAPER`), A4/Legal/... are honoured from the job.
* Fonts with no PostScript counterpart (Optima on the CD's samples) raise GlobalView's own
  "Font Interrupt" sheet; on the Local Printer an Error Sheet lists substitutions.

## Relocatable installs and the macOS port (Dec 4-5)

`build.sh` and `install.sh` make an install owned by an ordinary user, in any directory, with nothing
created outside it - the only way on macOS (read-only system volume, no /opt or / links)
and the default on Linux.  `tools/activate.sh` still has the old `system` mode (Linux,
root: /opt/XSoft bind mount, /xws ... links, xwssysu account, binfmt_misc).
- **Overlay** (`GVX_ROOT`, runtime `rt_hpath`): a Solaris path that exists in the install
  root is used from there (/opt/XSoft, /xws, /etc/passwd, /usr/openwin ...); /dev, /proc,
  /tmp stay the host's.  The Solaris-to-host remaps (zoneinfo, sunlib, LP) go through it;
  so do AF_UNIX socket paths (GVX's command channels; long paths get a /tmp alias).
- **Host programs**: scripts run by the host's shells are rewritten to ROOT paths at
  activation (`tools/relocate.py`, idempotent, re-roots a moved install).  Every exec from
  a translated program (`rt_host_exec`: the execve syscall and the libc exec thunks)
  rewrites install-root directories in `sh -c` commands, arguments and the environment
  (XWSScript runs `$XWS_TOPDIR/system/bin/GVXPackage`), and runs SPARC executables through
  sparcexec - directly or as command words of `sh -c` (GVXPackage's font rasterizer lives in
  the NS volume and is started with `sh -c "<file> 2>>/dev/null"`).
- **Credentials** (`GVX_FAKEROOT`): gvx.initiator insists on euid 0 and switches to xwssysu.
  The runtime keeps virtual Solaris uids/gids (start as a setuid-root program would,
  setuid/seteuid with Solaris rules, passed on in `GVX_VCRED`); chown/setgroups refused by
  the host succeed without effect.
- **Per-user services**: the xnskernel socket is /tmp/.xnskernel-<uid>
  (`GVX_XNSK_SOCKET`); gvx-services.sh (per launch) and gvx-launch replace the root-time
  activation steps.
- GlobalView needs a **window manager** (after logon its window-tree check dereferences a
  NIL sibling without one); gvx-display.sh starts mwm/olwm/twm on a display that has none.
- Faults in the guest window report **SEGV_MAPERR** where the guest has nothing mapped and
  SEGV_ACCERR only for protection (PCR turns these into VM.AddressFault vs
  VM.WriteProtectFault).
- **macOS**: `runtime/host.h` (memfd, executable path, mount table, statfs/stat fields,
  missing flags), symbolic errno map, binary128 quad floats emulated in double, direct
  stack switch instead of the deprecated ucontext calls (also used on Linux), Mach-O image
  embedding and `-bundle -undefined dynamic_lookup` modules (`tools/hostcc.py`), weak
  definitions for the native-program hook, SysV shared memory as mapped files
  (`RT_FILE_SHM`: macOS's SysV limits are a few MB, PCR uses 32 MB segments), SIGBUS ->
  SIGSEGV for protection faults, x18 left alone on arm64, getpeereid for xnskernel, an
  XQuartz keyboard file (macOS virtual keycodes + 8; tools/xkb has the xkb keycode tables
  macOS lacks).  `.github/workflows/macos-port.yml` builds on macos-15 (arm64) and
  macos-15-intel and runs translated CD programs.
- Window to UNIX File System: in a relocatable install (an ordinary user, virtual
  credentials) any readable directory works (/var/tmp, /home/..., the CD); the earlier
  "path name entered is not accessible" outside /tmp was seen only in the root-run system
  mode, where GlobalView's real user was root and it ran as xwssysu.

## Building, installing, upgrading (Dec 6)

One way to an install: `build.sh` builds a distribution in `build/` (working files in
`build/.work`: the CDs, the two XIST results `xist-sds` / `xist-nosds`, the tree being
translated with its `.sparc-originals`, which stay in the distribution because the File
Service's integrity checks read them), and `packaging/install.sh` (copied into the distribution as `install.sh`; it is not
in the repository's top directory, where it could not run)
installs it.  A release is `build.sh --no-install` zipped without `.work`.
- **Version**: `VERSION` (or `--version`) plus a build number that goes up whenever the
  sources a distribution is made from changed (`RELEASE_STAMP`).  `release.info` is copied
  into the install; `install.conf` records SDS / standalone / the startgvx directory.
- **Rebuilds**: the stages keep stamps of the sources they depend on (`.done-port`:
  translator, runtime, xnskernel; `.done-modules`: translator, modport) and redo only on a
  change; the compiler cache makes the unchanged units cheap.
- **Upgrade** (`tools/upgrade.py`): the new root is unpacked next to the old one
  (`root.new`), what is not the release's is moved into it by rename (modes and times
  unchanged), then the roots are swapped and the new one is activated.  Kept whole:
  `GVX/system/ns` (system volume, Loader; with SDS the Clearinghouse, Mail and Print
  Service data live in it), `GVX/system/printing` (printingVol), `GVX/desktops`,
  `SDS/XNSfileServers` (File Service volumes, `ns_volume_location`), `License/license.dat`.
  Kept per file in `SDS/scsx/bs5800` and `SDS/system`: the data files (`.StableData`,
  `FS/NAME.FS`, `adm/tabs`, `Genesis`, `config` ...), not the programs and scripts.  Kept
  anywhere: files only the old install has (`Comm/hostid.<uid>`, logs, `GVX/misc/UserX`,
  added fonts ...).  Not kept: `usr`, `tmp`, `newAppls`, `GVX/lp` (activation makes them),
  `.gvx-fixval` (the permission list is applied again to the new programs), and the native
  code cache unless both releases have the same translator and runtime (`RELEASE_ABI`).
  The Installation Guide (613P03531, appendix A and C) names desktops and system/printing
  as the user data of a workstation; the Loader is kept as well, and the
  `newAppls` the old install had already loaded are not offered again.  In `bs5800`,
  `adm/perm` and the shell files (`.login`, `.Profile` ...) are the release's.
- Not verified against a File Service volume made by the service (it does not register
  yet); tested with files placed in `SDS/XNSfileServers`.

## Online help (Dec 5)
The GVX Online Help button (a CUSP button: `EXECUTE UNIX '/online/online'`) runs the
KnowledgeSet reader `krsm` (Motif, translated like every other program) on the help library
online/krslibs/GVX.  It needed 31 more libc imports (abs, atof, __dtou/__ftou, qsort with a
guest comparator, wide-character conversions, readv/writev, fdopen, ungetc, uname,
tempnam, libthread and dl stubs) and a translator fix: a function address built by
`sethi` in a branch's delay slot (`be,a L ; sethi %hi(F),%o2`, `or %o2,%lo(F),%o2` at L)
was never seen, so the callback F had no translated entry.  The reader asks the X server
for 75-dpi bitmap fonts (Debian: xfonts-75dpi; XQuartz has them).
