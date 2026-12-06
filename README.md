# GlobalView for X Port

Xerox GlobalView for X Windows was the ViewPoint/GlobalView software that was written in Mesa ported to the Portable Common Runtime (PCR) to run on UNIX systems.

This project aims to run it natively on Linux and macOS, x86-64 and arm64 by
translating every SPARC program and every loadable application module into C and compiling
it. A small runtime then provides the Solaris system calls, signals, STREAMS and XNS networking. The release can be built from the original 

## Requirements

* **Linux**: On Debian/Ubuntu:
  `sudo apt install clang python3 curl csh libarchive-tools x11-utils x11-xserver-utils xfonts-75dpi xfonts-100dpi libx11-dev libxau-dev`
* **macOS**: Xcode command line tools (`xcode-select --install`), Python 3 and
  [XQuartz](https://www.xquartz.org).

## Installation

### Installing a prebuilt release

The [Releases](https://github.com/iblowmymind/gvx-port/releases) page has GlobalView
already translated for Linux x86-64 and macOS arm64 (Apple silicon).  No compiler is needed:

```sh
unzip GlobalView-<version>-<platform>.zip
cd GlobalView-<version>-<platform>
./install.sh
```

`install.sh` asks where to install (default `~/GlobalView`), whether to install the Shared
Document Services, whether this is a standalone or networked installation, and for a license file.  It then puts `startgvx` on your PATH.

### Building from source

You need the GlobalView CD-ROMs (the build downloads the 2.1 and 2.3.3 images
from Bitsavers if you do not have them) and a license file.

```sh
git clone https://github.com/iblowmymind/gvx-port && cd gvx-port
./build.sh
```

`build.sh` makes the same thing a prebuilt release holds, in `build/`:

1. fetches and extracts the CDs,
2. Installs 2.1 + the 2.3.3 upgrade,
3. translates GVX into native code (This takes a while: about an hour on a 4-core machine),
4. runs `build/install.sh`, which asks the questions above (`--no-install` stops before this).

Running it again rebuilds only what changed in the sources and gives the build the next
build number.  The version is in the `VERSION` file.

## Updating

Run the `install.sh` of a newer release (or, from source, `git pull` and `./build.sh`) and give it the
directory GlobalView is installed in.  It compares the versions and upgrades the install:
the programs, their native code, the helpers and launchers are replaced; your data is kept
(the GlobalView file system with the desktops and the printing volume, the File Service
volumes, the Clearinghouse, mail and print service data, the license, settings and logs).
Quit GlobalView and run `startgvx -cleanup` first: a running session or service blocks the upgrade.  The earlier programs stay in `root.old-<version>` and can be removed.

## Usage

```sh
startgvx            # start GlobalView
startgvx -cleanup   # Clean up behind a running (or crashed) session; stops the XNS services too
```

### Set up as a Services server

Log on with a local workstation account, open the Network Initialization Utility from the desktop menu and initialize the first Clearinghouse.  This takes about 20 minutes; when the sheet turns read-only, quit and start GlobalView again.

### Networking

gvx-port supports networking over both a local virtualized directory-backed network for networking between multiple GVX instances on the same device (`local`), or [NetHub](https://github.com/devhawala/dodo). Raw ethernet capture over Npcap is planned. 

The default backend is `local`.

Under your GlobalView installation directory (`~/GlobalView` by default), the file xnskernel.cfg is used to set networking configuration. You may use it to configure NetHub:

```
network_backend = nethub    ; or local
 
[NetHub]
host = localhost
port = 3333
```

TODO: Add raw ethernet capture, make it default, remove local

### Printing

You may either use the Local Printer (emulated LJ3, uses Interpress fonts, prints to a system printer dialog, **recommended**) or a UNIX Printer (uses PostScript fonts, worse quality)

## Documentation

See [docs/NOTES.md](docs/NOTES.md) for engineering notes about the translator
(`translator/`), the Solaris/PCR runtime, the XNS STREAMS host, the X proxy, printing, the
relocatable install (`GVX_ROOT` overlay, `tools/relocate.py`, virtual credentials) and the
macOS port.

## License

The port itself and the custom code in this repository is licensed under the MIT license, see [LICENSE](/LICENSE).

Xerox GlobalView for X Windows is proprietary software, © Xerox Corporation and XSoft. "Xerox", "XSoft" and "GlobalView" are trademarks of Xerox Corporation. This project is not affiliated with or endorsed by Xerox.

`tools/xkb` is keyboard description data from the X.Org xkeyboard-config project, distributed under its own permissive license; see [tools/xkb/COPYING](/tools/xkb/COPYING).