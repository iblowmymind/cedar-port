/*
 * rt_xnsdev.c - Solaris XNS STREAMS devices (/dev/courmux, /dev/xr, /dev/xpe, /dev/xs, ...)
 * for translated programs.  The drivers run in the xnskernel host (xnskernel/); each open
 * is a SOCK_SEQPACKET connection to it, and this file gives the connection the semantics
 * of a Solaris stream head: getmsg/putmsg, read/write, STREAMS ioctls and poll.
 */
#include "host.h"
#include "rt.h"
#include "xnsproto.h"

const char *rt_xnsk_socket(void)
{
    const char *e = getenv("GVX_XNSK_SOCKET");
    return e && *e ? e : XNSK_SOCKET_DEFAULT;
}
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define MAXFD 1024
struct xpkt { struct xpkt *next; struct xmsg h; uint32_t coff, doff; uint8_t *ctl, *data; };
static struct { int8_t known; int id; struct xpkt *pb, *pbtail; } xs[MAXFD];
static struct { char key[108]; int8_t ok; } xnsctl[8];

static const char *const xns_devs[] = {"courmux", "xr", "pexti", "pextim", "pextim_xpe", "xpe", "xpe_xr", "xs",
                                       "xs_xr", "xecho", "xecho_xr", "nulls", "le", NULL};

const char *rt_xns_devname(const char *path)
{
    if (strncmp(path, "/dev/", 5)) return NULL;
    for (int i = 0; xns_devs[i]; i++) if (!strcmp(path + 5, xns_devs[i])) return xns_devs[i];
    return NULL;
}

static int is_xns_socket(int fd)
{
    struct sockaddr_un sa;
    socklen_t l = sizeof sa;
    if (getpeername(fd, (struct sockaddr *)&sa, &l) < 0 || sa.sun_family != AF_UNIX) return 0;
    return !strcmp(sa.sun_path, XNSK_SOCKET);
}

int rt_xns_is(int fd)
{
    if (fd < 0 || fd >= MAXFD) return 0;
    if (!xs[fd].known) xs[fd].known = is_xns_socket(fd) ? 1 : -1;
    return xs[fd].known > 0;
}

/* forget cached state when a descriptor number is reused */
void rt_xns_forget(int fd)
{
    if (fd < 0 || fd >= MAXFD) return;
    for (struct xpkt *p = xs[fd].pb; p;) { struct xpkt *n = p->next; free(p->ctl); free(p->data); free(p); p = n; }
    memset(&xs[fd], 0, sizeof xs[fd]);
}

/* descriptors inherited across exec are probed lazily (rt_xns_is) */

/* Bind each connection to a unique client address before connecting.  The address is
   inherited with the descriptor, so every process holding it can derive the same key no
   matter which descriptor number it happens to use.  That key names the stream's lock
   files and lets xnskernel associate a private control connection with the shared data
   connection. */
static uint32_t xns_conn_seq;
static int connect_xnsk(char *key, size_t keylen)
{
    int fd = socket(AF_UNIX, XNSK_SOCKTYPE, 0);
    if (fd < 0) return -1;
    char mine[96];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    snprintf(mine, sizeof mine, "/tmp/.gxnc-%u-%u-%lx-%u", (unsigned)getuid(), (unsigned)getpid(),
             (unsigned long)(tv.tv_sec ^ tv.tv_usec), (unsigned)__sync_fetch_and_add(&xns_conn_seq, 1));
    struct sockaddr_un la = {.sun_family = AF_UNIX};
    snprintf(la.sun_path, sizeof la.sun_path, "%s", mine);
    unlink(mine);
    if (bind(fd, (struct sockaddr *)&la, sizeof la) < 0) { close(fd); return -1; }
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", XNSK_SOCKET);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        int e = errno;
        unlink(mine);
        close(fd);
        errno = e;
        return -1;
    }
    unlink(mine);       /* the socket keeps its local address after the name is gone */
    if (key) snprintf(key, keylen, "%s", mine);
    return fd;
}

static int conn_key(int fd, char *key, size_t keylen)
{
    struct sockaddr_un sa;
    socklen_t l = sizeof sa;
    if (getsockname(fd, (struct sockaddr *)&sa, &l) < 0 || sa.sun_family != AF_UNIX || !sa.sun_path[0]) return -1;
    snprintf(key, keylen, "%s", sa.sun_path);
    return 0;
}

static uint32_t key_hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

/* POSIX byte-range locks belong to a process rather than an inherited open file
   description: children do not accidentally keep a parent's lock alive across fork, and
   the lock still disappears if the holder dies.  Open the lock file anew for each
   critical section so unrelated processes contend normally. */
static int conn_lock(int fd, char kind, int nowait)
{
    char key[108], path[160];
    if (conn_key(fd, key, sizeof key) < 0) return -1;
    snprintf(path, sizeof path, "/tmp/.gxnl-%u-%08x-%c", (unsigned)getuid(), key_hash(key), kind);
    int lfd = open(path, O_RDWR | O_CREAT, 0600);
    if (lfd < 0) return -1;
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
    for (;;) {
        if (!fcntl(lfd, nowait ? F_SETLK : F_SETLKW, &fl)) return lfd;
        if (errno != EINTR) {
            int busy = nowait && (errno == EACCES || errno == EAGAIN);
            close(lfd);
            return busy ? -2 : -1;
        }
    }
}
static void conn_unlock(int lfd) { if (lfd >= 0) close(lfd); }

/* A blocking stream read must still notice guest signals while another process holds
   the receive lock, so do not sit uninterruptibly in F_SETLKW. */
static int conn_lock_read(int fd, int nonblock, int intr)
{
    for (;;) {
        int lfd = conn_lock(fd, 'r', 1);
        if (lfd != -2 || nonblock) return lfd;
        if (intr && rt_sig_unmasked_pending()) return -3;
        usleep(10000);
    }
}

static int send_req(int fd, uint32_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                    const void *ctl, uint32_t cl, const void *data, uint32_t dl)
{
    struct xmsg h = {op, a, b, c, d, cl, dl};
    ssize_t r = xmsg_send(fd, &h, ctl, data, MSG_NOSIGNAL | MSG_DONTWAIT);
    return r < 0 ? -errno : 0;
}

/* receive one packet from the host (blocking unless nonblock) */
/* intr: a signal the guest does not block ends the wait with EINTR (a getmsg, as on
   Solaris; the reply to a request of ours is waited for regardless).  On macOS the
   connection is a byte stream, so a complete packet must be received under a lock shared
   by every process holding this inherited descriptor; otherwise two readers can split
   one packet. */
static struct xpkt *recv_pkt(int fd, int nonblock, int intr, int shared)
{
    static uint8_t buf[sizeof(struct xmsg) + 2 * XNS_MAXPKT];
    int lfd = shared ? conn_lock_read(fd, nonblock, intr) : -1;
    if (lfd == -2) { errno = EAGAIN; return NULL; }
    if (lfd == -3) { errno = EINTR; return NULL; }
    struct xpkt *p = NULL;
    ssize_t n;
    for (;;) {
        n = xmsg_recv(fd, buf, sizeof buf, 1);
        if (n >= 0 || errno == EINTR) { if (n >= 0) break; continue; }
        if (errno != EAGAIN && errno != EWOULDBLOCK) break;
        if (nonblock) break;
        /* a blocking STREAMS wait, whatever O_NONBLOCK says about the socket */
        struct pollfd pf[2] = {{fd, POLLIN, 0}, {-1, POLLIN, 0}};
        if (intr) {
            pf[1].fd = rt_sig_wake_fd();
            if (rt_sig_unmasked_pending()) { errno = EINTR; goto out; }
        }
        poll(pf, 2, -1);
    }
    if (n < 0) goto out;
    if (n == 0) { errno = ENXIO; goto out; }        /* host gone: like a hung-up stream */
    if (n < (ssize_t)sizeof(struct xmsg)) goto out;
    p = calloc(1, sizeof *p);
    memcpy(&p->h, buf, sizeof p->h);
    p->ctl = malloc(p->h.ctl_len + 1);
    p->data = malloc(p->h.data_len + 1);
    memcpy(p->ctl, buf + sizeof p->h, p->h.ctl_len);
    memcpy(p->data, buf + sizeof p->h + p->h.ctl_len, p->h.data_len);
out:
    conn_unlock(lfd);
    return p;
}
static void push_back(int fd, struct xpkt *p)
{
    p->next = NULL;
    if (xs[fd].pbtail) xs[fd].pbtail->next = p; else xs[fd].pb = p;
    xs[fd].pbtail = p;
}
/* next stream message (X_MSG / X_ERROR), from the pushback list or the socket */
static struct xpkt *next_msg(int fd, int nonblock)
{
    if (xs[fd].pb) {
        struct xpkt *p = xs[fd].pb;
        xs[fd].pb = p->next;
        if (!xs[fd].pb) xs[fd].pbtail = NULL;
        return p;
    }
    for (;;) {
        struct xpkt *p = recv_pkt(fd, nonblock, 1, 1);
        if (!p) return NULL;
        if (p->h.op == X_MSG || p->h.op == X_ERROR) return p;
        free(p->ctl); free(p->data); free(p);   /* stray reply */
    }
}
static void unget(int fd, struct xpkt *p)
{
    p->next = xs[fd].pb;
    xs[fd].pb = p;
    if (!xs[fd].pbtail) xs[fd].pbtail = p;
}
/* wait for the reply to a request, keeping stream messages that arrive meanwhile */
static struct xpkt *wait_reply(int fd, uint32_t op, int shared)
{
    for (;;) {
        struct xpkt *p = recv_pkt(fd, 0, 0, shared);
        if (!p) return NULL;
        if (p->h.op == op) return p;
        if (p->h.op == X_MSG || p->h.op == X_ERROR) push_back(fd, p);
        else { free(p->ctl); free(p->data); free(p); }
    }
}
static void free_pkt(struct xpkt *p) { if (p) { free(p->ctl); free(p->data); free(p); } }

/* Serialized write to a data connection shared by forked/dup'ed processes.  Writes are
   independent of reads (a blocked reader must not stop output), so this is a separate
   lock from the receive lock. */
static int send_stream_req(int fd, uint32_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                           const void *ctl, uint32_t cl, const void *data, uint32_t dl)
{
    int lfd = conn_lock(fd, 'w', 0);
    int r = send_req(fd, op, a, b, c, d, ctl, cl, data, dl);
    conn_unlock(lfd);
    return r;
}

/* With a current xnskernel, STREAMS ioctls do not use the shared data connection: their
   replies would race with unrelated stream messages and with readers in other processes.
   Each operation opens a private connection and passes the data connection's bound client
   address in ctl; the target connection's control lock serializes concurrent ioctls
   across processes.  An older xnskernel does not advertise that protocol in X_OPENED, so
   ioctls then use the legacy shared-connection exchange. */
static struct xpkt *legacy_ioctl(int fd, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                                 const void *out, uint32_t outl)
{
    int r = send_stream_req(fd, X_IOCTL, a, b, c, d, NULL, 0, out, outl);
    if (r < 0) { errno = -r; return NULL; }
    return wait_reply(fd, X_IOCREPLY, 1);
}

static unsigned xnsctl_next;
static int control_lookup(const char *key, int *slot)
{
    int empty = -1;
    for (int i = 0; i < 8; i++) {
        if (!xnsctl[i].key[0]) { if (empty < 0) empty = i; continue; }
        if (!strcmp(xnsctl[i].key, key)) { *slot = i; return 1; }
    }
    if (empty < 0) empty = xnsctl_next++ % 8;
    *slot = empty;
    return 0;
}

static void control_store(int slot, const char *key, int ok)
{
    snprintf(xnsctl[slot].key, sizeof xnsctl[slot].key, "%s", key);
    xnsctl[slot].ok = ok;
}

/* Descriptors can be opened in one process and then passed to another (rather than
   inherited before the open), so X_OPENED's version word is not always visible here.
   Probe once per connection with the harmless XID ioctl: a current xnskernel answers,
   an older one silently ignores X_CONTROL. */
static int control_probe(const char *key)
{
    int cfd = connect_xnsk(NULL, 0);
    if (cfd < 0) return 0;
    send_req(cfd, X_CONTROL, 0x58494400, 0, 0, 0, key, strlen(key), NULL, 0);   /* XID */
    struct timeval start, now;
    gettimeofday(&start, NULL);
    int ok = 0;
    for (;;) {
        struct xpkt *p = recv_pkt(cfd, 1, 0, 0);
        if (p) {
            ok = p->h.op == X_IOCREPLY;
            free_pkt(p);
            if (ok) break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
        gettimeofday(&now, NULL);
        long elapsed = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_usec - start.tv_usec) / 1000;
        if (elapsed >= 300) break;
        usleep(1000);
    }
    close(cfd);
    return ok;
}

static struct xpkt *control_ioctl(int fd, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                                  const void *out, uint32_t outl)
{
    char key[108];
    if (conn_key(fd, key, sizeof key) < 0) { errno = EINVAL; return NULL; }
    int slot, ok;
    if (control_lookup(key, &slot)) ok = xnsctl[slot].ok;
    else {
        ok = control_probe(key);
        control_store(slot, key, ok);
    }
    if (!ok) return legacy_ioctl(fd, a, b, c, d, out, outl);
    int lfd = conn_lock(fd, 'c', 0);
    int cfd = connect_xnsk(NULL, 0);
    if (cfd < 0) { conn_unlock(lfd); return NULL; }
    int r = send_req(cfd, X_CONTROL, a, b, c, d, key, strlen(key), out, outl);
    struct xpkt *p = r < 0 ? NULL : wait_reply(cfd, X_IOCREPLY, 0);
    int e = errno;
    close(cfd);
    conn_unlock(lfd);
    if (!p && e) errno = e;
    return p;
}

/* open(): returns a host descriptor or -errno */
int rt_xns_open(const char *dev, int oflag)
{
    char key[108];
    int fd = connect_xnsk(key, sizeof key);
    if (fd < 0) {
        if (rt_trace & TR_FILES) rt_log("open(/dev/%s): XNS host not running", dev);
        return -ENOENT;
    }
    if (fd < MAXFD) rt_xns_forget(fd);
    send_req(fd, X_OPEN, oflag & 3, getuid(), getgid(), 0, key, strlen(key), dev, strlen(dev));
    struct xpkt *p = wait_reply(fd, X_OPENED, 0);
    uint32_t xnsctl = 0;
    if (p && p->h.ctl_len >= sizeof xnsctl) memcpy(&xnsctl, p->ctl, sizeof xnsctl);
    int ctlslot;
    control_lookup(key, &ctlslot);
    control_store(ctlslot, key, xnsctl != 0);
    int err = p ? (int)p->h.a : EIO, id = p ? (int)p->h.b : 0;
    free_pkt(p);
    if (err) { close(fd); return -err; }
    if (fd < MAXFD) { xs[fd].known = 1; xs[fd].id = id; }
    if (oflag & (0x04 | 0x80)) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);   /* O_NDELAY, O_NONBLOCK */
    if (rt_trace & TR_FILES) rt_log("open(/dev/%s): XNS stream %d on fd %d", dev, id, fd);
    return fd;
}

/* Put messages held in this process back on the stream's shared socket queue.  The
   pushback list is process-local, but the Solaris stream head it emulates is shared by
   the VP and its IOPs: a packet left here is invisible to the process meant to consume
   it, while poll keeps reporting the stream ready forever. */
static void requeue_pushback(int fd)
{
    struct xpkt *p = xs[fd].pb;
    xs[fd].pb = xs[fd].pbtail = NULL;
    unsigned n = 0;
    while (p) {
        struct xpkt *next = p->next;
        p->next = NULL;
        if (p->h.op == X_MSG) {
            uint32_t cl = p->h.ctl_len > p->coff ? p->h.ctl_len - p->coff : 0;
            uint32_t dl = p->h.data_len > p->doff ? p->h.data_len - p->doff : 0;
            (void)send_stream_req(fd, X_REQUEUE, p->h.a, p->h.b, 0, 0,
                                  cl ? p->ctl + p->coff : NULL, cl,
                                  dl ? p->data + p->doff : NULL, dl);
            n++;
        }
        free_pkt(p);
        p = next;
    }
    if (n && (rt_trace & TR_FILES)) rt_log("XNS fd %d: returned %u process-local message%s to the shared stream queue",
                                           fd, n, n == 1 ? "" : "s");
}

/* 0 if nothing is held back for fd; else 2 if the first message held back is a
   high-priority one (X_MSG kind 2), 1 if not.  Held-back messages are first returned to
   the shared queue above; the nonzero answer remains true because those bytes are only
   in transit back to the stream head. */
int rt_xns_pending(int fd)
{
    if (fd < 0 || fd >= MAXFD || !xs[fd].pb) return 0;
    int r = xs[fd].pb->h.op == X_MSG && xs[fd].pb->h.a == 2 ? 2 : 1;
    requeue_pushback(fd);
    return r;
}

static int nonblocking(int fd) { int fl = fcntl(fd, F_GETFL); return fl >= 0 && (fl & O_NONBLOCK); }

/* getmsg(fd, ctl, data, flagsp): strbuf = {int maxlen; int len; char *buf} */
int rt_xns_getmsg(int fd, uint32_t ctlp, uint32_t datap, uint32_t flagsp, uint32_t bandp)
{
    int hipri_only = flagsp && (LD32(flagsp) & 1);
    struct xpkt *p;
    for (;;) {
        p = next_msg(fd, nonblocking(fd));
        if (!p) return -(errno == EAGAIN || errno == EWOULDBLOCK ? EAGAIN : errno ? errno : EIO);
        if (p->h.op == X_ERROR) { int e = p->h.a; free_pkt(p); return -(e ? e : EPROTO); }
        if (!hipri_only || p->h.a == 2) break;
        push_back(fd, p);     /* only a high-priority message would do; none is queued */
        return -EAGAIN;
    }
    int more = 0;
    uint32_t cl = p->h.ctl_len - p->coff, dl = p->h.data_len - p->doff;
    int has_ctl = p->h.a != 0, has_data = p->h.data_len > 0 || p->h.a == 0;
    if (ctlp && (int32_t)LD32(ctlp) >= 0) {
        uint32_t max = LD32(ctlp), n = cl < max ? cl : max;
        if (n) memcpy(G2H(LD32(ctlp + 8)), p->ctl + p->coff, n);
        ST32(ctlp + 4, has_ctl ? n : (uint32_t)-1);
        p->coff += n;
        if (p->coff < p->h.ctl_len) more |= 1;   /* MORECTL */
    } else if (has_ctl && cl) more |= 1;
    if (datap && (int32_t)LD32(datap) >= 0) {
        uint32_t max = LD32(datap), n = dl < max ? dl : max;
        if (n) memcpy(G2H(LD32(datap + 8)), p->data + p->doff, n);
        ST32(datap + 4, has_data ? n : (uint32_t)-1);
        p->doff += n;
        if (p->doff < p->h.data_len) more |= 2;  /* MOREDATA */
    } else if (dl) more |= 2;
    if (flagsp) ST32(flagsp, p->h.a == 2 ? 1 : 0);
    if (bandp) ST32(bandp, p->h.b);
    if (more) unget(fd, p); else free_pkt(p);
    return more;
}

int rt_xns_putmsg(int fd, uint32_t ctlp, uint32_t datap, uint32_t flags, uint32_t band)
{
    int32_t cl = ctlp ? (int32_t)LD32(ctlp + 4) : -1, dl = datap ? (int32_t)LD32(datap + 4) : -1;
    if (cl < 0 && dl < 0) return 0;
    if ((flags & 1) && cl < 0) return -EINVAL;
    /* c: a data part of length 0 was given: unlike none (-1) it sends an empty M_DATA block */
    return send_stream_req(fd, X_PUTMSG, (flags & 1) && cl >= 0, band, dl == 0, 0,
                    cl > 0 ? G2H(LD32(ctlp + 8)) : NULL, cl > 0 ? cl : 0,
                    dl > 0 ? G2H(LD32(datap + 8)) : NULL, dl > 0 ? dl : 0);
}

ssize_t rt_xns_read(int fd, uint8_t *buf, size_t n)
{
    struct xpkt *p = next_msg(fd, nonblocking(fd));
    if (!p) return -(errno ? errno : EIO);
    if (p->h.op == X_ERROR) { int e = p->h.a; free_pkt(p); return -(e ? e : EPROTO); }
    if (p->h.a != 0 && p->coff < p->h.ctl_len) { unget(fd, p); return -EBADMSG; }   /* RNORM */
    uint32_t avail = p->h.data_len - p->doff, k = avail < n ? avail : (uint32_t)n;
    memcpy(buf, p->data + p->doff, k);
    p->doff += k;
    if (p->doff < p->h.data_len) unget(fd, p); else free_pkt(p);
    return k;
}

ssize_t rt_xns_write(int fd, const uint8_t *buf, size_t n)
{
    int r = send_stream_req(fd, X_WRITE, 0, 0, 0, 0, NULL, 0, buf, n);
    return r < 0 ? r : (ssize_t)n;
}

static int stream_id(int fd)
{
    if (fd >= 0 && fd < MAXFD && xs[fd].id) return xs[fd].id;
    struct xpkt *p = control_ioctl(fd, 0x58494400, 0, 0, 0, NULL, 0);
    int id = p && !p->h.b ? (int)p->h.a : 0;
    free_pkt(p);
    if (fd >= 0 && fd < MAXFD) xs[fd].id = id;
    return id;
}

/* STREAMS ioctls on XNS streams; returns 1 if handled (result in *res, -errno on error) */
int rt_xns_ioctl(int fd, uint32_t cmd, uint32_t arg, int32_t *res)
{
    uint32_t a = 0, b = 0, c = 0, d = 0;
    const void *out = NULL;
    uint32_t outl = 0;
    char name[16];
    switch (cmd) {
    case 0x5308: {   /* I_STR: struct strioctl {int ic_cmd, ic_timout, ic_len; char *ic_dp} */
        a = cmd; c = LD32(arg); d = LD32(arg + 4);
        int32_t len = (int32_t)LD32(arg + 8);
        if (len > 0) { out = G2H(LD32(arg + 12)); outl = len; }
        break;
    }
    case 0x5302: case 0x530b:   /* I_PUSH, I_FIND (module name) */
        snprintf(name, sizeof name, "%s", (const char *)G2H(arg));
        a = cmd; out = name; outl = strlen(name);
        break;
    case 0x530c: case 0x5316: { /* I_LINK, I_PLINK (lower stream descriptor) */
        int lid = rt_xns_is((int)arg) ? stream_id((int)arg) : 0;
        if (!lid) { *res = -EINVAL; return 1; }
        a = cmd; b = lid;
        break;
    }
    case 0x530d: case 0x5317: case 0x5305: case 0x5306:   /* I_UNLINK, I_PUNLINK, I_FLUSH, I_SRDOPT */
    case 0x5303: case 0x5304: case 0x5307: case 0x5322:   /* I_POP, I_LOOK, I_GRDOPT, I_CANPUT */
        a = cmd; b = arg;
        break;
    case 0x5301: {   /* I_NREAD: messages queued, size of the first data part */
        struct xpkt *p = next_msg(fd, 1);
        if (!p) { ST32(arg, 0); *res = 0; return 1; }
        ST32(arg, p->h.data_len - p->doff);
        unget(fd, p);
        *res = 1;
        return 1;
    }
    default:
        return 0;
    }
    struct xpkt *p = control_ioctl(fd, a, b, c, d, out, outl);
    if (!p) { *res = -(errno ? errno : EIO); return 1; }
    if (rt_trace & TR_FILES) {
        char hx[3 * 48 + 1] = "", tx[49] = "";
        const uint8_t *ob = (const uint8_t *)out;
        for (uint32_t i = 0; ob && i < outl && i < 48; i++) {
            sprintf(hx + 3 * i, " %02x", ob[i]);
            tx[i] = ob[i] >= 32 && ob[i] < 127 ? ob[i] : '.'; tx[i + 1] = 0;
        }
        rt_log("XNS ioctl fd %d %#x (ic_cmd %#x, %u bytes) -> rval %d errno %u, %u bytes back;%s |%s|", fd, cmd, c, outl,
               (int)p->h.a, p->h.b, p->h.data_len, hx, tx);
    }
    if (p->h.b) { *res = -(int)p->h.b; free_pkt(p); return 1; }
    if (cmd == 0x530c || cmd == 0x5316) {
        /* messages the lower stream's head passed up before the link: to the multiplexor */
        int lfd = (int)arg;
        struct xpkt *m;
        while ((m = next_msg(lfd, 1))) {
            if (m->h.op == X_MSG) {
                uint32_t cl = m->h.ctl_len > m->coff ? m->h.ctl_len - m->coff : 0;
                uint32_t dl = m->h.data_len > m->doff ? m->h.data_len - m->doff : 0;
                send_stream_req(lfd, X_REINJECT, m->h.a, m->h.b, 0, 0, m->ctl + m->coff, cl, m->data + m->doff, dl);
                if (rt_trace & TR_FILES) rt_log("XNS I_LINK: message (%u+%u bytes) of fd %d handed to the multiplexor", cl, dl, lfd);
            }
            free_pkt(m);
        }
    }
    switch (cmd) {
    case 0x5308: {
        uint32_t n = p->h.data_len, max = (int32_t)LD32(arg + 8) > 0 ? LD32(arg + 8) : 0;
        /* the reply may be larger than the request (ic_len is in/out); the caller's
           buffer must hold it, as on Solaris */
        if (n && LD32(arg + 12)) memcpy(G2H(LD32(arg + 12)), p->data, n);
        ST32(arg + 8, n);
        (void)max;
        break;
    }
    case 0x5304: if (p->h.data_len) memcpy(G2H(arg), p->data, p->h.data_len); break;
    case 0x5307: ST32(arg, p->h.a); *res = 0; free_pkt(p); return 1;
    }
    *res = (int32_t)p->h.a;
    free_pkt(p);
    return 1;
}

/* ------------------------------------------------------------------ host-buffer interface
   for the native TLI library (rt_tli.c), which works on XNS streams directly */

/* the next queued message without consuming it: 1 and its TPI primitive (-1 for a data
   message), 0 if none is queued (nonblock), or -errno */
int rt_xns_hpeek(int fd, int nonblock, uint32_t *prim)
{
    struct xpkt *p = next_msg(fd, nonblock);
    if (!p) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -(errno ? errno : EIO);
    *prim = (uint32_t)-1;
    if (p->h.op == X_MSG && p->h.a && p->coff == 0 && p->h.ctl_len >= 4)   /* big-endian TPI */
        *prim = (uint32_t)p->ctl[0] << 24 | p->ctl[1] << 16 | p->ctl[2] << 8 | p->ctl[3];
    unget(fd, p);
    return 1;
}

/* getmsg into host buffers: *cl = -1 when the message has no control part (or it was
   consumed by an earlier call); returns MORECTL|MOREDATA bits or -errno */
int rt_xns_hgetmsg(int fd, int nonblock, void *ctl, int ctlmax, int *cl, void *data, int datamax, int *dl)
{
    struct xpkt *p = next_msg(fd, nonblock);
    if (!p) return -(errno == EAGAIN || errno == EWOULDBLOCK ? EAGAIN : errno ? errno : EIO);
    if (p->h.op == X_ERROR) { int e = p->h.a; free_pkt(p); return -(e ? e : EPROTO); }
    int more = 0;
    uint32_t c = p->h.ctl_len - p->coff, d = p->h.data_len - p->doff;
    uint32_t nc = c < (uint32_t)ctlmax ? c : (uint32_t)ctlmax, nd = d < (uint32_t)datamax ? d : (uint32_t)datamax;
    if (p->h.a && p->coff < p->h.ctl_len) { memcpy(ctl, p->ctl + p->coff, nc); *cl = nc; p->coff += nc; }
    else *cl = -1;
    if (nd) memcpy(data, p->data + p->doff, nd);
    *dl = nd; p->doff += nd;
    if (p->coff < p->h.ctl_len && p->h.a) more |= 1;
    if (p->doff < p->h.data_len) more |= 2;
    if (more) unget(fd, p); else free_pkt(p);
    return more;
}

/* put a message back at the head of the queue (for TLI's look-ahead) */
void rt_xns_hunget(int fd, const void *ctl, int cl, const void *data, int dl, int hipri)
{
    struct xpkt *p = calloc(1, sizeof *p);
    p->h.op = X_MSG; p->h.a = cl >= 0 ? (hipri ? 2 : 1) : 0;
    p->h.ctl_len = cl > 0 ? cl : 0; p->h.data_len = dl > 0 ? dl : 0;
    p->ctl = malloc(p->h.ctl_len + 1); p->data = malloc(p->h.data_len + 1);
    if (cl > 0) memcpy(p->ctl, ctl, cl);
    if (dl > 0) memcpy(p->data, data, dl);
    unget(fd, p);
}

int rt_xns_hputmsg(int fd, const void *ctl, int cl, const void *data, int dl, int hipri)
{
    return send_stream_req(fd, X_PUTMSG, hipri && cl >= 0, 0, dl == 0, 0, cl > 0 ? ctl : NULL, cl > 0 ? cl : 0,
                    dl > 0 ? data : NULL, dl > 0 ? dl : 0);
}

/* simple STREAMS ioctls without data (I_FIND/I_PUSH take a module name): rval or -errno */
int rt_xns_hioctl(int fd, uint32_t cmd, uint32_t arg, const char *name)
{
    struct xpkt *p = control_ioctl(fd, cmd, arg, 0, 0, name, name ? strlen(name) : 0);
    if (!p) return -(errno ? errno : EIO);
    int r = p->h.b ? -(int)p->h.b : (int)p->h.a;
    free_pkt(p);
    return r;
}

/* I_STR: buf holds len bytes in and up to max bytes back (*len updated); rval or -errno */
int rt_xns_hstr(int fd, uint32_t ic_cmd, void *buf, int *len, int max)
{
    struct xpkt *p = control_ioctl(fd, 0x5308, 0, ic_cmd, 0, buf, *len > 0 ? *len : 0);
    if (!p) return -(errno ? errno : EIO);
    int r;
    if (rt_trace & TR_FILES)
        rt_log("TLI ioctl fd %d (ic_cmd %#x, %d bytes) -> rval %d errno %u, %u bytes back", fd, ic_cmd, *len,
               (int)p->h.a, p->h.b, p->h.data_len);
    if (p->h.b) { r = -(int)p->h.b; free_pkt(p); return r; }
    uint32_t n = p->h.data_len < (uint32_t)max ? p->h.data_len : (uint32_t)max;
    memcpy(buf, p->data, n);
    *len = n;
    r = (int)p->h.a;
    free_pkt(p);
    return r;
}

/* I_FDINSERT: send ctl/data on fd with the driver read queue of resfd's stream stored at
   offset off of the control part */
int rt_xns_hfdinsert(int fd, int resfd, const void *ctl, int cl, const void *data, int dl, int off)
{
    int tid = rt_xns_is(resfd) ? stream_id(resfd) : 0;
    if (!tid) return -EINVAL;
    uint32_t n = 4 + cl + (dl > 0 ? dl : 0);
    uint8_t *b = malloc(n);
    uint32_t c = cl;
    memcpy(b, &c, 4); memcpy(b + 4, ctl, cl);
    if (dl > 0) memcpy(b + 4 + cl, data, dl);
    struct xpkt *p = control_ioctl(fd, 0x5310, tid, off, 0, b, n);
    free(b);
    if (!p) return -(errno ? errno : EIO);
    int r = p->h.b ? -(int)p->h.b : 0;
    free_pkt(p);
    return r;
}

int rt_xns_nonblocking(int fd) { return nonblocking(fd); }
