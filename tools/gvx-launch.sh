#!/bin/sh
# gvx-launch [startgvx switches] - start GlobalView from this install (installed by
# tools/activate.sh as native/gvx-launch; install.sh's startgvx command runs it).
#
# Starts the session services (native/gvx-services.sh: XNS, SDS Genesis), then startgvx
# with a Solaris-like environment.  The display, keyboard and virtual printer are set up
# by the gvx wrapper (native/gvx-display.sh).
#
#   DISPLAY     X display (macOS: XQuartz is started when none is set)
#   GVX_VPS     PCR virtual processors (psrinfo CPUs); default 1
#   GVX_TRACE   runtime tracing (syscalls,signals,files,thunks,calls,windows,mmap)
#   GVX_LOG     runtime log file (default <install>/opt/XSoft/logs/gvxport.log)
#   GVX_STANDALONE=yes, GVX_XNS_DOMAIN, GVX_XNS_ORG, GVX_XNS_ROUTER: see gvx-services.sh
#   (the xnsup domain and organization are in [XNSup] in xnskernel.cfg)
#   startgvx -fileservice: administration of the XNS File Service (if installed)
#   startgvx -services: the terminal Services Executive (if Shared Document Services are installed)
OPT=@OPT@
NATIVE=$OPT/GVX/native
. "$NATIVE/gvx-env.sh"
. "$NATIVE/gvx-xns-config.sh"
# startgvx -fileservice: the XNS File Service's administration (the 58adm terminal
# interface the xnsadm account gets on Solaris: Logon, Enable, Register Server, Installer,
# Install Service, Start Services, File Service, Create Volume, Add File Drawer ...)
if [ "$1" = -fileservice ]; then
    BS=$GVX_INSTALL_ROOT/scsx/bs5800
    [ -x "$BS/bin/58adm" ] || { echo "startgvx: the XNS File Service is not installed" >&2; exit 1; }
    sh "$NATIVE/gvx-services.sh" >/dev/null || exit 1
    . "$NATIVE/gvx-env.sh"
    gvx_xns_settings "$GVX_INSTALL_ROOT"
    cd "$BS" || exit 1
    # as xnsadm (uid/gid 580 in GlobalView's accounts), with its .login's settings
    exec env HOME="$BS" USER=xnsadm LOGNAME=xnsadm TERM=${TERM:-ansi} RECURS=YES \
        BS5800_HOME="$BS" XNS=/usr/new/xns NLSPATH="$BS/adm/cmds/ROOT" GVX_READ_ORIGINALS=/scsx \
        BS5800_DEF_DOM="$XNS_DOMAIN" BS5800_DEF_ORG="$XNS_ORG" \
        PATH="$BS/vcs:$BS/bin:$GVX_INSTALL_ROOT/usr/local/sunos/bin:/usr/bin:/bin:." \
        GVX_VCRED=580:580:580:580 GVX_LOG="$OPT/logs/fileservice.log" "$BS/bin/58adm"
fi
# startgvx -services [server/service]: the terminal Services Executive (SEtty) of Shared
# Document Services: the commands of the Service Executive icon (Clearinghouse, Mail and
# Print Service) from a terminal; GlobalView has to be running
if [ "$1" = -services ]; then
    [ -x "$OPT/SDS/bin/setty" ] || { echo "startgvx: Shared Document Services are not installed" >&2; exit 1; }
    shift
    cd / && GVX_LOG="${GVX_LOG:-$OPT/logs/setty.log}" exec "$OPT/SDS/bin/setty" "$@"
fi
if [ -z "$DISPLAY" ] && [ "$(uname -s)" = Darwin ]; then
    open -a XQuartz 2>/dev/null
    DISPLAY=:0
    i=0; while ! xdpyinfo >/dev/null 2>&1 && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
fi
[ -n "$DISPLAY" ] || { echo "startgvx: no X display (set DISPLAY)" >&2; exit 1; }
case " $* " in *" -cleanup "*) ;; *)
    [ -s "$OPT/License/license.dat" ] || {
        echo "startgvx: no GlobalView license is installed; install yours with install.sh --license FILE" >&2; exit 1; } ;;
esac
sh "$NATIVE/gvx-services.sh" || exit 1
SYS=; [ "$GVX_INSTALL_MODE" = relocatable ] && SYS=$GVX_INSTALL_ROOT
cd "${HOME:-/}" 2>/dev/null || cd /
run_startgvx() {
    env SHELL=/bin/csh LANG=C OPENWINHOME=$SYS/usr/openwin \
        PATH=$SYS/usr/local/sunos/bin:/usr/bin:/bin:/usr/sbin:$SYS/usr/openwin/bin:$OPT/bin \
        DISPLAY=$DISPLAY GVX_VPS=${GVX_VPS:-1} GVX_LOG=${GVX_LOG:-$OPT/logs/gvxport.log} \
        /bin/csh -f $OPT/bin/startgvx "$@"
}
case " $* " in *" -cleanup "*) ;; *)
    exec env SHELL=/bin/csh LANG=C OPENWINHOME=$SYS/usr/openwin \
        PATH=$SYS/usr/local/sunos/bin:/usr/bin:/bin:/usr/sbin:$SYS/usr/openwin/bin:$OPT/bin \
        DISPLAY=$DISPLAY GVX_VPS=${GVX_VPS:-1} GVX_LOG=${GVX_LOG:-$OPT/logs/gvxport.log} \
        /bin/csh -f $OPT/bin/startgvx "$@" ;;
esac
# gvx.initiator -cleanup asks for confirmation and, reading end-of-file (no terminal: run
# from a script, nohup, </dev/null), asks again forever at full CPU with endless output:
# without a terminal, answer yes
if [ -t 0 ]; then
    run_startgvx "$@"
else
    yes y 2>/dev/null | run_startgvx "$@"
fi
# startgvx -cleanup: Xerox's XWSCleanup kills the processes of the xwssysu account, which
# GlobalView's processes are not (they are the user's); stop this install's that are left
# (the XNS services and the File Service stay up between sessions; -cleanup: see below)
rc=$?
re=$(printf '%s' "$OPT" | sed 's/[][\\.^$*+?(){}|]/\\&/g')
for p in "$re/GVX/+system/bin/GVXPackage" "$re/GVX/+bin/gvx\\.initiator" "$re/GVX/+system/bin/XWSScript"; do
    pkill -TERM -u "$(id -u)" -f "$p" 2>/dev/null
done
sleep 2
for p in "$re/GVX/+system/bin/GVXPackage" "$re/GVX/+bin/gvx\\.initiator" "$re/GVX/+system/bin/XWSScript"; do
    pkill -KILL -u "$(id -u)" -f "$p" 2>/dev/null
done
# and the display proxy and the virtual printer, which GlobalView's last session started
pkill -TERM -u "$(id -u)" -f "$re/GVX/+native/(x8proxy|gvx-printd\\.py)" 2>/dev/null
rm -f /tmp/.gvx-x8proxy.$(id -u) /tmp/.gvx-x8proxy.$(id -u).out /tmp/.gvx-printd.$(id -u).pid
# -cleanup also stops the services of this install that otherwise stay up between
# sessions; the next start brings them up again.  First the XNS File Service (58boot's
# server px2.v2, the VCS processes, an open 58adm), then the XNS daemons (xnsstart,
# tihelper, ...), then xnskernel, which they talk to.
case " $* " in *" -cleanup "*)
    stop() {   # stop NAME PATTERN
        pgrep -u "$(id -u)" -f "$2" >/dev/null 2>&1 || return 0
        pkill -TERM -u "$(id -u)" -f "$2" 2>/dev/null
        i=0; while pgrep -u "$(id -u)" -f "$2" >/dev/null 2>&1 && [ $i -lt 5 ]; do sleep 1; i=$((i+1)); done
        pkill -KILL -u "$(id -u)" -f "$2" 2>/dev/null   # (xnsstart ignores SIGTERM)
        echo "XNS: $1 stopped"
    }
    stop "File Service" "$(printf '%s' "${GVX_INSTALL_ROOT%/}" | sed 's/[][\\.^$*+?(){}|]/\\&/g')/+(scsx|opt/+XSoft/+SDS/+scsx)/+bs5800/"
    stop "services" "$re/Comm/+bin/"
    stop "xnskernel" "$re/GVX/+native/xnskernel" ;;
esac
exit $rc
