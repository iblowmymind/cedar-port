#!/usr/bin/env bash
# build.sh [--cd CD-TREE] [--skip-modules]
#
# Fetch (when needed) and prepare the CSL-93-16 Cedar CD environment:
# translate xrpcr to native code and ahead-of-time translate the loadable
# modules shipped in Cedar/cdpackage.  Nothing is installed outside build/.
set -e
REPO=$(cd "$(dirname "$0")" && pwd)
CD=$REPO/build/.work/csl-93-16-cdrom
SCAN=1
while [ $# -gt 0 ]; do
    case "$1" in
        --cd) CD=$2; shift 2 ;;
        --skip-modules) SCAN=; shift ;;
        -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
        *) echo "build.sh: unknown option $1" >&2; exit 2 ;;
    esac
done

if [ ! -d "$CD/Cedar" ] && [ ! -d "$CD/cedar" ]; then
    python3 "$REPO/tools/fetch_cedarcd.py" "$CD"
fi
if [ -d "$CD/cedar" ]; then XC=$CD/cedar; else XC=$CD/Cedar; fi
PKG=$XC/cdpackage/solaris2
[ -f "$PKG/xrpcr" ] || { echo "build.sh: no xrpcr under $CD" >&2; exit 1; }
chmod +x "$PKG/xrpcr" "$PKG/x11v" "$PKG"/exec/* 2>/dev/null || true

BUILD=$REPO/build/.work/cedar-build
mkdir -p "$BUILD" "$REPO/build/.work/cedar-modcache"
python3 "$REPO/translator/build.py" "$PKG/xrpcr" "$BUILD/xrpcr" \
    --work "$BUILD/xrpcr.build" --jobs "${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" --cc "${CC:-cc}"

if [ -n "$SCAN" ]; then
    python3 "$REPO/tools/modport.py" scan --cache "$REPO/build/.work/cedar-modcache" "$XC/cdpackage"
fi

echo "Cedar build ready: $BUILD/xrpcr"
echo "Run it with: tools/run-cedarcd.sh"
