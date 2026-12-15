# Cedar port engineering notes

These notes cover only the Cedar CSL-93-16 path kept in this branch.  GlobalView's XNS/SDS,
installer, licensing, printing and product-distribution machinery was removed rather than
carried along unused.

## CD image

`tools/fetch_cedarcd.sh` downloads `DISC_IMAGE_NUMBER_1.iso` from the Computer History
Museum with `curl`, verifies SHA-256 `37fb2dbfc902a1364208a2b592e7a6c5ff8820ab3c7384db28af84e6b6ef5a69`
with `sha256sum` or `shasum`, and extracts it with `xorriso`.  `xorriso` is used instead of
mounting the ISO or unpacking the nested HTML archive because its ISO9660/Rock Ridge reader
preserves the disc's capitalization, permissions, dotfiles, `YMTRANS.TBL` files and symlinks
without requiring root or kernel mount support.

The launch tree is the capitalized `Cedar/` directory.  Cedar nevertheless performs some
lower-case or differently capitalized lookups, so the runtime has an opt-in case-insensitive
path fallback (`CEDAR_CASEFOLD=1`, set by `tools/run-cedarcd.sh`).  The fallback first tries the
exact path and only searches case-insensitively when that path does not exist.

## Translation pipeline

`translator/gvxtranslate` is the C SPARC-to-native translator adopted from the current
GlobalView port.  Its `program` command statically translates the Solaris/SPARC `xrpcr`
executable with `translator/sparc2c.c` and links the generated C with the runtime in
`runtime/`; the output is `build/.work/cedar-build/xrpcr`.

Cedar's PCR environment loads additional relocatable modules at runtime.  Many CSL-93-16
modules are SunOS a.out relocatables rather than ELF.  `translator/aout2elf.c` converts those
to equivalent SPARC ELF relocatables for analysis; `gvxtranslate modules` translates them
ahead of time into native shared objects in `build/.work/cedar-modcache`.  Module cache keys
are FNV-1a hashes of the exact original relocatable bytes plus their lengths, so the a.out
conversion does not change a module's identity.

The normal build scans only `Cedar/cdpackage`, the small boot-time set.  The
`build.sh --all-modules` mode scans the entire Cedar tree and translates every distinct
loadable object, including the `sun4` and `sun4-debug` package objects.  That complete cache
is what `build.sh --release` bundles.  Missing modules can still be translated on demand
through the same code path when the prebuilt translator, its small runtime-header set, and a host
compiler are available.  `PCR_ExecServer` is a separate SPARC executable rather than a loadable
object, so `build.sh` translates it with the same `program` pipeline as `xrpcr` and the launchers
point `CEDAR_EXECSERVER` at the native result.  PCR still constructs and validates the original
`exec/PCR_ExecServer` path; the runtime substitutes the native executable only at `execve` time.
This preserves PCR's documented exec-server protocol while allowing Cedar compile commands and
other local Unix subprocesses to run.

`runtime/rt_modules.c` hooks PCR's incremental loader after relocation succeeds.  It maps the
native module's synthetic section bases to the addresses PCR chose in guest memory and adds the
module entry points to the runtime's dynamic dispatch table.  PCR uses several forked virtual
processor processes sharing guest memory, so registrations are also replayed through a small
registry file.

## DES replacement

CSL-93-16 references `DESPackage`, `DESAux`, `DESSoft`, and `DES.require` in
`Cedar/release/Top/DES.df`, but the actual `Cedar/release/DES` directory is absent from the CD
(and from the archive mirror of that tree).  Walnut reaches the missing module indirectly:
`WallTapestry` loads mail/transport packages, `XNSCHName.require` contains
`Require Cedar DES DES`, and `XNSAuthentication` imports the `DESFace` interface.

Cedar 10.1 does not load Cedar 6 `.bcd` files or old-style require descriptions.  Its PCR loader
loads SunOS a.out relocatables, while the `Run` command derives the module name and searches
`sun4/<module>.c2c.o`.  `packages/DES/DESPackage.c` therefore implements the archived
software-DES semantics directly against Cedar 10.1's C2C/PCR ABI.  The interface fingerprint,
size (18 slots), and the exact import encodings used by XNSAuthentication were recovered from the
CD's shipped `XNSAuthImpl.c2c.c`: XNSAuthentication imports only `CorrectParity` (slot 3) and `CryptData`
(slot 17).

`build.sh` cross-compiles that C source with clang for 32-bit SPARC V8 (V8 is important: PCR and
the translator do not accept SPARC V9 instructions such as conditional moves), then uses the host
program built from `translator/elf2aout.c` to merge the clang ELF sections and relocations into
the SunOS a.out format PCR expects.  More generally, every `packages/<Name>` directory is overlaid
on `Cedar/release/<Name>` before scanning: top-level `.c` files become `sun4/<name>.c2c.o` and all
other top-level files are copied verbatim.  DES uses this mechanism to write
`Cedar/release/DES/sun4/DESPackage.c2c.o` and a minimal `DES.require` containing `Run DESPackage`,
so release builds cache and ship the replacement like a normal CD module.  Release trees also carry
`elf2aout` in `libexec/cedar`.

The implementation validates against the standard NBS vector
`7CA110454A1A6E57 / 01A1D6D039776742 -> 690F5B0D9A26939B`; runtime testing also exercised
CorrectParity, ECB, CBC, CBCCheck, XOR checksum, and GetRandomKey parity through the real Cedar
loader.  `MakeKey` is intentionally absent because the archived split DES implementation had
already removed it.  The `BadKey` error cell and exact error-raising behavior are not reproduced;
the substitute performs software encryption after the caller-corrected keys used by Cedar's
authentication code.

## PCR runtime

The runtime is a Solaris 2.x/PCR compatibility layer, not a full machine emulator:

- system calls use Linux/macOS facilities directly, with Solaris errno, flags, stat, termios,
  socket, mmap and signal conversions;
- PCR virtual processors are host processes sharing guest memory through SysV shared memory;
  IPC_PRIVATE segments created by the initial process are marked for removal on normal exit so
  quitting Cedar does not leak them;
- signal delivery and setcontext semantics are reproduced closely because PCR threads depend
  on them;
- the brk/mmap/mprotect/mincore calls operate on the translated guest address space;
- `/etc/passwd` and `/etc/group` are synthesized with ordinary Solaris system accounts plus
  the current host user, because Cedar expects Sun-style account data to exist;
- Solaris paths are mostly host paths.  A small remap covers host locations that differ
  (`zoneinfo` and locale data); there is no GlobalView-style installation overlay.

PCR's Unix subprocess execution support is enabled.  Its shell commands are host `/bin/sh`
scripts rather than SPARC programs; the runtime maps Cedar's historical `/bin/csh` invocation to
the host shell and redirects the historical SPARC compiler path to `suncc`.

Cedar's `Term` command depends on the SunOS/BSD pseudo-terminal namespace.  The runtime
interposes opens of `/dev/pty[pqrs][0-9a-f]`, allocates a modern devpts terminal with
`posix_openpt`, and records the slave's real `/dev/pts/N` path in a per-user registry so helper
processes can resolve the legacy `/dev/tty...` name.  The original SPARC `LocalShell` is not a
loadable PCR module and relies on Solaris utmp/console behavior plus delay-slot instruction
patterns that are poor host compatibility targets, so `tools/localshell.c` is a small host-native
replacement.  It resolves that registry entry, makes the slave the controlling terminal, applies
`VAR=value` assignments passed by `Term`, and execs the user's interactive shell.  Launchers put
its directory on `PATH`, matching the way Cedar subprocess commands historically resolved it.

`translator/elf2aout.c` is the inverse of the a.out module reader for the non-PIC relocation
types clang emits for 32-bit SPARC.  `suncc` invokes clang as a SPARC cross-compiler, converts the
ELF relocatable with `elf2aout`, restores SunOS a.out's leading-underscore symbol convention, and
converts pc-relative external call addends back to a.out form.  The resulting `.c2c.o` is accepted
by PCR's incremental loader and then translated/cached by the ordinary runtime fallback.

`build.sh` also creates `build/.work/cedar-mobs`, a flat symlink farm of the release's `.mob`
interface symbol files, because Mimosa resolves interfaces through Cedar's `InPath` search-path
mechanism rather than recursively.  The release has the same farm under `share/cedar-port/mobs`;
launchers expose it through `/tmp/cedar-mobs` unless `CEDAR_VIRTUAL_MOBROOT` overrides that path.

## Floating point

Cedar uses extended-precision floating point in ways the original double-rounding host quad
emulation did not reproduce accurately enough.  `runtime/rt_quad.c` therefore has a precise
SPARC quad path, using MPFR when available.  `gvxtranslate` supplies the platform-specific
compiler/linker flags while building translated executables and `x8proxy`.

## X11 path

Cedar expects a TCP X11 endpoint and Sun-style MSBFirst bitmaps.  Modern X servers are
normally LSBFirst and often do not listen on TCP.  `x8proxy/x8proxy.c` therefore accepts an
8-bit PseudoColor, MSBFirst X display on both the usual Unix socket and the corresponding
localhost TCP port, then rewrites the protocol onto the real display.  It translates pixels
through the default colormap, rewrites image formats, handles pixmaps/cursors, and leaves
window management to the host window manager.

`CEDAR_DIRECT_X=1` bypasses this proxy only for debugging; direct modern servers generally do
not provide the pixel/image format Cedar expects.

Cedar 10.1 has 512 fixed icon slots.  `ViewerOps` computes rows × columns from the screen
geometry and raises `BoundsFault` on very large modern displays.  Use approximately 1024x768
or another small geometry.

## Debugging knobs

Runtime diagnostic environment variables:

- `CEDAR_TRACE=calls,syscalls,signals,mmap,thunks,all`
- `CEDAR_LOG=file`
- `CEDAR_BREAK=sym|0xaddr,...`
- `CEDAR_BREAK_PEEK="chain[;chain...]"`
- `CEDAR_WATCH=0xaddr,...`
- `CEDAR_PRECALL="fn(args);..."` and `CEDAR_PRECALL_EXIT=1`
- `CEDAR_FILE_SHM=1` to exercise the file-backed shared-memory implementation
- `CEDAR_DIR_SNAPSHOT=1` to exercise the directory snapshot path
- `CEDAR_TEST_PAGESIZE=16384` to exercise non-4K host-page handling

`CEDAR_MODCACHE` is the writable translated-module cache and `CEDAR_MODCACHE_BUNDLED` is an
optional read-only bundled cache searched after it.  `CEDAR_MODPORT` and `CEDAR_RUNTIME` locate
the fallback translator and the root containing its runtime headers; the distribution launcher
sets all four.  `CEDAR_EXECNAME` controls the Solaris exec name presented to the guest.

The launchers present the Cedar tree to the guest through the short virtual root `/tmp/cedar-cd`
(`CEDAR_VIRTUAL_CDROOT` overrides it) and the runtime maps that root back to the real tree.  This
avoids fixed-size path-buffer failures in PCR and its symbol-table code when the distribution is
extracted under a long directory name.
