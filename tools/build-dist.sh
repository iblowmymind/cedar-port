#!/usr/bin/env bash
# build-dist.sh [--cd CD-TREE] [--include-cd] [--output DIR] [--no-tar]
#
# Build a host-specific binary Cedar distribution.  Every loadable object in
# the Cedar tree is pretranslated into the bundled module cache, so running
# the distribution does not require a C compiler.  New modules (for example
# locally compiled Mimosa output) can still be translated on first use when a
# host compiler is available.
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
        -h|--help) sed -n '2,9p' "$0"; exit 0 ;;
        *) echo "build-dist: unknown option $1" >&2; exit 2 ;;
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
mkdir -p \
    "$DIST/bin" \
    "$DIST/libexec/cedar" \
    "$DIST/lib/cedar/modcache" \
    "$DIST/share/cedar" \
    "$DIST/share/cedar-port/runtime" \
    "$DIST/share/doc/cedar-port"

cp "$REPO/tools/dist/bin/cedar" "$REPO/tools/dist/bin/cedar-translate" "$DIST/bin/"
cp "$WORK/cedar-build/xrpcr" "$WORK/cedar-build/x8proxy" "$WORK/cedar-build/gvxtranslate" "$DIST/libexec/cedar/"
cp "$REPO/tools/xtcpproxy.py" "$DIST/libexec/cedar/"
cp "$WORK/cedar-modcache"/*.so "$DIST/lib/cedar/modcache/"
cp "$REPO/runtime/cpu.h" "$REPO/runtime/host.h" "$REPO/runtime/rt.h" "$DIST/share/cedar-port/runtime/"
cp "$REPO/LICENSE" "$DIST/share/doc/cedar-port/"

if [ -n "$INCLUDECD" ]; then
    mkdir -p "$DIST/share/cedar/csl-93-16"
    cp -pR "$CD/." "$DIST/share/cedar/csl-93-16/"
fi

MODULES=$(find "$DIST/lib/cedar/modcache" -name '*.so' | wc -l | tr -d ' ')
COMMIT=$(git -C "$REPO" rev-parse HEAD 2>/dev/null || echo unknown)
cat > "$DIST/share/doc/cedar-port/build-info.txt" <<EOF
format=cedar-port-distribution-1
platform=$OS-$ARCH
commit=$COMMIT
built_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)
cedar_iso_sha256=37fb2dbfc902a1364208a2b592e7a6c5ff8820ab3c7384db28af84e6b6ef5a69
bundled_modules=$MODULES
include_cd=$([ -n "$INCLUDECD" ] && echo yes || echo no)
EOF

cat > "$DIST/share/doc/cedar-port/README.txt" <<EOF
Cedar CSL-93-16 binary distribution
Platform: $OS/$ARCH

Run:
  bin/cedar

The distribution normally uses its bundled CSL-93-16 CD tree.  To use another
extracted CD tree:
  bin/cedar /path/to/csl-93-16-cdrom

Every loadable object shipped in the Cedar tree is pretranslated.  New SPARC
loadable modules, including locally produced Mimosa output, are translated into
the per-user module cache automatically the first time Cedar loads them.  That
fallback requires a host clang or cc.  To pretranslate modules explicitly:
  bin/cedar-translate /path/to/module-or-directory

Runtime requirements: python3 and an X11 server.  macOS uses XQuartz.
EOF
chmod +x "$DIST/bin/cedar" "$DIST/bin/cedar-translate" "$DIST/libexec/cedar/xrpcr" \
    "$DIST/libexec/cedar/x8proxy" "$DIST/libexec/cedar/gvxtranslate"

if [ -n "$TAR" ]; then
    COPYFILE_DISABLE=1 tar -C "$OUTROOT" -czf "$OUTROOT/$NAME.tar.gz" "$NAME"
    echo "distribution archive: $OUTROOT/$NAME.tar.gz"
fi
echo "distribution tree: $DIST"
