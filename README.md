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

* A GlobalView for X license.dat file, without it it will run in a 6-day grace period. After the grace period programs will no longer start.

## Installation

### Installing a prebuilt release

The [Releases](https://github.com/iblowmymind/gvx-port/releases) page has GlobalView
already translated for Linux x86-64 and macOS arm64 (Apple silicon).  No compiler is needed:

```sh
tar xzf GlobalView-<version>-<platform>.tar.gz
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
startgvx [-display host:n] [switches]   # start GlobalView
```

| Flag | What it does |
|---|---|
| (none) | Start GlobalView on `$DISPLAY` (macOS: XQuartz is started when `DISPLAY` is not set) |
| `-display host:n` | Use this X display instead of `$DISPLAY` |
| `-cleanup`, `-reset` | Clean up behind a running or crashed session. `-cleanup` also stops the XNS services, the File Service and `xnskernel`; run it before an upgrade |
| `-quit` | Terminate a suspended GlobalView |
| `-status` | Show the current GlobalView status |
| `-terminate` | Terminate GlobalView and write an `XWSCrashSummary` with full thread stacks |
| `-version` | Show the GlobalView version |
| `-help`, `-usage` | GlobalView's own summary of these flags and switches |
| `-fileservice` | Administration of the XNS File Service (Shared Document Services): Logon, Enable, Create Volume, Add File Drawer ... |
| `-services [server/service]` | The terminal Services Executive (Clearinghouse, Mail and Print Service); GlobalView has to be running |

`-fileservice` and `-services` are additions of gvx-port and need Shared Document Services; the others are GlobalView's.

Startup switches are single letters given together without a dash, for example `startgvx Nz`. They are case sensitive and all default to off:

| Switch | What it does |
|---|---|
| `c` | Do not run auto-run Common applications |
| `s` | Do not run auto-run Services applications |
| `w` | Do not run auto-run Workstation applications |
| `N` | Do not run any auto-run applications |
| `V` | Bring up the Workstation Administration option sheet before logon |
| `l` | Empty the Basic Icons folder during startup |
| `r` | Allow multiple instances of applications (development only) |
| `d` | Debugging log to the terminal instead of `pcr.log`; no crash summaries |
| `A` | Write full thread stacks in `XWSCrashSummary` |
| `z` | Turn off the confirmation for these switches |

### Set up as a Services server

Log on with a local workstation account, open the Network Initialization Utility from the desktop menu and initialize the first Clearinghouse.  This takes about 20 minutes; when the sheet turns read-only, quit and start GlobalView again.

(TODO: correct installation of SDS based on "Do not select more than one local printing option. Also, local printing cannot be co-resident with a different Shared Document Services printer option")

### Networking

`xnskernel` connects GlobalView's XNS stack to one of three networks, chosen in `xnskernel.cfg` under your GlobalView installation directory (`~/GlobalView` by default). The installer writes this file with the defaults and an upgrade keeps yours:

- `pcap` (the default): raw Ethernet on a host interface through libpcap (Npcap is the same interface). XNS frames (Ethernet type 0x0600) are captured from and sent on the interface, so GlobalView talks to real XNS machines and to other GVX instances on the same Ethernet.
- `nethub`: a [NetHub](https://github.com/devhawala/dodo) virtual Ethernet over TCP.
- `local`: a directory-backed network between GVX instances on the same machine.

```
network_backend = pcap      ; or nethub, or local

[XNSup]
domain = Home               ; the default Clearinghouse domain
organization = Xerox        ; and organization

[Pcap]
interface = en0             ; default: the first interface that is up and not loopback

[NetHub]
host = localhost
port = 3333
```

`GVX_XNS_DOMAIN` and `GVX_XNS_ORG` in the environment override the xnsup domain and organization for one launch. The `pcap` backend needs the right to capture on the interface: read/write access to `/dev/bpf*` on macOS (for example Wireshark's ChmodBPF), `CAP_NET_RAW` or root on Linux, and libpcap installed (it is part of macOS). GlobalView keeps its own station address, so the interface is opened promiscuous; this generally does not work on Wi-Fi. If the backend cannot start, `startgvx` stops with the error; there is no fallback to another backend. `GVX_STANDALONE=yes` runs without XNS networking.

### Printing

You may either use the Local Printer (emulated LJ3, uses Interpress fonts, prints to a system printer dialog) or a UNIX Printer (uses PostScript fonts, worse quality).

**The local printer is recommended.**

To set it up:
1. Download the GVX 2.1 ISO from BitSavers and mount it.
2. Copy the Local Printer device from Workstation > Local Devices to your desktop
3. Right click it and choose Printer File Directory, navigate to FNT. Click "Edit Directory".
4. On a "Window to UNIX File System", PROP'S and enter the path to the mounted ISO.
5. Open it and navigate to "InterpressPrinterFonts".
6. From the root of the folder and all the subfolders, copy all the files (except the YMTRANS.TBL's) into the FNT dir.
7. Click "Save Directory" and wait for "Font processing completed." on the Printing System Administration window.
8. You may now print documents to the emulated LJ3, they will be saved to the desktop as PDFs and the system printer dialog will open! You may also customize the paper size from Printer Media tab of Printing System Administration.

WIP: figure out color printing option for an Interpress Local Printer

### Keyboard

The default keyboard mapping is for a US English keyboard.

| PC key | GlobalView key |
|---|---|
| F1 | CENTER |
| F2 | BOLD |
| F3 | ITALIC |
| F4 | CASE |
| F5 | STRIKEOUT |
| F6 | UNDERLINE |
| F7 | SUPER/SUB |
| F8 | LARGER/SMALLER |
| F9 | MARGINS |
| F10 | FONT |
| F11 | OPEN |
| F12 | PROPS |
| Print Screen (Linux) / Right Cmd (Mac) | UNDO |
| Esc | STOP |
| Insert | AGAIN |
| Home | SAME |
| Page Up | COPY |
| Delete | DELETE |
| End | FIND |
| Page Down | MOVE |
| Right Ctrl | DEF/EXP |
| Left&Right Alt | KEYBOARD |
| Left | CURSOR LEFT |
| Up | CURSOR UP |
| Down | CURSOR DOWN |
| Right | CURSOR RIGHT |
| Keypad Enter | SKIP/NEXT |
| Pause | ESC (for VT) |

## Documentation

See [docs/NOTES.md](docs/NOTES.md) for engineering notes about the translator
(`translator/`), the Solaris/PCR runtime, the XNS STREAMS host, the X proxy, printing, the
relocatable install (`GVX_ROOT` overlay, `tools/relocate.py`, virtual credentials) and the
macOS port.

## License

The port itself and the custom code in this repository is licensed under the MIT license, see [LICENSE](/LICENSE).

Xerox GlobalView for X Windows is proprietary software, © Xerox Corporation and XSoft. "Xerox", "XSoft" and "GlobalView" are trademarks of Xerox Corporation. This project is not affiliated with or endorsed by Xerox.

`tools/xkb` is keyboard description data from the X.Org xkeyboard-config project, distributed under its own permissive license; see [tools/xkb/COPYING](/tools/xkb/COPYING).