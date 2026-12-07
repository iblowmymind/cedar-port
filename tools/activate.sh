#!/bin/sh
# activate.sh ROOT - make a mock-installed GVX tree live on this host.
#
# Two modes:
#   system       (Linux, run as root; GVX_INSTALL_MODE=system) - the way the XIST installer
#                leaves a Solaris system: /opt/XSoft (a bind mount of ROOT/opt/XSoft) and the
#                /XSoft, /xws, /wfw, /online, /nal links, the xwssysu/xwssysg account (26784),
#                the Solaris commands the GVX scripts call (/usr/sbin/psrinfo, ...) and a
#                binfmt_misc handler for SPARC executables.
#   relocatable  (macOS, or Linux as an ordinary user; GVX_INSTALL_MODE=relocatable) -
#                nothing outside ROOT changes.  Translated programs see the Solaris paths
#                through the runtime's GVX_ROOT overlay; the host-run scripts in ROOT are
#                rewritten to ROOT/... paths (tools/relocate.py); the Solaris commands live in
#                ROOT/usr/...; the runtime runs SPARC executables through sparcexec itself.
#
# GlobalView is started with ROOT/opt/XSoft/GVX/native/gvx-launch (install.sh puts a
# startgvx wrapper for it on PATH), which runs native/gvx-services.sh first: the XNS
# STREAMS host and daemons and the SDS Genesis file, per session.  In system mode
# activation runs gvx-services.sh too (GVX_NO_SERVICES=yes skips it).
set -e
ROOT=$(cd "${1:?usage: activate.sh ROOT}" && pwd)
REPO=$(cd "$(dirname "$0")/.." && pwd)
case "$(uname -s)" in Darwin) OS=macos ;; *) OS=linux ;; esac
MODE=${GVX_INSTALL_MODE:-}
if [ -z "$MODE" ]; then
    if [ $OS = linux ] && [ "$(id -u)" = 0 ]; then MODE=system; else MODE=relocatable; fi
fi
if [ $MODE = system ]; then
    OPT=/opt/XSoft   # where host commands find the install
    SYS=             # prefix of the Solaris commands (/usr/sbin/psrinfo ...)
else
    OPT=$ROOT/opt/XSoft
    SYS=$ROOT
fi
NATIVE="$ROOT/opt/XSoft/GVX/native"
mkdir -p "$NATIVE" "$ROOT/opt/XSoft/logs"
chmod 1777 "$NATIVE" 2>/dev/null || true
chmod 1777 "$ROOT/opt/XSoft/logs" 2>/dev/null || true
# install a helper script with its install paths filled in
inst() {   # src dst [mode]
    sed -e "s|@OPT@|$OPT|g" -e "s|@NATIVE@|$OPT/GVX/native|g" -e "s|@REPO@|$REPO|g" -e "s|@ROOT@|$ROOT|g" \
        -e "s|@MODE@|$MODE|g" "$1" > "$2.tmp$$" && mv -f "$2.tmp$$" "$2" && chmod "${3:-755}" "$2"
}

# ------------------------------------------------------------------ the Solaris directories
if [ $MODE = system ]; then
    mkdir -p /opt
    # /opt/XSoft must *be* the install (GVX resolves paths with /bin/pwd and expects
    # /opt/XSoft/..., as on Solaris where the installer created a real directory):
    # bind-mount the mock root there; fall back to a symlink if mounting is impossible.
    if mountpoint -q /opt/XSoft 2>/dev/null && [ /opt/XSoft/. -ef "$ROOT/opt/XSoft/." ]; then
        :   # already active (possibly in use by a running GVX)
    else
        if mountpoint -q /opt/XSoft 2>/dev/null; then umount /opt/XSoft; fi
        [ -L /opt/XSoft ] && rm -f /opt/XSoft
        mkdir -p /opt/XSoft
        if ! mount --bind "$ROOT/opt/XSoft" /opt/XSoft 2>/dev/null; then
            rmdir /opt/XSoft && ln -sfn "$ROOT/opt/XSoft" /opt/XSoft
        fi
    fi
    ln -sfn /opt/XSoft /XSoft
    ln -sfn "$ROOT/xws" /xws
    [ -e "$ROOT/opt/XSoft/GVX/msfilters" ] && ln -sfn /opt/XSoft/GVX/msfilters /wfw
    [ -e "$ROOT/opt/XSoft/online" ] && ln -sfn /opt/XSoft/online /online
    [ -e "$ROOT/opt/XSoft/nal" ] && ln -sfn /opt/XSoft/nal /nal
    getent group xwssysg >/dev/null || groupadd -g 26784 xwssysg
    getent passwd xwssysu >/dev/null || useradd -u 26784 -g 26784 -c GVX_User -d /tmp -s /bin/csh xwssysu
else
    # the same links inside ROOT (seen through the overlay)
    ln -sfn opt/XSoft "$ROOT/XSoft"
    [ -e "$ROOT/opt/XSoft/GVX/msfilters" ] && ln -sfn opt/XSoft/GVX/msfilters "$ROOT/wfw"
    [ -e "$ROOT/opt/XSoft/online" ] && ln -sfn opt/XSoft/online "$ROOT/online"
    [ -e "$ROOT/opt/XSoft/nal" ] && ln -sfn opt/XSoft/nal "$ROOT/nal"
    # (GlobalView's /etc/passwd and /etc/group are synthesized by the runtime: the Solaris
    # and GlobalView accounts, xwssysu/xwssysg included, plus the invoking user and group;
    # files left here by older activations are not used)
    rm -f "$ROOT/etc/passwd" "$ROOT/etc/group"
fi

# ------------------------------------------------------------------ Solaris commands
# OpenWindows location used by startgvx/XWSScript
mkdir -p "$SYS/usr/openwin/bin" "$SYS/usr/openwin/lib" "$SYS/usr/sbin" "$SYS/usr/local/sunos/bin"
for t in xhost xrdb xset xmodmap; do
    p=$(command -v $t || true)
    # (macOS: XQuartz's X11 commands are in /opt/X11/bin, which a non-login shell may not have on PATH)
    [ -z "$p" ] && [ -x /opt/X11/bin/$t ] && p=/opt/X11/bin/$t
    [ -n "$p" ] && ln -sfn "$p" "$SYS/usr/openwin/bin/$t"
done

# psrinfo: XWSScript starts one PCR virtual processor per on-line CPU
cat > "$SYS/usr/sbin/psrinfo" <<'EOF'
#!/bin/sh
n=${GVX_VPS:-$(nproc 2>/dev/null || /usr/sbin/sysctl -n hw.ncpu 2>/dev/null || echo 1)}
i=0
while [ $i -lt $n ]; do
    echo "$i	on-line   since 01/01/98 00:00:00"
    i=$((i+1))
done
EOF
chmod 755 "$SYS/usr/sbin/psrinfo"

# swap: Solaris "swap -s" summary (gvx checks for >= 65000 KB available virtual swap)
cat > "$SYS/usr/sbin/swap" <<'SWAPEOF'
#!/bin/sh
# Solaris swap(1M) emulation: -s summary and -l listing
if [ -r /proc/meminfo ]; then
    case "$1" in
    -l) awk '/SwapTotal/{t=$2}/SwapFree/{f=$2}END{print "swapfile             dev  swaplo blocks   free";
         printf "/dev/swap            0,0      16 %d %d\n", t*2, f*2}' /proc/meminfo ;;
    *)  awk '/MemTotal/{mt=$2}/MemAvailable/{ma=$2}/MemFree/{mf=$2}/^Cached/{c=$2}/SwapTotal/{st=$2}/SwapFree/{sf=$2}
         END{if(!ma)ma=mf+c; used=(mt-ma)+(st-sf); avail=ma+sf;
             if(avail>2097151)avail=2097151;   # (see the macOS branch)
             printf "total: %dk bytes allocated + %dk reserved = %dk used, %dk available\n", used*3/4, used/4, used, avail}' /proc/meminfo ;;
    esac
else   # macOS (no /proc/meminfo, no free): swap files are added on demand, so "available" is
       # the reclaimable memory (vm_stat: free + inactive + speculative pages) plus the free
       # swap (vm.swapusage), and at least the physical memory (hw.memsize)
    PATH=$PATH:/usr/sbin:/usr/bin
    mt=$(sysctl -n hw.memsize 2>/dev/null) || mt=
    mt=$(( ${mt:-1073741824} / 1024 ))
    ma=$(vm_stat 2>/dev/null | awk '/page size of/{ps=$(NF-1)}
         /^Pages (free|inactive|speculative):/{n+=$NF}END{printf "%d\n", n*(ps?ps:4096)/1024}')
    # "total = 2048.00M  used = 1024.50M  free = 1023.50M  (encrypted)" -> KB
    read st su sf <<EOF
$(sysctl -n vm.swapusage 2>/dev/null | awk '{for(i=1;i<NF;i++)if($i=="="){v=$(i+1);k=v+0;
    if(v~/G$/)k*=1048576;else if(v~/M$/)k*=1024;else if(v!~/K$/)k/=1024;printf "%d ",k}}')
EOF
    st=${st:-0} sf=${sf:-0} ma=${ma:-0}
    [ "$ma" -le "$mt" ] || ma=$mt
    used=$((mt - ma + st - sf)) avail=$((ma + sf))
    [ "$avail" -ge "$mt" ] || avail=$mt
    # GlobalView's logon takes a large figure for none ("16777216k available", on a 16 GB
    # machine: "WARNING - This Workstation has less than 10000 disk swap pages available");
    # stay below 2 GB
    [ "$avail" -le 2097151 ] || avail=2097151
    case "$1" in
    -l) echo "swapfile             dev  swaplo blocks   free"; echo "/dev/swap            0,0      16 $((st*2)) $((sf*2))" ;;
    *)  echo "total: $((used*3/4))k bytes allocated + $((used/4))k reserved = ${used}k used, ${avail}k available" ;;
    esac
fi
SWAPEOF
chmod 755 "$SYS/usr/sbin/swap"

# autopush(1M): the xnskernel STREAMS host applies autopush configurations itself
if [ ! -x "$SYS/usr/sbin/autopush" ] || grep -q xnskernel "$SYS/usr/sbin/autopush" 2>/dev/null; then
    printf '#!/bin/sh\n# autopush(1M): the xnskernel STREAMS host applies autopush configurations itself\nexit 0\n' > "$SYS/usr/sbin/autopush"
    chmod 755 "$SYS/usr/sbin/autopush"
fi

# Solaris-format commands that the GVX shell scripts parse (first on GVX's PATH)
cat > "$SYS/usr/local/sunos/bin/ipcs" <<'IPCSEOF'
#!/bin/sh
# Solaris ipcs(1) output format ("T ID KEY MODE OWNER GROUP ..."), as parsed by XWSScript
[ -d /proc/sysvipc ] || exec /usr/bin/ipcs "$@"   # BSD (macOS) ipcs prints the Solaris format
echo "IPC status from <running system> as of `date`"
echo "T         ID      KEY        MODE        OWNER    GROUP"
echo "Shared Memory:"
awk 'NR>1 {printf "m %10d 0x%08x --rw-rw-rw- %8s %8s %d\n", $2, $1, $8, $9, $4}' /proc/sysvipc/shm |
while read t id key mode uid gid sz; do
    echo "$t $id $key $mode `getent passwd $uid | cut -d: -f1` `getent group $gid | cut -d: -f1` $sz"
done
echo "Semaphores:"
awk 'NR>1 {printf "s %10d 0x%08x --ra-ra-ra- %8s %8s %d\n", $2, $1, $5, $6, $4}' /proc/sysvipc/sem |
while read t id key mode uid gid n; do
    echo "$t $id $key $mode `getent passwd $uid | cut -d: -f1` `getent group $gid | cut -d: -f1` $n"
done
IPCSEOF
chmod 755 "$SYS/usr/local/sunos/bin/ipcs"
# XWSScript and XWSCleanup split ps/ipcs lines with "set $line": on an empty line (macOS's
# ipcs prints them) that lists every shell variable, into pcr.log and the terminal.
# "set -- $line" splits the same way and does not.
python3 - "$ROOT/opt/XSoft/GVX/system/bin/XWSScript" "$ROOT/opt/XSoft/GVX/system/bin/XWSCleanup" <<'SETEOF'
import os, re, sys
for p in sys.argv[1:]:
    if not os.path.isfile(p):
        continue
    t = open(p, 'rb').read().decode('latin1')
    n = re.sub(r'(?m)^(\s*)set \$line\s*$', r'\1set -- $line', t)
    if n != t:
        mode = os.stat(p).st_mode & 0o7777
        os.chmod(p, mode | 0o200)
        open(p, 'wb').write(n.encode('latin1'))
        os.chmod(p, mode)
SETEOF

# Solaris date(1) for translated programs: xnstime -s runs "date mmddHHMM[[cc]yy]" to set
# the clock from the XNS time service.  The host clock is kept (it is the time source the
# loopback XNS network serves anyway); the request is only logged.  xnstime 1.x formats the
# year as tm_year, so 2000 and later arrive as 3 digits (126 = 2026).
cat > "$SYS/usr/local/sunos/bin/date" <<DATEEOF
#!/bin/sh
case "\$1" in
[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]*)
    echo "\$(/bin/date +%T) date: clock set request '\$1' from \$(ps -o comm= -p \$PPID 2>/dev/null) ignored; host clock: \$(/bin/date)" >> $OPT/logs/date.log 2>/dev/null
    /bin/date
    exit 0 ;;
esac
exec /bin/date "\$@"
DATEEOF
chmod 755 "$SYS/usr/local/sunos/bin/date"

# Solaris /bin/sh (Bourne shell) semantics for "sh -c" commands spawned by GVX: a failing
# special built-in such as cd aborts the non-interactive shell.  The runtime runs this in
# place of /bin/sh for translated programs.  (dash: Linux, and macOS 10.15 and later)
SH=/bin/dash; [ -x $SH ] || SH=/bin/sh
cat > "$SYS/usr/local/sunos/bin/sh" <<SHEOF
#!$SH
if [ "\$1" = "-c" ] && [ \$# -ge 2 ]; then
    shift; __solaris_cmd=\$1; shift; export __solaris_cmd
    # (Solaris /bin is /usr/bin: popen("/bin/tty"), "/bin/grep ... | /bin/cut ..." where the
    # host keeps the command in /usr/bin)
    case \$__solaris_cmd in */bin/*)
        for __c in \$(printf '%s\n' "\$__solaris_cmd" | grep -oE '(^|[|;&(] *)/bin/[A-Za-z0-9_.-]+' | sed 's:.*/bin/:/bin/:' | sort -u); do
            [ -x "\$__c" ] || [ ! -x "/usr\$__c" ] ||
                __solaris_cmd=\$(printf '%s\n' "\$__solaris_cmd" | sed -E "s:(^|[|;&(] *)\$__c( |\\\$):\\1/usr\$__c\\2:g")
        done;;
    esac
    exec $SH -c 'cd() { command cd "\$@" || exit 1; }; unset -f __x 2>/dev/null; eval "\$__solaris_cmd"' sh "\$@"
fi
exec $SH "\$@"
SHEOF
chmod 755 "$SYS/usr/local/sunos/bin/sh"

# cp and mv for the scripts of translated products that move their own programs about
# (the File Service's Install Service copies p10.v5 and fsadm5 out of FS, Start Services
# renames _p10.v5): the SPARC original of a translated program (ROOT/.sparc-originals,
# which the integrity checks read: GVX_READ_ORIGINALS in the runtime) goes with it.
for t in cp mv; do
cat > "$SYS/usr/local/sunos/bin/$t" <<CPEOF
#!/bin/sh
T=/bin/$t; [ -x \$T ] || T=/usr/bin/$t
\$T "\$@" || exit \$?
R=\$(cd "$SYS" 2>/dev/null && pwd -P) || exit 0
O=\$R/.sparc-originals; [ -d "\$O" ] || exit 0
ab() { __d=\$(cd "\$(dirname "\$1")" 2>/dev/null && pwd -P) && echo "\$__d/\$(basename "\$1")"; }
P=; for d; do case $t\$d in cp-*p*) P=-p;; esac; done
n=\$#
for s; do
    n=\$((n - 1)); [ \$n -gt 0 ] || break
    case \$s in -*) continue;; esac
    if [ -d "\$d" ]; then dd=\$d/\$(basename "\$s"); else dd=\$d; fi
    sa=\$(ab "\$s") && da=\$(ab "\$dd") || continue
    case \$da in "\$R"/*) ;; *) continue;; esac
    do=\$O\${da#"\$R"}
    case \$sa in "\$R"/*) so=\$O\${sa#"\$R"};; *) so=;; esac
    if [ -n "\$so" ] && [ -f "\$so" ]; then
        mkdir -p "\$(dirname "\$do")" && \$T \$P "\$so" "\$do" 2>/dev/null
    elif [ -f "\$do" ] && [ -f "\$dd" ]; then
        rm -f "\$do"
    fi
done
exit 0
CPEOF
chmod 755 "$SYS/usr/local/sunos/bin/$t"
done

# stale PCR symbol-table files and module registries from earlier runs
rm -f /tmp/ILsymtab.pid* /tmp/.gvxmods.* /tmp/.gvxmod-* 2>/dev/null || true

# ------------------------------------------------------------------ native helpers
# native code cache for PCR loadable modules (applications): filled ahead of time by
# tools/modport.py scan, and on demand by the runtime through the modport wrapper
cat > "$NATIVE/modport" <<MODEOF
#!/bin/sh
# translate one SPARC relocatable (file offset size out.so) into native code
exec python3 $REPO/tools/modport.py one "\$@"
MODEOF
chmod 755 "$NATIVE/modport"

# install environment for the launcher and the helpers
{
    echo "# generated by tools/activate.sh"
    echo "GVX_INSTALL_ROOT='$ROOT'; GVX_OPT='$OPT'; GVX_INSTALL_MODE='$MODE'"
    if [ $MODE = relocatable ]; then
        echo "GVX_ROOT='$ROOT'; export GVX_ROOT"
        [ "$(id -u)" != 0 ] && echo "GVX_FAKEROOT=1; export GVX_FAKEROOT   # virtual Solaris uids (runtime)"
        echo "GVX_XNSK_SOCKET=/tmp/.xnskernel-\$(id -u); export GVX_XNSK_SOCKET   # this user's XNS STREAMS host"
        echo "PATH='$SYS/usr/local/sunos/bin':\$PATH; export PATH"
    fi
    # XNS choices made at installation (the launcher's environment can still override them)
    [ -n "${GVX_STANDALONE:-}" ] && echo ": \${GVX_STANDALONE:=$GVX_STANDALONE}; export GVX_STANDALONE"
    [ -n "${GVX_XNS_DOMAIN:-}" ] && echo ": \${GVX_XNS_DOMAIN:=$GVX_XNS_DOMAIN}; export GVX_XNS_DOMAIN"
    [ -n "${GVX_XNS_ORG:-}" ] && echo ": \${GVX_XNS_ORG:=$GVX_XNS_ORG}; export GVX_XNS_ORG"
    echo "export GVX_INSTALL_ROOT GVX_OPT GVX_INSTALL_MODE"
} > "$NATIVE/gvx-env.sh"

# Keyboard: GVX's keyboard files bind Star keys to vendor X keycodes (Sun, IBM AIX, SGI);
# X.Org uses evdev keycodes, XQuartz macOS virtual keycodes + 8.  Generate descriptions for
# both from the IBM one (typing block and layout from the Sun Type 5 description; see
# tools/mkkeyboard.py); the gvx wrapper selects one (GVX's XR_KEYBOARD) from the server's
# Return keycode (evdev 36, XQuartz 44).  Other servers keep GVX's own detection.
BWS="$ROOT/opt/XSoft/GVX/system/bwsdata"
if [ -f "$BWS/IBMUS101Keyboard.data" ] && [ -f "$BWS/SunType5Keyboard.data" ]; then
    for kb in LinuxPC101:evdev XQuartzMac:xquartz; do
        name=${kb%%:*}; target=${kb#*:}
        out="$BWS/${name}Keyboard.data"
        if ! grep -q 'typing block' "$out" 2>/dev/null || [ "$REPO/tools/mkkeyboard.py" -nt "$out" ]; then
            python3 "$REPO/tools/mkkeyboard.py" "$BWS/IBMUS101Keyboard.data" 'ibm(rs6k-101)' "$out" \
                "$BWS/SunType5Keyboard.data" 'sun(type6)' --target $target >/dev/null || echo "warning: ${name} keyboard file not generated"
            chmod 644 "$out" 2>/dev/null || true
            [ $MODE = system ] && chown "$(stat -c %u:%g "$BWS/IBMUS101Keyboard.data")" "$out" 2>/dev/null || true
        fi
    done
fi
# startgvx turns a local display ":N" into "unix:0", dropping the display number (on a
# Sun the console was always :0).  Keep the number: "unix:N".
SGVX="$ROOT/opt/XSoft/bin/startgvx"
if [ -f "$SGVX" ] && grep -q '^		setenv DISPLAY unix:0$' "$SGVX"; then
    sed 's/^		setenv DISPLAY unix:0$/		setenv DISPLAY "unix$DISPLAY"/' "$SGVX" > "$SGVX.tmp$$" &&
        cat "$SGVX.tmp$$" > "$SGVX" && rm -f "$SGVX.tmp$$"
fi
GVXW="$ROOT/opt/XSoft/GVX/bin/gvx"
# Without Shared Document Services, GVX/bin/gvx is the initiator program itself; the SDS
# installation renames it gvx.initiator and puts a script in its place (which sets
# XWS_PCRARGS).  Do the same, so the display and keyboard setup below have a script to go in.
if [ -f "$GVXW" ] && ! head -c 2 "$GVXW" | grep -q '#!'; then
    mv -f "$GVXW" "$ROOT/opt/XSoft/GVX/bin/gvx.initiator"
    O="$ROOT/.sparc-originals/opt/XSoft/GVX/bin"
    [ -f "$O/gvx" ] && mv -f "$O/gvx" "$O/gvx.initiator"
    printf '#! /bin/sh\nexec /opt/XSoft/GVX/bin/gvx.initiator $*\n' > "$GVXW"
    chmod 755 "$GVXW"
    echo "GVX/bin/gvx: the initiator is gvx.initiator, started by a script (as with SDS)"
fi
# Display: GlobalView 2.x draws for monochrome and 8-bit PseudoColor framebuffers with
# Sun's default colormap (white is pixel 0, black pixel 1) and cannot initialise a 24-bit
# screen.  The gvx wrapper sources native/gvx-display.sh, which on any other display puts
# x8proxy (x8proxy/x8proxy.c) in between: an X protocol proxy presenting an 8-bit
# PseudoColor screen with Sun's colormap, so GlobalView's windows are ordinary windows on
# the user's desktop.  GVX_DISPLAY_MODE=xephyr uses a nested Xephyr screen instead, =no
# leaves $DISPLAY alone.
if [ -f "$REPO/x8proxy/x8proxy.c" ] && { [ ! -x "$NATIVE/x8proxy" ] || [ "$REPO/x8proxy/x8proxy.c" -nt "$NATIVE/x8proxy" ]; }; then
    XF="$(python3 "$REPO/tools/hostcc.py" x11) $(python3 "$REPO/tools/hostcc.py" xau)"
    ${CC:-cc} -O2 -o "$NATIVE/x8proxy" "$REPO/x8proxy/x8proxy.c" $XF || echo "warning: x8proxy did not build (needs a C compiler and libXau)"
fi
inst "$REPO/tools/gvx-display.sh" "$NATIVE/gvx-display.sh" 644
inst "$REPO/tools/gvx-xns-config.sh" "$NATIVE/gvx-xns-config.sh" 644
inst "$REPO/tools/gvx-services.sh" "$NATIVE/gvx-services.sh"
inst "$REPO/tools/gvx-launch.sh" "$NATIVE/gvx-launch"
cp "$REPO/tools/gvx-printd.py" "$REPO/tools/pcl2pdf.py" "$NATIVE/"
# UNIX Printing: the runtime resolves /usr/bin/lp to native/lp (tools/gvx-lp.py, which
# embeds the CD's Xerox Type 1 fonts and prints through the host's lp or to a PDF) and
# /etc/lp/printers/ to GVX/lp/printers (tools/gvx-printers.sh keeps it in step with CUPS).
cp "$REPO/tools/gvx-lp.py" "$NATIVE/"
inst "$REPO/tools/gvx-printers.sh" "$NATIVE/gvx-printers.sh"
printf '#!/bin/sh\nexec %s %s/GVX/native/gvx-lp.py "$@"\n' "$(command -v python3 || echo python3)" "$OPT" > "$NATIVE/lp"
for c in lpstat cancel; do   # the host's CUPS commands when there are any
    printf '#!/bin/sh\nfor p in /usr/bin/%s /usr/local/bin/%s /opt/homebrew/bin/%s; do [ -x "$p" ] && exec "$p" "$@"; done\nexit 0\n' $c $c $c > "$NATIVE/$c"
done
chmod 755 "$NATIVE/lp" "$NATIVE/lpstat" "$NATIVE/cancel"
mkdir -p "$ROOT/opt/XSoft/GVX/lp/printers"
chmod 1777 "$ROOT/opt/XSoft/GVX/lp" "$ROOT/opt/XSoft/GVX/lp/printers" 2>/dev/null || true
sh "$NATIVE/gvx-printers.sh" "$ROOT/opt/XSoft/GVX/lp"
if [ -f "$GVXW" ] && grep -q 'gvx-port: display' "$GVXW" && ! grep -q 'gvx-display.sh' "$GVXW"; then
    # an older inline display block: replace it
    tmpw=$(mktemp)
    awk '/^# gvx-port: display/{skip=1} !skip{print} skip && /^fi$/{skip=0}' "$GVXW" > "$tmpw" && cat "$tmpw" > "$GVXW"
    rm -f "$tmpw"
fi
if [ -f "$GVXW" ] && head -c 2 "$GVXW" | grep -q '#!' && ! grep -q 'gvx-port: display' "$GVXW"; then
    tmpw=$(mktemp)
    awk 'BEGIN{done=0} (/^# gvx-port: keyboard/ || /^exec /) && !done {
      done=1
      print "# gvx-port: display - an 8-bit PseudoColor screen with white = pixel 0 (see tools/activate.sh)"
      print ". /opt/XSoft/GVX/native/gvx-display.sh"} {print}' "$GVXW" > "$tmpw" && cat "$tmpw" > "$GVXW"
    rm -f "$tmpw"
fi
if [ -f "$GVXW" ] && grep -q 'gvx-port: keyboard' "$GVXW" && ! grep -q 'gvx-port: keyboard (3)' "$GVXW"; then
    # the keyboard block of an earlier activation: replace it
    tmpw=$(mktemp)
    awk '/^# gvx-port: keyboard/{skip=1} !skip{print} skip && /^fi$/{skip=0}' "$GVXW" > "$tmpw" && cat "$tmpw" > "$GVXW"
    rm -f "$tmpw"
fi
if [ -f "$GVXW" ] && head -c 2 "$GVXW" | grep -q '#!' && ! grep -q 'gvx-port: keyboard' "$GVXW"; then
    tmpw=$(mktemp)
    # (xmodmap: XQuartz's in /opt/X11/bin; "unix:N" is ":N" to its Xlib)
    awk '/^exec /{print "# gvx-port: keyboard (3) - X.Org evdev and XQuartz servers need generated keyboard files";
                  print "if [ -z \"$XR_KEYBOARD\" ]; then";
                  print "    gvx_km=`PATH=$PATH:/opt/X11/bin xmodmap -display \"${DISPLAY#unix}\" -pke 2>/dev/null`";
                  print "    if echo \"$gvx_km\" | grep -q \"^keycode  *36 = Return\"; then XR_KEYBOARD=LinuxPC101Keyboard.data; export XR_KEYBOARD";
                  print "    elif echo \"$gvx_km\" | grep -q \"^keycode  *44 = Return\"; then XR_KEYBOARD=XQuartzMacKeyboard.data; export XR_KEYBOARD; fi";
                  print "    unset gvx_km";
                  print "fi"} {print}' "$GVXW" > "$tmpw" && cat "$tmpw" > "$GVXW"
    rm -f "$tmpw"
fi

# Local time zone: GlobalView keeps its zone in misc/localTimeZone, an entry of
# misc/localTimeParameters ("name EAST|WEST NORTH|SOUTH hours dststart dstend minutes",
# DST as days of the year).  Describe the host's zone there as "LinuxLocal" and select it,
# so GlobalView shows the host's local time and agrees with the network time server
# (xnskernel announces the same parameters).  Zone names are 10 characters.
LTP="$ROOT/opt/XSoft/GVX/misc/localTimeParameters"
if [ -f "$LTP" ]; then
    python3 - "$LTP" "$ROOT/opt/XSoft/GVX/misc/localTimeZone" <<'TZEOF'
import sys, time
ltp, ltz = sys.argv[1], sys.argv[2]
y = time.localtime().tm_year
days = [time.localtime(time.mktime((y, 1, 1 + d, 12, 0, 0, 0, 0, -1))) for d in range(366)]
std = [t for t in days if t.tm_isdst == 0] or days
off = -time.timezone if not std else std[0].tm_gmtoff
start = end = 0
for d in range(1, len(days)):
    if days[d].tm_isdst > 0 and days[d - 1].tm_isdst <= 0: start = days[d].tm_yday
    if days[d].tm_isdst <= 0 and days[d - 1].tm_isdst > 0: end = days[d].tm_yday
south = start > end > 0
entry = 'LinuxLocal %s %s %02d %03d %03d %02d' % ('EAST' if off >= 0 else 'WEST', 'SOUTH' if south else 'NORTH',
                                                   abs(off) // 3600, start, end, abs(off) % 3600 // 60)
lines = [l for l in open(ltp).read().splitlines() if not l.startswith(('LinuxHost ', 'LinuxLocal '))]
term = [i for i, l in enumerate(lines) if l.startswith('XXXXXXXXXX')]
lines.insert(term[0] if term else len(lines), entry)
open(ltp, 'w').write('\n'.join(lines) + '\n')
open(ltz, 'w').write('LinuxLocal\n')
TZEOF
fi

# Solaris static-library members for PCR's symbol search (runtime maps /lib/libc.a and
# /usr/lib/libm.a here)
python3 "$REPO/tools/mksunlib.py" "$NATIVE/sunlib" >/dev/null

# SPARC executables outside the ported tree (helpers stored in the NS volume) are
# translated on first use by sparcexec.  The runtime runs them through it; in system mode
# binfmt_misc also lets the host run them directly.
inst "$REPO/tools/sparcexec" "$NATIVE/sparcexec"
touch "$NATIVE/exec-build.log" && chmod 666 "$NATIVE/exec-build.log" 2>/dev/null || true
if [ $MODE = system ]; then
    if [ ! -e /proc/sys/fs/binfmt_misc/register ]; then
        mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc 2>/dev/null || true
    fi
    if [ -e /proc/sys/fs/binfmt_misc/register ]; then
        [ -e /proc/sys/fs/binfmt_misc/sparcsol ] && echo -1 > /proc/sys/fs/binfmt_misc/sparcsol
        printf '%s' ':sparcsol:M::\x7fELF\x01\x02\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\x02:\xff\xff\xff\xff\xff\xff\xff\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff\xff\xff:/opt/XSoft/GVX/native/sparcexec:P' \
            > /proc/sys/fs/binfmt_misc/register || echo "warning: could not register the SPARC binfmt handler"
    fi
fi

# ------------------------------------------------------------------ relocatable install
if [ $MODE = relocatable ]; then
    python3 "$REPO/tools/relocate.py" "$ROOT"
fi

if [ $MODE = system ] && [ "${GVX_NO_SERVICES:-}" != yes ]; then
    sh "$NATIVE/gvx-services.sh"
fi

echo "GVX activated from $ROOT ($MODE install)"
