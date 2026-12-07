#!/bin/sh
# gvx-services.sh - per-session services of a GlobalView install (installed by
# tools/activate.sh as native/gvx-services.sh; run by native/gvx-launch, and by activation in
# system mode): what booting a Solaris workstation with GlobalView installed starts.
#
#   - xnskernel, the STREAMS host for the Solaris XNS drivers (what loading them into the
#     kernel at boot does on Solaris; built by tools/build_xnskernel.py)
#   - the XNS userland, as /opt/XSoft/Comm/bin/xnssetup.csh configures it on Solaris: an
#     xnsup script (from xnsup.awk) that starts xnsstart on the network interface and
#     tihelper with the default domain and organization.  The loopback interface "le0"
#     served by xnskernel stands in for the Ethernet; xnskernel loads install.ap itself, so
#     autopush(1M) has nothing left to do.
#   - Shared Document Services: the Genesis file (first Clearinghouse on this network); the
#     Clearinghouse itself is then initialized from GlobalView (Initialize Network)
#
# The xnsup domain and organization come from [XNSup] in xnskernel.cfg (default Home /
# Xerox); GVX_XNS_DOMAIN / GVX_XNS_ORG override them.  GVX_STANDALONE=yes (no network:
# boot switch U), GVX_XNS_ROUTER=no (another workstation routes), GVX_XNSK_TRACE.
OPT=@OPT@
ROOT=@ROOT@
NATIVE=$OPT/GVX/native
[ -f "$NATIVE/gvx-env.sh" ] && . "$NATIVE/gvx-env.sh"
. "$NATIVE/gvx-xns-config.sh"
LOGS=$OPT/logs
# (macOS has no setsid, and its nohup refuses to run outside a login session)
detach() {
    if command -v setsid >/dev/null 2>&1; then setsid "$@"
    elif command -v perl >/dev/null 2>&1; then perl -MPOSIX -e 'setsid(); $SIG{HUP} = "IGNORE"; exec @ARGV or exit 127' "$@"
    else nohup "$@"; fi
}

# Standalone: a standalone install (XIST "XNS: no") appends boot switch U, which keeps the
# network services (CHNameToAddrMapper, ...) from initialising; Initialize Network then
# crashes on the never-built mapper cache.  With the XNS stack running here, boot without
# it.  GVX_STANDALONE=yes keeps (or restores) the standalone configuration instead.
SW=$OPT/GVX/system/bwsdata/DefaultStartupSW.data
if [ -f "$SW" ]; then
    if [ "${GVX_STANDALONE:-no}" = yes ]; then
        if ! grep -q U "$SW"; then
            printf '%sU\n' "$(tr -d '\n' < "$SW")" > "$SW.tmp" && cat "$SW.tmp" > "$SW" && rm -f "$SW.tmp"
            echo "GVX: standalone configuration (boot switch U): $(cat "$SW")"
        fi
    elif grep -q U "$SW"; then
        tr -d U < "$SW" > "$SW.tmp" && cat "$SW.tmp" > "$SW" && rm -f "$SW.tmp"
        echo "XNS: boot switch U (standalone) removed: $(cat "$SW")"
    fi
fi
[ "${GVX_STANDALONE:-no}" = yes ] && exit 0

[ -x "$NATIVE/xnskernel" ] && [ -d "$ROOT/kernel/drv" ] || exit 0
SOCK=${GVX_XNSK_SOCKET:-/tmp/.xnskernel}
ME=$(id -u)
for i in 1 2 3 4 5; do   # a host that is shutting down
    [ -S $SOCK ] || ! pgrep -u $ME -x xnskernel >/dev/null 2>&1 || break; sleep 1
done
COMM=$OPT/Comm/bin
if ! pgrep -u $ME -x xnskernel >/dev/null 2>&1; then
    # XNS daemons bound to an earlier host (they ignore SIGTERM, like on Solaris)
    pkill -9 -u $ME -f "$COMM/(xnsstart|tihelper)" 2>/dev/null || true
    GVX_TRACE=${GVX_XNSK_TRACE:-} GVX_LOG=$LOGS/xnskernel.log "$NATIVE/xnskernel" \
        -d "$ROOT/kernel/drv" -a "$COMM/install.ap" </dev/null >/dev/null 2>&1 || {
        echo "error: xnskernel did not start:" >&2
        grep 'xnsk: ' "$LOGS/xnskernel.log" 2>/dev/null | tail -3 >&2
        exit 1
    }
fi
gvx_xns_settings "$ROOT"
# xnsstart -r enables XNS routing (xr_allow_routing 1): this workstation is the internetwork
# router of its (loopback) network.  SDS init_genesis makes the Genesis file say
# IsGenesis:TRUE, with the router's network number, only on a router, and the first
# Clearinghouse ("Initialize Network") needs it.  GVX_XNS_ROUTER=no leaves routing off
# (another workstation routes; this one joins its Clearinghouse).
# (xnsstart reads -r only as its first argument)
XNS_RFLAG='-r '; [ "${GVX_XNS_ROUTER:-yes}" = no ] && XNS_RFLAG=
if [ -f $COMM/xnsup.awk ]; then
    tin=/tmp/xnsup-in.$$; tout=/tmp/xnsup-out.$$
    printf '0 le \n%s\n%s\n' "$XNS_DOMAIN" "$XNS_ORG" > $tin
    awk -f $COMM/xnsup.awk $tin | sed "s|^$COMM/xnsstart |&$XNS_RFLAG|" > $tout
    if ! cmp -s $tout $COMM/xnsup 2>/dev/null; then
        cat $tout > $COMM/xnsup && chmod 755 $COMM/xnsup
    fi
    rm -f $tin $tout
fi
if [ -x $COMM/xnsup ] && ! pgrep -u $ME -f "$COMM/tihelper" >/dev/null 2>&1; then
    # (GVX_XNSUP_TRACE: runtime tracing for the XNS helpers alone, e.g. syscalls,files)
    (cd / && GVX_TRACE=${GVX_XNSUP_TRACE:-$GVX_TRACE} GVX_LOG=$LOGS/xnsup.log detach /bin/csh -f $COMM/xnsup </dev/null >>$LOGS/xnsup.log 2>&1 &)
    echo "XNS: xnsup started (domain $XNS_DOMAIN, organization $XNS_ORG; log $LOGS/xnsup.log)"
fi
# GVX needs the TI variables tihelper sets (ti_init_info) before it starts
i=0; while [ $i -lt 30 ]; do pgrep -u $ME -f "$COMM/tihelper" >/dev/null 2>&1 && break; sleep 1; i=$((i+1)); done
pgrep -u $ME -f "$COMM/tihelper" >/dev/null 2>&1 || echo "warning: tihelper is not running; see $LOGS/xnsup.log"
# (a Genesis file written while routing was off has no network number: redo it)
G=$OPT/SDS/system/Genesis
grep -q '^NetworkNumber:H' $G 2>/dev/null && [ -n "$XNS_RFLAG" ] && rm -f $G
if [ -x $OPT/SDS/bin/init_genesis ] && [ ! -f $G ]; then
    (cd / && GVX_LOG=$LOGS/init_genesis.log $OPT/SDS/bin/init_genesis) &&
        echo "SDS: Genesis file created ($(grep NetworkNumber $G))"
fi
# The XNS File Service (SDS fsCell: the Siemens BS5800 Courier server, /scsx/bs5800), when
# installed: what scsxpost and the boot scripts do on Solaris.  The permission list is
# applied once (fixval), then 58boot starts the server (px2.v2).  Administration is the
# 58adm terminal interface of the xnsadm account: gvx-fileservice.  GVX_FILESERVICE=no
# leaves it off.
BS=$ROOT/scsx/bs5800
sparc_elf() { [ "$(od -An -tx1 -j18 -N2 "$1" 2>/dev/null | tr -d ' \n')" = 0002 ]; }   # e_machine SPARC
if [ -x "$BS/bin/58boot" ] && [ -x "$BS/bin/px2.v2" ] && ! sparc_elf "$BS/bin/px2.v2" && [ "${GVX_FILESERVICE:-yes}" != no ]; then
    if ! pgrep -u $ME -f "$BS/bin/px2.v2" >/dev/null 2>&1; then
        SOLSH=$ROOT/usr/local/sunos/bin/sh; [ -x "$SOLSH" ] || SOLSH=/bin/sh
        # (its integrity checks read the SPARC originals of the programs: see the runtime)
        export BS5800_HOME=$BS XNS=/usr/new/xns NLSPATH=$BS/adm/cmds/ROOT GVX_READ_ORIGINALS=/scsx
        export BS5800_DEF_DOM="$XNS_DOMAIN" BS5800_DEF_ORG="$XNS_ORG"
        # (the perm list names its Solaris directory: /etc/perms, through the install root)
        PERMS=/etc/perms/bs5800; [ -n "$GVX_ROOT" ] || PERMS=$ROOT/etc/perms/bs5800
        # (the perm list's ./tmp/init.root: the installer's /tmp copy; /tmp is the host's)
        [ -f /tmp/init.root ] || cp -p "$ROOT/tmp/init.root" /tmp/init.root 2>/dev/null
        if [ ! -f "$BS/.gvx-fixval" ] && [ -x "$BS/etc/fixval" ]; then
            (cd / && GVX_LOG=$LOGS/fileservice.log "$BS/etc/fixval" "$PERMS" &&
                GVX_LOG=$LOGS/fileservice.log "$BS/etc/fixval" -l "$PERMS") >>$LOGS/fileservice.log 2>&1 &&
                touch "$BS/.gvx-fixval"
        fi
        (cd "$BS" && GVX_LOG=$LOGS/fileservice.log detach "$SOLSH" bin/58boot </dev/null >>$LOGS/fileservice.log 2>&1 &)
        echo "XNS: File Service started (log $LOGS/fileservice.log; administration: gvx-fileservice)"
    fi
fi
exit 0
