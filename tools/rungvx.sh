#!/bin/sh
# rungvx.sh [startgvx switches] - start GlobalView the way a Solaris user would
# (startgvx from a fresh login shell) with a clean, Solaris-like environment.
#
#   DISPLAY     X display (default :0; startgvx maps ":N" to unix:0 like on Solaris)
#   GVX_VPS     PCR virtual processors (psrinfo CPUs); default 1
#   GVX_TRACE   runtime tracing (syscalls,signals,files,thunks,calls,windows,mmap)
#   GVX_LOG     runtime log file (default /opt/XSoft/logs/gvxport.log)
LOG=${GVX_LOG:-/opt/XSoft/logs/gvxport.log}
exec env -i \
    HOME=/ USER=root LOGNAME=root SHELL=/bin/csh TERM=${TERM:-xterm} \
    PATH=/usr/local/sunos/bin:/usr/bin:/bin:/usr/sbin:/usr/openwin/bin:/opt/XSoft/bin \
    OPENWINHOME=/usr/openwin TZ=${TZ:-US/Pacific} LANG=C \
    DISPLAY=${DISPLAY:-:0} GVX_VPS=${GVX_VPS:-1} \
    ${GVX_TRACE:+GVX_TRACE=$GVX_TRACE} ${GVX_BREAK:+GVX_BREAK=$GVX_BREAK} ${GVX_BREAK_STR:+GVX_BREAK_STR=$GVX_BREAK_STR} ${GVX_BREAK_PEEK:+GVX_BREAK_PEEK=$GVX_BREAK_PEEK} ${GVX_WATCH:+GVX_WATCH=$GVX_WATCH} ${GVX_PRECALL:+GVX_PRECALL=$GVX_PRECALL} GVX_LOG=$LOG \
    /opt/XSoft/bin/startgvx "$@"
