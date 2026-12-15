#!/usr/bin/env bash
# build-dist.sh [--cd CD-TREE] [--include-cd] [--output DIR] [--no-tar]
#
# Compatibility wrapper.  Release-tree assembly now lives in build.sh --release,
# which always writes the exact tree under build/.  This wrapper only archives
# that tree for callers that still expect build-dist.sh to produce a tarball.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
CD=$REPO/build/.work/csl-93-16-cdrom
OUTROOT=$REPO/dist
TAR=1
while [ $# -gt 0 ]; do
    case "$1" in
        --cd) CD=$2; shift 2 ;;
        --include-cd) shift ;;
        --output) OUTROOT=$2; shift 2 ;;
        --no-tar) TAR=; shift ;;
        -h|--help) sed -n '2,7p' "$0"; exit 0 ;;
        *) echo "build-dist: unknown option $1" >&2; exit 2 ;;
    esac
done

"$REPO/build.sh" --release --cd "$CD"

OS=$(uname -s | tr '[:upper:]' '[:lower:]')
[ "$OS" = darwin ] && OS=macos
ARCH=$(uname -m)
[ "$ARCH" = aarch64 ] && ARCH=arm64
NAME=cedar-csl93-$OS-$ARCH
if [ -n "$TAR" ]; then
    mkdir -p "$OUTROOT"
    COPYFILE_DISABLE=1 tar -C "$REPO/build" -czf "$OUTROOT/$NAME.tar.gz" "$NAME"
    echo "distribution archive: $OUTROOT/$NAME.tar.gz"
fi
echo "distribution tree: $REPO/build/$NAME"
