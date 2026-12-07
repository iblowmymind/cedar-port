#!/bin/sh
# build.sh - build Xerox GlobalView for X (2.1 + 2.3.3) natively for this computer from the
# original CD-ROMs, then install it for the current user.
#
#   git clone ... gvx-port && cd gvx-port && ./build.sh
#
# Linux (x86-64, arm64) and macOS (Apple silicon, Intel; with XQuartz).  No root needed.
#
# The result is a distribution in build/ (the same thing a prebuilt release holds, not
# zipped): build/install.sh, build/root, build/gvx-port, build/variants, build/release.info.
# build.sh ends by running build/install.sh, which installs it or upgrades the install
# that is already there (see packaging/install.sh).
#
# What it does:
#   1. fetches the GlobalView 2.1 and 2.3.3 CD images from bitsavers (or uses the
#      ISO files / mounted or extracted CDs you name) and extracts them
#   2. re-enacts the Xerox installer (XIST) for GlobalView 2.1 and the 2.3.3 upgrade with
#      every application, with and without Shared Document Services (tools/mockinstall.py)
#   3. translates every SPARC/Solaris program and loadable application module of the install
#      into native code (translator/, tools/port.py, tools/modport.py)
#   4. puts the distribution together in build/ and gives it a version: the one in the
#      VERSION file plus a build number
#   5. runs build/install.sh (not with --no-install)
#
# Running it again reuses what is in build/ (the working files are in build/.work): only
# what changed in the sources is rebuilt, and the build number goes up, so that install.sh
# upgrades an install made from the earlier build.
#
# Options:
#   --no-install          only build the distribution in build/
#   --cd21 ISO|DIR        GlobalView 2.1 CD (default: download from bitsavers)
#   --cd233 ISO|DIR       GlobalView 2.3.3 CD
#   --no-modules          do not translate the application modules ahead of time (each is
#                         translated the first time GlobalView loads it)
#   --version V           the version of this build (default: the VERSION file)
#   --jobs N              parallel compile jobs
#   --force               redo every stage
#   --prefix DIR, --bin DIR, --license FILE, --no-license, --sds yes|no,
#   --standalone yes|no, --yes
#                         passed on to install.sh (see packaging/install.sh --help)
set -e
REPO=$(cd "$(dirname "$0")" && pwd)
CD21=; CD233=; FORCE=; JOBS=; NOMOD=; NOINSTALL=; VERSION=; YES=
IARGS=   # install.sh's options (paths with spaces are not supported here)
while [ $# -gt 0 ]; do
    case "$1" in
    --prefix|--bin|--license|--sds|--standalone) IARGS="$IARGS $1 $2"; shift ;;
    --no-license) IARGS="$IARGS $1" ;;
    --yes|-y) IARGS="$IARGS --yes"; YES=1 ;;
    --cd21) CD21=$2; shift ;;
    --cd232) shift ;;   # no longer needed (accepted, ignored)
    --cd233) CD233=$2; shift ;;
    --no-modules) NOMOD=1 ;;
    --no-install) NOINSTALL=1 ;;
    --version) VERSION=$2; shift ;;
    --jobs) JOBS=$2; shift ;;
    --force) FORCE=1 ;;
    -h|--help) sed -n '2,/^set -e/p' "$0" | sed 's/^# \{0,1\}//; /^set -e/d'; exit 0 ;;
    *) echo "build.sh: unknown option $1 (see --help)" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
die() { printf 'build.sh: %s\n' "$*" >&2; exit 1; }
OS=$(uname -s); ARCH=$(uname -m)
echo "GlobalView for X - native build for $OS $ARCH"

# the working files: the CDs, the Xerox installer's results, the tree being translated
# (root, with the SPARC originals of the programs) and the compiler's intermediate files
DIST=$REPO/build
PREFIX=$DIST/.work
ROOT=$PREFIX/root; MEDIA=$PREFIX/media; BUILD=$PREFIX/build
mkdir -p "$MEDIA" "$BUILD"
LICENSE=$BUILD/no-license.dat; : > "$LICENSE"   # (a license is never part of a build)
[ -n "$VERSION" ] || VERSION=$(cat "$REPO/VERSION")
VERSION=${VERSION#v}
[ -n "$JOBS" ] || JOBS=$( (nproc || sysctl -n hw.ncpu) 2>/dev/null || echo 2)
stage_done() { [ -z "$FORCE" ] && [ -f "$PREFIX/.done-$1" ]; }
mark() { touch "$PREFIX/.done-$1"; }
# the native-code stage is redone when the translator, runtime or XNS host changed since
# (a git pull followed by ./build.sh rebuilds what changed; unchanged files are reused)
port_stamp() {
    cat "$REPO"/translator/*.py "$REPO"/runtime/*.[chS] "$REPO"/xnskernel/*.[ch] \
        "$REPO"/tools/port.py "$REPO"/tools/build_xnskernel.py "$REPO"/tools/hostcc.py 2>/dev/null | cksum | cut -d' ' -f1
}
port_done() { stage_done port && [ "$(cat "$PREFIX/.done-port")" = "$(port_stamp)" ]; }
# the application modules are translated again when the translator changed
mod_stamp() { cat "$REPO"/translator/*.py "$REPO"/runtime/cpu.h "$REPO"/tools/modport.py "$REPO"/tools/prebuild_ns.py | cksum | cut -d' ' -f1; }
mod_done() { stage_done modules && [ "$(cat "$PREFIX/.done-modules")" = "$(mod_stamp)" ]; }
# everything a distribution is made from: when it changed, the build number goes up
src_stamp() {
    { echo "$VERSION ${NOMOD:-mod}"; find "$REPO"/translator "$REPO"/runtime "$REPO"/xnskernel "$REPO"/x8proxy "$REPO"/tools \
        "$REPO"/packaging "$REPO"/build.sh "$REPO"/README.md "$REPO"/docs -type f ! -name '*.pyc' ! -name x8proxy -print0 | sort -z | xargs -0 cat; } | cksum | cut -d' ' -f1
}
# a compiler cache, if one is installed (GVX_CC_LAUNCHER= turns it off)
if [ -z "${GVX_CC_LAUNCHER+set}" ] && command -v ccache >/dev/null 2>&1; then
    export GVX_CC_LAUNCHER=ccache
fi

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
    die "install the missing programs and run build.sh again"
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
    # names that differ only in case, and the recording time zone (see the tool)
    python3 "$REPO/tools/isofix.py" "$iso" "$dir" || die "isofix failed on $(basename "$iso")"
    touch "$dir/.extracted"
    eval "$1=\$dir"
}
say "GlobalView CDs"
media CD21 "GlobalView 2.1" 600E68551_GVX_Ver_2.1_SDS_Ver_14.0.iso.gz cd21
media CD233 "GlobalView 2.3.3" GVX_2.3.3_19990422.iso.gz cd233
[ -d "$CD21/installdir.Solaris" ] || die "$CD21 is not the GlobalView 2.1 CD (no installdir.Solaris)"
[ -d "$CD233/English/installdir.Solaris" ] || die "$CD233 is not the GlobalView 2.3.3 CD"

# ------------------------------------------------------------------ install (XIST)
# twice: without and with Shared Document Services.  The tree with SDS is the one that is
# translated; what the other lacks or has differently becomes variants/nosds.tar, which
# install.sh applies for an install without SDS.
if ! stage_done install; then
    say "Installing GlobalView 2.1 and the 2.3.3 upgrade (XIST), without and with Shared Document Services"
    mkdir -p "$BUILD/tools"
    python3 "$REPO/translator/build.py" "$CD21/installdir.Solaris/XIST/test.o" "$BUILD/tools/test.o" \
        --work "$BUILD/tools/test.o.build" --jobs "$JOBS"
    rm -rf "$ROOT" "$PREFIX/xist-sds" "$PREFIX/xist-nosds"
    for v in nosds sds; do
        opts=; [ $v = nosds ] && opts=--no-sds
        python3 "$REPO/tools/mockinstall.py" --root "$PREFIX/xist-$v" --cd21 "$CD21/installdir.Solaris" \
            --cd233 "$CD233/English/installdir.Solaris" --license "$LICENSE" \
            --sparc-tools "$BUILD/tools" $opts > "$BUILD/mockinstall-$v.out"
        chmod -R u+w "$PREFIX/xist-$v"
    done
    python3 "$REPO/tools/variant.py" make "$PREFIX/xist-sds" "$PREFIX/xist-nosds" "$PREFIX/nosds.tar"
    # tar keeps the links, modes and times (cp -a is not the same everywhere)
    mkdir -p "$ROOT" && (cd "$PREFIX/xist-sds" && tar cf - .) | (cd "$ROOT" && tar xpf -)
    ln -sfn "$CD21" "$ROOT/cdrom"
    mark install
    rm -f "$PREFIX/.done-port" "$PREFIX/.done-modules" "$PREFIX/.done-activate"
fi

# ------------------------------------------------------------------ native code
if ! port_done; then
    if stage_done port; then say "The translator or runtime changed: rebuilding the native code (changed files only)"
    else say "Translating the SPARC programs into native code (this takes a while)"; fi
    python3 "$REPO/tools/port.py" --root "$ROOT" --build "$BUILD/port" | grep -v '^   installed' || true
    python3 "$REPO/tools/build_xnskernel.py" --root "$ROOT"
    port_stamp > "$PREFIX/.done-port"
fi
if [ -z "$NOMOD" ] && ! mod_done; then
    if stage_done modules; then
        say "The translator changed: translating the application modules again"
        rm -f "$ROOT"/opt/XSoft/GVX/native/*.so "$ROOT"/opt/XSoft/GVX/native/exec-[0-9a-f]*
    else say "Translating the application modules (the longest step)"; fi
    dirs="$ROOT/opt/XSoft/GVX/system/ns"; [ -d "$ROOT/opt/XSoft/GVX/newAppls" ] && dirs="$dirs $ROOT/opt/XSoft/GVX/newAppls"
    python3 "$REPO/tools/modport.py" scan --cache "$ROOT/opt/XSoft/GVX/native" $dirs | tail -3
    python3 "$REPO/tools/prebuild_ns.py" "$ROOT" --jobs "$JOBS" | grep -v '^   ' || true
    mod_stamp > "$PREFIX/.done-modules"
fi

# ------------------------------------------------------------------ activation
# (of the working tree: what activation builds - x8proxy, the keyboard files, the Solaris
# library members - is part of the distribution; install.sh activates again in place)
say "Activating the build"
GVX_INSTALL_MODE=relocatable sh "$REPO/tools/activate.sh" "$ROOT"
mark activate

# ------------------------------------------------------------------ the distribution
STAMP=$(src_stamp)
BUILDNO=0; OLDSTAMP=
if [ -f "$DIST/release.info" ]; then
    BUILDNO=$(sed -n 's/^RELEASE_BUILD=//p' "$DIST/release.info"); OLDSTAMP=$(sed -n 's/^RELEASE_STAMP=//p' "$DIST/release.info")
    OLDVERSION=$(sed -n 's/^RELEASE_VERSION=//p' "$DIST/release.info")
    [ "$OLDVERSION" = "$VERSION" ] || { BUILDNO=0; OLDSTAMP=; }
fi
if [ "$STAMP" = "$OLDSTAMP" ] && [ -z "$FORCE" ] && [ -d "$DIST/root" ] && [ -x "$DIST/install.sh" ]; then
    say "The distribution in $DIST is up to date: version $VERSION build $BUILDNO"
else
    BUILDNO=$((${BUILDNO:-0} + 1))
    say "Putting the distribution together in $DIST: version $VERSION build $BUILDNO"
    rm -f "$DIST/release.info"   # (not a distribution while it is being replaced)
    rm -rf "$DIST/root" "$DIST/gvx-port" "$DIST/variants"
    mkdir -p "$DIST/variants" "$DIST/gvx-port"
    # the translated tree, without what belongs to this build: the CD, an NS volume
    # (GlobalView makes it on the first start), logs, a license, a host number.  The SPARC
    # originals stay: the File Service's integrity checks read them (GVX_READ_ORIGINALS).
    (cd "$PREFIX" && tar cf - --exclude=root/cdrom \
        --exclude=root/opt/XSoft/GVX/system/ns --exclude='root/opt/XSoft/logs/*' root) | (cd "$DIST" && tar xpf -)
    rm -f "$DIST/root/etc/passwd" "$DIST/root/etc/group"   # (synthesized by the runtime)
    rm -f "$DIST/root/opt/XSoft/License/license.dat" "$DIST"/root/opt/XSoft/Comm/hostid.*
    # the tools install.sh and the installed GlobalView use (no x8proxy source: it is built)
    cp -R "$REPO/tools" "$REPO/translator" "$REPO/runtime" "$REPO/xnskernel" "$REPO/docs" "$REPO/README.md" "$DIST/gvx-port/"
    find "$DIST/gvx-port" -name __pycache__ -type d -prune -exec rm -rf {} +
    touch "$DIST/gvx-port/.prebuilt"
    cp "$PREFIX/nosds.tar" "$DIST/variants/"
    cp "$REPO/packaging/install.sh" "$DIST/install.sh"; chmod 755 "$DIST/install.sh"
    cp "$REPO/README.md" "$DIST/README.md"
    arch=$ARCH; case "$arch" in aarch64) arch=arm64 ;; amd64) arch=x86_64 ;; esac
    printf 'RELEASE_OS=%s\nRELEASE_ARCH=%s\nRELEASE_VERSION=%s\nRELEASE_BUILD=%s\nRELEASE_ABI=%s\nRELEASE_STAMP=%s\n' \
        "$OS" "$arch" "$VERSION" "$BUILDNO" "$(port_stamp)-$(mod_stamp)" "$STAMP" > "$DIST/release.info"
fi

# ------------------------------------------------------------------ install
if [ -n "$NOINSTALL" ]; then
    echo "Not installed (--no-install).  To install or upgrade: $DIST/install.sh"
    exit 0
fi
exec "$DIST/install.sh" $IARGS
