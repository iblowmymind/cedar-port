#!/bin/sh
# restartgvx.sh [TAG] - development helper: stop any running GlobalView, keep the previous
# logs as *.TAG, clean up IPC/lock state (gvx -cleanup) and start GVX again in the
# background via rungvx.sh (GVX_TRACE / GVX_BREAK / GVX_VPS are passed through).
TAG=${1:-prev}
HERE=$(cd "$(dirname "$0")" && pwd)
pkill -9 -f 'GVXPackage -vp' 2>/dev/null
pkill -9 -f '/opt/XSoft/GVX/native/exec-' 2>/dev/null
sleep 1
# activate first: after a reboot /opt/XSoft is not mounted yet
sh "$HERE/activate.sh" "$(dirname "$(readlink -f /xws)")" >/dev/null 2>&1 || true
cd /opt/XSoft/logs || exit 1
for f in gvxport.log pcr.log; do [ -f $f ] && mv $f $f.$TAG; done
yes y | env -i HOME=/ PATH=/usr/local/sunos/bin:/usr/bin:/bin:/usr/sbin:/opt/XSoft/bin DISPLAY=${DISPLAY:-:0} TERM=xterm \
    /opt/XSoft/bin/gvx -cleanup >/dev/null 2>&1
setsid "$HERE/rungvx.sh" > /tmp/rungvx.out 2>&1 < /dev/null &
echo "GVX restarted (pid $!); logs in /opt/XSoft/logs"
