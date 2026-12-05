#!/bin/sh
# setup.sh - install a prebuilt release of Xerox GlobalView for X (gvx-port) for the current
# user.  The release holds GlobalView 2.1 + 2.3.3 already installed and translated into
# native code for this kind of computer; setup.sh only puts it in place:
#
#   unzip GlobalView-<version>-<platform>.zip && cd GlobalView-<version>-<platform> && ./setup.sh
#
# No compiler and no root needed; nothing outside the install directory is changed apart
# from the startgvx command (and, if you agree, a PATH line in your shell profile).
#
# Options (anything not given is asked for; --yes takes the defaults):
#   --prefix DIR          install location (default ~/GlobalView)
#   --bin DIR             where the startgvx command goes (default ~/.local/bin)
#   --license FILE        your GlobalView license file (license.dat)
#   --no-license          install without one (add it later: ./setup.sh --license FILE)
#   --sds yes|no          Shared Document Services (Clearinghouse, mail, print and file
#                         services for the XNS network)                         [default yes]
#   --standalone yes|no   standalone workstation: no XNS network                [default no]
#   --yes                 do not ask; use the defaults for anything not given
# Running it again on a finished install with --license FILE only installs the license.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
PREFIX=; BIN=; LICENSE=; SDS=; STANDALONE=; YES=; NOLIC=
while [ $# -gt 0 ]; do
    case "$1" in
    --prefix) PREFIX=$2; shift ;;
    --bin) BIN=$2; shift ;;
    --license) LICENSE=$2; shift ;;
    --no-license) NOLIC=1 ;;
    --sds) SDS=$2; shift ;;
    --standalone) STANDALONE=$2; shift ;;
    --yes|-y) YES=1 ;;
    -h|--help) sed -n '2,/^set -e/p' "$0" | sed 's/^# \{0,1\}//; /^set -e/d'; exit 0 ;;
    *) echo "setup.sh: unknown option $1 (see --help)" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
die() { printf 'setup.sh: %s\n' "$*" >&2; exit 1; }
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
. "$HERE/release.info"            # RELEASE_OS RELEASE_ARCH RELEASE_VERSION
echo "GlobalView for X $RELEASE_VERSION - prebuilt for $RELEASE_OS $RELEASE_ARCH"
case "$ARCH" in aarch64) A=arm64 ;; amd64) A=x86_64 ;; *) A=$ARCH ;; esac
[ "$OS" = "$RELEASE_OS" ] && [ "$A" = "$RELEASE_ARCH" ] ||
    die "this release is for $RELEASE_OS $RELEASE_ARCH, not $OS $ARCH (build from source with install.sh)"

ask PREFIX "Install GlobalView in" "$HOME/GlobalView"
mkdir -p "$PREFIX"; PREFIX=$(cd "$PREFIX" && pwd)
ROOT=$PREFIX/root; REPO=$PREFIX/gvx-port
HOW="./setup.sh --license FILE"
. "$HERE/gvx-port/tools/finish-install.sh"

if [ -f "$PREFIX/.setup-done" ] && [ -n "$LICENSE" ]; then
    # a finished install: only the license
    [ -f "$LICENSE" ] || die "no license file $LICENSE"
    finish_license
    exit 0
fi

ask BIN "Put the startgvx command in" "$HOME/.local/bin"
ask SDS "Install Shared Document Services (Clearinghouse, mail, print, file services)? (yes/no)" yes
ask STANDALONE "Standalone workstation without an XNS network? (yes/no)" no
SDS=$(yesno "$SDS"); STANDALONE=$(yesno "$STANDALONE")
[ -n "$NOLIC" ] || ask LICENSE "GlobalView license file (license.dat)" ""
[ -n "$NOLIC" ] || [ -n "$LICENSE" ] || die "a GlobalView license file is required (--license FILE; --no-license to install without one)"
if [ -n "$LICENSE" ]; then
    [ -f "$LICENSE" ] || die "no license file $LICENSE"
    LICENSE=$(cd "$(dirname "$LICENSE")" && pwd)/$(basename "$LICENSE")
fi
mkdir -p "$BIN"

# ------------------------------------------------------------------ prerequisites
say "Checking prerequisites"
miss=
for c in python3 csh xdpyinfo xprop xmodmap xset xrdb xhost; do
    command -v $c >/dev/null 2>&1 || miss="$miss $c"
done
if [ -n "$miss" ]; then
    echo "missing:$miss"
    if [ "$OS" = Darwin ]; then
        echo "Install XQuartz (https://www.xquartz.org) and Python 3 (xcode-select --install)."
    else
        echo "Debian/Ubuntu: sudo apt install python3 csh x11-utils x11-xserver-utils xfonts-75dpi xfonts-100dpi"
        echo "Fedora:        sudo dnf install python3 tcsh xorg-x11-utils xorg-x11-server-utils xorg-x11-fonts-75dpi xorg-x11-fonts-100dpi"
    fi
    die "install the missing programs and run setup.sh again"
fi

# ------------------------------------------------------------------ files
say "Installing in $PREFIX"
if [ "$HERE" != "$PREFIX" ]; then
    [ -e "$ROOT" ] && { [ -f "$PREFIX/.setup-done" ] || [ -f "$ROOT/.relocated-root" ]; } && {
        echo "replacing the earlier install in $ROOT (your GlobalView desktop data is in it:"
        echo "it is kept as $ROOT.old)"
        rm -rf "$ROOT.old"; mv "$ROOT" "$ROOT.old"; }
    rm -rf "$REPO"
    # tar keeps the links and modes (cp -a is not the same everywhere)
    (cd "$HERE" && tar cf - root gvx-port) | (cd "$PREFIX" && tar xpf -)
    cp "$HERE/release.info" "$PREFIX/"
fi
if [ $SDS = no ]; then
    echo "without Shared Document Services"
    python3 "$REPO/tools/variant.py" apply "$ROOT" "$HERE/variants/nosds.tar"
fi
# An update keeps the GlobalView file system (the NS volume: desktops, documents, the
# installed applications); the next start installs this release's newAppls into it,
# replacing applications of the same name.  GVX_FRESH=yes starts from an empty one.
if [ -d "$ROOT.old/opt/XSoft/GVX/system/ns" ] && [ ! -e "$ROOT/opt/XSoft/GVX/system/ns" ] && [ "${GVX_FRESH:-no}" != yes ]; then
    mv "$ROOT.old/opt/XSoft/GVX/system/ns" "$ROOT/opt/XSoft/GVX/system/ns"
    echo "kept the GlobalView file system (NS volume) of the earlier install"
fi
chmod -R u+w "$ROOT"

# ------------------------------------------------------------------ activation
say "Activating the install"
GVX_INSTALL_MODE=relocatable GVX_STANDALONE=$STANDALONE sh "$REPO/tools/activate.sh" "$ROOT"

finish_license
finish_startgvx
touch "$PREFIX/.setup-done"
echo "GlobalView is installed in $PREFIX; the unpacked release ($HERE) can be removed."
echo "See README.md for the first start."
