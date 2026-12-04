#!/bin/sh
# gvx-printers.sh - keep GlobalView's view of the Solaris LP printer list in step with the
# host.  GlobalView's UNIX Printing lists the printers in /etc/lp/printers/<name>/ (and
# shows each one's comment file); the runtime resolves that path to
# /opt/XSoft/GVX/lp/printers/.  The printer names and states GlobalView shows come from
# lpsched's status file /var/spool/lp/system/pstatus (resolved to /opt/XSoft/GVX/lp/pstatus):
# one record per printer, its name on the first line and "enabled accepting" on the
# second, records separated by a line starting with '+'.  This script puts there
#   GlobalView_PDF   the virtual destination: the job becomes a PDF offered to the host's
#                    print dialog, or saved to the Desktop (tools/gvx-lp.py)
#   every printer the host's CUPS knows (lpstat), printed through the host's lp.
# Printers it added earlier and the host no longer has are removed.  Installed as
# /opt/XSoft/GVX/native/gvx-printers.sh; run by tools/activate.sh and the gvx wrapper.
lp=${1:-/opt/XSoft/GVX/lp}
d=$lp/printers
mkdir -p "$d" 2>/dev/null || exit 0
[ -w "$d" ] || exit 0
add() {   # name comment
    mkdir -p "$d/$1" && echo "$2" > "$d/$1/comment" && touch "$d/$1/.gvx-host"
    printf 'Banner: optional\nContent types: postscript,simple\nPrinter type: PS\nInterface: /usr/lib/lp/model/standard\n' > "$d/$1/configuration"
}
add GlobalView_PDF "PDF through the host print dialog"
host=
if command -v lpstat >/dev/null 2>&1; then
    host=`lpstat -e 2>/dev/null || lpstat -a 2>/dev/null | awk '{print $1}'`
fi
for p in $host; do
    case "$p" in */*|.*|GlobalView_PDF) continue;; esac
    add "$p" "Host printer $p"
done
for e in "$d"/*; do
    n=`basename "$e"`
    [ -f "$e/.gvx-host" ] || continue
    [ "$n" = GlobalView_PDF ] && continue
    case " `echo $host` " in *" $n "*) ;; *) rm -rf "$e";; esac
done
tmp=$lp/pstatus.$$
for e in "$d"/*; do
    [ -d "$e" ] && printf '%s\nenabled accepting\n+\n' "`basename "$e"`"
done > "$tmp" && chmod 644 "$tmp" && mv -f "$tmp" "$lp/pstatus"
exit 0
