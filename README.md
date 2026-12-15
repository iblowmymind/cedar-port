# Cedar CD runtime port

This branch runs the Cedar environment from Xerox PARC's CSL-93-16 CD-ROM on a modern
Linux or macOS host.  It statically translates the SPARC Solaris/PCR runtime `xrpcr` to
native code, translates Cedar's loadable PCR modules ahead of time, and connects Cedar's
X11 display protocol to a contemporary X server.

Unlike the GlobalView port this tree was derived from, there is no product installer,
XNS/SDS networking stack, licensing machinery, printing pipeline, or relocatable installation
root here.  Cedar is run directly out of the extracted CD tree under `build/.work`; a simple
host-specific binary distribution can be produced with `./build.sh --release`.

## Requirements

- `curl` and `xorriso` for the initial verified CD download/extraction
- a C compiler (`clang` or `gcc`) and normal development tools; `clang` is required for SPARC cross-compilation when building replacement packages or compiling new Cedar/Mesa source through Mimosa
- X11 client development headers/libraries
- a running X server and window manager

On Linux, installing the X11 development package for your distribution is normally enough
(for example `libx11-dev` on Debian/Ubuntu).  On macOS the X11 support is expected from
XQuartz.

## Build and run

```sh
./build.sh
tools/run-cedarcd.sh
```

`build.sh` downloads and verifies the CSL-93-16 CD image when the extracted tree is absent,
translates `xrpcr`, and pretranslates the boot-time loadable modules in `Cedar/cdpackage`.
Other Cedar modules are translated on demand and added to the same cache.  Artifacts
stay in `build/.work`:

- `csl-93-16-cdrom` — extracted CD tree
- `cedar-build` — translated native `xrpcr` and build intermediates
- `cedar-modcache` — translated PCR loadable modules

`run-cedarcd.sh` rebuilds `xrpcr` when needed, starts `x8proxy` unless
`CEDAR_DIRECT_X=1` is set, then executes Cedar with the CD's `x11v` startup script.
PCR's Unix subprocess service is enabled through the translated `PCR_ExecServer`, so
Cedar commands such as the compile pipeline can execute host programs.

To pretranslate every loadable object in the CD tree rather than only the boot-time set:

```sh
./build.sh --all-modules
```

This is much slower and produces a much larger cache, but after it completes Cedar does not
need a compiler or translator run when it loads additional packages.

## Replacement packages

`build.sh` overlays every directory in `packages/` onto `Cedar/release` before scanning modules.
In `packages/<Name>/`, each top-level `.c` file is cross-compiled as a freestanding SPARC V8
module and converted to `sun4/<name>.c2c.o`; every other top-level file or directory is copied
unchanged into `Cedar/release/<Name>`.  `packages/DES` is the first such restoration.  Release
builds include both the overlaid files and the shared host `elf2aout` converter in
`libexec/cedar`.

## Binary distribution

```sh
./build.sh --release
```

This performs the `--all-modules` build and writes the exact release tree to
`build/cedar-csl93-<os>-<arch>/`.  Archiving is deliberately separate: tar that directory when a
release archive is needed.  The distribution uses a prefix-style layout: `bin/cedar` is the launcher,
architecture-specific executables live under `libexec/cedar`, the complete pretranslated module
cache lives under `lib/cedar/modcache`, the CD tree lives under `share/cedar/csl-93-16`, and
documentation plus the small headers needed by the translator live under `share/`.  It does not
include the port's implementation source tree.  It is specific to the operating system,
architecture, and C runtime on which it was built.

In the distribution the launcher uses prebuilt binaries and needs no compiler for the bundled
modules.  A prebuilt `gvxtranslate` remains available for new SPARC loadable modules, including
Mimosa output: they are translated automatically on first use into a per-user cache, or explicitly
with `bin/cedar-translate`.  Translating new modules requires a host compiler.  Compiling new
Cedar/Mesa source with Mimosa additionally requires `clang`, which the bundled `suncc` driver uses
as a SPARC cross-compiler before converting its output back to PCR's a.out module format.

The release includes a flat link farm of Cedar's interface symbol files.  The launcher makes it
visible as `/tmp/cedar-mobs` (override with `CEDAR_VIRTUAL_MOBROOT`).  `tests/TestPort.mesa` is a
small known-good example.  Copy it to a writable directory, then use this Commander session:

```text
cd /tmp/my-cedar-program/
MkDir sun4
Compile -path . /tmp/cedar-mobs htap- TestPort
Run sun4/TestPort.c2c.o
TestPortRun
```

Cedar has a fixed table of 512 icon positions.  Very large displays make `ViewerOps` exceed
that table while opening icons, so use a smaller screen geometry such as 1024x768.  For a
throwaway local server:

```sh
Xvfb :99 -screen 0 1024x768x24 &
DISPLAY=:99 tools/run-cedarcd.sh
```

Useful environment variables:

| Variable | Meaning |
| --- | --- |
| `CEDAR_SKIP_BUILD=1` | do not rebuild `xrpcr` in `run-cedarcd.sh` |
| `CEDAR_DIRECT_X=1` | connect directly to `$DISPLAY` instead of using `x8proxy` |
| `CEDAR_REAL_DISPLAY=display` | real display behind `x8proxy` |
| `CEDAR_X8DISPLAY=n` | display number used by `x8proxy` (default 20) |
| `CEDAR_VP=n` | number of PCR virtual processors (default 2) |
| `CEDAR_TRACE=calls,syscalls,signals,mmap,thunks,all` | runtime tracing |
| `CEDAR_LOG=file` | write runtime logs to a file |
| `CEDAR_MODCACHE=dir` | writable translated-module cache |
| `CEDAR_MODCACHE_BUNDLED=dir` | additional read-only bundled module cache |
| `CEDAR_MODPORT=path` | translator used for uncached modules |
| `CEDAR_RUNTIME=dir` | root containing runtime headers for module translation |
| `CEDAR_VIRTUAL_CDROOT=path` | short virtual Cedar root (default `/tmp/cedar-cd`) |
| `CEDAR_VIRTUAL_MOBROOT=path` | stable symlink to the flat `.mob` search directory (default `/tmp/cedar-mobs`) |
| `CEDAR_SUNCC=path` | SPARC C compiler driver used by Cedar compile commands |
| `CEDAR_EXECSERVER=path` | translated `PCR_ExecServer` binary |

## Layout

- `translator/` — C SPARC-to-C translator (`gvxtranslate`), including SunOS a.out conversion
- `runtime/` — Solaris syscall/PCR support runtime used by the translated code
- `tools/fetch_cedarcd.sh` — verified CSL-93-16 ISO downloader/extractor
- `tools/run-cedarcd.sh` — Cedar launcher
- `packages/` — replacement Cedar packages overlaid into the release tree (`packages/DES` restores the CD's omitted `DES.require` module)
- `examples/` — runtime test/load examples, including `test_des_runtime.sh`
- `tools/scan_cedar_deps.py` — Cedar release dependency/missing-file scanner used for reconstruction triage
- `tools/dist/bin/` — prefix-style distribution launchers
- `tools/dist/libexec/cedar/suncc` — clang-based SPARC/a.out compiler driver for Mimosa output
- `x8proxy/` — 8-bit PseudoColor/MSBFirst X protocol proxy with the TCP endpoint Cedar expects

`docs/NOTES.md` has implementation notes.

## License

The port code in this repository is MIT-licensed; see [LICENSE](LICENSE).  The Cedar CD
image is fetched from the Computer History Museum's Software Preservation collection and
remains subject to its own terms.  Xerox, Cedar, and related names are trademarks of their
respective owners; this project is not affiliated with or endorsed by Xerox.
