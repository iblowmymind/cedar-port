#include "host.h"
/*
 * main.c - xnskernel: the STREAMS "kernel" for GVX's XNS networking.
 *
 * Loads Xerox's Solaris XNS drivers (Mentat STREAMS modules: courmux, xr, pexti, ...),
 * runs their _init/attach, and serves opens of /dev/courmux, /dev/xr, /dev/xpe, ... for
 * GVX processes over Unix sockets (runtime/xnsproto.h).  Implements the stream head
 * (putmsg/getmsg/read/write, I_STR ioctls, I_PUSH/I_POP, I_LINK/I_PLINK multiplexing,
 * autopush from install.ap) and provides a loopback DLPI Ethernet device (/dev/le) for
 * the XNS router (xr) to sit on.
 *
 *   xnskernel [-d DRIVERDIR] [-a install.ap] [-f]       (-f: stay in the foreground)
 */
#include "xnsk.h"
#include <time.h>
#include "xnsproto.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <dirent.h>
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <strings.h>
#if HOST_MACOS
#include <sys/ucred.h>
#endif

/* ------------------------------------------------------------------ configuration */
struct devname { char name[32]; char driver[32]; };
static struct devname devnames[64];
static int ndevnames;
struct apush { char driver[32]; int n; char mods[8][16]; };
static struct apush apushes[32];
static int napush;

static void add_devname(const char *name, const char *driver)
{
    if (ndevnames >= 64) return;
    snprintf(devnames[ndevnames].name, 32, "%s", name);
    snprintf(devnames[ndevnames].driver, 32, "%s", driver);
    ndevnames++;
}

static void load_autopush(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { rt_log("xnsk: no autopush file %s", path); return; }
    char line[512];
    while (fgets(line, sizeof line, f) && napush < 32) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || !*p) continue;
        char drv[32], minor[16], last[16];
        int pos = 0;
        if (sscanf(p, "%31s %15s %15s%n", drv, minor, last, &pos) < 3) continue;
        struct apush *a = &apushes[napush++];
        snprintf(a->driver, 32, "%s", drv);
        char *q = p + pos, mod[16];
        int k;
        while (a->n < 8 && sscanf(q, "%15s%n", mod, &k) == 1) { snprintf(a->mods[a->n++], 16, "%s", mod); q += k; }
    }
    fclose(f);
}

/* ------------------------------------------------------------------ streams */
struct kstream {
    int used, id, sock;
    uint32_t peer_uid, peer_gid, peer_pid;
    char peer_key[108];            /* bound client address of the data connection */
    int ioc_reply;                 /* connection that receives an asynchronous ioctl reply */
    uint32_t connseq, ioc_reply_seq; /* generation checks for reused control connection slots */
    uint32_t head;                 /* head queue pair (read queue address) */
    uint32_t drvq;                 /* driver queue pair (read queue) */
    uint32_t dev, cred;
    struct kdriver *drv;
    int nmods;
    uint32_t modq[8];              /* module queue pairs, modq[nmods-1] is the top */
    char modname[8][16];
    int rdopt;
    uint32_t ioc_id;               /* pending ioctl */
    int ioc_pending, ioc_kind;     /* kind: 0 I_STR, 1 I_LINK/I_PLINK, 2 I_UNLINK */
    int ioc_lower;                 /* stream linked by the pending I_LINK */
    uint32_t ioc_deadline;
    int linked, muxid, link_upper, persistent;
    int client_gone;
    int error;
};
static struct kstream streams[512];
static uint32_t head_rinit, head_winit;
static int next_muxid = 1;
static uint32_t next_ioc_id = 1;
static uint32_t next_connseq = 1;

static struct kstream *stream_of_head(uint32_t q)
{
    uint32_t r = RDQ(q);
    int id = LD32(r + Q_PTR);
    return id > 0 && id < 512 && streams[id].used ? &streams[id] : NULL;
}

static void send_pkt(struct kstream *s, uint32_t op, uint32_t a, uint32_t b, const void *ctl, uint32_t cl,
                     const void *data, uint32_t dl)
{
    if (s->sock < 0) return;
    struct xmsg h = {op, a, b, 0, 0, cl, dl};
    if (xmsg_send(s->sock, &h, ctl, data, MSG_NOSIGNAL) < 0 && errno != EPIPE)
        rt_log("xnsk: stream %d: send failed: %s", s->id, strerror(errno));
}

/* copy a message chain's data of one class into a host buffer */
static uint32_t gather(uint32_t mp, int want_data, uint8_t *buf, uint32_t cap, uint32_t *rest)
{
    uint32_t n = 0;
    for (; mp; mp = LD32(mp + B_CONT)) {
        int isdata = LDU8(LD32(mp + B_DATAP) + DB_TYPE) == M_DATA;
        if (isdata != want_data) { if (want_data) continue; else break; }
        uint32_t r = LD32(mp + B_RPTR), w = LD32(mp + B_WPTR);
        uint32_t len = w > r ? w - r : 0;
        if (n + len > cap) len = cap - n;
        memcpy(buf + n, G2H(r), len);
        n += len;
    }
    if (rest) *rest = 0;
    return n;
}

static void trace_msg(const char *dir, struct kstream *s, uint32_t op, uint32_t a, uint32_t b,
                      const uint8_t *ctl, uint32_t cl, const uint8_t *data, uint32_t dl);

static struct kstream *ioc_reply_target(struct kstream *s)
{
    int id = s->ioc_reply;
    if (id <= 0 || id >= 512 || !streams[id].used) return NULL;
    return streams[id].connseq == s->ioc_reply_seq ? &streams[id] : NULL;
}

/* ---- stream head read side: messages arriving from below */
static uint32_t head_rput(CPU *C)
{
    uint32_t q = A(0), mp = A(1);
    struct kstream *s = stream_of_head(q);
    uint32_t type = LDU8(LD32(mp + B_DATAP) + DB_TYPE);
    if (!s) { k_freemsg(mp); RETURN(0); }
    static uint8_t ctl[XNS_MAXPKT], data[XNS_MAXPKT];
    switch (type) {
    case M_DATA: case M_PROTO: case M_PCPROTO: {
        uint32_t cl = type == M_DATA ? 0 : gather(mp, 0, ctl, sizeof ctl, NULL);
        uint32_t dl = gather(type == M_DATA ? mp : LD32(mp + B_CONT), 1, data, sizeof data, NULL);
        if (rt_trace & TR_FILES) trace_msg("to client", s, X_MSG, type, 0, ctl, cl, data, dl);
        send_pkt(s, X_MSG, type == M_DATA ? 0 : type == M_PROTO ? 1 : 2, LDU8(mp + B_BAND), ctl, cl, data, dl);
        k_freemsg(mp);
        break;
    }
    case M_IOCACK: case M_IOCNAK: {
        uint32_t ioc = LD32(mp + B_RPTR);
        if (!s->ioc_pending || LD32(ioc + IOC_ID) != s->ioc_id) { k_freemsg(mp); break; }
        s->ioc_pending = 0;
        int err = type == M_IOCNAK ? (LD32(ioc + IOC_ERROR) ? LD32(ioc + IOC_ERROR) : 22) : LD32(ioc + IOC_ERROR);
        uint32_t rval = LD32(ioc + IOC_RVAL);
        if (s->ioc_kind == 1) {        /* I_LINK / I_PLINK */
            struct kstream *l = &streams[s->ioc_lower];
            if (err) {                 /* restore the lower stream's head */
                k_setq(l->head, head_rinit, head_winit);
            } else {
                l->linked = 1;
                l->muxid = rval = l->muxid;
                l->link_upper = s->id;
            }
        }
        uint32_t dl = 0;
        if (!err && LD32(mp + B_CONT)) {
            dl = gather(LD32(mp + B_CONT), 1, data, sizeof data, NULL);
            uint32_t cnt = LD32(ioc + IOC_COUNT);
            if (cnt != TRANSPARENT && dl > cnt) dl = cnt;
        }
        struct kstream *rs = ioc_reply_target(s);
        if (rs) send_pkt(rs, X_IOCREPLY, rval, err, NULL, 0, data, dl);
        k_freemsg(mp);
        break;
    }
    case M_FLUSH: {
        uint8_t f = LDU8(LD32(mp + B_RPTR));
        if (f & FLUSHW) {
            ST8(LD32(mp + B_RPTR), f & ~FLUSHR);
            k_qreply(q, mp);
        } else k_freemsg(mp);
        break;
    }
    case M_ERROR: case M_HANGUP:
        s->error = type == M_HANGUP ? 6 : LDU8(LD32(mp + B_RPTR));   /* ENXIO for hangup */
        send_pkt(s, X_ERROR, s->error, type, NULL, 0, NULL, 0);
        k_freemsg(mp);
        break;
    case M_COPYIN: case M_COPYOUT: {
        /* transparent ioctls are not used by the Solaris XNS user code; fail them */
        ST8(LD32(mp + B_DATAP) + DB_TYPE, M_IOCDATA);
        uint32_t cr = LD32(mp + B_RPTR);
        ST32(cr + 12, 1);   /* cp_rval != 0: failure */
        k_qreply(q, mp);
        break;
    }
    default:
        k_freemsg(mp);
    }
    RETURN(0);
}
static uint32_t head_wput(CPU *C) { k_putnext(A(0), A(1)); RETURN(0); }

/* ---- building and tearing down streams */
static uint32_t top_wq(struct kstream *s) { return WRQ(s->nmods ? s->modq[s->nmods - 1] : s->drvq); }
static uint32_t top_rq(struct kstream *s) { return s->nmods ? s->modq[s->nmods - 1] : s->drvq; }

static void relink(struct kstream *s)
{
    /* write side: head -> top module ... -> driver; read side: driver -> ... -> head */
    uint32_t below_w = WRQ(s->drvq);
    for (int i = 0; i < s->nmods; i++) {
        kern_set_next(WRQ(s->modq[i]), below_w);
        below_w = WRQ(s->modq[i]);
    }
    kern_set_next(WRQ(s->head), below_w);
    uint32_t prev_r = s->drvq;
    for (int i = 0; i < s->nmods; i++) { kern_set_next(prev_r, s->modq[i]); prev_r = s->modq[i]; }
    kern_set_next(prev_r, s->head);
}

static int push_module(struct kstream *s, const char *name)
{
    struct kfmod *f = kern_fmod(name);
    if (!f || !f->streamtab) { rt_log("xnsk: no STREAMS module %s", name); return 22; }
    if (s->nmods >= 8) return 34;
    uint32_t st = f->streamtab;
    uint32_t q = k_allocq_pair(LD32(st + ST_RDINIT), LD32(st + ST_WRINIT));
    s->modq[s->nmods] = q;
    snprintf(s->modname[s->nmods], 16, "%s", name);
    s->nmods++;
    relink(s);
    uint32_t devp = rt_gmalloc(4);
    ST32(devp, s->dev);
    uint32_t qopen = LD32(LD32(st + ST_RDINIT) + QI_QOPEN);
    int32_t r = qopen ? (int32_t)rt_call_guest(KC, qopen, 5, q, devp, 3, MODOPEN, s->cred) : 0;
    rt_gfree(devp);
    kern_run_queues();
    if (r) {
        rt_log("xnsk: open of module %s failed: %d", name, r);
        s->nmods--;
        relink(s);
        kern_forget_queue(q); kern_forget_queue(q + Q_SIZE);
        return r;
    }
    return 0;
}

static void close_queue_pair(uint32_t q, uint32_t cred)
{
    uint32_t qi = LD32(q + Q_QINFO);
    uint32_t qclose = qi ? LD32(qi + QI_QCLOSE) : 0;
    if (qclose) rt_call_guest(KC, qclose, 3, q, 3, cred);
    kern_run_queues();
    kern_forget_queue(q); kern_forget_queue(q + Q_SIZE);
}

static void pop_module(struct kstream *s)
{
    if (!s->nmods) return;
    uint32_t q = s->modq[--s->nmods];
    close_queue_pair(q, s->cred);
    relink(s);
}

static void destroy_stream(struct kstream *s);
static void unlink_lower(struct kstream *u, struct kstream *l)
{
    /* tell the multiplexor, then give the lower stream its head back */
    uint32_t mp = k_allocb(IOCBLK_SIZE, M_IOCTL);
    uint32_t ioc = LD32(mp + B_RPTR);
    ST32(ioc + IOC_CMD, l->persistent ? I_PUNLINK : I_UNLINK);
    ST32(ioc + IOC_CR, u->cred);
    ST32(ioc + IOC_ID, next_ioc_id++);
    ST32(ioc + IOC_COUNT, LINKBLK_SIZE);
    ST32(mp + B_WPTR, ioc + IOCBLK_SIZE);
    uint32_t lb = k_allocb(LINKBLK_SIZE, M_DATA);
    uint32_t b = LD32(lb + B_RPTR);
    ST32(b + L_QTOP, l->persistent ? 0 : WRQ(u->drvq));
    ST32(b + L_QBOT, WRQ(l->head));
    ST32(b + L_INDEX, l->muxid);
    ST32(lb + B_WPTR, b + LINKBLK_SIZE);
    ST32(mp + B_CONT, lb);
    k_putnext(WRQ(u->head), mp);
    kern_run_queues();
    k_setq(l->head, head_rinit, head_winit);
    l->linked = 0;
    if (l->client_gone) destroy_stream(l);
}

static void destroy_stream(struct kstream *s)
{
    if (!s->used) return;
    if (!s->drv) {             /* accepted connection closed before X_OPEN */
        if (s->sock >= 0) close(s->sock);
        memset(s, 0, sizeof *s);
        return;
    }
    /* unlink streams linked under this one (non-persistent links) */
    for (int i = 1; i < 512; i++)
        if (streams[i].used && streams[i].linked && streams[i].link_upper == s->id && !streams[i].persistent)
            unlink_lower(s, &streams[i]);
    while (s->nmods) pop_module(s);
    if (s->drvq) close_queue_pair(s->drvq, s->cred);
    kern_forget_queue(s->head); kern_forget_queue(s->head + Q_SIZE);
    if (s->sock >= 0) close(s->sock);
    rt_log("xnsk: stream %d (%s) closed", s->id, s->drv ? s->drv->name : "?");
    memset(s, 0, sizeof *s);
}

static struct kstream *new_stream(void)
{
    for (int i = 1; i < 512; i++)
        if (!streams[i].used) {
            struct kstream *s = &streams[i];
            memset(s, 0, sizeof *s);
            s->used = 1; s->id = i; s->sock = -1;
            return s;
        }
    return NULL;
}

static int open_stream(struct kstream *s, const char *devname, uint32_t oflag, uint32_t uid, uint32_t gid)
{
    const char *drvname = devname;
    for (int i = 0; i < ndevnames; i++) if (!strcmp(devnames[i].name, devname)) { drvname = devnames[i].driver; break; }
    struct kdriver *d = kern_driver(drvname);
    if (!d || !d->streamtab) return 2;   /* ENOENT */
    s->drv = d;
    s->cred = k_cred(uid, gid);
    s->head = k_allocq_pair(head_rinit, head_winit);
    ST32(s->head + Q_PTR, s->id);
    ST32(s->head + Q_SIZE + Q_PTR, s->id);
    uint32_t st = d->streamtab;
    s->drvq = k_allocq_pair(LD32(st + ST_RDINIT), LD32(st + ST_WRINIT));
    relink(s);
    s->dev = (uint32_t)d->major << NMINORBITS;
    uint32_t devp = rt_gmalloc(4);
    ST32(devp, s->dev);
    uint32_t qopen = LD32(LD32(st + ST_RDINIT) + QI_QOPEN);
    int32_t r = qopen ? (int32_t)rt_call_guest(KC, qopen, 5, s->drvq, devp, oflag & 3, CLONEOPEN, s->cred) : 0;
    s->dev = LD32(devp);
    rt_gfree(devp);
    kern_run_queues();
    if (r) { rt_log("xnsk: open of %s failed: %d", devname, r); return r; }
    /* autopush */
    for (int i = 0; i < napush; i++)
        if (!strcmp(apushes[i].driver, d->name))
            for (int k = 0; k < apushes[i].n; k++) {
                int pr = push_module(s, apushes[i].mods[k]);
                if (pr) return pr;
            }
    rt_log("xnsk: stream %d: %s opened (dev %u,%u%s)", s->id, devname, s->dev >> NMINORBITS, s->dev & MAXMIN,
           s->nmods ? ", modules pushed" : "");
    return 0;
}

/* ---- requests from clients */
static void trace_msg(const char *dir, struct kstream *s, uint32_t op, uint32_t a, uint32_t b,
                      const uint8_t *ctl, uint32_t cl, const uint8_t *data, uint32_t dl)
{
    char hc[2 * 48 + 1] = "", hd[2 * 96 + 1] = "";
    for (uint32_t i = 0; i < cl && i < 48; i++) snprintf(hc + 2 * i, 3, "%02x", ctl[i]);
    for (uint32_t i = 0; i < dl && i < 96; i++) snprintf(hd + 2 * i, 3, "%02x", data[i]);
    rt_log("xnsk: stream %d (%s) %s: op %u a %u b %u ctl %u [%s] data %u [%s]", s->id,
           s->drv ? s->drv->name : "?", dir, op, a, b, cl, hc, dl, hd);
}

static uint32_t mk_data(const uint8_t *p, uint32_t n, uint32_t type)
{
    uint32_t mp = k_allocb(n, type);
    if (n) memcpy(G2H(LD32(mp + B_WPTR)), p, n);
    ST32(mp + B_WPTR, LD32(mp + B_WPTR) + n);
    return mp;
}

static void do_ioctl(struct kstream *s, struct xmsg *h, const uint8_t *data, struct kstream *reply)
{
    uint32_t cmd = h->a;
    s->ioc_reply = reply->id;
    s->ioc_reply_seq = reply->connseq;
    char name[32];
    switch (cmd) {
    case I_STR: {
        uint32_t mp = k_allocb(IOCBLK_SIZE, M_IOCTL);
        uint32_t ioc = LD32(mp + B_RPTR);
        s->ioc_id = next_ioc_id++;
        ST32(ioc + IOC_CMD, h->c);
        ST32(ioc + IOC_CR, s->cred);
        ST32(ioc + IOC_ID, s->ioc_id);
        ST32(ioc + IOC_COUNT, h->data_len);
        ST32(mp + B_WPTR, ioc + IOCBLK_SIZE);
        if (h->data_len) ST32(mp + B_CONT, mk_data(data, h->data_len, M_DATA));
        s->ioc_pending = 1; s->ioc_kind = 0;
        s->ioc_deadline = kern_ticks() + 100 * ((int32_t)h->d > 0 ? h->d : 15);
        k_putnext(WRQ(s->head), mp);
        return;   /* reply when the M_IOCACK/M_IOCNAK arrives */
    }
    case I_LINK: case I_PLINK: {
        int lid = h->b;
        if (lid <= 0 || lid >= 512 || !streams[lid].used || streams[lid].linked || lid == s->id) break;
        uint32_t st = s->drv->streamtab;
        if (!LD32(st + ST_MUXRINIT)) break;
        struct kstream *l = &streams[lid];
        l->muxid = next_muxid++;
        l->persistent = cmd == I_PLINK;
        k_setq(l->head, LD32(st + ST_MUXRINIT), LD32(st + ST_MUXWINIT));
        uint32_t mp = k_allocb(IOCBLK_SIZE, M_IOCTL);
        uint32_t ioc = LD32(mp + B_RPTR);
        s->ioc_id = next_ioc_id++;
        ST32(ioc + IOC_CMD, cmd);
        ST32(ioc + IOC_CR, s->cred);
        ST32(ioc + IOC_ID, s->ioc_id);
        ST32(ioc + IOC_COUNT, LINKBLK_SIZE);
        ST32(mp + B_WPTR, ioc + IOCBLK_SIZE);
        uint32_t lb = k_allocb(LINKBLK_SIZE, M_DATA);
        uint32_t b = LD32(lb + B_RPTR);
        ST32(b + L_QTOP, cmd == I_PLINK ? 0 : WRQ(s->drvq));
        ST32(b + L_QBOT, WRQ(l->head));
        ST32(b + L_INDEX, l->muxid);
        ST32(lb + B_WPTR, b + LINKBLK_SIZE);
        ST32(mp + B_CONT, lb);
        s->ioc_pending = 1; s->ioc_kind = 1; s->ioc_lower = lid;
        s->ioc_deadline = kern_ticks() + 1500;
        rt_log("xnsk: %s stream %d (%s) under %d (%s), muxid %d", cmd == I_PLINK ? "I_PLINK" : "I_LINK",
               lid, l->drv->name, s->id, s->drv->name, l->muxid);
        k_putnext(WRQ(s->head), mp);
        return;
    }
    case I_UNLINK: case I_PUNLINK: {
        int muxid = (int32_t)h->b, n = 0;
        for (int i = 1; i < 512; i++) {
            struct kstream *l = &streams[i];
            if (!l->used || !l->linked || l->link_upper != s->id) continue;
            if (muxid != -1 && l->muxid != muxid) continue;
            if ((cmd == I_PUNLINK) != (l->persistent != 0)) continue;
            unlink_lower(s, l);
            n++;
        }
        send_pkt(reply, X_IOCREPLY, 0, n || muxid == -1 ? 0 : 22, NULL, 0, NULL, 0);
        return;
    }
    case I_PUSH:
        snprintf(name, sizeof name, "%.*s", (int)(h->data_len < 31 ? h->data_len : 31), (const char *)data);
        send_pkt(reply, X_IOCREPLY, 0, push_module(s, name), NULL, 0, NULL, 0);
        return;
    case I_POP:
        if (!s->nmods) break;
        pop_module(s);
        send_pkt(reply, X_IOCREPLY, 0, 0, NULL, 0, NULL, 0);
        return;
    case I_LOOK: {
        const char *n = s->nmods ? s->modname[s->nmods - 1] : NULL;
        if (!n) break;
        send_pkt(reply, X_IOCREPLY, 0, 0, NULL, 0, n, strlen(n) + 1);
        return;
    }
    case I_FIND: {
        snprintf(name, sizeof name, "%.*s", (int)(h->data_len < 31 ? h->data_len : 31), (const char *)data);
        int found = 0;
        for (int i = 0; i < s->nmods; i++) if (!strcmp(s->modname[i], name)) found = 1;
        send_pkt(reply, X_IOCREPLY, found, kern_fmod(name) ? 0 : 22, NULL, 0, NULL, 0);
        return;
    }
    case I_FLUSH: {
        uint32_t mp = k_allocb(1, M_FLUSH);
        ST8(LD32(mp + B_WPTR), h->b & 3);
        ST32(mp + B_WPTR, LD32(mp + B_WPTR) + 1);
        k_putnext(WRQ(s->head), mp);
        send_pkt(reply, X_IOCREPLY, 0, 0, NULL, 0, NULL, 0);
        return;
    }
    case I_SRDOPT: s->rdopt = h->b; send_pkt(reply, X_IOCREPLY, 0, 0, NULL, 0, NULL, 0); return;
    case I_GRDOPT: send_pkt(reply, X_IOCREPLY, s->rdopt, 0, NULL, 0, NULL, 0); return;
    case I_CANPUT: send_pkt(reply, X_IOCREPLY, 1, 0, NULL, 0, NULL, 0); return;
    case I_FDINSERT: {
        /* putmsg with the read queue pointer of another stream's driver stored into the
           control part (b = that stream, c = offset, d = high priority); the client sends
           the control part as [u32 ctl_len][ctl][data].  TLI t_accept uses it to pass the
           accepting stream in T_CONN_RES. */
        int tid = h->b;
        uint32_t off = h->c, cl = h->data_len >= 4 ? *(const uint32_t *)data : 0;
        if (tid <= 0 || tid >= 512 || !streams[tid].used || 4 + cl > h->data_len || off + 4 > cl || (off & 3)) break;
        const uint8_t *ctl = data + 4, *dat = ctl + cl;
        uint32_t dl = h->data_len - 4 - cl;
        uint32_t mp = mk_data(ctl, cl, h->d ? M_PCPROTO : M_PROTO);
        ST32(LD32(mp + B_RPTR) + off, streams[tid].drvq);
        if (dl) ST32(mp + B_CONT, mk_data(dat, dl, M_DATA));
        rt_log("xnsk: I_FDINSERT on stream %d (%s): read queue of stream %d (%s) at offset %u",
               s->id, s->drv->name, tid, streams[tid].drv->name, off);
        k_putnext(WRQ(s->head), mp);
        send_pkt(reply, X_IOCREPLY, 0, 0, NULL, 0, NULL, 0);
        return;
    }
    case 0x58494400: send_pkt(reply, X_IOCREPLY, s->id, 0, NULL, 0, NULL, 0); return;   /* 'XID': stream id */
    }
    send_pkt(reply, X_IOCREPLY, (uint32_t)-1, 22, NULL, 0, NULL, 0);
}

static struct kstream *stream_by_peer_key(const char *key)
{
    for (int i = 1; i < 512; i++)
        if (streams[i].used && streams[i].drv && !strcmp(streams[i].peer_key, key)) return &streams[i];
    return NULL;
}

static void handle_packet(struct kstream *s, uint8_t *pkt, ssize_t n)
{
    if (n < (ssize_t)sizeof(struct xmsg)) return;
    struct xmsg *h = (struct xmsg *)pkt;
    if (sizeof *h + (size_t)h->ctl_len + h->data_len > (size_t)n) return;
    const uint8_t *ctl = pkt + sizeof *h, *data = ctl + h->ctl_len;
    if (rt_trace & TR_FILES) trace_msg("from client", s, h->op, h->a, h->op == X_PUTMSG ? h->c : h->b, ctl, h->ctl_len, data, h->data_len);
    switch (h->op) {
    case X_OPEN: {
        char dn[64];
        if (h->ctl_len && h->ctl_len < sizeof s->peer_key) {
            memset(s->peer_key, 0, sizeof s->peer_key);
            memcpy(s->peer_key, ctl, h->ctl_len);
        }
        snprintf(dn, sizeof dn, "%.*s", (int)(h->data_len < 63 ? h->data_len : 63), (const char *)data);
        int err = open_stream(s, dn, h->a, h->b, h->c);
        uint32_t xnsctl = 1;
        send_pkt(s, X_OPENED, err, s->id, &xnsctl, sizeof xnsctl, NULL, 0);
        if (err) { int sk = s->sock; s->sock = -1; destroy_stream(s); close(sk); }
        break;
    }
    case X_CONTROL: {
        if (s->drv || h->ctl_len >= sizeof s->peer_key) break;
        char key[sizeof s->peer_key];
        memset(key, 0, sizeof key);
        memcpy(key, ctl, h->ctl_len);
        struct kstream *target = stream_by_peer_key(key);
        if (!target) send_pkt(s, X_IOCREPLY, (uint32_t)-1, 2, NULL, 0, NULL, 0);
        else do_ioctl(target, h, data, s);
        break;
    }
    case X_PUTMSG: {
        uint32_t mp = 0;
        if (h->ctl_len || h->a) mp = mk_data(ctl, h->ctl_len, h->a ? M_PCPROTO : M_PROTO);
        if (h->data_len || !mp || h->c) {
            uint32_t d = mk_data(data, h->data_len, M_DATA);
            if (mp) ST32(mp + B_CONT, d); else mp = d;
        }
        ST8(mp + B_BAND, h->b);
        k_putnext(WRQ(s->head), mp);
        break;
    }
    case X_WRITE:
        k_putnext(WRQ(s->head), mk_data(data, h->data_len, M_DATA));
        break;
    case X_REINJECT: {
        /* On Solaris a lower stream's head holds what arrived before the link, and the
           local SPP handshake goes through service queues, so the multiplexor (courmux)
           is linked before a connection's first data arrives.  Here that data can reach
           the process first: it gives it back, and it goes up into the multiplexor. */
        if (!s->linked) break;
        uint32_t mp = 0;
        if (h->ctl_len || h->a) mp = mk_data(ctl, h->ctl_len, h->a == 2 ? M_PCPROTO : M_PROTO);
        if (h->data_len || !mp) {
            uint32_t d = mk_data(data, h->data_len, M_DATA);
            if (mp) ST32(mp + B_CONT, d); else mp = d;
        }
        ST8(mp + B_BAND, h->b);
        rt_log("xnsk: stream %d: message received before its I_LINK passed to the multiplexor", s->id);
        k_put(s->head, mp);
        break;
    }
    case X_REQUEUE: {
        /* A stream head is shared by every process holding the descriptor on Solaris.
           Here the socket is that shared queue, so a message one process only peeked at
           (or had to move out of the way of a control reply) goes back onto it.  For an
           unlinked stream the head's put procedure simply emits it to the socket again;
           for a linked lower stream the same put enters the multiplexor, as X_REINJECT. */
        uint32_t mp = 0;
        if (h->ctl_len || h->a) mp = mk_data(ctl, h->ctl_len, h->a == 2 ? M_PCPROTO : M_PROTO);
        if (h->data_len || !mp) {
            uint32_t d = mk_data(data, h->data_len, M_DATA);
            if (mp) ST32(mp + B_CONT, d); else mp = d;
        }
        ST8(mp + B_BAND, h->b);
        k_put(s->head, mp);
        break;
    }
    case X_IOCTL:
        if (s->drv) do_ioctl(s, h, data, s);
        break;
    }
}

/* ------------------------------------------------------------------ loopback DLPI Ethernet (/dev/le) */
#define DL_INFO_REQ 0x00
#define DL_BIND_REQ 0x01
#define DL_UNBIND_REQ 0x02
#define DL_INFO_ACK 0x03
#define DL_BIND_ACK 0x04
#define DL_ERROR_ACK 0x05
#define DL_OK_ACK 0x06
#define DL_UNITDATA_REQ 0x07
#define DL_UNITDATA_IND 0x08
#define DL_ATTACH_REQ 0x0b
#define DL_DETACH_REQ 0x0c
#define DL_ENABMULTI_REQ 0x1d
#define DL_DISABMULTI_REQ 0x1e
#define DL_PROMISCON_REQ 0x1f
#define DL_PROMISCOFF_REQ 0x20
#define DL_PHYS_ADDR_REQ 0x31
#define DL_PHYS_ADDR_ACK 0x32
struct leep { int used; uint32_t rq; uint32_t sap; int attached, bound; };
static struct leep leeps[32];
static uint8_t le_mac[6];

static uint32_t le_reply(uint32_t q, uint32_t len, uint32_t prim)
{
    uint32_t mp = k_allocb(len, M_PCPROTO);
    uint32_t p = LD32(mp + B_RPTR);
    memset(G2H(p), 0, len);
    ST32(p, prim);
    ST32(mp + B_WPTR, p + len);
    (void)q;
    return mp;
}
/* Deliver an Ethernet frame (payload pay/n) to endpoint o as DL_UNITDATA_IND from src */
static void le_deliver(struct leep *o, const uint8_t *src, const uint8_t *dst, const uint8_t *pay, uint32_t n)
{
    uint32_t ind = le_reply(0, 28 + 16, DL_UNITDATA_IND);
    uint32_t a = LD32(ind + B_RPTR);
    ST32(a + 4, 8); ST32(a + 8, 28); ST32(a + 12, 8); ST32(a + 16, 36);
    ST32(a + 20, dst[0] & 1);
    memcpy(G2H(a + 28), dst, 6); ST16(a + 34, o->sap);
    memcpy(G2H(a + 36), src, 6); ST16(a + 42, o->sap);
    ST8(LD32(ind + B_DATAP) + DB_TYPE, M_PROTO);
    uint32_t c = k_allocb(n, M_DATA);
    memcpy(G2H(LD32(c + B_WPTR)), pay, n);
    ST32(c + B_WPTR, LD32(c + B_WPTR) + n);
    ST32(ind + B_CONT, c);
    k_putnext(o->rq, ind);
}

/* An XNS time server station on the segment (every Xerox network had one; xnstime and
   GlobalView's TimeServer ask it for the time and the local time parameters at startup).
   XNS Time Protocol over Packet Exchange (client type 1) on socket 8: request {version 2,
   type 1}; response {version 2, type 2, time (seconds since 1-Jan-1901 GMT), offset
   direction (0 west, 1 east), offset hours, offset minutes, start and end of DST (day of
   year, 0 = none), tolerance type (1 = milliseconds), tolerance}.  The time is the host
   clock; the zone is the host's.  Returns 1 if the frame was a time request. */
static const uint8_t timesrv_mac[6] = {0x02, 0x00, 0xaa, 0x7f, 0x01, 0xfe};
static int le_time_server(struct leep *e, const uint8_t *f, uint32_t n)
{
    if (!e || n < 40 || f[5] != 4 /* PEX */ || (f[16] << 8 | f[17]) != 8 /* time socket */) return 0;
    if ((f[34] << 8 | f[35]) != 1 /* client type: time */ || (f[38] << 8 | f[39]) != 1 /* request */) return 0;
    uint8_t r[30 + 6 + 26];
    memset(r, 0, sizeof r);
    r[0] = r[1] = 0xff;                         /* no checksum */
    r[2] = sizeof r >> 8; r[3] = sizeof r & 0xff;
    r[5] = 4;
    memcpy(r + 6, f + 18, 12);                  /* destination: the requester */
    memcpy(r + 18, f + 6, 4);                   /* source: this network, */
    memcpy(r + 22, timesrv_mac, 6);             /* the time server host, */
    r[28] = 0; r[29] = 8;                       /* the time socket */
    memcpy(r + 30, f + 30, 6);                  /* PEX id and client type */
    uint8_t *t = r + 36;
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    long off = lt.tm_gmtoff;
    uint32_t xt = (uint32_t)(now + 2177452800u);   /* 1901 epoch */
    t[1] = 2; t[3] = 2;
    t[4] = xt >> 24; t[5] = xt >> 16; t[6] = xt >> 8; t[7] = xt;
    /* daylight saving: first and last day of this year's DST period (0 = none), from the
       host zone, like the "LinuxLocal" entry tools/activate.sh adds to localTimeParameters */
    {
        int start = 0, end = 0, prev = -1, y = lt.tm_year;
        for (int d = 0; d < 366; d++) {
            struct tm q = {.tm_year = y, .tm_mon = 0, .tm_mday = 1 + d, .tm_hour = 12, .tm_isdst = -1};
            time_t tt = mktime(&q);
            struct tm r;
            localtime_r(&tt, &r);
            if (r.tm_year != y) break;
            if (prev == 0 && r.tm_isdst > 0) start = r.tm_yday;
            if (prev > 0 && r.tm_isdst <= 0) end = r.tm_yday;
            if (r.tm_isdst <= 0 && d == 0) off = r.tm_gmtoff;   /* standard offset */
            prev = r.tm_isdst;
        }
        t[14] = start >> 8; t[15] = start & 0xff;
        t[16] = end >> 8; t[17] = end & 0xff;
    }
    t[9] = off >= 0;                            /* 1 = east of Greenwich (standard time) */
    if (off < 0) off = -off;
    t[11] = off / 3600; t[13] = off % 3600 / 60;
    t[19] = 1;                                  /* tolerance in milliseconds */
    t[25] = 10;
    if (rt_trace & TR_FILES) rt_log("xnsk: time server: answered time request from socket %02x%02x", f[28], f[29]);
    le_deliver(e, timesrv_mac, le_mac, r, sizeof r);
    return 1;
}

static void le_ok(uint32_t q, uint32_t prim)
{
    uint32_t mp = le_reply(q, 8, DL_OK_ACK);
    ST32(LD32(mp + B_RPTR) + 4, prim);
    k_qreply(q, mp);
}
static void le_err(uint32_t q, uint32_t prim, uint32_t dlerr)
{
    uint32_t mp = le_reply(q, 16, DL_ERROR_ACK);
    uint32_t p = LD32(mp + B_RPTR);
    ST32(p + 4, prim); ST32(p + 8, dlerr); ST32(p + 12, 0);
    k_qreply(q, mp);
}
static struct leep *le_ep(uint32_t q) { int i = LD32(RDQ(q) + Q_PTR); return i > 0 && i < 32 ? &leeps[i] : NULL; }
static uint32_t le_open(CPU *C)
{
    uint32_t q = A(0), devp = A(1);
    int i;
    for (i = 1; i < 32 && leeps[i].used; i++) {}
    if (i == 32) RETURN(12);
    leeps[i] = (struct leep){1, q, 0, 0, 0};
    ST32(q + Q_PTR, i); ST32(q + Q_SIZE + Q_PTR, i);
    ST32(devp, (LD32(devp) & ~MAXMIN) | i);
    RETURN(0);
}
static uint32_t le_close(CPU *C) { struct leep *e = le_ep(A(0)); if (e) e->used = 0; RETURN(0); }
/* The segment: le's frames reach the other XNS hosts (GlobalView instances) on this
   machine.  Each xnskernel binds a datagram socket named after its MAC address in a shared
   directory ($GVX_XNS_ETHER_DIR, default /tmp/.gvx-ether); a frame {dst[6] src[6] sap[2]
   payload} goes to the destination's socket, a broadcast or multicast to every socket there.
   GVX_XNS_ETHER=off keeps the segment to this host alone. */
static int ether_fd = -1;
static char ether_dir[256], ether_me[300];

/* The NetHub backend (Dodo's virtual Ethernet, github.com/devhawala/dodo): instead of the
   directory segment, every frame goes over one TCP connection to a NetHub, which relays it
   to the other machines attached there.  On the wire each frame is a 2-byte big-endian
   length followed by the raw Ethernet frame {dst[6] src[6] type[2] payload}.
   Configured in xnskernel.cfg in the install directory (the parent of the install root;
   $GVX_XNSK_CONFIG names another file):
       network_backend = nethub        (pcap, nethub or local; default: pcap)
       [NetHub]
       host = localhost
       port = 3333
   A hub that is not there (yet, or any more) is tried again every few seconds. */
static int nethub_on, nethub_fd = -1, nethub_port = 3333;
static char nethub_host[256] = "localhost";
static uint8_t nethub_buf[4096];
static size_t nethub_have;
static time_t nethub_next_try;

/* The pcap backend (the default): le is a station on a real Ethernet.  Frames are
   captured from and injected into a host interface through the packet capture library
   (libpcap; Npcap is the same interface), loaded at run time so that neither building nor
   running needs it.  le keeps its own station address, so the interface is opened
   promiscuous; only XNS frames (Ethernet type 0x0600) are captured.
       network_backend = pcap
       [Pcap]
       interface = en0                 (default: the first interface that is up, not loopback)
   Capturing needs the right to open the interface (root, CAP_NET_RAW, or access to
   /dev/bpf*); without it, or without the library, xnskernel does not start. */
static int raw_on = 1;
static char raw_if[64];
static void *raw_pc;
struct raw_hdr { struct timeval ts; uint32_t caplen, len; };
struct raw_if { struct raw_if *next; char *name, *desc; void *addrs; uint32_t flags; };
struct raw_prog { unsigned len; void *insns; };
static int (*raw_next_ex)(void *, struct raw_hdr **, const uint8_t **);
static int (*raw_inject)(void *, const void *, size_t);
static int raw_start(void)
{
    static const char *const names[] = {
#if HOST_MACOS
        "libpcap.dylib", "/usr/lib/libpcap.dylib",
#else
        "libpcap.so.1", "libpcap.so.0.8", "libpcap.so",
#endif
        NULL};
    void *h = NULL;
    for (int i = 0; names[i] && !h; i++) h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!h) { rt_log("xnsk: pcap: no packet capture library (libpcap)"); return 0; }
    void *(*p_create)(const char *, char *) = dlsym(h, "pcap_create");
    int (*p_set)(void *, int) ;
    int (*p_activate)(void *) = dlsym(h, "pcap_activate");
    char *(*p_geterr)(void *) = dlsym(h, "pcap_geterr");
    void (*p_close)(void *) = dlsym(h, "pcap_close");
    int (*p_nonblock)(void *, int, char *) = dlsym(h, "pcap_setnonblock");
    int (*p_fd)(void *) = dlsym(h, "pcap_get_selectable_fd");
    int (*p_compile)(void *, struct raw_prog *, const char *, int, uint32_t) = dlsym(h, "pcap_compile");
    int (*p_setfilter)(void *, struct raw_prog *) = dlsym(h, "pcap_setfilter");
    int (*p_findall)(struct raw_if **, char *) = dlsym(h, "pcap_findalldevs");
    raw_next_ex = dlsym(h, "pcap_next_ex");
    raw_inject = dlsym(h, "pcap_inject");
    if (!p_create || !p_activate || !p_geterr || !p_close || !p_nonblock || !p_fd || !p_compile || !p_setfilter ||
        !p_findall || !raw_next_ex || !raw_inject) { rt_log("xnsk: pcap: unusable packet capture library"); return 0; }
    char err[512] = "";
    if (!*raw_if) {
        struct raw_if *all = NULL;
        if (p_findall(&all, err) == 0)
            for (struct raw_if *d = all; d && !*raw_if; d = d->next)
                if (!(d->flags & 1) && (d->flags & 6) == 6) snprintf(raw_if, sizeof raw_if, "%s", d->name);
        void (*p_freeall)(struct raw_if *) = dlsym(h, "pcap_freealldevs");
        if (all && p_freeall) p_freeall(all);
        if (!*raw_if) { rt_log("xnsk: pcap: no interface to attach to%s%s", *err ? ": " : "", err); return 0; }
    }
    void *pc = p_create(raw_if, err);
    if (!pc) { rt_log("xnsk: pcap %s: %s", raw_if, err); return 0; }
    static const char *const opts[] = {"pcap_set_snaplen", "pcap_set_promisc", "pcap_set_immediate_mode", "pcap_set_timeout"};
    static const int vals[] = {1600, 1, 1, 1};
    for (int i = 0; i < 4; i++) if ((p_set = dlsym(h, opts[i]))) p_set(pc, vals[i]);
    if (p_activate(pc) < 0) { rt_log("xnsk: pcap %s: %s", raw_if, p_geterr(pc)); p_close(pc); return 0; }
    struct raw_prog prog;
    if (p_compile(pc, &prog, "ether proto 0x0600", 1, 0xffffffffu) < 0 || p_setfilter(pc, &prog) < 0 ||
        p_nonblock(pc, 1, err) < 0 || p_fd(pc) < 0) {
        rt_log("xnsk: pcap %s: %s", raw_if, p_geterr(pc));
        p_close(pc);
        return 0;
    }
    void (*p_freecode)(struct raw_prog *) = dlsym(h, "pcap_freecode");
    if (p_freecode) p_freecode(&prog);
    raw_pc = pc;
    ether_fd = p_fd(pc);
    fcntl(ether_fd, F_SETFD, FD_CLOEXEC);
    return 1;
}

static char *cfg_trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}
static void cfg_path(char *out, size_t n)
{
    const char *e = getenv("GVX_XNSK_CONFIG"), *root = getenv("GVX_ROOT");
    *out = 0;
    if (e && *e) { snprintf(out, n, "%s", e); return; }
    char r[1024];
    if (root && *root) snprintf(r, sizeof r, "%s", root);
    else {
        /* no overlay root: this program is ROOT/opt/XSoft/GVX/native/xnskernel */
        char exe[1024], *q;
        if (!rt_hpath("/opt/XSoft/GVX/native/xnskernel", exe, sizeof exe) || !realpath(exe, r)) return;
        for (int i = 0; i < 5 && (q = strrchr(r, '/')); i++) *q = 0;
        if (!*r) return;                      /* installed in /: no install directory */
    }
    size_t l = strlen(r);
    while (l > 1 && r[l - 1] == '/') r[--l] = 0;
    char *q = strrchr(r, '/');
    if (!q) return;
    *q = 0;
    snprintf(out, n, "%s/xnskernel.cfg", r);
}
static void cfg_load(void)
{
    char path[1100], line[512], sect[64] = "";
    cfg_path(path, sizeof path);
    FILE *f = *path ? fopen(path, "r") : NULL;
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *s = cfg_trim(line);
        if (!*s || *s == '#' || *s == ';') continue;
        if (*s == '[') {
            char *e = strchr(s, ']');
            if (e) *e = 0;
            snprintf(sect, sizeof sect, "%s", cfg_trim(s + 1));
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = cfg_trim(s), *v = cfg_trim(eq + 1);
        size_t vl = strlen(v);
        if (vl >= 2 && (*v == '"' || *v == '\'') && v[vl - 1] == *v) { v[vl - 1] = 0; v++; }
        if (!*sect && !strcasecmp(k, "network_backend")) {
            if (!strcasecmp(v, "nethub")) nethub_on = 1, raw_on = 0;
            else if (!strcasecmp(v, "local")) nethub_on = raw_on = 0;
            else if (!strcasecmp(v, "pcap") || !*v) nethub_on = 0, raw_on = 1;
            else rt_log("xnsk: %s: unknown network_backend \"%s\" (pcap, nethub or local)", path, v);
        } else if (!strcasecmp(sect, "Pcap") && !strcasecmp(k, "interface")) {
            snprintf(raw_if, sizeof raw_if, "%s", v);
        } else if (!strcasecmp(sect, "NetHub") && !strcasecmp(k, "host")) {
            if (*v) snprintf(nethub_host, sizeof nethub_host, "%s", v);
        } else if (!strcasecmp(sect, "NetHub") && !strcasecmp(k, "port")) {
            int pn = atoi(v);
            if (pn > 0 && pn < 65536) nethub_port = pn;
            else rt_log("xnsk: %s: bad NetHub port \"%s\"", path, v);
        }
    }
    fclose(f);
    rt_log("xnsk: %s: network backend %s", path, nethub_on ? "nethub" : raw_on ? "pcap" : "local");
}
static void nethub_drop(const char *why)
{
    if (nethub_fd < 0) return;
    rt_log("xnsk: NetHub %s:%d: %s; trying again", nethub_host, nethub_port, why);
    close(nethub_fd);
    nethub_fd = ether_fd = -1;
    nethub_have = 0;
    nethub_next_try = time(NULL) + 3;
}
static void nethub_connect(void)
{
    static int said;
    if (!nethub_on || nethub_fd >= 0 || time(NULL) < nethub_next_try) return;
    nethub_next_try = time(NULL) + 3;
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *res = NULL, *ai;
    char port[16];
    snprintf(port, sizeof port, "%d", nethub_port);
    int gr = getaddrinfo(nethub_host, port, &hints, &res), fd = -1;
    for (ai = gr ? NULL : res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        /* never hang the STREAMS host on an unreachable hub */
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        int cr = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (cr < 0 && errno == EINPROGRESS) {
            struct pollfd p = {fd, POLLOUT, 0};
            int err = 0;
            socklen_t el = sizeof err;
            if (poll(&p, 1, 2000) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && !err) cr = 0;
        }
        if (cr == 0) break;
        close(fd);
        fd = -1;
    }
    if (res) freeaddrinfo(res);
    if (fd < 0) {
        if (!said) rt_log("xnsk: NetHub %s:%d not reachable; trying again every 3 s", nethub_host, nethub_port);
        said = 1;
        return;
    }
    said = 0;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    nethub_fd = ether_fd = fd;
    nethub_have = 0;
    rt_log("xnsk: le attached to NetHub %s:%d as %02x%02x%02x%02x%02x%02x", nethub_host, nethub_port,
           le_mac[0], le_mac[1], le_mac[2], le_mac[3], le_mac[4], le_mac[5]);
}
static void nethub_tx(const uint8_t *f, size_t n)
{
    uint8_t b[2 + 1600];
    if (n < 60) { memset(b + 2 + n, 0, 60 - n); }   /* the Ethernet minimum */
    memcpy(b + 2, f, n);
    if (n < 60) n = 60;
    b[0] = n >> 8; b[1] = n;
    size_t off = 0;
    n += 2;
    while (off < n) {
        ssize_t w = send(nethub_fd, b + off, n - off, 0);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = {nethub_fd, POLLOUT, 0};
            if (poll(&p, 1, 2000) == 1) continue;
            nethub_drop("send timed out");
            return;
        }
        nethub_drop(w < 0 ? strerror(errno) : "closed");
        return;
    }
}

static void ether_open(void)
{
    cfg_load();
    if (nethub_on) { nethub_connect(); return; }   /* the hub is the whole segment */
    if (raw_on) {
        if (!raw_start()) {
            rt_log("xnsk: the pcap network backend cannot start (see network_backend in xnskernel.cfg)");
            _exit(1);
        }
        rt_log("xnsk: le attached to Ethernet %s as %02x%02x%02x%02x%02x%02x", raw_if,
               le_mac[0], le_mac[1], le_mac[2], le_mac[3], le_mac[4], le_mac[5]);
        return;
    }
    const char *m = getenv("GVX_XNS_ETHER");
    if (m && !strcmp(m, "off")) return;
    const char *d = getenv("GVX_XNS_ETHER_DIR");
    snprintf(ether_dir, sizeof ether_dir, "%s", d && *d ? d : "/tmp/.gvx-ether");
    mkdir(ether_dir, 01777);
    chmod(ether_dir, 01777);
    snprintf(ether_me, sizeof ether_me, "%s/%02x%02x%02x%02x%02x%02x", ether_dir,
             le_mac[0], le_mac[1], le_mac[2], le_mac[3], le_mac[4], le_mac[5]);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", ether_me);
    unlink(ether_me);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(fd); return; }
    chmod(ether_me, 0666);
    int sz = 1 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    ether_fd = fd;
    rt_log("xnsk: le segment %s", ether_me);
}
static void ether_send_to(const char *path, const uint8_t *f, size_t n)
{
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    if (sendto(ether_fd, f, n, 0, (struct sockaddr *)&sa, sizeof sa) < 0 && (errno == ECONNREFUSED || errno == ENOENT))
        unlink(path);                         /* a host that is gone */
}
static void ether_tx(const uint8_t *dst, uint32_t sap, uint32_t data)
{
    if (ether_fd < 0 || !data || !memcmp(dst, le_mac, 6)) return;   /* to this host: looped back locally */
    uint8_t f[1600];
    uint32_t n = 14;
    memcpy(f, dst, 6); memcpy(f + 6, le_mac, 6); f[12] = sap >> 8; f[13] = sap;
    for (uint32_t b = data; b && n < sizeof f; b = LD32(b + B_CONT)) {
        uint32_t len = LD32(b + B_WPTR) - LD32(b + B_RPTR);
        if (len > sizeof f - n) len = sizeof f - n;
        memcpy(f + n, G2H(LD32(b + B_RPTR)), len);
        n += len;
    }
    if (nethub_on) { nethub_tx(f, n); return; }
    if (raw_pc) {
        if (n < 60) { memset(f + n, 0, 60 - n); n = 60; }   /* the Ethernet minimum */
        if (raw_inject(raw_pc, f, n) < 0 && (rt_trace & TR_FILES)) rt_log("xnsk: pcap %s: send failed", raw_if);
        return;
    }
    if (dst[0] & 1) {
        DIR *d = opendir(ether_dir);
        struct dirent *de;
        char path[600];
        while (d && (de = readdir(d))) {
            if (strlen(de->d_name) != 12) continue;
            snprintf(path, sizeof path, "%s/%s", ether_dir, de->d_name);
            if (strcmp(path, ether_me)) ether_send_to(path, f, n);
        }
        if (d) closedir(d);
    } else {
        char path[600];
        snprintf(path, sizeof path, "%s/%02x%02x%02x%02x%02x%02x", ether_dir, dst[0], dst[1], dst[2], dst[3], dst[4], dst[5]);
        ether_send_to(path, f, n);
    }
}
static void ether_frame(const uint8_t *f, size_t n)
{
    if (n < 14 || (!(f[0] & 1) && memcmp(f, le_mac, 6))) return;
    uint32_t sap = f[12] << 8 | f[13];
    if (rt_trace & TR_FILES && n >= 14 + 30) {
        const uint8_t *h = f + 14;
        rt_log("xnsk: le rx from %02x%02x%02x%02x%02x%02x: IDP len %u type %u %02x%02x%02x%02x/%02x%02x%02x%02x%02x%02x/%02x%02x"
               " <- %02x%02x%02x%02x/%02x%02x", f[6], f[7], f[8], f[9], f[10], f[11], h[2] << 8 | h[3], h[5],
               h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15], h[16], h[17],
               h[18], h[19], h[20], h[21], h[28], h[29]);
    }
    for (int i = 1; i < 32; i++) {
        struct leep *o = &leeps[i];
        if (o->used && o->bound && o->sap == sap) le_deliver(o, f + 6, f, f + 14, (uint32_t)n - 14);
    }
}
static void ether_rx(void)
{
    if (nethub_on) {
        for (;;) {                             /* (drain; never wait here) */
            ssize_t r = recv(nethub_fd, nethub_buf + nethub_have, sizeof nethub_buf - nethub_have, MSG_DONTWAIT);
            if (r == 0) { nethub_drop("closed by the hub"); return; }
            if (r < 0) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) nethub_drop(strerror(errno));
                return;
            }
            nethub_have += (size_t)r;
            size_t off = 0;
            while (nethub_have - off >= 2) {
                size_t len = nethub_buf[off] << 8 | nethub_buf[off + 1];
                if (len > sizeof nethub_buf - 2) { nethub_drop("oversized frame"); return; }
                if (nethub_have - off < 2 + len) break;
                ether_frame(nethub_buf + off + 2, len);
                if (nethub_fd < 0) return;
                off += 2 + len;
            }
            memmove(nethub_buf, nethub_buf + off, nethub_have - off);
            nethub_have -= off;
        }
    }
    if (raw_pc) {
        struct raw_hdr *h;
        const uint8_t *d;
        while (raw_next_ex(raw_pc, &h, &d) == 1) {   /* (drain; never wait here) */
            size_t n = h->caplen;
            if (n < 14 + 30 || !memcmp(d + 6, le_mac, 6)) continue;   /* (this host's own frame, seen sent) */
            size_t idp = ((d[16] << 8 | d[17]) + 1) & ~1u;           /* without the Ethernet padding */
            if (idp >= 30 && 14 + idp < n) n = 14 + idp;
            ether_frame(d, n);
        }
        return;
    }
    uint8_t f[1600];
    ssize_t n;
    while ((n = recv(ether_fd, f, sizeof f, MSG_DONTWAIT)) >= 14) ether_frame(f, (size_t)n);   /* (drain; never wait here) */
}

static uint32_t le_rput(CPU *C) { k_putnext(A(0), A(1)); RETURN(0); }
static uint32_t le_wput(CPU *C)
{
    uint32_t q = A(0), mp = A(1);
    struct leep *e = le_ep(q);
    uint32_t type = LDU8(LD32(mp + B_DATAP) + DB_TYPE);
    if (type == M_FLUSH) {
        uint8_t f = LDU8(LD32(mp + B_RPTR));
        if (f & FLUSHR) { ST8(LD32(mp + B_RPTR), f & ~FLUSHW); k_qreply(q, mp); } else k_freemsg(mp);
        RETURN(0);
    }
    if (type == M_IOCTL) {
        ST8(LD32(mp + B_DATAP) + DB_TYPE, M_IOCNAK);
        ST32(LD32(mp + B_RPTR) + IOC_ERROR, 22);
        k_qreply(q, mp);
        RETURN(0);
    }
    if (type != M_PROTO && type != M_PCPROTO) { k_freemsg(mp); RETURN(0); }
    uint32_t p = LD32(mp + B_RPTR), prim = LD32(p);
    switch (prim) {
    case DL_INFO_REQ: {
        uint32_t r = le_reply(q, 76 + 8 + 6, DL_INFO_ACK);
        uint32_t a = LD32(r + B_RPTR);
        ST32(a + 4, 1500); ST32(a + 8, 46); ST32(a + 12, 8); ST32(a + 16, 4 /* DL_ETHER */);
        ST32(a + 24, e && e->bound ? 3 /* DL_IDLE */ : e && e->attached ? 1 /* DL_UNBOUND */ : 2 /* DL_UNATTACHED */);
        ST32(a + 28, (uint32_t)-2); ST32(a + 32, 1 /* DL_CLDLS */);
        ST32(a + 52, 0x2 /* DL_STYLE2 */); ST32(a + 56, 76); ST32(a + 60, 2 /* DL_VERSION_2 */);
        ST32(a + 64, 6); ST32(a + 68, 84);
        memcpy(G2H(a + 76), le_mac, 6); ST16(a + 82, e ? e->sap : 0);
        memset(G2H(a + 84), 0xff, 6);
        k_freemsg(mp); k_qreply(q, r);
        break;
    }
    case DL_ATTACH_REQ: if (e) e->attached = 1; k_freemsg(mp); le_ok(q, prim); break;
    case DL_DETACH_REQ: if (e) e->attached = 0; k_freemsg(mp); le_ok(q, prim); break;
    case DL_BIND_REQ: {
        if (e) { e->sap = LD32(p + 4); e->bound = 1; }
        uint32_t r = le_reply(q, 24 + 8, DL_BIND_ACK);
        uint32_t a = LD32(r + B_RPTR);
        ST32(a + 4, e ? e->sap : 0); ST32(a + 8, 8); ST32(a + 12, 24);
        memcpy(G2H(a + 24), le_mac, 6); ST16(a + 30, e ? e->sap : 0);
        rt_log("xnsk: le: bound sap %#x", e ? e->sap : 0);
        k_freemsg(mp); k_qreply(q, r);
        break;
    }
    case DL_UNBIND_REQ: if (e) e->bound = 0; k_freemsg(mp); le_ok(q, prim); break;
    case DL_PHYS_ADDR_REQ: {
        uint32_t r = le_reply(q, 12 + 6, DL_PHYS_ADDR_ACK);
        uint32_t a = LD32(r + B_RPTR);
        ST32(a + 4, 6); ST32(a + 8, 12);
        memcpy(G2H(a + 12), le_mac, 6);
        k_freemsg(mp); k_qreply(q, r);
        break;
    }
    case DL_ENABMULTI_REQ: case DL_DISABMULTI_REQ: case DL_PROMISCON_REQ: case DL_PROMISCOFF_REQ:
        k_freemsg(mp); le_ok(q, prim); break;
    case DL_UNITDATA_REQ: {
        /* a loopback segment with only this host on it: deliver to the other bound
           endpoints with the same SAP (for example a second XNS router instance) */
        uint32_t dlen = LD32(p + 4), doff = LD32(p + 8);
        uint8_t dst[8] = {0};
        memcpy(dst, G2H(p + doff), dlen < 8 ? dlen : 8);
        uint32_t data = LD32(mp + B_CONT);
        if (rt_trace & TR_FILES && data && LD32(data + B_WPTR) - LD32(data + B_RPTR) >= 30) {
            /* IDP header: checksum, length, transport control, packet type, dest (net, host,
               socket), source (net, host, socket) */
            const uint8_t *h = G2H(LD32(data + B_RPTR));
            rt_log("xnsk: le tx to %02x%02x%02x%02x%02x%02x: IDP len %u type %u %02x%02x%02x%02x/%02x%02x%02x%02x%02x%02x/%02x%02x"
                   " <- socket %02x%02x", dst[0], dst[1], dst[2], dst[3], dst[4], dst[5], h[2] << 8 | h[3], h[5],
                   h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15], h[16], h[17], h[28], h[29]);
        }
        if (data && e && e->sap == 0x600 && (dst[0] & 1)) {   /* broadcast IDP */
            uint8_t frame[1536];
            uint32_t n = 0;
            for (uint32_t b = data; b && n < sizeof frame; b = LD32(b + B_CONT)) {
                uint32_t len = LD32(b + B_WPTR) - LD32(b + B_RPTR);
                if (len > sizeof frame - n) len = sizeof frame - n;
                memcpy(frame + n, G2H(LD32(b + B_RPTR)), len);
                n += len;
            }
            if (rt_trace & TR_FILES && n >= 40 && frame[5] == 4)
                rt_log("xnsk: PEX broadcast to socket %u, client type %u", frame[16] << 8 | frame[17], frame[34] << 8 | frame[35]);
            le_time_server(e, frame, n);
        }
        if (e) ether_tx(dst, e->sap, data);   /* the other hosts on the segment */
        for (int i = 1; i < 32; i++) {
            struct leep *o = &leeps[i];
            /* Broadcast and multicast frames are looped back to every stream bound to the
               SAP, the sender included, as Solaris' le driver does: a Clearinghouse on this
               host must hear its own clients' expanding-ring broadcasts (socket 20). */
            if (!o->used || !o->bound || (o == e && !(dst[0] & 1)) || (e && o->sap != e->sap)) continue;
            uint32_t ind = le_reply(q, 28 + 16, DL_UNITDATA_IND);
            uint32_t a = LD32(ind + B_RPTR);
            ST32(a + 4, 8); ST32(a + 8, 28); ST32(a + 12, 8); ST32(a + 16, 36);
            ST32(a + 20, dst[0] & 1);
            memcpy(G2H(a + 28), dst, 6); ST16(a + 34, o->sap);
            memcpy(G2H(a + 36), le_mac, 6); ST16(a + 42, o->sap);
            ST8(LD32(ind + B_DATAP) + DB_TYPE, M_PROTO);
            if (data) ST32(ind + B_CONT, LD32(LD32(data + B_DATAP) + DB_REF) ? 0 : 0);
            ST32(ind + B_CONT, data ? k_allocb(0, M_DATA) : 0);
            if (data) {   /* copy the payload */
                uint32_t n = k_msgdsize(data);
                uint32_t c = k_allocb(n, M_DATA), w = LD32(c + B_WPTR);
                for (uint32_t b = data; b; b = LD32(b + B_CONT)) {
                    uint32_t len = LD32(b + B_WPTR) - LD32(b + B_RPTR);
                    memcpy(G2H(w), G2H(LD32(b + B_RPTR)), len);
                    w += len;
                }
                ST32(c + B_WPTR, w);
                k_freemsg(LD32(ind + B_CONT));
                ST32(ind + B_CONT, c);
            }
            k_putnext(o->rq, ind);
        }
        k_freemsg(mp);
        break;
    }
    default:
        k_freemsg(mp);
        le_err(q, prim, 0x12 /* DL_NOTSUPPORTED */);
    }
    RETURN(0);
}

static void le_install(void)
{
    uint32_t rinit = k_native_qinit(le_rput, NULL, "le"), winit = k_native_qinit(le_wput, NULL, "le");
    /* open/close procedures */
    extern uint32_t rt_find_free(uint32_t, uint32_t, uint32_t);
    uint32_t ostub = rt_find_free(0x2000, 0x40000000u, 0x2000);
    rt_map_fixed(ostub, 0x2000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    rt_add_import(ostub, le_open);
    rt_add_import(ostub + 8, le_close);
    ST32(rinit + QI_QOPEN, ostub);
    ST32(rinit + QI_QCLOSE, ostub + 8);
    uint32_t st = rt_gmalloc(16);
    memset(G2H(st), 0, 16);
    ST32(st + ST_RDINIT, rinit); ST32(st + ST_WRINIT, winit);
    kern_add_native_driver("le", st);
    /* A locally administered MAC address: the workstation's XNS host number, which the
       Clearinghouse records, so it must not change.  It is kept in the install
       (/opt/XSoft/Comm/hostid.<uid>), made the first time from the host id and the user
       (every user's GlobalView is a host of its own on the segment); GVX_XNS_HOSTID
       overrides it. */
    uint32_t h = (uint32_t)gethostid() ^ ((uint32_t)getuid() * 2654435761u);
    const char *mx = getenv("GVX_XNS_HOSTID");
    if (mx && *mx) h = (uint32_t)strtoul(mx, NULL, 16);
    else {
        char gp[64], hp[1024], line[64];
        snprintf(gp, sizeof gp, "/opt/XSoft/Comm/hostid.%u", (unsigned)getuid());
        const char *path = rt_hpath(gp, hp, sizeof hp);
        FILE *hf = path ? fopen(path, "r") : NULL;
        uint32_t saved = 0;
        if (hf) {
            if (fgets(line, sizeof line, hf)) saved = (uint32_t)strtoul(line, NULL, 16);
            fclose(hf);
        }
        if (saved) h = saved;
        else if (path && (hf = fopen(path, "w"))) {
            fprintf(hf, "%06x\n", h & 0xffffff);
            fclose(hf);
            rt_log("xnsk: XNS host number %06x saved in %s", h & 0xffffff, path);
        }
    }
    le_mac[0] = 0x02; le_mac[1] = 0x00; le_mac[2] = 0xaa;
    le_mac[3] = h >> 16; le_mac[4] = h >> 8; le_mac[5] = h;
}

/* ------------------------------------------------------------------ main loop */
int rt_has_native_main = 1;
void rt_native_main(CPU *C, int argc, char **argv)
{
    KC = C;
    const char *drvdir = "/opt/XSoft/Comm/drv", *apfile = "/opt/XSoft/Comm/bin/install.ap";
    int fg = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) drvdir = argv[++i];
        else if (!strcmp(argv[i], "-a") && i + 1 < argc) apfile = argv[++i];
        else if (!strcmp(argv[i], "-f")) fg = 1;
    }
    signal(SIGPIPE, SIG_IGN);
    kern_init();
    head_rinit = k_native_qinit(head_rput, NULL, "strrhead");
    head_winit = k_native_qinit(head_wput, NULL, "strwhead");
    static const char *mods[] = {"courmux", "xr", "pexti", "pextim_xpe", "xpe_xr", "xs_xr", "xecho_xr", "nulls", NULL};
    for (int i = 0; mods[i]; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/%s", drvdir, mods[i]);
        struct kmod *m = kobj_load(p);
        if (!m) { fprintf(stderr, "xnskernel: cannot load %s\n", p); _exit(1); }
        kern_install_module(m);
    }
    le_install();
    ether_open();
    extern void timod_install(void);
    timod_install();
    /* /dev names: every driver by name, plus the devlink.tab aliases XIST adds */
    add_devname("xecho", "xecho_xr");
    add_devname("xpe", "xpe_xr");
    add_devname("xs", "xs_xr");
    add_devname("pextim", "pextim_xpe");
    load_autopush(apfile);
    int ls = socket(AF_UNIX, XNSK_SOCKTYPE, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", XNSK_SOCKET);
    unlink(XNSK_SOCKET);
    if (ls < 0 || bind(ls, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(ls, 64) < 0) {
        rt_log("xnsk: cannot listen on %s: %s", XNSK_SOCKET, strerror(errno));
        fprintf(stderr, "xnskernel: cannot listen on %s: %s\n", XNSK_SOCKET, strerror(errno));
        _exit(1);
    }
    chmod(XNSK_SOCKET, 0666);
    rt_log("xnsk: ready: %d drivers, %d STREAMS modules, listening on %s", nkdrivers, nkfmods, XNSK_SOCKET);
    fprintf(stderr, "xnskernel: XNS STREAMS host ready (%d drivers, %d modules)\n", nkdrivers, nkfmods);
    if (!fg) {   /* daemon: detach from the caller's terminal and pipes */
        if (fork() > 0) _exit(0);
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
    }
    static uint8_t pkt[XNS_MAXPKT + sizeof(struct xmsg) + XNS_MAXPKT];
    for (;;) {
        struct pollfd pf[513];
        int map[513], np = 0;
        pf[np].fd = ls; pf[np].events = POLLIN; map[np++] = 0;
        int ether_k = -1;
        nethub_connect();
        if (ether_fd >= 0) { ether_k = np; pf[np].fd = ether_fd; pf[np].events = POLLIN; map[np++] = 0; }
        for (int i = 1; i < 512; i++)
            if (streams[i].used && streams[i].sock >= 0) { pf[np].fd = streams[i].sock; pf[np].events = POLLIN; map[np++] = i; }
        int to = kern_run_timers();
        /* pending ioctl timeouts */
        uint32_t now = kern_ticks();
        for (int i = 1; i < 512; i++) {
            struct kstream *s = &streams[i];
            if (s->used && s->ioc_pending && (int32_t)(now - s->ioc_deadline) >= 0) {
                s->ioc_pending = 0;
                if (s->ioc_kind == 1) k_setq(streams[s->ioc_lower].head, head_rinit, head_winit);
                struct kstream *rs = ioc_reply_target(s);
                if (rs) send_pkt(rs, X_IOCREPLY, (uint32_t)-1, 62 /* ETIME */, NULL, 0, NULL, 0);
            } else if (s->used && s->ioc_pending) {
                int ms = (int32_t)(s->ioc_deadline - now) * 10;
                if (to < 0 || ms < to) to = ms;
            }
        }
        if (nethub_on && nethub_fd < 0 && (to < 0 || to > 3000)) to = 3000;   /* look for the hub again */
        if (poll(pf, np, to) < 0 && errno != EINTR) break;
        if (pf[0].revents & POLLIN) {
            int c = accept(ls, NULL, NULL);
            if (c >= 0) {
                struct kstream *s = new_stream();
                if (s) {
                    s->sock = c;
                    s->connseq = next_connseq++;
                    struct sockaddr_un ca;
                    socklen_t cl = sizeof ca;
                    if (getpeername(c, (struct sockaddr *)&ca, &cl) == 0 && ca.sun_family == AF_UNIX)
                        snprintf(s->peer_key, sizeof s->peer_key, "%s", ca.sun_path);
#if HOST_MACOS
                    uid_t pu; gid_t pg; pid_t pp = 0; socklen_t pl = sizeof pp;
                    if (getpeereid(c, &pu, &pg) == 0) { s->peer_uid = pu; s->peer_gid = pg; }
                    if (getsockopt(c, SOL_LOCAL, LOCAL_PEERPID, &pp, &pl) == 0) s->peer_pid = pp;
#else
                    struct ucred uc;
                    socklen_t ul = sizeof uc;
                    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &uc, &ul) == 0) {
                        s->peer_uid = uc.uid; s->peer_gid = uc.gid; s->peer_pid = uc.pid;
                    }
#endif
                } else close(c);
            }
        }
        if (ether_k >= 0 && (pf[ether_k].revents & (POLLIN | POLLHUP | POLLERR))) { ether_rx(); kern_run_queues(); }
        for (int k = 1; k < np; k++) {
            if (k == ether_k) continue;
            struct kstream *s = &streams[map[k]];
            if (!(pf[k].revents & (POLLIN | POLLHUP | POLLERR)) || !s->used) continue;
            ssize_t n = xmsg_recv(s->sock, pkt, sizeof pkt, 0);
            if (n <= 0) {                 /* every holder of the descriptor has closed it */
                close(s->sock);
                s->sock = -1;
                s->client_gone = 1;
                if (!s->linked) destroy_stream(s);
                continue;
            }
            kern_set_curproc(s->peer_uid, s->peer_gid, s->peer_pid);
            handle_packet(s, pkt, n);
            kern_run_queues();
        }
        kern_run_queues();
    }
}

/* the runtime expects these tables from a translated executable; a native host has none */
const uint32_t rt_ntab = 0;
const struct rt_entry rt_tab[1];
const uint32_t rt_nsym = 0;
const struct rt_sym rt_syms[1];
const uint32_t rt_nimp = 0;
const struct { uint32_t pc; const char *name; } rt_imps[1];
const uint32_t rt_ncopy = 0;
const struct { uint32_t addr, size; const char *name; } rt_copies[1];
/* a native program: no embedded SPARC image */
#if HOST_MACOS
__asm__(".section __TEXT,__const\n.globl _rt_image\n.globl _rt_image_end\n_rt_image:\n_rt_image_end:\n.text");
#else
__asm__(".section .rodata\n.globl rt_image\n.globl rt_image_end\nrt_image:\nrt_image_end:\n.previous");
#endif
