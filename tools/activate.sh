#!/bin/sh
# activate.sh ROOT - make a mock-installed GVX tree live on this Linux host, the way
# the XIST installer leaves a Solaris system: /opt/XSoft and the /XSoft, /xws, /wfw,
# /online, /nal links, the xwssysu/xwssysg account (26784), plus the few Solaris
# commands the GVX scripts call (/usr/openwin/bin/xhost, /usr/sbin/psrinfo).
set -e
ROOT=$(cd "${1:?usage: activate.sh ROOT}" && pwd)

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

# OpenWindows location used by startgvx/XWSScript
mkdir -p /usr/openwin/bin /usr/openwin/lib
for t in xhost xrdb xset xmodmap; do
    p=$(command -v $t || true)
    [ -n "$p" ] && ln -sfn "$p" /usr/openwin/bin/$t
done

# psrinfo: XWSScript starts one PCR virtual processor per on-line CPU
cat > /usr/sbin/psrinfo <<'EOF'
#!/bin/sh
n=${GVX_VPS:-$(nproc)}
i=0
while [ $i -lt $n ]; do
    echo "$i	on-line   since 01/01/98 00:00:00"
    i=$((i+1))
done
EOF
chmod 755 /usr/sbin/psrinfo

# swap: Solaris "swap -s" summary (gvx checks for >= 65000 KB available virtual swap)
cat > /usr/sbin/swap <<'SWAPEOF'
#!/bin/sh
# Solaris swap(1M) emulation from /proc/meminfo: -s summary and -l listing
case "$1" in
-l) awk '/SwapTotal/{t=$2}/SwapFree/{f=$2}END{print "swapfile             dev  swaplo blocks   free";
     printf "/dev/swap            0,0      16 %d %d\n", t*2, f*2}' /proc/meminfo ;;
*)  awk '/MemTotal/{mt=$2}/MemAvailable/{ma=$2}/SwapTotal/{st=$2}/SwapFree/{sf=$2}
     END{used=(mt-ma)+(st-sf); avail=ma+sf;
         printf "total: %dk bytes allocated + %dk reserved = %dk used, %dk available\n", used*3/4, used/4, used, avail}' /proc/meminfo ;;
esac
SWAPEOF
chmod 755 /usr/sbin/swap

# Solaris-format commands that the GVX shell scripts parse (first on GVX's PATH)
mkdir -p /usr/local/sunos/bin
cat > /usr/local/sunos/bin/ipcs <<'IPCSEOF'
#!/bin/sh
# Solaris ipcs(1) output format ("T ID KEY MODE OWNER GROUP ..."), as parsed by XWSScript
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
chmod 755 /usr/local/sunos/bin/ipcs

# Solaris /bin/sh (Bourne shell) semantics for "sh -c" commands spawned by GVX: a failing
# special built-in such as cd aborts the non-interactive shell.  The runtime runs this in
# place of /bin/sh for translated programs.
cat > /usr/local/sunos/bin/sh <<'SHEOF'
#!/bin/dash
if [ "$1" = "-c" ] && [ $# -ge 2 ]; then
    shift; __solaris_cmd=$1; shift; export __solaris_cmd
    exec /bin/dash -c 'cd() { command cd "$@" || exit 1; }; unset -f __x 2>/dev/null; eval "$__solaris_cmd"' sh "$@"
fi
exec /bin/dash "$@"
SHEOF
chmod 755 /usr/local/sunos/bin/sh

# stale PCR symbol-table files and module registries from earlier runs
rm -f /tmp/ILsymtab.pid* /tmp/.gvxmods.* /tmp/.gvxmod-* 2>/dev/null || true

# native code cache for PCR loadable modules (applications): filled ahead of time by
# tools/modport.py scan, and on demand by the runtime through the modport wrapper
REPO=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$ROOT/opt/XSoft/GVX/native"
chmod 1777 "$ROOT/opt/XSoft/GVX/native"
cat > "$ROOT/opt/XSoft/GVX/native/modport" <<MODEOF
#!/bin/sh
# translate one SPARC relocatable (file offset size out.so) into native code
exec python3 $REPO/tools/modport.py one "\$@"
MODEOF
chmod 755 "$ROOT/opt/XSoft/GVX/native/modport"

# Keyboard: GVX's keyboard files bind Star keys to vendor X keycodes (Sun, IBM AIX, SGI);
# X.Org uses evdev keycodes.  Generate a PC-101 description for evdev from the IBM one and
# make the gvx wrapper select it (GVX's XR_KEYBOARD) when the server's Return key is the
# evdev keycode 36.  Other servers keep GVX's own detection.
BWS="$ROOT/opt/XSoft/GVX/system/bwsdata"
if [ -f "$BWS/IBMUS101Keyboard.data" ] && [ ! -f "$BWS/LinuxPC101Keyboard.data" ]; then
    python3 "$REPO/tools/mkkeyboard.py" "$BWS/IBMUS101Keyboard.data" 'ibm(rs6k-101)' "$BWS/LinuxPC101Keyboard.data" &&
        chown --reference="$BWS/IBMUS101Keyboard.data" "$BWS/LinuxPC101Keyboard.data" &&
        chmod --reference="$BWS/IBMUS101Keyboard.data" "$BWS/LinuxPC101Keyboard.data"
fi
GVXW="$ROOT/opt/XSoft/GVX/bin/gvx"
if [ -f "$GVXW" ] && head -c 2 "$GVXW" | grep -q '#!' && ! grep -q 'gvx-port: keyboard' "$GVXW"; then
    tmpw=$(mktemp)
    awk '/^exec /{print "# gvx-port: keyboard - X.Org evdev servers need the generated PC-101 keyboard file";
                  print "if [ -z \"$XR_KEYBOARD\" ] && xmodmap -pke 2>/dev/null | grep -q \"^keycode  *36 = Return\"; then";
                  print "    XR_KEYBOARD=LinuxPC101Keyboard.data; export XR_KEYBOARD";
                  print "fi"} {print}' "$GVXW" > "$tmpw" && cat "$tmpw" > "$GVXW"
    rm -f "$tmpw"
fi

# SPARC executables outside the ported tree (helpers stored in the NS volume) run through
# binfmt_misc: the handler executes their cached native translation
sed "s|@REPO@|$REPO|" "$REPO/tools/sparcexec" > "$ROOT/opt/XSoft/GVX/native/sparcexec"
chmod 755 "$ROOT/opt/XSoft/GVX/native/sparcexec"
if [ ! -e /proc/sys/fs/binfmt_misc/register ]; then
    mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc 2>/dev/null || true
fi
if [ -e /proc/sys/fs/binfmt_misc/register ]; then
    [ -e /proc/sys/fs/binfmt_misc/sparcsol ] && echo -1 > /proc/sys/fs/binfmt_misc/sparcsol
    printf '%s' ':sparcsol:M::\x7fELF\x01\x02\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\x02:\xff\xff\xff\xff\xff\xff\xff\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff\xff\xff:/opt/XSoft/GVX/native/sparcexec:P' \
        > /proc/sys/fs/binfmt_misc/register || echo "warning: could not register the SPARC binfmt handler"
else
    echo "warning: binfmt_misc unavailable; SPARC helpers in the NS volume cannot run"
fi

# XNS: the STREAMS host for the Solaris XNS drivers (what loading them into the kernel
# at boot does on Solaris); built by tools/build_xnskernel.py
if [ -x "$ROOT/opt/XSoft/GVX/native/xnskernel" ] && [ -d "$ROOT/kernel/drv" ]; then
    for i in 1 2 3 4 5; do   # a host that is shutting down
        [ -S /tmp/.xnskernel ] || ! pgrep -x xnskernel >/dev/null 2>&1 || break; sleep 1
    done
    if ! pgrep -x xnskernel >/dev/null 2>&1; then
        # XNS daemons bound to an earlier host (they ignore SIGTERM, like on Solaris)
        pkill -9 -f '/opt/XSoft/Comm/bin/(xnsstart|tihelper)' 2>/dev/null || true
        GVX_LOG=/opt/XSoft/logs/xnskernel.log "$ROOT/opt/XSoft/GVX/native/xnskernel" \
            -d "$ROOT/kernel/drv" -a /opt/XSoft/Comm/bin/install.ap </dev/null >/dev/null 2>&1 || echo "warning: xnskernel did not start"
    fi
    # The XNS userland, as /opt/XSoft/Comm/bin/xnssetup.csh configures it on Solaris: an
    # xnsup script (from xnsup.awk) that starts xnsstart on the network interface and
    # tihelper with the default domain and organization.  The loopback interface "le0"
    # served by xnskernel stands in for the Ethernet.  The host loads install.ap itself, so
    # autopush(1M) has nothing left to do.
    COMM=/opt/XSoft/Comm/bin
    XNS_DOMAIN=${GVX_XNS_DOMAIN:-Home}; XNS_ORG=${GVX_XNS_ORG:-Xerox}
    if [ -f $COMM/xnsup.awk ] && ! grep -q "\"default domain\" \"$XNS_DOMAIN\"" $COMM/xnsup 2>/dev/null; then
        printf '0 le \n%s\n%s\n' "$XNS_DOMAIN" "$XNS_ORG" > /tmp/xnsup.tmp
        awk -f $COMM/xnsup.awk /tmp/xnsup.tmp > $COMM/xnsup && chmod 755 $COMM/xnsup
        rm -f /tmp/xnsup.tmp
    fi
    if [ ! -x /usr/sbin/autopush ]; then
        printf '#!/bin/sh\n# autopush(1M): the xnskernel STREAMS host applies autopush configurations itself\nexit 0\n' > /usr/sbin/autopush
        chmod 755 /usr/sbin/autopush
    fi
    if [ -x $COMM/xnsup ] && ! pgrep -f "$COMM/tihelper" >/dev/null 2>&1; then
        (cd / && GVX_LOG=/opt/XSoft/logs/xnsup.log setsid /bin/csh -f $COMM/xnsup </dev/null >>/opt/XSoft/logs/xnsup.log 2>&1 &)
        echo "XNS: xnsup started (domain $XNS_DOMAIN, organization $XNS_ORG; log /opt/XSoft/logs/xnsup.log)"
    fi
fi

echo "GVX activated from $ROOT"
