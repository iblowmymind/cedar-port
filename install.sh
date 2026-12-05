#!/bin/sh
# install.sh - build Xerox GlobalView for X (2.1 + 2.3.3) natively for this computer from the
# original CD-ROMs and install it for the current user.
#
#   git clone ... gvx-port && cd gvx-port && ./install.sh
#
# Linux (x86-64, arm64) and macOS (Apple silicon, Intel; with XQuartz).  No root needed:
# the install is self-contained in PREFIX (default ~/GlobalView) and only one command is
# put on your PATH: startgvx.
#
# What it does:
#   1. fetches the GlobalView 2.1, 2.3.2 and 2.3.3 CD images from bitsavers (or uses the
#      ISO files / mounted or extracted CDs you name) and extracts them
#   2. re-enacts the Xerox installer (XIST) for GlobalView 2.1 and the 2.3.3 upgrade with
#      every application, optionally with Shared Document Services (tools/mockinstall.py)
#   3. translates every SPARC/Solaris program and loadable application module of the install
#      into native code (translator/, tools/port.py, tools/modport.py)
#   4. activates the install (tools/activate.sh: relocatable mode) and installs startgvx
#
# Options (anything not given is asked for; --yes takes the defaults):
#   --prefix DIR          install location (default ~/GlobalView)
#   --bin DIR             where the startgvx command goes (default ~/.local/bin)
#   --cd21 ISO|DIR        GlobalView 2.1 CD (default: download from bitsavers)
#   --cd232 ISO|DIR       GlobalView 2.3.2 CD (fills files missing from the 2.3.3 image)
#   --cd233 ISO|DIR       GlobalView 2.3.3 CD
#   --license FILE        your GlobalView license file (license.dat)
#   --no-license          build without one (install it later: ./install.sh --license FILE,
#                         which only installs the license when the rest is done)
#   --no-modules          do not translate the application modules ahead of time (each is
#                         translated the first time GlobalView loads it)
#   --sds yes|no          install Shared Document Services (Clearinghouse, mail, print and
#                         file services for the XNS network)   [default yes]
#   --standalone yes|no   standalone workstation: no XNS network                [default no]
#   --jobs N              parallel compile jobs
#   --yes                 do not ask; use the defaults for anything not given
# Each stage is skipped when it has completed before; --force redoes them all.
set -e
REPO=$(cd "$(dirname "$0")" && pwd)
PREFIX=; BIN=; CD21=; CD232=; CD233=; LICENSE=; SDS=; STANDALONE=; YES=; FORCE=; JOBS=; NOLIC=; NOMOD=
while [ $# -gt 0 ]; do
    case "$1" in
    --prefix) PREFIX=$2; shift ;;
    --bin) BIN=$2; shift ;;
    --cd21) CD21=$2; shift ;;
    --cd232) CD232=$2; shift ;;
    --cd233) CD233=$2; shift ;;
    --license) LICENSE=$2; shift ;;
    --no-license) NOLIC=1 ;;
    --no-modules) NOMOD=1 ;;
    --sds) SDS=$2; shift ;;
    --standalone) STANDALONE=$2; shift ;;
    --jobs) JOBS=$2; shift ;;
    --yes|-y) YES=1 ;;
    --force) FORCE=1 ;;
    -h|--help) sed -n '2,/^set -e/p' "$0" | sed 's/^# \{0,1\}//; /^set -e/d'; exit 0 ;;
    *) echo "install.sh: unknown option $1 (see --help)" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
die() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }
# ask VAR "question" default
ask() {
    eval "cur=\${$1}"
    [ -n "$cur" ] && return
    if [ -n "$YES" ] || ! [ -t 0 ]; then eval "$1=\$3"; return; fi
    printf '%s [%s]: ' "$2" "$3"
    read ans </dev/tty || ans=
    eval "$1=\${ans:-\$3}"
}
yesno() { case "$1" in [Yy]*|1|true|on) echo yes ;; *) echo no ;; esac; }

OS=$(uname -s); ARCH=$(uname -m)
echo "GlobalView for X - native build for $OS $ARCH"

# ------------------------------------------------------------------ choices
ask PREFIX "Install GlobalView in" "$HOME/GlobalView"
ask BIN "Put the startgvx command in" "$HOME/.local/bin"
ask SDS "Install Shared Document Services (Clearinghouse, mail, print, file services)? (yes/no)" yes
ask STANDALONE "Standalone workstation without an XNS network? (yes/no)" no
SDS=$(yesno "$SDS"); STANDALONE=$(yesno "$STANDALONE")
[ -n "$NOLIC" ] || ask LICENSE "GlobalView license file (license.dat)" ""
[ -n "$NOLIC" ] || [ -n "$LICENSE" ] || die "a GlobalView license file is required (--license FILE; --no-license to build without one)"
mkdir -p "$PREFIX" "$BIN"
PREFIX=$(cd "$PREFIX" && pwd)
ROOT=$PREFIX/root; MEDIA=$PREFIX/media; BUILD=$PREFIX/build
mkdir -p "$MEDIA" "$BUILD"
if [ -z "$LICENSE" ]; then   # an empty placeholder: GlobalView will not start until one is installed
    LICENSE=$BUILD/no-license.dat; : > "$LICENSE"
else
    [ -f "$LICENSE" ] || die "no license file $LICENSE"
    LICENSE=$(cd "$(dirname "$LICENSE")" && pwd)/$(basename "$LICENSE")
fi
[ -n "$JOBS" ] || JOBS=$( (nproc || sysctl -n hw.ncpu) 2>/dev/null || echo 2)
stage_done() { [ -z "$FORCE" ] && [ -f "$PREFIX/.done-$1" ]; }
mark() { touch "$PREFIX/.done-$1"; }

# ------------------------------------------------------------------ prerequisites
say "Checking prerequisites"
miss=
for c in python3 curl gunzip csh xdpyinfo xprop xmodmap xset xrdb xhost; do
    command -v $c >/dev/null 2>&1 || miss="$miss $c"
done
CC=${CC:-$(command -v clang || command -v cc || true)}
[ -n "$CC" ] || miss="$miss clang"
EXTRACT=
if command -v bsdtar >/dev/null 2>&1; then EXTRACT=bsdtar
elif command -v 7z >/dev/null 2>&1; then EXTRACT=7z
else miss="$miss bsdtar"; fi
if [ -n "$miss" ]; then
    echo "missing:$miss"
    if [ "$OS" = Darwin ]; then
        echo "Install the Xcode command line tools (xcode-select --install), XQuartz (https://www.xquartz.org)"
        echo "and Python 3; bsdtar, curl and csh come with macOS."
    else
        echo "Debian/Ubuntu: sudo apt install clang python3 curl csh libarchive-tools x11-utils x11-xserver-utils xfonts-75dpi xfonts-100dpi libx11-dev libxau-dev"
        echo "Fedora:        sudo dnf install clang python3 curl tcsh bsdtar xorg-x11-utils xorg-x11-server-utils libX11-devel libXau-devel"
    fi
    die "install the missing programs and run install.sh again"
fi
# the X11 development files (Xlib for the runtime, libXau for x8proxy)
XF="$(python3 "$REPO/tools/hostcc.py" x11) $(python3 "$REPO/tools/hostcc.py" xau)"
printf '#include <X11/Xlib.h>\n#include <X11/Xauth.h>\nint main(void){return XOpenDisplay(0)==0 && XauFileName()==0;}\n' > "$BUILD/x11test.c"
if ! $CC -o "$BUILD/x11test" "$BUILD/x11test.c" $XF > "$BUILD/x11test.log" 2>&1; then
    cat "$BUILD/x11test.log" >&2
    die "cannot build against X11 (Xlib, libXau development files; on macOS install XQuartz)"
fi
export CC

# ------------------------------------------------------------------ the CDs
BITSAVERS="https://bitsavers.trailing-edge.com https://bitsavers.org http://www.bitsavers.org"
fetch() {   # name file -> $MEDIA/file
    [ -s "$MEDIA/$2" ] && return
    for m in $BITSAVERS; do
        echo "fetching $1 CD from $m"
        curl -fL --retry 3 -o "$MEDIA/$2.part" "$m/bits/Xerox/XSoft/GVX/$2" && mv "$MEDIA/$2.part" "$MEDIA/$2" && return
    done
    die "could not download $2 from bitsavers; download it yourself and pass the ISO with --cd..."
}
media() {   # var name bitsavers-file dir -> sets var to the extracted CD directory
    eval "src=\${$1}"
    dir=$MEDIA/$4
    if [ -n "$src" ] && [ -d "$src" ]; then eval "$1=\$(cd \"\$src\" && pwd)"; return; fi
    if [ -f "$dir/.extracted" ] && [ -z "$FORCE" ]; then eval "$1=\$dir"; return; fi
    if [ -z "$src" ]; then fetch "$2" "$3"; src=$MEDIA/$3; fi
    iso=$src
    case "$src" in *.gz)
        iso=$MEDIA/$4.iso
        [ -s "$iso" ] || { echo "decompressing $(basename "$src")"; gunzip -c "$src" > "$iso.part" && mv "$iso.part" "$iso"; } ;;
    esac
    echo "extracting $(basename "$iso")"
    rm -rf "$dir"; mkdir -p "$dir"
    # (the 2.3.3 image on bitsavers is truncated: extract what is there)
    if [ $EXTRACT = bsdtar ]; then bsdtar -xf "$iso" -C "$dir" 2>/dev/null || true
    else 7z x -y -o"$dir" "$iso" >/dev/null 2>&1 || true; fi
    chmod -R u+w "$dir"
    touch "$dir/.extracted"
    eval "$1=\$dir"
}
say "GlobalView CDs"
media CD21 "GlobalView 2.1" 600E68551_GVX_Ver_2.1_SDS_Ver_14.0.iso.gz cd21
media CD232 "GlobalView 2.3.2" GVX_2.3.2_19980721.iso.gz cd232
media CD233 "GlobalView 2.3.3" GVX_2.3.3_19990422.iso.gz cd233
[ -d "$CD21/installdir.Solaris" ] || die "$CD21 is not the GlobalView 2.1 CD (no installdir.Solaris)"
[ -d "$CD233/English/installdir.Solaris" ] || die "$CD233 is not the GlobalView 2.3.3 CD"

# ------------------------------------------------------------------ install (XIST)
if ! stage_done install; then
    say "Installing GlobalView 2.1 and the 2.3.3 upgrade (XIST)"
    mkdir -p "$BUILD/tools"
    python3 "$REPO/translator/build.py" "$CD21/installdir.Solaris/XIST/test.o" "$BUILD/tools/test.o" \
        --work "$BUILD/tools/test.o.build" --jobs "$JOBS"
    rm -rf "$ROOT"
    opts=
    [ $SDS = no ] && opts="$opts --no-sds"
    [ $STANDALONE = yes ] && opts="$opts --standalone"
    c232=; [ -d "$CD232/English/installdir.Solaris" ] && c232="--cd232 $CD232/English/installdir.Solaris"
    python3 "$REPO/tools/mockinstall.py" --root "$ROOT" --cd21 "$CD21/installdir.Solaris" \
        --cd233 "$CD233/English/installdir.Solaris" $c232 --license "$LICENSE" \
        --sparc-tools "$BUILD/tools" $opts > "$BUILD/mockinstall.out"
    chmod -R u+w "$ROOT"
    ln -sfn "$CD21" "$ROOT/cdrom"    # the 2.1 CD, for the Window to UNIX File System
    mark install
    rm -f "$PREFIX/.done-port" "$PREFIX/.done-modules" "$PREFIX/.done-activate"
fi

# ------------------------------------------------------------------ native code
if ! stage_done port; then
    say "Translating the SPARC programs into native code (this takes a while)"
    python3 "$REPO/tools/port.py" --root "$ROOT" --build "$BUILD/port" | grep -v '^   installed' || true
    python3 "$REPO/tools/build_xnskernel.py" --root "$ROOT"
    mark port
fi
if [ -z "$NOMOD" ] && ! stage_done modules; then
    say "Translating the application modules (the longest step)"
    dirs="$ROOT/opt/XSoft/GVX/system/ns"; [ -d "$ROOT/opt/XSoft/GVX/newAppls" ] && dirs="$dirs $ROOT/opt/XSoft/GVX/newAppls"
    python3 "$REPO/tools/modport.py" scan --cache "$ROOT/opt/XSoft/GVX/native" $dirs | tail -3
    python3 "$REPO/tools/prebuild_ns.py" "$ROOT" --jobs "$JOBS" | grep -v '^   ' || true
    mark modules
fi

# ------------------------------------------------------------------ activation
say "Activating the install"
GVX_INSTALL_MODE=relocatable GVX_STANDALONE=$STANDALONE sh "$REPO/tools/activate.sh" "$ROOT"
mark activate

# ------------------------------------------------------------------ the license
# (the installer copied it; installed again here so that ./install.sh --license FILE on a
# finished install just installs a license)
if [ -s "$LICENSE" ]; then
    mkdir -p "$ROOT/opt/XSoft/License"
    cp "$LICENSE" "$ROOT/opt/XSoft/License/license.dat" && chmod 644 "$ROOT/opt/XSoft/License/license.dat"
    echo "license installed: $ROOT/opt/XSoft/License/license.dat"
else
    echo "no license installed: GlobalView will not start until you run ./install.sh --license FILE"
fi

# ------------------------------------------------------------------ the startgvx command
cat > "$BIN/startgvx" <<EOF
#!/bin/sh
# startgvx - start Xerox GlobalView for X (installed in $PREFIX by gvx-port install.sh)
#   startgvx -cleanup     clear what a crashed GlobalView left behind
# Environment: GVX_STANDALONE=yes|no, GVX_XNS_DOMAIN, GVX_XNS_ORG, GVX_DISPLAY_MODE
# (proxy|xephyr|no), GVX_PRINT_ACTION (dialog|save|none), GVX_VPS.
exec "$ROOT/opt/XSoft/GVX/native/gvx-launch" "\$@"
EOF
chmod 755 "$BIN/startgvx"
say "Done"
echo "GlobalView is installed in $PREFIX (the build files in $BUILD can be removed)."
case ":$PATH:" in
*":$BIN:"*) echo "Start it with: startgvx" ;;
*)  rc=$HOME/.profile; [ "$OS" = Darwin ] && rc=$HOME/.zprofile
    line="export PATH=\"$BIN:\$PATH\""
    a=yes; [ -t 0 ] && [ -z "$YES" ] && { printf 'Add %s to PATH in %s? [yes]: ' "$BIN" "$rc"; read a </dev/tty || a=; a=${a:-yes}; }
    if [ "$(yesno "$a")" = yes ]; then
        grep -qF "$line" "$rc" 2>/dev/null || echo "$line" >> "$rc"
        echo "Added $BIN to PATH in $rc (open a new terminal), then start it with: startgvx"
    else
        echo "Start it with: $BIN/startgvx"
    fi ;;
esac
echo "Log on as the administrator you set up during the first start (see docs/NOTES.md)."
