# GlobalView for X on today's Linux and macOS

Xerox GlobalView for X Windows 2.1 (with the 2.3.3 upgrade) was a Solaris/SPARC product:
the ViewPoint/Star desktop and its applications, written in Mesa and Cedar and running on
Xerox PARC's Portable Common Runtime (PCR).  This project runs it natively on Linux (x86-64,
arm64) and macOS (Apple silicon, Intel) by **statically translating** every SPARC program
and every loadable application module into C, compiled for your machine.  There is no
emulator: a small runtime (`runtime/`) provides the Solaris system calls, signals, STREAMS
and XNS networking (`xnskernel/`), and the original Xerox installer is re-enacted from the
CD-ROMs.

## Installing a prebuilt release

The [Releases](https://github.com/iblowmymind/gvx-port/releases) page has GlobalView
already translated for Linux x86-64 and macOS arm64 (Apple silicon).  No compiler is needed:

```sh
unzip GlobalView-<version>-<platform>.zip
cd GlobalView-<version>-<platform>
./setup.sh
```

`setup.sh` asks where to install (default `~/GlobalView`), whether to install **Shared
Document Services**, whether this is a **standalone** workstation, and for your GlobalView
**license file** (`license.dat`; none is included).  It then puts `startgvx` on your PATH.
`./setup.sh --license FILE` on a finished install only installs a license.  The first start
creates GlobalView's file system and installs the applications into it (a few minutes),
as a new GlobalView installation does.

## Installing from source

You need the GlobalView CD-ROMs (the installer downloads the 2.1, 2.3.2 and 2.3.3 images
from bitsavers if you do not have them) and a GlobalView **license file** (`license.dat`).

```sh
git clone https://github.com/iblowmymind/gvx-port && cd gvx-port
./install.sh
```

`install.sh` asks where to install (default `~/GlobalView`), whether to install **Shared
Document Services** (the Clearinghouse, mail, print and file services of an XNS network)
and whether this is a **standalone** workstation (no XNS network).  It then

1. fetches and extracts the CDs,
2. runs the Xerox installer's steps (every application, the HP LaserJet III local printer),
3. translates all SPARC programs and application modules into native code (this takes a
   while: about an hour on a 4-core machine),
4. puts one command on your PATH: **`startgvx`**.

No root/administrator rights are needed and nothing outside the install directory is
changed (apart from the `startgvx` command and, if you agree, a PATH line in your shell
profile).  Run `./install.sh --help` for the options (`--sds`, `--standalone`, `--cd21`,
`--license`, `--prefix`, `--yes` ...).  To install or change the license later, run
`./install.sh --license FILE` again: the finished steps are skipped.  To update, `git pull`
and run `./install.sh` again: it rebuilds the native code when the translator or runtime
changed, recompiling only what changed (and through ccache, if installed), and keeps your
GlobalView file system.

Requirements:

* **Linux**: a C compiler (clang or gcc), Python 3, csh/tcsh, bsdtar (libarchive-tools),
  curl, the X11 utilities (xdpyinfo, xprop, xmodmap, xset, xrdb, xhost) and the Xlib/libXau
  development files.  Debian/Ubuntu:
  `sudo apt install clang python3 curl csh libarchive-tools x11-utils x11-xserver-utils xfonts-75dpi xfonts-100dpi libx11-dev libxau-dev`
* **macOS**: the Xcode command line tools (`xcode-select --install`), Python 3 and
  [XQuartz](https://www.xquartz.org).

## Using it

```sh
startgvx            # start GlobalView (XQuartz is started on macOS)
startgvx -cleanup   # clear what a crashed session left behind
```

GlobalView draws for 8-bit PseudoColor screens; on today's 24-bit displays its windows go
through `x8proxy`, an X protocol proxy that translates colours, so they appear as ordinary
windows on your desktop.  A window manager is required (every desktop has one).

* **First start on a network** (Shared Document Services installed, not standalone): log on
  with the local workstation account, open the Network Initialization Utility from the
  desktop menu and initialize the first Clearinghouse (domain `Home`, organization
  `Xerox` by default).  This takes about 20 minutes; when the sheet turns read-only, quit
  and start GlobalView again.  From then on you log on as `Admin` (or any user you create)
  with the password you gave.
* **Printing**: the *Local Printer* is a virtual HP LaserJet III.  Its output becomes a PDF
  at the paper size you chose (Printing System Administration > Printer Media), offered to
  your system's print dialog, or saved to your Desktop.  *UNIX Printing* sends PostScript
  (with the Xerox Type 1 fonts embedded) to your system's printers, plus a
  `GlobalView_PDF` destination.
* Settings: `GVX_STANDALONE=yes|no`, `GVX_XNS_DOMAIN`, `GVX_XNS_ORG`,
  `GVX_PRINT_ACTION=dialog|save|none`, `GVX_DISPLAY_MODE=proxy|xephyr|no`.

## How it works

See [docs/NOTES.md](docs/NOTES.md) for the engineering notes: the translator
(`translator/`), the Solaris/PCR runtime, the XNS STREAMS host, the X proxy, printing, the
relocatable install (`GVX_ROOT` overlay, `tools/relocate.py`, virtual credentials) and the
macOS port.
