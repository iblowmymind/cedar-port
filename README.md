# Cedar CD runtime port

This branch runs the Cedar environment from Xerox PARC's CSL-93-16 CD-ROM on a modern
Linux or macOS host.  It statically translates the SPARC Solaris/PCR runtime `xrpcr` to
native code, translates Cedar's loadable PCR modules ahead of time, and connects Cedar's
X11 display protocol to a contemporary X server.

Unlike the GlobalView port this tree was derived from, there is no product installer,
XNS/SDS networking stack, licensing machinery, printing pipeline, or relocatable installation
root here.  Cedar is run directly out of the extracted CD tree under `build/.work`; a simple
host-specific binary distribution can be produced with `tools/build-dist.sh`.

## Requirements

- Python 3
- a C compiler (`clang` or `gcc`) and normal development tools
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

`run-cedarcd.sh` rebuilds `xrpcr` when needed, starts `x8proxy` and `xtcpproxy` unless
`CEDAR_DIRECT_X=1` is set, then executes Cedar with PCR's Unix subprocess support disabled
(`-noexec`) and the CD's `x11v` startup script.

To pretranslate every loadable object in the CD tree rather than only the boot-time set:

```sh
./build.sh --all-modules
```

This is much slower and produces a much larger cache, but after it completes Cedar does not
need a compiler or translator run when it loads additional packages.

## Binary distribution

```sh
tools/build-dist.sh
```

This performs the `--all-modules` build and writes `dist/cedar-csl93-<os>-<arch>/` plus a
tar archive.  The distribution contains the translated `xrpcr`, `x8proxy`, launcher, translator
fallback, and complete pretranslated module cache.  It is specific to the operating system,
architecture, and C runtime on which it was built.  The CD tree is not copied by default; pass
`--include-cd` for a self-contained local distribution after checking the CD's redistribution
terms.  In the distribution the launcher uses the prebuilt binaries and does not require a C compiler.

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
| `GVX_TRACE=calls,syscalls,signals,mmap,thunks,all` | runtime tracing |
| `GVX_LOG=file` | write runtime logs to a file |

The `GVX_*` names are inherited internal runtime knobs; they do not imply that GlobalView
is installed or required.

## Layout

- `translator/` — C SPARC-to-C translator (`gvxtranslate`), including SunOS a.out conversion
- `runtime/` — Solaris syscall/PCR support runtime used by the translated code
- `tools/fetch_cedarcd.py` — verified CSL-93-16 ISO downloader/extractor
- `tools/run-cedarcd.sh` — Cedar launcher
- `tools/build-dist.sh` — host-specific binary distribution builder with full module cache
- `tools/xtcpproxy.py` — TCP-to-Unix-socket X11 endpoint Cedar expects
- `x8proxy/` — 8-bit PseudoColor/MSBFirst X protocol proxy

`docs/NOTES.md` has implementation notes.

## License

The port code in this repository is MIT-licensed; see [LICENSE](LICENSE).  The Cedar CD
image is fetched from the Computer History Museum's Software Preservation collection and
remains subject to its own terms.  Xerox, Cedar, and related names are trademarks of their
respective owners; this project is not affiliated with or endorsed by Xerox.
