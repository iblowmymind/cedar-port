# Cedar 10.1 Port

This is the modern port of a semi-complete distribution of Cedar 10.1 for SPARC Solaris, released alongside the paper "Using Threads in Interactive Systems: A Case Study" (1993) as a companion CD-ROM.

Like its sister project, [gvx-port](https://github.com/iblowmymind/gvx-port), cedar-port uses a sparc2c translator, couples that with Solaris runtime wrappers and produces executable code that runs on modern platforms, such as macOS arm64 and Linux x64/arm64 (and theoretically Windows through WSL2). The main binary `xrpcr` is converted directly while the loadable Cedar PCR modules (.o) are translated ahead-of-time and cached. Newly added modules can also be translated too (therefore Mimosa works). Finally, an X11 proxy is included that converts modern true-color X displays to MSBFirst psuedo-color X displays that Cedar/GVX expects.

Networking is not implemented. Unix subprocess execution through PCR_ExecServer is implemented and used by Cedar compile commands.

## Requirements

**For running the release:**
- `clang` with SPARC target support (Homebrew LLVM on macOS as Xcode clang does not include SPARC) if you want to use Mimosa
- An X server (such as XQuartz on Mac)

**For compiling from source:**
On top of the runtime dependencies, compiling cedar-port requires:
- `curl` and `xorriso` for the ISO download
- `clang` with SPARC target support (ie. Homebrew LLVM on macOS). `gcc` does not work with Mimosa or building stand-in packages, such as DES. Standard C development tools must also be present.
- X11 development headers/libraries
- (optional) `ccache` for speeding up build times

## Getting Started

Download a prebuilt release from the [Releases](https://github.com/iblowmymind/cedar-port/releases) page and extract it somewhere (~/Cedar, for example). Then, run `(path to distribution)/bin/cedar` to launch Cedar.

_Note: If you have a very large display, consider using Xephyr, as Cedar does not support massive displays (where visible icons at the bottom exceed 512)_

### Building from source

```
git clone https://github.com/iblowmymind/cedar-port && cd cedar-port
./build.sh --release
```

Building and translating PCR + all modules should take around ~10 minutes. The resulting release will be found under `build/`.

## Features

### Color display

Cedar 10.1 includes 8-bit PseudoColor display support, and the launchers enable it by default with `X11ViewersMode color8`. Cedar conservatively defaults to black-and-white when MIT-SHM is unavailable, but `x8proxy` implements the 8-bit PseudoColor translation needed by the color path. To override the mode after startup, use Commander (for example `X11ViewersMode bw`) or the X11Viewers menu's Display mode submenu. If `COMMANDER_INITIAL_COMMAND` already contains an `X11ViewersMode` command, the launchers leave it in control.

### Stand-in packages

Since the original Cedar distribution from this CD-ROM is an incomplete distribution, notable packages such as DES are missing, preventing a lot of packages from loading correctly.

In the future more stand-in packages will be built. For now we support:
- DES (packages/DES)

### Mimosa support

This port includes a flat link farm of Cedar's interface symbol files, visible in Cedar under `/tmp/cedar-mobs`. To build the `examples/TestPort.mesa` example program, copy it to a writable directory, then in Commander:

```text
cd /tmp/my-cedar-program/
MkDir sun4
Compile -path . /tmp/cedar-mobs htap- TestPort
Run sun4/TestPort.c2c.o
TestPortRun
```

## Configuration

Run-time configuration is performed via environment variables:

| Variable | Meaning |
| --- | --- |
| `CEDAR_SKIP_BUILD=1` | do not rebuild `xrpcr` in `run-cedarcd.sh` |
| `CEDAR_DIRECT_X=1` | connect directly to `$DISPLAY` instead of using `x8proxy` |
| `CEDAR_REAL_DISPLAY=display` | real display behind `x8proxy` |
| `CEDAR_X8DISPLAY=n` | display number used by `x8proxy` (default 20) |
| `CEDAR_VP=n` | number of PCR virtual processors (default 2) |
| `CEDAR_TRACE=calls,syscalls,signals,mmap,thunks,all` | runtime tracing |
| `CEDAR_LOG=file` | write runtime logs to a file |
| `CEDAR_MODCACHE=dir` | path to writable translated-module cache |
| `CEDAR_MODCACHE_BUNDLED=dir` | path to additional read-only bundled module cache |
| `CEDAR_MODPORT=path` | path to translator used for uncached modules |
| `CEDAR_RUNTIME=dir` | path to root containing runtime headers for module translation |
| `CEDAR_VIRTUAL_CDROOT=path` | path to virtual Cedar root ($XeroxCedar) (default `/tmp/cedar-cd`) |
| `CEDAR_VIRTUAL_MOBROOT=path` | path to the flat `.mob` search directory (default `/tmp/cedar-mobs`) |
| `CEDAR_SUNCC=path` | path to SPARC C compiler driver used by Cedar compile commands |
| `CEDAR_EXECSERVER=path` | path to translated `PCR_ExecServer` binary |

## Layout

- `examples/` — Runtime test/load examples
- `packages/` — Stand-in packages
- `runtime/` — PCR Solaris runtime wrapper
- `tools/` — Tools used to fetch Cedar CD-ROM and launch Cedar
- `translator/` — C SPARC-to-C translator (`gvxtranslate`) + SunOS a.out <-> ELF converter
- `x8proxy/` — Modern X server proxy

## License and Acknowledgments

The port itself and the custom code in this repository is licensed under the MIT license, see [LICENSE](/LICENSE).

The Cedar CD-ROM is fetched from the Computer History Museum Software Preservation collection and remains subject to their terms. Eternal thanks for making this resource public!

"Xerox", "Cedar" and related names are trademarks of respective owners. This project is not affiliated with or endorsed by Xerox.
