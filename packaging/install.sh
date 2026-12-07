#!/bin/sh
# install.sh - install Xerox GlobalView for X (gvx-port) for the current user from a
# distribution: a prebuilt release, or the build/ directory that build.sh makes.  The
# distribution holds GlobalView 2.1 + 2.3.3 already installed and translated into native
# code for this kind of computer; install.sh puts it in place, or upgrades the install
# that is already there:
#
#   tar xzf GlobalView-<version>-<platform>.tar.gz && cd GlobalView-<version>-<platform> && ./install.sh
#   (from source: ./build.sh, which copies this file to build/install.sh and ends by running it)
#
# No compiler and no root needed; nothing outside the install directory is changed apart
# from the startgvx command (and, if you agree, a PATH line in your shell profile).
#
# A new install asks whether to install Shared Document Services, whether this is a
# standalone workstation, and for your license file.
#
# When GlobalView is already installed in the directory, the versions are compared:
#   - this distribution is newer: an upgrade.  The programs, their native code, the
#     helpers, launchers and the native code cache of the applications become this
#     release's.  Everything else is kept: the GlobalView file system (system volume,
#     Loader, desktops, the printing volume), the File Service volumes, the Clearinghouse,
#     mail and print service data, the license, the XNS host number, settings, logs and
#     any file that is not part of a release (tools/upgrade.py has the list).  The choices
#     of the first install (SDS, standalone, where startgvx is) are kept unless given
#     again.  The earlier programs are left in root.old-<version>, which can be removed.
#   - the same version: nothing to do (with --license FILE: the license is installed)
#   - older: refused
#   --force installs this distribution over the existing install whatever the versions.
#
# Options (anything not given is asked for; --yes takes the defaults):
#   --prefix DIR          install location (default ~/GlobalView)
#   --bin DIR             where the startgvx command goes (default ~/.local/bin)
#   --license FILE        your GlobalView license file (license.dat)
#   --no-license          install without one (add it later: ./install.sh --license FILE)
#   --sds yes|no          Shared Document Services (Clearinghouse, mail, print and file
#                         services for the XNS network)                          [default no]
#   --standalone yes|no   standalone workstation: no XNS network                [default no]
#   --force               install over the existing install whatever its version
#   --yes                 do not ask; use the defaults for anything not given
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
PREFIX=; BIN=; LICENSE=; SDS=; STANDALONE=; YES=; NOLIC=; FORCE=
while [ $# -gt 0 ]; do
    case "$1" in
    --prefix) PREFIX=$2; shift ;;
    --bin) BIN=$2; shift ;;
    --license) LICENSE=$2; shift ;;
    --no-license) NOLIC=1 ;;
    --sds) SDS=$2; shift ;;
    --standalone) STANDALONE=$2; shift ;;
    --force) FORCE=1 ;;
    --yes|-y) YES=1 ;;
    -h|--help) sed -n '2,/^set -e/p' "$0" | sed 's/^# \{0,1\}//; /^set -e/d'; exit 0 ;;
    *) echo "install.sh: unknown option $1 (see --help)" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
die() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }
ask() {
    eval "cur=\${$1}"
    [ -n "$cur" ] && return
    if [ -n "$YES" ] || ! [ -t 0 ]; then eval "$1=\$3"; return; fi
    printf '%s [%s]: ' "$2" "$3"
    read ans </dev/tty || ans=
    eval "$1=\${ans:-\$3}"
}
yesno() { case "$1" in [Yy]*|1|true|on) echo yes ;; *) echo no ;; esac; }
# info FILE KEY: a value of a release.info / install.conf file
info() { [ -f "$1" ] && sed -n "s/^$2=//p" "$1" | head -1; }
# newer A B: version A (dotted numbers) is newer than B
newer() {
    [ "$1" != "$2" ] && [ "$(printf '%s\n%s\n' "$1" "$2" | sort -t. -k1,1n -k2,2n -k3,3n -k4,4n | tail -1)" = "$1" ]
}

OS=$(uname -s); ARCH=$(uname -m)
[ -f "$HERE/release.info" ] && [ -d "$HERE/root" ] ||
    die "this script installs the distribution it is part of, and there is none in $HERE.
Extract a release and run its install.sh, or build one from source with ./build.sh"
NEW_VERSION=$(info "$HERE/release.info" RELEASE_VERSION); NEW_BUILD=$(info "$HERE/release.info" RELEASE_BUILD)
RELEASE_OS=$(info "$HERE/release.info" RELEASE_OS); RELEASE_ARCH=$(info "$HERE/release.info" RELEASE_ARCH)
NEW=$NEW_VERSION.${NEW_BUILD:-0}
echo "GlobalView for X $NEW_VERSION (build ${NEW_BUILD:-0}) for $RELEASE_OS $RELEASE_ARCH"
case "$ARCH" in aarch64) A=arm64 ;; amd64) A=x86_64 ;; *) A=$ARCH ;; esac
[ "$OS" = "$RELEASE_OS" ] && [ "$A" = "$RELEASE_ARCH" ] ||
    die "this distribution is for $RELEASE_OS $RELEASE_ARCH, not $OS $ARCH (build from source with build.sh)"

ask PREFIX "Install GlobalView in" "$HOME/GlobalView"
mkdir -p "$PREFIX"; PREFIX=$(cd "$PREFIX" && pwd)
[ "$HERE" != "$PREFIX" ] || die "the install location is the distribution itself; choose another directory"
ROOT=$PREFIX/root; REPO=$PREFIX/gvx-port
HOW="./install.sh --license FILE"
. "$HERE/gvx-port/tools/finish-install.sh"
if [ -n "$LICENSE" ]; then
    [ -f "$LICENSE" ] || die "no license file $LICENSE"
    LICENSE=$(cd "$(dirname "$LICENSE")" && pwd)/$(basename "$LICENSE")
fi

# ------------------------------------------------------------------ what is there
# an existing install: one made by this script (release.info), by its predecessors
# (setup.sh: .setup-done; the earlier install.sh: .done-install) or any activated root
MODE=fresh
if [ -d "$ROOT/opt/XSoft" ] && { [ -f "$PREFIX/release.info" ] || [ -f "$PREFIX/.setup-done" ] ||
     [ -f "$PREFIX/.done-install" ] || [ -f "$ROOT/.relocated-root" ]; }; then
    OLD_VERSION=$(info "$PREFIX/release.info" RELEASE_VERSION); OLD_BUILD=$(info "$PREFIX/release.info" RELEASE_BUILD)
    case "$OLD_VERSION" in ""|*[!0-9.]*) OLD_VERSION=0 ;; esac   # (before versions, or a dated release name)
    OLD=$OLD_VERSION.${OLD_BUILD:-0}
    OLDNAME="version $OLD_VERSION build ${OLD_BUILD:-0}"; [ "$OLD" = 0.0 ] && OLDNAME="an earlier, unnumbered version"
    echo "GlobalView is installed in $PREFIX: $OLDNAME"
    if [ -n "$FORCE" ] || newer "$NEW" "$OLD"; then MODE=upgrade
    elif [ "$NEW" = "$OLD" ]; then
        if [ -n "$LICENSE" ]; then finish_license; exit 0; fi
        echo "It is this version: nothing to do.  (--license FILE installs a license; --force installs again.)"
        exit 0
    else
        die "the installed version is newer than this one ($NEW_VERSION build ${NEW_BUILD:-0}); nothing was changed (--force to install it anyway)"
    fi
elif [ -e "$ROOT" ]; then
    die "$ROOT exists but is not a GlobalView install of gvx-port; choose another directory or move it away"
fi

if [ $MODE = upgrade ]; then
    # the choices of the first install, unless given again
    C=$PREFIX/install.conf
    [ -n "$BIN" ] || BIN=$(info "$C" BIN)
    [ -n "$SDS" ] || SDS=$(info "$C" SDS)
    [ -n "$STANDALONE" ] || STANDALONE=$(info "$C" STANDALONE)
    # (installs made before install.conf: SDS is there or not; standalone is in gvx-env.sh)
    [ -n "$SDS" ] || { [ -d "$ROOT/opt/XSoft/SDS" ] && SDS=yes || SDS=no; }
    [ -n "$STANDALONE" ] || STANDALONE=$(sed -n 's/^: ${GVX_STANDALONE:=\([a-z]*\)}.*/\1/p' "$ROOT/opt/XSoft/GVX/native/gvx-env.sh" 2>/dev/null | head -1)
    [ -n "$BIN" ] || { p=$(command -v startgvx 2>/dev/null || true); [ -n "$p" ] && grep -qF "$ROOT/" "$p" 2>/dev/null && BIN=$(dirname "$p"); }
    ask BIN "Put the startgvx command in" "$HOME/.local/bin"
    SDS=$(yesno "$SDS"); STANDALONE=$(yesno "${STANDALONE:-no}")
    # Neither GlobalView nor a service of this install (xnskernel and the XNS daemons, the
    # File Service: they stay up between sessions and may be serving others) may be
    # running: their files are about to be moved.  Nothing is stopped here.
    if pgrep -f "$ROOT/(opt|scsx|usr)/" >/dev/null 2>&1; then
        pgrep -fl "$ROOT/(opt|scsx|usr)/" | cut -c1-120 | head -8
        echo "To stop them: log off and quit GlobalView, then startgvx -cleanup (it stops what is left of the"
        echo "session, the File Service and the XNS services; the next startgvx starts them again)."
        die "GlobalView or its services are running from $ROOT; nothing was changed"
    fi
else
    ask BIN "Put the startgvx command in" "$HOME/.local/bin"
    ask SDS "Install Shared Document Services (Clearinghouse, mail, print, file services)? (yes/no)" no
    ask STANDALONE "Standalone workstation without an XNS network? (yes/no)" no
    SDS=$(yesno "$SDS"); STANDALONE=$(yesno "$STANDALONE")
    [ -n "$NOLIC" ] || ask LICENSE "GlobalView license file (license.dat)" ""
    [ -n "$NOLIC" ] || [ -n "$LICENSE" ] || die "a GlobalView license file is required (--license FILE; --no-license to install without one)"
    if [ -n "$LICENSE" ]; then
        [ -f "$LICENSE" ] || die "no license file $LICENSE"
        LICENSE=$(cd "$(dirname "$LICENSE")" && pwd)/$(basename "$LICENSE")
    fi
fi
mkdir -p "$BIN"; BIN=$(cd "$BIN" && pwd)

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
    die "install the missing programs and run install.sh again"
fi

# ------------------------------------------------------------------ files
# The new root is put together next to the installed one (root.new) and takes its place
# only when it is complete; until then the install is untouched.
if [ $MODE = upgrade ]; then say "Upgrading GlobalView in $PREFIX ($OLDNAME -> version $NEW_VERSION build ${NEW_BUILD:-0})"
else say "Installing in $PREFIX"; fi
NEWROOT=$PREFIX/root.new
rm -rf "$NEWROOT"; mkdir "$NEWROOT"
# tar keeps the links and modes (cp -a is not the same everywhere)
(cd "$HERE/root" && tar cf - .) | (cd "$NEWROOT" && tar xpf -)
chmod -R u+w "$NEWROOT"
if [ $SDS = no ]; then
    echo "without Shared Document Services"
    python3 "$HERE/gvx-port/tools/variant.py" apply "$NEWROOT" "$HERE/variants/nosds.tar"
fi
if [ $MODE = upgrade ]; then
    # the native code cache holds what GlobalView translated itself: usable by this release
    # when its translator and runtime are the ones the cache was made with
    KEEPNATIVE=
    abi=$(info "$PREFIX/release.info" RELEASE_ABI)
    [ -n "$abi" ] && [ "$abi" = "$(info "$HERE/release.info" RELEASE_ABI)" ] && KEEPNATIVE=--keep-native
    python3 "$HERE/gvx-port/tools/upgrade.py" "$ROOT" "$NEWROOT" $KEEPNATIVE ||
        { rm -rf "$NEWROOT"; die "the upgrade failed; the install in $PREFIX is unchanged"; }
    # the earlier programs (no user data is left in them)
    BACKUP=$PREFIX/root.old-$OLD
    [ -e "$BACKUP" ] && BACKUP=$BACKUP-$(date +%Y%m%d%H%M%S)
    mv "$ROOT" "$BACKUP"
    mv "$NEWROOT" "$ROOT"
    echo "the earlier version's programs are in $BACKUP (it can be removed)"
    rm -f "$PREFIX/.setup-done" "$PREFIX"/.done-*   # (markers of the earlier installers)
else
    mv "$NEWROOT" "$ROOT"
fi
rm -rf "$REPO"
(cd "$HERE" && tar cf - gvx-port) | (cd "$PREFIX" && tar xpf -)

# ------------------------------------------------------------------ activation
say "Activating the install"
GVX_INSTALL_MODE=relocatable GVX_STANDALONE=$STANDALONE sh "$REPO/tools/activate.sh" "$ROOT"

# the network configuration of xnskernel, with the defaults (an upgrade keeps the user's)
[ -e "$PREFIX/xnskernel.cfg" ] || cat > "$PREFIX/xnskernel.cfg" <<'EOF'
; xnskernel.cfg - the network GlobalView's XNS stack is attached to
;
; network_backend:
;   pcap     raw Ethernet on a host interface through libpcap (the default)
;   nethub   a NetHub virtual Ethernet over TCP (github.com/devhawala/dodo)
;   local    a network between the GlobalView instances on this machine only
network_backend = pcap

[XNSup]
; the default Clearinghouse domain and organization
; (GVX_XNS_DOMAIN/GVX_XNS_ORG in the environment override them)
domain = Home
organization = Xerox

[Pcap]
; the interface to attach to; empty: the first one that is up and not loopback
interface =

[NetHub]
host = localhost
port = 3333
EOF

finish_license
finish_startgvx
# what is installed: the version, and the choices (for the next upgrade)
cp "$HERE/release.info" "$PREFIX/release.info"
printf 'SDS=%s\nSTANDALONE=%s\nBIN=%s\n' "$SDS" "$STANDALONE" "$BIN" > "$PREFIX/install.conf"
if [ $MODE = upgrade ]; then
    echo "GlobalView in $PREFIX is now version $NEW_VERSION build ${NEW_BUILD:-0}."
else
    echo "GlobalView $NEW_VERSION build ${NEW_BUILD:-0} is installed in $PREFIX."
    echo "See README.md for the first start."
fi
