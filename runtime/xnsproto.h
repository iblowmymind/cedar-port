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
    X_OPEN = 1,      /* c->k  a=oflag b=uid c=gid; ctl = bound client address,
                        data = device name                                      */
    X_OPENED,        /* k->c  a=errno b=stream id; ctl = protocol version word    */
    X_PUTMSG,        /* c->k  a=1 if high priority, b=band, c=1 if an empty data part was
                        given (it sends an empty M_DATA block); ctl + data     */
    X_WRITE,         /* c->k  data                                           */
    X_IOCTL,         /* c->k  a=cmd b=arg c=ic_cmd d=timeout; data = payload */
    X_IOCREPLY,      /* k->c  a=rval b=errno; data = returned payload        */
    X_MSG,           /* k->c  a=kind (0 data, 1 proto, 2 pcproto) b=band    */
    X_ERROR,         /* k->c  a=errno (M_ERROR / M_HANGUP)                   */
    X_REINJECT,      /* c->k  a=kind b=band; ctl + data: a message the stream head had
                        passed up before the stream was linked under a multiplexor
                        (I_LINK), handed to the multiplexor's lower read side    */
    X_CONTROL,       /* c->k  like X_IOCTL, but on a private control connection;
                        ctl is the target data connection's bound client address    */
    X_REQUEUE,       /* c->k  a=kind b=band; ctl + data: a message a process had to
                        take off the shared socket before knowing whether it was for it,
                        returned so every process holding the stream can race for it again */
};

struct xmsg {
    uint32_t op, a, b, c, d;
    uint32_t ctl_len, data_len;
};

#define XNS_MAXPKT (256 * 1024)

/* The connection: a SOCK_SEQPACKET socket keeps packets apart.  macOS has no Unix
   SOCK_SEQPACKET sockets: there it is a stream socket, and a packet is read whole (its
   header says how long it is) and written whole. */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <poll.h>
#include <errno.h>
#include <string.h>
#if defined(__APPLE__) || defined(XNSK_FORCE_STREAM)   /* (the latter: to test it elsewhere) */
#define XNSK_SOCKTYPE SOCK_STREAM
#define XNSK_STREAM 1
#else
#define XNSK_SOCKTYPE SOCK_SEQPACKET
#define XNSK_STREAM 0
#endif

static inline int xmsg_wait(int fd, short ev)
{
    struct pollfd pf = {fd, ev, 0};
    return poll(&pf, 1, -1);
}

/* send one packet (header, ctl, data); nonblocking sends wait for room */
static inline ssize_t xmsg_send(int fd, const struct xmsg *h, const void *ctl, const void *data, int flags)
{
    struct iovec iov[3] = {{(void *)h, sizeof *h}, {(void *)ctl, h->ctl_len}, {(void *)data, h->data_len}};
    size_t total = sizeof *h + h->ctl_len + h->data_len, done = 0;
    int idx = 0;
    while (done < total) {
        struct msghdr mh = {.msg_iov = iov + idx, .msg_iovlen = 3 - idx};
        ssize_t r = sendmsg(fd, &mh, flags);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { xmsg_wait(fd, POLLOUT); continue; }
            return -1;
        }
        done += (size_t)r;
        if (!XNSK_STREAM) break;
        while (idx < 3 && (size_t)r >= iov[idx].iov_len) { r -= (ssize_t)iov[idx].iov_len; iov[idx].iov_len = 0; idx++; }
        if (idx < 3) { iov[idx].iov_base = (char *)iov[idx].iov_base + r; iov[idx].iov_len -= (size_t)r; }
    }
    return (ssize_t)done;
}

/* receive one packet into buf (cap bytes); dontwait: -1/EAGAIN if none has arrived.
   Returns its length, 0 when the other end has closed */
static inline ssize_t xmsg_recv(int fd, void *buf, size_t cap, int dontwait)
{
    if (!XNSK_STREAM) return recv(fd, buf, cap, dontwait ? MSG_DONTWAIT : 0);
    size_t got = 0, want = sizeof(struct xmsg);
    while (got < want) {
        ssize_t r = recv(fd, (char *)buf + got, want - got, (dontwait && !got) ? MSG_DONTWAIT : 0);
        if (r == 0) return got ? (errno = EPROTO, -1) : 0;
        if (r < 0) {
            if (errno == EINTR) continue;
            if ((errno == EAGAIN || errno == EWOULDBLOCK) && got) { xmsg_wait(fd, POLLIN); continue; }
            return -1;
        }
        got += (size_t)r;
        if (got == sizeof(struct xmsg) && want == sizeof(struct xmsg)) {
            const struct xmsg *h = (const struct xmsg *)buf;
            want += (size_t)h->ctl_len + h->data_len;
            if (want > cap) { errno = EMSGSIZE; return -1; }
        }
    }
    return (ssize_t)got;
}
#endif
