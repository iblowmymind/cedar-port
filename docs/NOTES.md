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
compiler are available.  `PCR_ExecServer`
is a separate SPARC executable rather than a loadable object and is not translated; the Cedar
launcher runs PCR with `-noexec`, so that helper is unused.

`runtime/rt_modules.c` hooks PCR's incremental loader after relocation succeeds.  It maps the
native module's synthetic section bases to the addresses PCR chose in guest memory and adds the
module entry points to the runtime's dynamic dispatch table.  PCR uses several forked virtual
processor processes sharing guest memory, so registrations are also replayed through a small
registry file.

## PCR runtime

The runtime is a Solaris 2.x/PCR compatibility layer, not a full machine emulator:

- system calls use Linux/macOS facilities directly, with Solaris errno, flags, stat, termios,
  socket, mmap and signal conversions;
- PCR virtual processors are host processes sharing guest memory through SysV shared memory;
- signal delivery and setcontext semantics are reproduced closely because PCR threads depend
  on them;
- the brk/mmap/mprotect/mincore calls operate on the translated guest address space;
- `/etc/passwd` and `/etc/group` are synthesized with ordinary Solaris system accounts plus
  the current host user, because Cedar expects Sun-style account data to exist;
- Solaris paths are mostly host paths.  A small remap covers host locations that differ
  (`zoneinfo` and locale data); there is no GlobalView-style installation overlay.

`-noexec` is intentional in the Cedar launcher.  PCR's Unix subprocess execution support is
not needed for the CD startup path, so the branch does not carry the GlobalView machinery for
executing SPARC helper programs or rewriting an installation root in child environments.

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
