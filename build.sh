#!/usr/bin/env bash
# build.sh [--cd CD-TREE] [--skip-modules] [--all-modules] [--release]
#
# Fetch (when needed) and prepare the CSL-93-16 Cedar CD environment:
# translate xrpcr to native code and ahead-of-time translate the loadable
# modules shipped in Cedar/cdpackage.  --all-modules pretranslates every
# loadable module in the Cedar tree.  --release implies --all-modules and
# assembles the exact standalone release tree as build/cedar-csl93-OS-ARCH;
# archiving that tree is left to the caller.  Nothing is installed outside build/.
set -eo pipefail
REPO=$(cd "$(dirname "$0")" && pwd)
CD=$REPO/build/.work/csl-93-16-cdrom
SCAN=1
SCANROOT=
RELEASE=
while [ $# -gt 0 ]; do
    case "$1" in
        --cd) CD=$2; shift 2 ;;
        --skip-modules) SCAN=; shift ;;
        --all-modules) SCANROOT=all; shift ;;
        --release) RELEASE=1; SCANROOT=all; shift ;;
        -h|--help) sed -n '2,9p' "$0"; exit 0 ;;
        *) echo "build.sh: unknown option $1" >&2; exit 2 ;;
    esac
done

if [ ! -d "$CD/Cedar" ] && [ ! -d "$CD/cedar" ]; then
    "$REPO/tools/fetch_cedarcd.sh" "$CD"
fi
if [ -d "$CD/cedar" ]; then XC=$CD/cedar; else XC=$CD/Cedar; fi
PKG=$XC/cdpackage/solaris2
if [ "$SCANROOT" = all ]; then SCANROOT=$XC; else SCANROOT=$XC/cdpackage; fi
[ -f "$PKG/xrpcr" ] || { echo "build.sh: no xrpcr under $CD" >&2; exit 1; }
chmod +x "$PKG/xrpcr" "$PKG/x11v" "$PKG"/exec/* 2>/dev/null || true

BUILD=$REPO/build/.work/cedar-build
MODCACHE=$REPO/build/.work/cedar-modcache
mkdir -p "$BUILD" "$MODCACHE"

# elf2aout converts clang's SPARC ELF relocatables to the SunOS a.out
# format consumed by PCR.  Build it before overlaying replacement packages;
# suncc uses the same converter for interactive Mimosa compilation.
E2A=$BUILD/elf2aout
E2ASRC=$REPO/translator/elf2aout.c
if [ ! -x "$E2A" ] || [ "$E2ASRC" -nt "$E2A" ]; then
    ${CC:-cc} -O2 -Wall -Wextra -o "$E2A" "$E2ASRC"
fi

# Replacement packages live in packages/<CedarPackage>/ and are overlaid on
# the extracted CD before module scanning.  Top-level .c files are compiled
# as freestanding SPARC V8 and converted to sun4/<name>.c2c.o; every other
# top-level file or directory (for example DES.require) is copied verbatim.
# This deliberately lets missing Cedar packages be restored with the same
# layout they would have had in Cedar/release.
OVERLAY_PACKAGES=
if [ -d "$REPO/packages" ]; then
    for PKGDIR in "$REPO"/packages/*; do
        [ -d "$PKGDIR" ] || continue
        PKGNAME=$(basename "$PKGDIR")
        OVERLAY_PACKAGES="${OVERLAY_PACKAGES:+$OVERLAY_PACKAGES }$PKGNAME"
        DEST=$XC/release/$PKGNAME
        mkdir -p "$DEST"

        # The extracted CD tree is mutable.  Keep a manifest of files written by
        # previous overlay passes so removed/renamed replacement files do not
        # leak silently into later distributions.
        MANIFEST=$DEST/.cedar-port-overlay-files
        if [ -f "$MANIFEST" ]; then
            while IFS= read -r REL; do
                case "$REL" in ''|/*|*..*) continue ;; esac
                rm -rf "$DEST/$REL"
            done < "$MANIFEST"
            rm -f "$MANIFEST"
        fi
        NEWMANIFEST=$BUILD/$PKGNAME.overlay-files
        : > "$NEWMANIFEST"

        for SRC in "$PKGDIR"/*.c; do
            [ -f "$SRC" ] || continue
            CLANG=${CLANG:-clang}
            command -v "$CLANG" >/dev/null 2>&1 || {
                echo "build.sh: clang is required to cross-compile $SRC for SPARC" >&2
                exit 1
            }
            BASE=$(basename "$SRC" .c)
            ELFOUT=$BUILD/$PKGNAME-$BASE.elf.o
            AOUTTMP=$BUILD/$PKGNAME-$BASE.c2c.o.tmp
            TARGET=$DEST/sun4/$BASE.c2c.o
            mkdir -p "$DEST/sun4"
            "$CLANG" --target=sparc-sun-solaris2 -m32 -mcpu=v8 -O2 \
                -ffreestanding -fno-pic -fno-builtin \
                -c "$SRC" -o "$ELFOUT"
            "$E2A" "$ELFOUT" "$AOUTTMP" >/dev/null
            if ! cmp -s "$AOUTTMP" "$TARGET" 2>/dev/null; then
                cp "$AOUTTMP" "$TARGET"
            fi
            echo "sun4/$BASE.c2c.o" >> "$NEWMANIFEST"
            rm -f "$AOUTTMP"
        done

        find "$PKGDIR" -mindepth 1 -maxdepth 1 ! -name '*.c' -print0 |
            while IFS= read -r -d '' ITEM; do
                cp -pR "$ITEM" "$DEST/"
                basename "$ITEM" >> "$NEWMANIFEST"
            done
        mv "$NEWMANIFEST" "$MANIFEST"
    done
fi

# gvxtranslate is the port's C translator.  Its ID is part of the translation stamp;
# when it changes, cached loadable modules are translated again.
GVXT=$BUILD/gvxtranslate
TSRC="$REPO/translator/gvxtranslate.c $REPO/translator/sparc2c.c $REPO/translator/sparc2c.h $REPO/translator/aout2elf.c $REPO/translator/aout2elf.h $REPO/translator/sha1.c $REPO/runtime/cpu.h"
GVXT_ID=$(cat $TSRC | cksum | cut -d' ' -f1)
REBUILD=
[ -x "$GVXT" ] || REBUILD=1
for f in $TSRC; do [ ! "$f" -nt "$GVXT" ] || REBUILD=1; done
if [ -n "$REBUILD" ]; then
    ${CC:-cc} -O2 -D_GNU_SOURCE -I"$REPO/translator" -DGVXT_ID="\"$GVXT_ID\"" \
        -o "$GVXT" "$REPO/translator/gvxtranslate.c" "$REPO/translator/sparc2c.c" "$REPO/translator/aout2elf.c" "$REPO/translator/sha1.c" -lm
fi
cp "$REPO/tools/dist/libexec/cedar/suncc" "$BUILD/suncc"
chmod +x "$BUILD/suncc"
GVXTCMD=("$GVXT" --runtime "$REPO")

"${GVXTCMD[@]}" program "$PKG/xrpcr" "$BUILD/xrpcr" \
    --work "$BUILD/xrpcr.build" --jobs "${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" --cc "${CC:-cc}"
"${GVXTCMD[@]}" program "$PKG/exec/PCR_ExecServer" "$BUILD/PCR_ExecServer" \
    --work "$BUILD/PCR_ExecServer.build" --jobs "${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" --cc "${CC:-cc}"

# Mimosa resolves interface definitions by file name through Cedar's InPath
# search-path mechanism.  Build a flat link farm of the release's .mob files;
# duplicate leaf names keep the first release path in deterministic order.
MOBS=$REPO/build/.work/cedar-mobs
rm -rf "$MOBS"
mkdir -p "$MOBS"
find "$XC/release" -type f -name '*.mob' | LC_ALL=C sort | while IFS= read -r MOB; do
    BASE=${MOB##*/}
    [ -e "$MOBS/$BASE" ] || ln -s "$MOB" "$MOBS/$BASE"
done

if [ -n "$SCAN" ]; then
    if [ "$(cat "$MODCACHE/.gvxt-id" 2>/dev/null)" != "$GVXT_ID" ]; then
        rm -f "$MODCACHE"/*.so
        echo "$GVXT_ID" > "$MODCACHE/.gvxt-id"
    fi
    "${GVXTCMD[@]}" modules --cache "$MODCACHE" --jobs "${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" "$SCANROOT"
fi

if [ -n "$RELEASE" ]; then
    [ -n "$SCAN" ] || { echo "build.sh: --release cannot be combined with --skip-modules" >&2; exit 2; }

    # x8proxy is a host binary in the release, so build it here even though the
    # development launcher can build it lazily.
    XF="$("$GVXT" --runtime "$REPO" flags x11) $("$GVXT" --runtime "$REPO" flags xau)"
    ${CC:-cc} -O2 -o "$BUILD/x8proxy" "$REPO/x8proxy/x8proxy.c" $XF

    KEYS=$("$GVXT" --runtime "$REPO" images "$XC" | awk -F '\t' '{print $4}' | sort -u)
    MODULE_COUNT=0
    MISSING=0
    for KEY in $KEYS; do
        MODULE_COUNT=$((MODULE_COUNT + 1))
        [ -f "$MODCACHE/$KEY.so" ] || MISSING=$((MISSING + 1))
    done
    [ "$MISSING" = 0 ] || { echo "build.sh: $MISSING modules are missing from the cache" >&2; exit 1; }
    echo "complete module cache: $MODULE_COUNT distinct objects"

    OS=$(uname -s | tr '[:upper:]' '[:lower:]')
    [ "$OS" = darwin ] && OS=macos
    ARCH=$(uname -m)
    [ "$ARCH" = aarch64 ] && ARCH=arm64
    NAME=cedar-csl93-$OS-$ARCH
    DIST=$REPO/build/$NAME
    WORK=$REPO/build/.work
    rm -rf "$DIST"
    mkdir -p \
        "$DIST/bin" \
        "$DIST/libexec/cedar" \
        "$DIST/lib/cedar/modcache" \
        "$DIST/share/cedar" \
        "$DIST/share/cedar-port/runtime" \
        "$DIST/share/cedar-port/mobs" \
        "$DIST/share/doc/cedar-port/examples"

    cp "$REPO/tools/dist/bin/cedar" "$REPO/tools/dist/bin/cedar-translate" "$DIST/bin/"
    cp "$WORK/cedar-build/xrpcr" "$WORK/cedar-build/PCR_ExecServer" "$WORK/cedar-build/x8proxy" "$WORK/cedar-build/gvxtranslate" "$WORK/cedar-build/elf2aout" "$WORK/cedar-build/suncc" "$DIST/libexec/cedar/"
    cp "$WORK/cedar-modcache"/*.so "$DIST/lib/cedar/modcache/"
    cp "$REPO/runtime/cpu.h" "$REPO/runtime/host.h" "$REPO/runtime/rt.h" "$DIST/share/cedar-port/runtime/"
    cp "$REPO/LICENSE" "$DIST/share/doc/cedar-port/"
    cp "$REPO/tests/TestPort.mesa" "$DIST/share/doc/cedar-port/examples/"

    find "$CD" -type f -path '*/release/*.mob' | LC_ALL=C sort | while IFS= read -r MOB; do
        BASE=${MOB##*/}
        if [ ! -e "$DIST/share/cedar-port/mobs/$BASE" ] && [ ! -L "$DIST/share/cedar-port/mobs/$BASE" ]; then
            REL=${MOB#"$CD"/}
            ln -s "../../cedar/csl-93-16/$REL" "$DIST/share/cedar-port/mobs/$BASE"
        fi
    done

    mkdir -p "$DIST/share/cedar/csl-93-16"
    cp -pR "$CD/." "$DIST/share/cedar/csl-93-16/"

    MODULES=$(find "$DIST/lib/cedar/modcache" -name '*.so' | wc -l | tr -d ' ')
    COMMIT=$(git -C "$REPO" rev-parse HEAD 2>/dev/null || echo unknown)
    cat > "$DIST/share/doc/cedar-port/build-info.txt" <<EOF
format=cedar-port-distribution-1
platform=$OS-$ARCH
commit=$COMMIT
built_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)
cedar_iso_sha256=37fb2dbfc902a1364208a2b592e7a6c5ff8820ab3c7384db28af84e6b6ef5a69
bundled_modules=$MODULES
include_cd=yes
replacement_packages=${OVERLAY_PACKAGES:-none}
EOF

    cat > "$DIST/share/doc/cedar-port/README.txt" <<EOF
Cedar CSL-93-16 binary distribution
Platform: $OS/$ARCH

Run:
  bin/cedar

The distribution normally uses its bundled CSL-93-16 CD tree.  To use another
extracted CD tree:
  bin/cedar /path/to/csl-93-16-cdrom

Every loadable object shipped in the Cedar tree is pretranslated, including
replacement packages overlaid by the port.  New SPARC loadable modules,
including locally produced Mimosa output, are translated into the per-user
module cache automatically the first time Cedar loads them.  That fallback
requires a host clang or cc.  Compiling new Cedar/Mesa source with Mimosa
requires clang because it is used as a SPARC cross-compiler.  Interface symbol
files are linked into the flat directory share/cedar-port/mobs and are normally
visible in Cedar as /tmp/cedar-mobs; for example, from a writable working
directory containing share/doc/cedar-port/examples/TestPort.mesa:
  MkDir sun4
  Compile -path . /tmp/cedar-mobs htap- TestPort
  Run sun4/TestPort.c2c.o
  TestPortRun

To pretranslate modules explicitly:
  bin/cedar-translate /path/to/module-or-directory

The libexec/cedar/elf2aout host tool converts clang SPARC ELF relocatables
to the SunOS a.out format PCR loads; it is shared by replacement-package builds
and interactive Mimosa compilation.

Runtime requirements: an X11 server.  macOS uses XQuartz.
EOF
    chmod +x "$DIST/bin/cedar" "$DIST/bin/cedar-translate" "$DIST/libexec/cedar/xrpcr" \
        "$DIST/libexec/cedar/PCR_ExecServer" "$DIST/libexec/cedar/x8proxy" "$DIST/libexec/cedar/gvxtranslate" "$DIST/libexec/cedar/elf2aout" "$DIST/libexec/cedar/suncc"

    echo "release tree: $DIST"
fi

echo "Cedar build ready: $BUILD/xrpcr"
echo "Run it with: tools/run-cedarcd.sh"
