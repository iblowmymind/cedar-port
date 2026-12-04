#!/bin/sh
# testdisplay.sh [DISPLAY] - a headless X display resembling a 1990s workstation for running
# GVX in tests: Xvfb with an 8-bit PseudoColor screen whose default colormap has Sun's
# pixel assignment (white 0, black 1), like the framebuffers GVX was made for, the default
# root weave, and a window manager (GVX requires one - OPEN LOOK,
# OpenWindows or Motif per the Workspace User Guide; mwm is the Motif window manager).
D=${1:-:0}
if ! xdpyinfo -display "$D" >/dev/null 2>&1; then
    Xvfb "$D" -screen 0 1280x1024x8 -blackpixel 1 -whitepixel 0 -nolisten tcp >/dev/null 2>&1 &
    for i in 1 2 3 4 5 6 7 8 9 10; do xdpyinfo -display "$D" >/dev/null 2>&1 && break; sleep 0.5; done
fi
DISPLAY=$D xsetroot -def 2>/dev/null
if ! pgrep -x mwm >/dev/null 2>&1; then
    DISPLAY=$D setsid mwm </dev/null >/dev/null 2>&1 &
fi
echo "test display $D ready"
