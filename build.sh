#!/usr/bin/env bash
# build.sh [--cd CD-TREE] [--skip-modules] [--all-modules]
#
# Fetch (when needed) and prepare the CSL-93-16 Cedar CD environment:
# translate xrpcr to native code and ahead-of-time translate the loadable
# modules shipped in Cedar/cdpackage.  --all-modules pretranslates every
# loadable module in the Cedar tree for a binary distribution.  Nothing is
# installed outside build/.
set -e
REPO=$(cd "$(dirname "$0")" && pwd)
CD=$REPO/build/.work/csl-93-16-cdrom
SCAN=1
SCANROOT=
while [ $# -gt 0 ]; do
    case "$1" in
        --cd) CD=$2; shift 2 ;;
        --skip-modules) SCAN=; shift ;;
        --all-modules) SCANROOT=all; shift ;;
        -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
        *) echo "build.sh: unknown option $1" >&2; exit 2 ;;
    esac
done

if [ ! -d "$CD/Cedar" ] && [ ! -d "$CD/cedar" ]; then
    python3 "$REPO/tools/fetch_cedarcd.py" "$CD"
fi
if [ -d "$CD/cedar" ]; then XC=$CD/cedar; else XC=$CD/Cedar; fi
PKG=$XC/cdpackage/solaris2
if [ "$SCANROOT" = all ]; then SCANROOT=$XC; else SCANROOT=$XC/cdpackage; fi
[ -f "$PKG/xrpcr" ] || { echo "build.sh: no xrpcr under $CD" >&2; exit 1; }
chmod +x "$PKG/xrpcr" "$PKG/x11v" "$PKG"/exec/* 2>/dev/null || true

BUILD=$REPO/build/.work/cedar-build
MODCACHE=$REPO/build/.work/cedar-modcache
mkdir -p "$BUILD" "$MODCACHE"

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
GVXTCMD=("$GVXT" --runtime "$REPO")

"${GVXTCMD[@]}" program "$PKG/xrpcr" "$BUILD/xrpcr" \
    --work "$BUILD/xrpcr.build" --jobs "${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" --cc "${CC:-cc}"

if [ -n "$SCAN" ]; then
    if [ "$(cat "$MODCACHE/.gvxt-id" 2>/dev/null)" != "$GVXT_ID" ]; then
        rm -f "$MODCACHE"/*.so
        echo "$GVXT_ID" > "$MODCACHE/.gvxt-id"
    fi
    "${GVXTCMD[@]}" modules --cache "$MODCACHE" --jobs "${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" "$SCANROOT"
fi

echo "Cedar build ready: $BUILD/xrpcr"
echo "Run it with: tools/run-cedarcd.sh"
