/*
 * xnsproto.h - protocol between GVX processes (runtime/rt_xnsdev.c) and the xnskernel
 * STREAMS host.  Each open of an XNS device is one SOCK_SEQPACKET connection to the
 * host; the socket descriptor is what the guest holds (so it can be dup'ed, inherited
 * and passed with I_SENDFD like any Solaris stream).  Every packet is one xmsg header
 * followed by ctl_len control bytes and data_len data bytes.
 */
#ifndef XNSPROTO_H
#define XNSPROTO_H
#include <stdint.h>

#define XNSK_SOCKET_DEFAULT "/tmp/.xnskernel"
/* the xnskernel's socket: $GVX_XNSK_SOCKET (relocatable installs use one per user), else
   XNSK_SOCKET_DEFAULT */
const char *rt_xnsk_socket(void);
#define XNSK_SOCKET rt_xnsk_socket()

enum {
    X_OPEN = 1,      /* c->k  a=oflag b=uid c=gid; data = device name       */
    X_OPENED,        /* k->c  a=errno b=stream id                            */
    X_PUTMSG,        /* c->k  a=1 if high priority, b=band; ctl + data       */
    X_WRITE,         /* c->k  data                                           */
    X_IOCTL,         /* c->k  a=cmd b=arg c=ic_cmd d=timeout; data = payload */
    X_IOCREPLY,      /* k->c  a=rval b=errno; data = returned payload        */
    X_MSG,           /* k->c  a=kind (0 data, 1 proto, 2 pcproto) b=band    */
    X_ERROR,         /* k->c  a=errno (M_ERROR / M_HANGUP)                   */
};

struct xmsg {
    uint32_t op, a, b, c, d;
    uint32_t ctl_len, data_len;
};

#define XNS_MAXPKT (256 * 1024)
#endif
