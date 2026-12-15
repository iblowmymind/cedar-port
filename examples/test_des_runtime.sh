#!/usr/bin/env bash
# test_des_runtime.sh: load the replacement DES module in real Cedar and run DESRuntimeTest.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
CD=$REPO/build/.work/csl-93-16-cdrom
if [ -d "$CD/cedar" ]; then XC=$CD/cedar; else XC=$CD/Cedar; fi
DESDIR=$XC/release/DES
BUILD=$REPO/build/.work/cedar-build
CLANG=${CLANG:-clang}
OUT=$(mktemp)
ERR=$(mktemp)
XVFB=
PGID=

cleanup() {
    rm -f "$DESDIR/sun4/DESRuntimeTest.c2c.o" "$OUT" "$ERR"
    if [ -n "$PGID" ]; then kill -TERM -- -"$PGID" 2>/dev/null || true; fi
    if [ -n "$XVFB" ]; then kill "$XVFB" 2>/dev/null || true; fi
}
trap cleanup EXIT

"$REPO/build.sh" --skip-modules >/dev/null
mkdir -p "$DESDIR/sun4" "$BUILD"
"$CLANG" --target=sparc-sun-solaris2 -m32 -mcpu=v8 -O2 \
    -ffreestanding -fno-pic -fno-builtin \
    -c "$REPO/examples/DESRuntimeTest.c" -o "$BUILD/DESRuntimeTest.elf.o"
"$BUILD/elf2aout" "$BUILD/DESRuntimeTest.elf.o" \
    "$DESDIR/sun4/DESRuntimeTest.c2c.o" >/dev/null

if [ -n "${CEDAR_TEST_DISPLAY:-}" ]; then
    REAL=$CEDAR_TEST_DISPLAY
else
    REAL=:99
    if ! DISPLAY=$REAL xdpyinfo >/dev/null 2>&1; then
        Xvfb :99 -screen 0 1024x768x24 >/dev/null 2>&1 &
        XVFB=$!
        for i in 1 2 3 4 5 6 7 8 9 10; do
            DISPLAY=$REAL xdpyinfo >/dev/null 2>&1 && break
            sleep 0.2
        done
    fi
fi

setsid bash -c '
    { printf "Require Cedar DES DES\n"; printf "CD /Cedar/DES\n"; printf "Run DESRuntimeTest\n"; sleep 25; } |
    env DISPLAY="$0" CEDAR_REAL_DISPLAY="$0" "$1/tools/run-cedarcd.sh" >"$2" 2>"$3"
' "$REAL" "$REPO" "$OUT" "$ERR" &
PGID=$!

ok=
for i in $(seq 1 120); do
    if grep -q "DES runtime test" "$OUT" 2>/dev/null; then ok=1; break; fi
    sleep 0.25
done
kill -TERM -- -"$PGID" 2>/dev/null || true
sleep 0.2
kill -KILL -- -"$PGID" 2>/dev/null || true
PGID=

if [ -z "$ok" ]; then
    echo "DES runtime test did not complete" >&2
    tail -80 "$OUT" >&2 || true
    tail -40 "$ERR" >&2 || true
    exit 1
fi
if ! grep -q "DES runtime test ok" "$OUT"; then
    echo "DES runtime test failed" >&2
    tail -80 "$OUT" >&2 || true
    exit 1
fi
echo "DES runtime test ok"
