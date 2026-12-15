#!/usr/bin/env bash
# run-cedarcd.sh [CD-TREE]: translate and run the CSL-93-16 Cedar CD environment.
# CD-TREE is the output of tools/fetch_cedarcd.sh (default: build/.work/csl-93-16-cdrom).
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
CD=${1:-$REPO/build/.work/csl-93-16-cdrom}
[ $# -gt 0 ] && shift
if [ -d "$CD/cedar" ]; then XC=$CD/cedar; else XC=$CD/Cedar; fi
XC=$(cd "$XC" 2>/dev/null && pwd)
PKG=$XC/cdpackage/solaris2
[ -x "$PKG/xrpcr" ] || [ -f "$PKG/xrpcr" ] || { echo "run-cedarcd: no Cedar tree at $CD" >&2; exit 2; }
chmod +x "$PKG/xrpcr" "$PKG/x11v" "$PKG"/exec/* 2>/dev/null || true

BUILD=$REPO/build/.work/cedar-build
mkdir -p "$BUILD" "$REPO/build/.work/cedar-modcache"
GVXT=$BUILD/gvxtranslate
HAVETSRC=
TSRC="$REPO/translator/gvxtranslate.c $REPO/translator/sparc2c.c $REPO/translator/sparc2c.h $REPO/translator/aout2elf.c $REPO/translator/aout2elf.h $REPO/translator/sha1.c $REPO/runtime/cpu.h"
if [ -f "$REPO/translator/gvxtranslate.c" ] && [ ! -f "$BUILD/.prebuilt" ]; then
    HAVETSRC=1
    GVXT_ID=$(cat $TSRC | cksum | cut -d' ' -f1)
    REBUILD=
    [ -x "$GVXT" ] || REBUILD=1
    for f in $TSRC; do [ ! "$f" -nt "$GVXT" ] || REBUILD=1; done
    if [ -n "$REBUILD" ]; then
        ${CC:-cc} -O2 -D_GNU_SOURCE -I"$REPO/translator" -DGVXT_ID="\"$GVXT_ID\"" \
            -o "$GVXT" "$REPO/translator/gvxtranslate.c" "$REPO/translator/sparc2c.c" "$REPO/translator/aout2elf.c" "$REPO/translator/sha1.c" -lm
    fi
fi
GVXTCMD=("$GVXT" --runtime "$REPO")
if [ -z "${CEDAR_SKIP_BUILD:-}" ] && [ -n "$HAVETSRC" ]; then
    "${GVXTCMD[@]}" program "$PKG/xrpcr" "$BUILD/xrpcr" --work "$BUILD/xrpcr.build" --jobs "${JOBS:-4}" --cc "${CC:-cc}"
fi
[ -x "$BUILD/xrpcr" ] || { echo "run-cedarcd: no translated xrpcr at $BUILD/xrpcr" >&2; exit 1; }

# Cedar speaks TCP X11 (port 6000+display) and expects Sun's MSBFirst bitmaps.
# x8proxy presents an 8-bit PseudoColor, MSBFirst display on top of the real server
# and itself listens on both the Unix socket and localhost TCP endpoint.  Set
# CEDAR_DIRECT_X=1 to bypass x8proxy (useful only for debugging: modern servers are LSBFirst).
tcp_listening() {
    (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null
}
if [ "$(uname -s)" = Darwin ]; then
    PATH="/opt/X11/bin:$PATH"
    if [ -z "${CEDAR_REAL_DISPLAY:-}" ] && { [ -z "${DISPLAY:-}" ] || ! xdpyinfo >/dev/null 2>&1; }; then
        open -a XQuartz 2>/dev/null || true
        DISPLAY=:0
        export DISPLAY
        i=0; while ! xdpyinfo >/dev/null 2>&1 && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
    fi
fi
REALDISPLAY=${CEDAR_REAL_DISPLAY:-${DISPLAY:-:0}}
if [ -z "${CEDAR_DIRECT_X:-}" ]; then
    X8N=${CEDAR_X8DISPLAY:-20}
    X8P=$BUILD/x8proxy
    if [ ! -x "$X8P" ] || [ "$REPO/x8proxy/x8proxy.c" -nt "$X8P" ]; then
        XF="$("${GVXTCMD[@]}" flags x11) $("${GVXTCMD[@]}" flags xau)"
        ${CC:-cc} -O2 -o "$X8P" "$REPO/x8proxy/x8proxy.c" $XF
    fi
    XPORT=$((6000 + X8N))
    X8PID=
    if ! tcp_listening "$XPORT"; then
        rm -f /tmp/.cedar-x8proxy.$X8N.out /tmp/.cedar-x8proxy.$X8N.log
        "$X8P" -display "$REALDISPLAY" -n "$X8N" >/tmp/.cedar-x8proxy.$X8N.out 2>/tmp/.cedar-x8proxy.$X8N.log &
        X8PID=$!
        for i in 1 2 3 4 5 6 7 8 9 10; do [ -s /tmp/.cedar-x8proxy.$X8N.out ] && break; sleep 0.2; done
    fi
    if [ -n "$X8PID" ]; then
        cleanup_x8proxy() {
            kill "$X8PID" 2>/dev/null || true
            wait "$X8PID" 2>/dev/null || true
        }
        trap cleanup_x8proxy EXIT
    fi
    tcp_listening "$XPORT" || { echo "run-cedarcd: x8proxy is not listening on TCP port $XPORT" >&2; exit 1; }
    export DISPLAY=:$X8N
fi

# Cedar 10.1 has 512 icon slots.  Very large modern displays make rows*columns
# exceed that fixed table and ViewerOps raises BoundsFault while opening icons.
if command -v xrandr >/dev/null 2>&1; then
    eval "$(xrandr -display "$REALDISPLAY" 2>/dev/null | awk '/^Screen 0:/ {for(i=1;i<=NF;i++) {if($i=="current"){print "CW="$(i+1)" CH="$(i+3); exit}}}')"
    CW=${CW//[^0-9]/}; CH=${CH//[^0-9]/}
    if [ -n "${CW:-}" ] && [ $(( ((CH-16)/68) * ((CW+4)/68) )) -gt 512 ]; then
        echo "run-cedarcd: ${CW}x${CH} is too large for Cedar's 512 icon slots; use xrandr to choose 1024x768 (for example)" >&2
        exit 1
    fi
fi

cd "$PKG"
export CEDAR_CDROOT=$XC
export XeroxCedar=${CEDAR_VIRTUAL_CDROOT:-/tmp/cedar-cd}
export CEDAR_MOBPATH=${CEDAR_MOBPATH:-$REPO/build/.work/cedar-mobs}
ln -sfn "$CEDAR_MOBPATH" "${CEDAR_VIRTUAL_MOBROOT:-/tmp/cedar-mobs}" 2>/dev/null || true
export CEDAR_MODCACHE=${CEDAR_MODCACHE:-$REPO/build/.work/cedar-modcache}
export CEDAR_MODPORT=${CEDAR_MODPORT:-$GVXT}
export CEDAR_EXECSERVER=${CEDAR_EXECSERVER:-$BUILD/PCR_ExecServer}
export CEDAR_SUNCC=${CEDAR_SUNCC:-$BUILD/suncc}
export CEDAR_ELF2AOUT=${CEDAR_ELF2AOUT:-$BUILD/elf2aout}
export CEDAR_RUNTIME=${CEDAR_RUNTIME:-$REPO}
export CEDAR_CASEFOLD=1
PATH=$BUILD:$PATH
export PATH
# x8proxy hides MIT-SHM because it cannot proxy shared-memory image buffers.
# Cedar conservatively treats such connections as remote/black-and-white, even
# though x8proxy implements the 8-bit PseudoColor path it needs.  Ask for color
# explicitly after startup; users can still override it with a later
# X11ViewersMode command in COMMANDER_INITIAL_COMMAND or from Cedar's menu.
case ${COMMANDER_INITIAL_COMMAND:-} in
    *X11ViewersMode*) ;;
    *)
        if [ -n "${COMMANDER_INITIAL_COMMAND:-}" ]; then
            COMMANDER_INITIAL_COMMAND="X11ViewersMode color8; $COMMANDER_INITIAL_COMMAND"
        else
            COMMANDER_INITIAL_COMMAND="X11ViewersMode color8"
        fi
        export COMMANDER_INITIAL_COMMAND
        ;;
esac

# argv[0] must remain ./xrpcr: PPCR's base export reads the SPARC executable by that name.
# Keep this launcher alive while xrpcr runs so its EXIT trap can stop the
# per-launch x8proxy.  The subshell uses exec -a to preserve PCR's argv[0].
( exec -a ./xrpcr "$BUILD/xrpcr" -vp "${CEDAR_VP:-2}" -initial_command "@ ../common/x11v.pcr" "$@" )
