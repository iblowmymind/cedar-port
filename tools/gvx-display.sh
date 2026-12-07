# gvx-display.sh - sourced by the gvx wrapper (installed by tools/activate.sh as
# /opt/XSoft/GVX/native/gvx-display.sh).
#
# GlobalView 2.x draws for monochrome and 8-bit PseudoColor framebuffers with Sun's default
# colormap (white is pixel 0, black pixel 1): its raster code stores ink bits as pixel values
# and it cannot initialise a 24-bit screen.  When $DISPLAY is not such a screen, GlobalView
# is given one:
#   GVX_DISPLAY_MODE=proxy  (default) x8proxy, an X protocol proxy that presents an 8-bit
#                           PseudoColor screen with Sun's colormap and translates pixels,
#                           images and colormaps to the real (TrueColor) display: GlobalView's
#                           windows are ordinary windows on the user's desktop.
#   GVX_DISPLAY_MODE=xephyr a nested 8-bit Xephyr screen with mwm (GVX_GEOMETRY sets its size)
#   GVX_DISPLAY_MODE=no     use $DISPLAY as it is (GVX_NESTED=no means the same)
gvx_native=@NATIVE@
[ -f $gvx_native/gvx-env.sh ] && . $gvx_native/gvx-env.sh
# (macOS: XQuartz's X11 commands are in /opt/X11/bin, which a non-login shell may lack)
case ":$PATH:" in *:/opt/X11/bin:*) ;; *) [ -d /opt/X11/bin ] && PATH=$PATH:/opt/X11/bin ;; esac
gvx_updpy=$DISPLAY
# (startgvx hands over "unix:N"; XQuartz's Xlib/xcb on macOS only opens ":N")
case "$DISPLAY" in unix:*) gvx_xdpy=${DISPLAY#unix};; *) gvx_xdpy=$DISPLAY;; esac
case " $* " in *" -cleanup "*) gvx_mode=no;; *) gvx_mode=${GVX_DISPLAY_MODE:-proxy};; esac
[ "$GVX_NESTED" = no ] && gvx_mode=no
if [ "$gvx_mode" != no ]; then
    gvx_dpy=`DISPLAY=$gvx_xdpy xdpyinfo 2>/dev/null`
    if echo "$gvx_dpy" | grep -q "depth of root window: *8 planes" && echo "$gvx_dpy" | grep -q "black 1, white 0"; then
        gvx_mode=no   # already a Sun-style 8-bit screen
    fi
fi
# GlobalView's window code assumes a window manager (its window-tree check after logon
# dereferences a NIL sibling otherwise).  Desktops always have one; a bare X server (Xvfb, a
# remote X server) gets mwm/olwm/twm.  A manager that advertises neither EWMH nor Motif
# properties makes the one started here exit at once (the display is taken).
if [ "$gvx_mode" = proxy ] && command -v xprop >/dev/null 2>&1 &&
   ! DISPLAY=$gvx_xdpy xprop -root _NET_SUPPORTING_WM_CHECK _MOTIF_WM_INFO 2>/dev/null | grep -q "^_NET_SUPPORTING_WM_CHECK(WINDOW)\|^_MOTIF_WM_INFO(_MOTIF_WM_INFO) ="; then
    for wm in mwm olwm twm; do
        if command -v $wm >/dev/null 2>&1; then
            if [ $wm = mwm ]; then
                (DISPLAY=$gvx_xdpy mwm -xrm "Mwm*enforceKeyFocus: False" -xrm "Mwm*startupKeyFocus: False" </dev/null >/dev/null 2>&1 &)
            else
                (DISPLAY=$gvx_xdpy $wm </dev/null >/dev/null 2>&1 &)
            fi
            echo "GVX: no window manager on $DISPLAY; started $wm"
            sleep 1; break
        fi
    done
fi
case "$gvx_mode" in
proxy)
    gvx_state=/tmp/.gvx-x8proxy.`id -u`
    n=; up=
    [ -f $gvx_state ] && read n up pid < $gvx_state
    # (a proxy from before an update, whose program has changed since, is replaced)
    if [ -n "$n" ] && [ $gvx_native/x8proxy -nt $gvx_state ]; then
        [ -n "$pid" ] && kill $pid 2>/dev/null
        n=
    fi
    if [ -z "$n" ] || [ "$up" != "$DISPLAY" ] || ! xdpyinfo -display :$n >/dev/null 2>&1; then
        rm -f $gvx_state.out
        pid=`$gvx_native/x8proxy -display "$DISPLAY" > $gvx_state.out 2>>/tmp/.gvx-x8proxy.\`id -u\`.log & echo $!`
        i=0; while [ ! -s $gvx_state.out ] && [ $i -lt 50 ]; do sleep 0.1; i=`expr $i + 1`; done
        n=`sed -n 's/^://p' $gvx_state.out`
        [ -n "$n" ] && echo "$n $DISPLAY $pid" > $gvx_state
    fi
    if [ -n "$n" ]; then
        echo "GVX: 8-bit display :$n (x8proxy) on $DISPLAY"
        DISPLAY=unix:$n; export DISPLAY   # gvx.initiator wants host:N
    else
        echo "GVX: x8proxy did not start (see /tmp/.gvx-x8proxy.`id -u`.log)" >&2
    fi
    ;;
xephyr)
    gvx_state=/tmp/.gvx-nested-display.`id -u`
    n=`cat $gvx_state 2>/dev/null`
    if [ -z "$n" ] || ! xdpyinfo -display :$n >/dev/null 2>&1; then
        n=20; while [ -e /tmp/.X11-unix/X$n ] || [ -e /tmp/.X$n-lock ]; do n=`expr $n + 1`; done
        Xephyr :$n -screen ${GVX_GEOMETRY:-1280x1024}x8 -title "GlobalView (display :$n)" -nolisten tcp -no-host-grab >/dev/null 2>&1 &
        i=0; while [ ! -S /tmp/.X11-unix/X$n ] && [ $i -lt 50 ]; do sleep 0.2; i=`expr $i + 1`; done
        echo $n > $gvx_state
        DISPLAY=:$n xsetroot -def >/dev/null 2>&1
        # mwm must not force the keyboard focus onto its frame: GVX windows are globally
        # active (WM_TAKE_FOCUS, input hint False) and set the focus themselves
        if command -v mwm >/dev/null 2>&1; then
            (DISPLAY=:$n mwm -xrm "Mwm*enforceKeyFocus: False" -xrm "Mwm*startupKeyFocus: False" </dev/null >/dev/null 2>&1 &)
        else
            for wm in olwm twm; do if command -v $wm >/dev/null 2>&1; then (DISPLAY=:$n $wm </dev/null >/dev/null 2>&1 &); break; fi; done
        fi
    fi
    DISPLAY=unix:$n; export DISPLAY
    echo "GVX: running on a nested 8-bit display ($DISPLAY)"
    ;;
esac

# The virtual LaserJet behind Local Printing (tools/gvx-printd.py): the HP LaserJet III print
# manager's PCL is turned into a PDF at the job's paper size, saved to the Desktop and then
# offered to the host's print dialog.  GVX_PRINTER=no leaves it off.
if [ "${GVX_PRINTER:-yes}" != no ] && [ -f $gvx_native/gvx-printd.py ] && command -v python3 >/dev/null 2>&1; then
    gvx_pid=/tmp/.gvx-printd.`id -u`.pid
    if ! { [ -f $gvx_pid ] && kill -0 `cat $gvx_pid` 2>/dev/null; }; then
        # (not nohup: on macOS it refuses to run outside a login session)
        (trap '' HUP; DISPLAY=$gvx_updpy python3 $gvx_native/gvx-printd.py </dev/null >>/tmp/.gvx-printd.`id -u`.log 2>&1 & echo $! > $gvx_pid)
        echo "GVX: virtual printer started (log /tmp/.gvx-printd.`id -u`.log)"
    fi
fi
# UNIX Printing's printer list follows the host's printers
[ -x $gvx_native/gvx-printers.sh ] && $gvx_native/gvx-printers.sh @OPT@/GVX/lp
GVX_HOST_DISPLAY=$gvx_updpy; export GVX_HOST_DISPLAY   # for gvx-lp.py's print dialog
unset gvx_mode gvx_dpy gvx_state gvx_native gvx_pid gvx_updpy n up i pid
