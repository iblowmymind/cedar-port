#!/usr/bin/env bash
# build-dist.sh [--cd CD-TREE] [--include-cd] [--output DIR] [--no-tar]
#
# Build a host-specific binary Cedar distribution.  Every loadable object in
# the Cedar tree is pretranslated into the bundled module cache, so running
# the distribution does not require a C compiler.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
CD=$REPO/build/.work/csl-93-16-cdrom
OUTROOT=$REPO/dist
INCLUDECD=
TAR=1
while [ $# -gt 0 ]; do
    case "$1" in
        --cd) CD=$2; shift 2 ;;
        --include-cd) INCLUDECD=1; shift ;;
        --output) OUTROOT=$2; shift 2 ;;
        --no-tar) TAR=; shift ;;
        -h|--help) sed -n '2,7p' "$0"; exit 0 ;;
        *) echo "build-dist.sh: unknown option $1" >&2; exit 2 ;;
    esac
done

"$REPO/build.sh" --cd "$CD" --all-modules

# x8proxy is a host binary in the distribution, so build it here even though
# build.sh itself does not need it.
GVXT=$REPO/build/.work/cedar-build/gvxtranslate
XF="$("$GVXT" --runtime "$REPO" flags x11) $("$GVXT" --runtime "$REPO" flags xau)"
${CC:-cc} -O2 -o "$REPO/build/.work/cedar-build/x8proxy" "$REPO/x8proxy/x8proxy.c" $XF

if [ -d "$CD/cedar" ]; then XC=$CD/cedar; else XC=$CD/Cedar; fi
python3 - "$GVXT" "$REPO" "$XC" "$REPO/build/.work/cedar-modcache" <<'PY'
import os, subprocess, sys

gvxt, repo, root, cache = sys.argv[1:]
out = subprocess.check_output([gvxt, "--runtime", repo, "images", root], text=True)
keys = {line.split("\t")[3] for line in out.splitlines()}
missing = sorted(k for k in keys if not os.path.exists(os.path.join(cache, k + ".so")))
if missing:
    print(f"build-dist: {len(missing)} modules are missing from the cache", file=sys.stderr)
    sys.exit(1)
print(f"complete module cache: {len(keys)} distinct objects")
PY

OS=$(uname -s | tr '[:upper:]' '[:lower:]')
[ "$OS" = darwin ] && OS=macos
ARCH=$(uname -m)
NAME=cedar-csl93-$OS-$ARCH
DIST=$OUTROOT/$NAME
WORK=$REPO/build/.work
rm -rf "$DIST"
mkdir -p "$DIST/tools" "$DIST/build/.work/cedar-build" "$DIST/build/.work/cedar-modcache"

cp "$REPO/LICENSE" "$DIST/"
cp "$REPO/tools/run-cedarcd.sh" "$REPO/tools/xtcpproxy.py" "$DIST/tools/"
cp -pR "$REPO/translator" "$REPO/runtime" "$REPO/x8proxy" "$DIST/"
find "$DIST" -type d -name __pycache__ -prune -exec rm -rf {} +
cp "$WORK/cedar-build/xrpcr" "$WORK/cedar-build/x8proxy" "$WORK/cedar-build/gvxtranslate" "$DIST/build/.work/cedar-build/"
touch "$DIST/build/.work/cedar-build/.prebuilt"
cp -pR "$WORK/cedar-modcache/." "$DIST/build/.work/cedar-modcache/"

if [ -n "$INCLUDECD" ]; then
    mkdir -p "$DIST/build/.work/csl-93-16-cdrom"
    cp -pR "$CD/." "$DIST/build/.work/csl-93-16-cdrom/"
fi

cat > "$DIST/README.txt" <<EOF
Cedar CSL-93-16 binary distribution
Platform: $OS/$ARCH

Run:
  tools/run-cedarcd.sh /path/to/csl-93-16-cdrom

When built with --include-cd, the CD tree is already in the distribution and
the path argument can be omitted.  The native executables and pretranslated
module cache are specific to this operating system, architecture, and C runtime.
EOF
chmod +x "$DIST/tools/run-cedarcd.sh"

if [ -n "$TAR" ]; then
    COPYFILE_DISABLE=1 tar -C "$OUTROOT" -czf "$OUTROOT/$NAME.tar.gz" "$NAME"
    echo "distribution archive: $OUTROOT/$NAME.tar.gz"
fi
echo "distribution tree: $DIST"
