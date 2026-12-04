/*
 * rt_tli.c - the Solaris 2.6 Transport Layer Interface (libnsl t_* functions) for
 * translated programs that import it: the XNS tools xnsstart and tihelper.
 *
 * TLI is a library over STREAMS: t_open opens the transport device and pushes timod;
 * t_bind/t_unbind/t_getinfo/t_optmgmt are TI_* I_STR ioctls that timod turns into TPI
 * requests; data transfer is putmsg/getmsg of TPI primitives (T_UNITDATA_REQ,
 * T_CONN_IND, ...).  The transports are the Mentat XNS drivers in the xnskernel host, so
 * this works on the host-buffer stream head interface of rt_xnsdev.c.
 *
 * TPI control parts are big-endian, as on SPARC.  The TLI structures live in guest
 * memory (ILP32): struct netbuf {unsigned maxlen, len; char *buf}.
 */
#define _GNU_SOURCE
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>

#define A(i) (C->w[i])
#define RETURN(v) do { C->w[0] = (uint32_t)(v); return C->w[7] + 8; } while (0)

extern const uint32_t rt_ncopy;
extern const struct rt_copy { uint32_t addr, size; const char *name; } rt_copies[];

int rt_xns_hpeek(int fd, int nonblock, uint32_t *prim);
int rt_xns_hgetmsg(int fd, int nonblock, void *ctl, int ctlmax, int *cl, void *data, int datamax, int *dl);
void rt_xns_hunget(int fd, const void *ctl, int cl, const void *data, int dl, int hipri);
int rt_xns_hputmsg(int fd, const void *ctl, int cl, const void *data, int dl, int hipri);
int rt_xns_hioctl(int fd, uint32_t cmd, uint32_t arg, const char *name);
int rt_xns_hstr(int fd, uint32_t ic_cmd, void *buf, int *len, int max);
int rt_xns_hfdinsert(int fd, int resfd, const void *ctl, int cl, const void *data, int dl, int off);
int rt_xns_nonblocking(int fd);

/* TPI primitives (sys/tihdr.h) */
enum { T_CONN_REQ = 0, T_CONN_RES = 1, T_DISCON_REQ = 2, T_DATA_REQ = 3, T_EXDATA_REQ = 4, T_INFO_REQ = 5,
       T_BIND_REQ = 6, T_UNBIND_REQ = 7, T_UNITDATA_REQ = 8, T_OPTMGMT_REQ = 9, T_ORDREL_REQ = 10,
       T_CONN_IND = 11, T_CONN_CON = 12, T_DISCON_IND = 13, T_DATA_IND = 14, T_EXDATA_IND = 15,
       T_INFO_ACK = 16, T_BIND_ACK = 17, T_ERROR_ACK = 18, T_OK_ACK = 19, T_UNITDATA_IND = 20,
       T_UDERROR_IND = 21, T_OPTMGMT_ACK = 22, T_ORDREL_IND = 23 };
/* timod ioctls */
#define TI_GETINFO 0x548c
#define TI_OPTMGMT 0x548d
#define TI_BIND 0x548e
#define TI_UNBIND 0x548f
/* TLI errors (t_errno) */
enum { TBADADDR = 1, TBADOPT, TACCES, TBADF, TNOADDR, TOUTSTATE, TBADSEQ, TSYSERR, TLOOK, TBADDATA,
       TBUFOVFLW, TFLOW, TNODATA, TNODIS, TNOUDERR, TBADFLAG, TNOREL, TNOTSUPPORT, TSTATECHNG };
/* t_look events */
#define T_LISTEN 0x0001
#define T_CONNECT 0x0002
#define T_DATA 0x0004
#define T_EXDATA 0x0008
#define T_DISCONNECT 0x0010
#define T_UDERR 0x0040
#define T_ORDREL 0x0080
#define T_MORE 0x0001
/* TLI states */
enum { T_UNINIT = 0, T_UNBND, T_IDLE, T_OUTCON, T_INCON, T_DATAXFER, T_OUTREL, T_INREL };
/* t_alloc structure types and fields */
enum { T_BIND_STR = 1, T_OPTMGMT_STR, T_CALL_STR, T_DIS_STR, T_UNITDATA_STR, T_UDERROR_STR, T_INFO_STR };
#define T_ADDR 0x01
#define T_OPT 0x02
#define T_UDATA 0x04

#define MAXFD 1024
static struct tli {
    int open;
    int state;
    int32_t addr, options, tsdu, etsdu, connect, discon, servtype;
} tl[MAXFD];

static uint32_t g_t_errno, g_errno;
static const char *const t_errs[] = {
    "Error 0", "Incorrect address format", "Incorrect options format", "Illegal permissions",
    "Illegal file descriptor", "Couldn't allocate address", "Routine will place interface out of state",
    "Illegal called/calling sequence number", "System error", "An event requires attention",
    "Illegal amount of data", "Buffer not large enough", "Can't send message - (blocked)",
    "No message currently available", "Disconnect message not found", "Unitdata error message not found",
    "Incorrect flags specified", "Orderly release message not found", "Primitive not supported by provider",
    "State is in process of changing"};

static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static uint32_t tli_fail(CPU *C, int terr, int uerr, const char *fn, int fd)
{
    if (g_t_errno) ST32(g_t_errno, terr);
    if (terr == TSYSERR && g_errno) ST32(g_errno, linux2sol_errno(uerr));
    if (rt_trace & TR_FILES)
        rt_log("%s(fd %d): %s%s%s", fn, fd, t_errs[terr < 20 ? terr : 0], terr == TSYSERR ? ": " : "",
               terr == TSYSERR ? strerror(uerr) : "");
    RETURN(-1);
}
#define TFAIL(t, u) return tli_fail(C, (t), (u), __func__ + 2, fd)

static struct tli *tli_of(int fd) { return fd >= 0 && fd < MAXFD && tl[fd].open ? &tl[fd] : NULL; }

/* netbuf helpers (guest ILP32 struct netbuf {maxlen, len, buf}) */
static int nb_put(uint32_t nb, const uint8_t *src, uint32_t n)
{
    if (!nb) return 0;
    if (n && LD32(nb) < n) return -1;
    if (n) memcpy(G2H(LD32(nb + 8)), src, n);
    ST32(nb + 4, n);
    return 0;
}
static uint32_t nb_len(uint32_t nb) { return nb ? LD32(nb + 4) : 0; }
static const uint8_t *nb_buf(uint32_t nb) { return nb && LD32(nb + 4) ? G2H(LD32(nb + 8)) : NULL; }

/* append len bytes at the next 4-aligned offset of a TPI control part; returns the offset */
static uint32_t tpi_append(uint8_t *ctl, uint32_t *cl, const uint8_t *src, uint32_t len)
{
    uint32_t off = (*cl + 3) & ~3u;
    if (len) memcpy(ctl + off, src, len);
    *cl = off + len;
    return len ? off : 0;
}

/* receive one message into host buffers; >0 primitive / -1 data only, 0 none, <0 -errno */
static uint8_t rctl[4096], rdata[65536];
static int rcl, rdl;
static int64_t tli_recv(int fd, int nonblock)
{
    int more = rt_xns_hgetmsg(fd, nonblock, rctl, sizeof rctl, &rcl, rdata, sizeof rdata, &rdl);
    if (more == -EAGAIN) return 0;
    if (more < 0) return more;
    if (rcl < 4) return 0x100000000LL;   /* data only */
    return rd32(rctl);
}

/* wait for T_OK_ACK/T_ERROR_ACK (or want), keeping other messages queued in order */
static int tli_wait_ack(int fd, uint32_t want, int *terr, int *uerr)
{
    struct saved { uint8_t *c, *d; int cl, dl; } sv[32];
    int ns = 0, r = -1;
    for (;;) {
        int64_t p = tli_recv(fd, 0);
        if (p < 0) { *terr = TSYSERR; *uerr = (int)-p; break; }
        if (p == T_ERROR_ACK && rcl >= 16) {
            *terr = rd32(rctl + 8); *uerr = rd32(rctl + 12);
            break;
        }
        if (p == (int64_t)want || p == T_OK_ACK) { r = 0; break; }
        if (ns < 32) {   /* an indication that arrived first: keep it for t_look/t_rcv* */
            sv[ns].c = malloc(rcl > 0 ? rcl : 1); sv[ns].d = malloc(rdl > 0 ? rdl : 1);
            if (rcl > 0) memcpy(sv[ns].c, rctl, rcl);
            if (rdl > 0) memcpy(sv[ns].d, rdata, rdl);
            sv[ns].cl = rcl; sv[ns].dl = rdl; ns++;
        }
    }
    while (ns--) { rt_xns_hunget(fd, sv[ns].c, sv[ns].cl, sv[ns].d, sv[ns].dl, 0); free(sv[ns].c); free(sv[ns].d); }
    return r;
}

/* timod ioctl: rval 0 ok; nonzero = TLI error | UNIX errno << 8 */
static int tli_ioctl(int fd, uint32_t cmd, uint8_t *buf, int *len, int max, int *terr, int *uerr)
{
    int r = rt_xns_hstr(fd, cmd, buf, len, max);
    if (r < 0) { *terr = TSYSERR; *uerr = -r; return -1; }
    if (r) { *terr = r & 0xff; *uerr = (r >> 8) & 0xff; if (!*terr) *terr = TSYSERR; return -1; }
    return 0;
}

static int32_t tli_size(int32_t s, int32_t dflt) { return s == -1 ? dflt : s < 0 ? 0 : s; }

/* ------------------------------------------------------------------ t_open / t_close / t_getinfo */
static void copy_info(struct tli *t, uint32_t info)
{
    if (!info) return;
    ST32(info, t->addr); ST32(info + 4, t->options); ST32(info + 8, t->tsdu); ST32(info + 12, t->etsdu);
    ST32(info + 16, t->connect); ST32(info + 20, t->discon); ST32(info + 24, t->servtype);
}

static int tli_getinfo(int fd, struct tli *t, int *terr, int *uerr)
{
    uint8_t b[64] = {0};
    int len = 4;
    be32(b, T_INFO_REQ);
    if (tli_ioctl(fd, TI_GETINFO, b, &len, sizeof b, terr, uerr)) return -1;
    if (len < 44 || rd32(b) != T_INFO_ACK) { *terr = TSYSERR; *uerr = EPROTO; return -1; }
    t->tsdu = rd32(b + 4); t->etsdu = rd32(b + 8); t->connect = rd32(b + 12); t->discon = rd32(b + 16);
    t->addr = rd32(b + 20); t->options = rd32(b + 24); t->servtype = rd32(b + 32);
    return 0;
}

static uint32_t t_t_open(CPU *C)
{
    const char *path = (const char *)G2H(A(0));
    uint32_t oflag = A(1), info = A(2);
    int fd = -1;
    const char *dev = rt_xns_devname(path);
    if (!dev) {   /* only the XNS transports exist here */
        if (rt_trace & TR_FILES) rt_log("t_open(%s): not an XNS transport", path);
        TFAIL(TSYSERR, ENOENT);
    }
    fd = rt_xns_open(dev, oflag);
    if (fd < 0) { int e = -fd; fd = -1; TFAIL(TSYSERR, e); }
    if (fd >= MAXFD) { close(fd); TFAIL(TSYSERR, EMFILE); }
    int terr, uerr;
    int found = rt_xns_hioctl(fd, 0x530b, 0, "timod");   /* I_FIND */
    if (found == 0) found = rt_xns_hioctl(fd, 0x5302, 0, "timod") < 0 ? -1 : 1;   /* I_PUSH */
    if (found < 0) { rt_xns_forget(fd); close(fd); TFAIL(TSYSERR, ENOSR); }
    struct tli *t = &tl[fd];
    memset(t, 0, sizeof *t);
    if (tli_getinfo(fd, t, &terr, &uerr)) { rt_xns_forget(fd); close(fd); TFAIL(terr, uerr); }
    t->open = 1;
    t->state = T_UNBND;
    copy_info(t, info);
    rt_log("t_open(%s) = %d: addr %d opt %d tsdu %d etsdu %d connect %d discon %d servtype %d", path, fd,
           t->addr, t->options, t->tsdu, t->etsdu, t->connect, t->discon, t->servtype);
    RETURN(fd);
}

static uint32_t t_t_close(CPU *C)
{
    int fd = A(0);
    if (!tli_of(fd)) TFAIL(TBADF, 0);
    tl[fd].open = 0;
    rt_xns_forget(fd);
    close(fd);
    RETURN(0);
}

static uint32_t t_t_getinfo(CPU *C)
{
    int fd = A(0), terr, uerr;
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    if (tli_getinfo(fd, t, &terr, &uerr)) TFAIL(terr, uerr);
    copy_info(t, A(1));
    RETURN(0);
}

static uint32_t t_t_getstate(CPU *C)
{
    int fd = A(0);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    RETURN(t->state);
}

static uint32_t t_t_sync(CPU *C)
{
    int fd = A(0);
    struct tli *t = tli_of(fd);
    if (!rt_xns_is(fd)) TFAIL(TBADF, 0);
    if (!t) {   /* a TLI descriptor inherited across exec */
        t = &tl[fd];
        memset(t, 0, sizeof *t);
        int terr, uerr;
        if (tli_getinfo(fd, t, &terr, &uerr)) TFAIL(terr, uerr);
        t->open = 1;
        t->state = T_IDLE;
    }
    RETURN(t->state);
}

/* ------------------------------------------------------------------ binding */
static int do_bind(int fd, struct tli *t, uint32_t req, uint32_t ret, int *terr, int *uerr)
{
    static uint8_t b[4096];
    uint32_t cl = 16, alen = req ? nb_len(req) : 0;
    memset(b, 0, 16);
    be32(b, T_BIND_REQ);
    be32(b + 4, alen);
    be32(b + 8, alen ? tpi_append(b, &cl, nb_buf(req), alen) : 0);
    be32(b + 12, req ? LD32(req + 12) : 0);
    int len = cl;
    if (tli_ioctl(fd, TI_BIND, b, &len, sizeof b, terr, uerr)) return -1;
    if (len < 16 || rd32(b) != T_BIND_ACK) { *terr = TSYSERR; *uerr = EPROTO; return -1; }
    uint32_t rl = rd32(b + 4), ro = rd32(b + 8);
    if (rt_trace & TR_FILES) {
        char hex[100] = "";
        for (uint32_t i = 0; i < rl && i < 32; i++) sprintf(hex + 2 * i, "%02x", b[ro + i]);
        rt_log("t_bind(fd %d): bound to %s (qlen %u)", fd, hex, rd32(b + 12));
    }
    t->state = T_IDLE;
    if (ret) {
        if (rl > (uint32_t)len || ro > (uint32_t)len - rl || nb_put(ret, b + ro, rl) < 0) { *terr = TBUFOVFLW; return -1; }
        ST32(ret + 12, rd32(b + 12));
    }
    return 0;
}

static uint32_t t_t_bind(CPU *C)
{
    int fd = A(0), terr = 0, uerr = 0;
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    if (t->state != T_UNBND) TFAIL(TOUTSTATE, 0);
    if (do_bind(fd, t, A(1), A(2), &terr, &uerr)) TFAIL(terr, uerr);
    RETURN(0);
}

static uint32_t t_t_unbind(CPU *C)
{
    int fd = A(0), terr, uerr;
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    if (t->state != T_IDLE) TFAIL(TOUTSTATE, 0);
    uint8_t b[16];
    int len = 4;
    be32(b, T_UNBIND_REQ);
    if (tli_ioctl(fd, TI_UNBIND, b, &len, sizeof b, &terr, &uerr)) TFAIL(terr, uerr);
    t->state = T_UNBND;
    RETURN(0);
}

/* t_optmgmt(fd, req, ret): struct t_optmgmt {netbuf opt; long flags} */
static uint32_t t_t_optmgmt(CPU *C)
{
    int fd = A(0), terr, uerr;
    uint32_t req = A(1), ret = A(2);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    static uint8_t b[4096];
    uint32_t cl = 16, ol = nb_len(req);
    be32(b, T_OPTMGMT_REQ);
    be32(b + 4, ol);
    be32(b + 8, ol ? tpi_append(b, &cl, nb_buf(req), ol) : 0);
    be32(b + 12, LD32(req + 12));
    int len = cl;
    if (tli_ioctl(fd, TI_OPTMGMT, b, &len, sizeof b, &terr, &uerr)) TFAIL(terr, uerr);
    if (len < 16 || rd32(b) != T_OPTMGMT_ACK) TFAIL(TSYSERR, EPROTO);
    uint32_t rl = rd32(b + 4), ro = rd32(b + 8);
    if (ret) {
        if (rl > (uint32_t)len || ro > (uint32_t)len - rl || nb_put(ret, b + ro, rl) < 0) TFAIL(TBUFOVFLW, 0);
        ST32(ret + 12, rd32(b + 12));
    }
    RETURN(0);
}

/* ------------------------------------------------------------------ events */
static int prim_event(int64_t p)
{
    switch (p) {
    case T_CONN_IND: return T_LISTEN;
    case T_CONN_CON: return T_CONNECT;
    case T_DATA_IND: case T_UNITDATA_IND: case 0x100000000LL: return T_DATA;
    case T_EXDATA_IND: return T_EXDATA;
    case T_DISCON_IND: return T_DISCONNECT;
    case T_UDERROR_IND: return T_UDERR;
    case T_ORDREL_IND: return T_ORDREL;
    }
    return 0;
}

static uint32_t t_t_look(CPU *C)
{
    int fd = A(0);
    if (!tli_of(fd)) TFAIL(TBADF, 0);
    uint32_t prim;
    int r = rt_xns_hpeek(fd, 1, &prim);
    if (r < 0) TFAIL(TSYSERR, -r);
    RETURN(r ? prim_event(prim == (uint32_t)-1 ? 0x100000000LL : prim) : 0);
}

/* ------------------------------------------------------------------ connectionless */
/* t_sndudata(fd, unitdata): struct t_unitdata {netbuf addr, opt, udata} */
static uint32_t t_t_sndudata(CPU *C)
{
    int fd = A(0);
    uint32_t ud = A(1);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    if (t->servtype != 3) TFAIL(TNOTSUPPORT, 0);   /* T_CLTS */
    if (t->state != T_IDLE) TFAIL(TOUTSTATE, 0);
    uint32_t dl = nb_len(ud + 24);
    if (t->tsdu > 0 && dl > (uint32_t)t->tsdu) TFAIL(TBADDATA, 0);
    static uint8_t b[4096];
    uint32_t cl = 20, al = nb_len(ud), ol = nb_len(ud + 12);
    if (al + ol + 28 > sizeof b) TFAIL(TBADADDR, 0);
    be32(b, T_UNITDATA_REQ);
    be32(b + 4, al);
    be32(b + 8, al ? tpi_append(b, &cl, nb_buf(ud), al) : 0);
    be32(b + 12, ol);
    be32(b + 16, ol ? tpi_append(b, &cl, nb_buf(ud + 12), ol) : 0);
    int r = rt_xns_hputmsg(fd, b, cl, nb_buf(ud + 24), dl, 0);
    if (r < 0) TFAIL(TSYSERR, -r);
    RETURN(0);
}

/* t_rcvudata(fd, unitdata, flags) */
static uint32_t t_t_rcvudata(CPU *C)
{
    int fd = A(0);
    uint32_t ud = A(1), flagsp = A(2);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    if (t->servtype != 3) TFAIL(TNOTSUPPORT, 0);
    if (t->state != T_IDLE) TFAIL(TOUTSTATE, 0);
    int64_t p = tli_recv(fd, rt_xns_nonblocking(fd));
    if (p == 0) TFAIL(TNODATA, 0);
    if (p < 0) TFAIL(TSYSERR, (int)-p);
    if (p == T_UDERROR_IND) { rt_xns_hunget(fd, rctl, rcl, rdata, rdl, 0); TFAIL(TLOOK, 0); }
    uint32_t umax = LD32(ud + 24);
    if (p == 0x100000000LL) {   /* the rest of a unit that did not fit last time */
        ST32(ud + 4, 0); ST32(ud + 16, 0);
    } else if (p == T_UNITDATA_IND && rcl >= 20) {
        uint32_t al = rd32(rctl + 4), ao = rd32(rctl + 8), ol = rd32(rctl + 12), oo = rd32(rctl + 16);
        if (ao + al > (uint32_t)rcl || oo + ol > (uint32_t)rcl) TFAIL(TSYSERR, EPROTO);
        if (nb_put(ud, rctl + ao, al) < 0 || nb_put(ud + 12, rctl + oo, ol) < 0) TFAIL(TBUFOVFLW, 0);
    } else {
        rt_xns_hunget(fd, rctl, rcl, rdata, rdl, 0);
        TFAIL(p == T_DISCON_IND || p == T_ORDREL_IND ? TLOOK : TSYSERR, EPROTO);
    }
    uint32_t n = (uint32_t)rdl < umax ? (uint32_t)rdl : umax;
    if (n) memcpy(G2H(LD32(ud + 32)), rdata, n);
    ST32(ud + 28, n);
    int more = 0;
    if (n < (uint32_t)rdl) { rt_xns_hunget(fd, NULL, -1, rdata + n, rdl - n, 0); more = T_MORE; }
    if (flagsp) ST32(flagsp, more);
    RETURN(0);
}

/* t_rcvuderr(fd, uderr): struct t_uderr {netbuf addr, opt; long error} */
static uint32_t t_t_rcvuderr(CPU *C)
{
    int fd = A(0);
    uint32_t ue = A(1);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    uint32_t prim;
    int r = rt_xns_hpeek(fd, 1, &prim);
    if (r < 0) TFAIL(TSYSERR, -r);
    if (!r || prim != T_UDERROR_IND) TFAIL(TNOUDERR, 0);
    int64_t p = tli_recv(fd, 1);
    if (p != T_UDERROR_IND || rcl < 24) TFAIL(TSYSERR, EPROTO);
    uint32_t al = rd32(rctl + 4), ao = rd32(rctl + 8), ol = rd32(rctl + 12), oo = rd32(rctl + 16);
    rt_log("t_rcvuderr(fd %d): unit data error %u", fd, rd32(rctl + 20));
    if (ue) {
        if (ao + al > (uint32_t)rcl || oo + ol > (uint32_t)rcl) TFAIL(TSYSERR, EPROTO);
        if (nb_put(ue, rctl + ao, al) < 0 || nb_put(ue + 12, rctl + oo, ol) < 0) TFAIL(TBUFOVFLW, 0);
        ST32(ue + 24, rd32(rctl + 20));
    }
    RETURN(0);
}

/* ------------------------------------------------------------------ connection-oriented
   struct t_call {netbuf addr, opt, udata; int sequence}
   struct t_discon {netbuf udata; int reason; int sequence} */
static uint32_t t_t_listen(CPU *C)
{
    int fd = A(0);
    uint32_t call = A(1);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    if (t->servtype == 3) TFAIL(TNOTSUPPORT, 0);
    if (t->state != T_IDLE && t->state != T_INCON) TFAIL(TOUTSTATE, 0);
    int64_t p = tli_recv(fd, rt_xns_nonblocking(fd));
    if (p == 0) TFAIL(TNODATA, 0);
    if (p < 0) TFAIL(TSYSERR, (int)-p);
    if (p != T_CONN_IND || rcl < 24) { rt_xns_hunget(fd, rctl, rcl, rdata, rdl, 0); TFAIL(TLOOK, 0); }
    uint32_t al = rd32(rctl + 4), ao = rd32(rctl + 8), ol = rd32(rctl + 12), oo = rd32(rctl + 16);
    if (ao + al > (uint32_t)rcl || oo + ol > (uint32_t)rcl) TFAIL(TSYSERR, EPROTO);
    if (call) {
        if (nb_put(call, rctl + ao, al) < 0 || nb_put(call + 12, rctl + oo, ol) < 0 ||
            nb_put(call + 24, rdata, rdl) < 0) {
            rt_xns_hunget(fd, rctl, rcl, rdata, rdl, 0);
            TFAIL(TBUFOVFLW, 0);
        }
        ST32(call + 36, rd32(rctl + 20));
    }
    t->state = T_INCON;
    rt_log("t_listen(fd %d): connect indication, sequence %u", fd, rd32(rctl + 20));
    RETURN(0);
}

static uint32_t t_t_accept(CPU *C)
{
    int fd = A(0), resfd = A(1), terr = 0, uerr = 0;
    uint32_t call = A(2);
    struct tli *t = tli_of(fd), *rt = tli_of(resfd);
    if (!t || !rt) TFAIL(TBADF, 0);
    if (t->state != T_INCON) TFAIL(TOUTSTATE, 0);
    if (resfd != fd) {
        if (rt->state == T_UNBND && do_bind(resfd, rt, 0, 0, &terr, &uerr)) TFAIL(terr, uerr);
        if (rt->state != T_IDLE) TFAIL(TOUTSTATE, 0);
    }
    /* an indication that arrived since t_listen must be looked at first */
    uint32_t prim;
    if (rt_xns_hpeek(fd, 1, &prim) > 0 && (prim == T_CONN_IND || prim == T_DISCON_IND)) TFAIL(TLOOK, 0);
    static uint8_t b[4096];
    uint32_t cl = 20, ol = nb_len(call + 12);
    be32(b, T_CONN_RES);
    be32(b + 4, 0);   /* QUEUE_ptr: filled in by I_FDINSERT */
    be32(b + 8, ol);
    be32(b + 12, ol ? tpi_append(b, &cl, nb_buf(call + 12), ol) : 0);
    be32(b + 16, LD32(call + 36));
    int r = rt_xns_hfdinsert(fd, resfd, b, cl, nb_buf(call + 24), nb_len(call + 24), 4);
    if (r < 0) TFAIL(TSYSERR, -r);
    if (tli_wait_ack(fd, T_OK_ACK, &terr, &uerr)) TFAIL(terr, uerr);
    rt->state = T_DATAXFER;
    if (resfd != fd) t->state = T_IDLE;   /* (further pending indications are not counted) */
    rt_log("t_accept(fd %d): sequence %u accepted on fd %d", fd, LD32(call + 36), resfd);
    RETURN(0);
}

static uint32_t t_t_snddis(CPU *C)
{
    int fd = A(0), terr = 0, uerr = 0;
    uint32_t call = A(1);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    if (t->servtype == 3) TFAIL(TNOTSUPPORT, 0);
    if (t->state == T_UNBND || t->state == T_IDLE) TFAIL(TOUTSTATE, 0);
    uint8_t b[8];
    be32(b, T_DISCON_REQ);
    be32(b + 4, call ? LD32(call + 36) : (uint32_t)-1);
    int r = rt_xns_hputmsg(fd, b, 8, call ? nb_buf(call + 24) : NULL, call ? nb_len(call + 24) : 0, 0);
    if (r < 0) TFAIL(TSYSERR, -r);
    if (tli_wait_ack(fd, T_OK_ACK, &terr, &uerr)) TFAIL(terr, uerr);
    t->state = T_IDLE;
    RETURN(0);
}

static uint32_t t_t_rcvdis(CPU *C)
{
    int fd = A(0);
    uint32_t dis = A(1);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    uint32_t prim;
    int r = rt_xns_hpeek(fd, 1, &prim);
    if (r < 0) TFAIL(TSYSERR, -r);
    if (!r || prim != T_DISCON_IND) TFAIL(TNODIS, 0);
    tli_recv(fd, 1);
    if (dis && rcl >= 12) {
        if (nb_put(dis, rdata, rdl) < 0) TFAIL(TBUFOVFLW, 0);
        ST32(dis + 12, rd32(rctl + 4)); ST32(dis + 16, rd32(rctl + 8));
    }
    t->state = T_IDLE;
    RETURN(0);
}

/* ------------------------------------------------------------------ t_alloc / t_free */
static uint32_t nb_alloc(uint32_t nb, int32_t size)
{
    if (size <= 0) return 0;
    uint32_t p = rt_gmalloc(size);
    if (!p) return -1;
    memset(G2H(p), 0, size);
    ST32(nb, size); ST32(nb + 4, 0); ST32(nb + 8, p);
    return 0;
}

static uint32_t t_t_alloc(CPU *C)
{
    int fd = A(0), type = A(1), fields = A(2);
    struct tli *t = tli_of(fd);
    if (!t) TFAIL(TBADF, 0);
    static const uint32_t sizes[] = {0, 16, 16, 40, 20, 36, 28, 32};
    if (type < 1 || type > 7) TFAIL(TSYSERR, EINVAL);
    uint32_t s = rt_gmalloc(sizes[type]);
    if (!s) TFAIL(TSYSERR, ENOMEM);
    memset(G2H(s), 0, sizes[type]);
    int32_t asz = tli_size(t->addr, 1024), osz = tli_size(t->options, 1024);
    switch (type) {
    case T_BIND_STR: if (fields & T_ADDR) nb_alloc(s, asz); break;
    case T_OPTMGMT_STR: if (fields & T_OPT) nb_alloc(s, osz); break;
    case T_CALL_STR:
        if (fields & T_ADDR) nb_alloc(s, asz);
        if (fields & T_OPT) nb_alloc(s + 12, osz);
        if (fields & T_UDATA) nb_alloc(s + 24, tli_size(t->connect, 1024));
        break;
    case T_DIS_STR: if (fields & T_UDATA) nb_alloc(s, tli_size(t->discon, 1024)); break;
    case T_UNITDATA_STR:
        if (fields & T_ADDR) nb_alloc(s, asz);
        if (fields & T_OPT) nb_alloc(s + 12, osz);
        if (fields & T_UDATA) nb_alloc(s + 24, tli_size(t->tsdu, 4096));
        break;
    case T_UDERROR_STR:
        if (fields & T_ADDR) nb_alloc(s, asz);
        if (fields & T_OPT) nb_alloc(s + 12, osz);
        break;
    }
    RETURN(s);
}

static uint32_t t_t_free(CPU *C)
{
    uint32_t s = A(0);
    int type = A(1);
    static const int nnb[] = {0, 1, 1, 3, 1, 3, 2, 0};
    if (!s) RETURN(0);
    if (type >= 1 && type <= 7)
        for (int i = 0; i < nnb[type]; i++) { uint32_t b = LD32(s + 12 * i + 8); if (b) rt_gfree(b); }
    rt_gfree(s);
    RETURN(0);
}

/* ------------------------------------------------------------------ errors */
static uint32_t t_t_error(CPU *C)
{
    const char *msg = A(0) ? (const char *)G2H(A(0)) : NULL;
    int te = g_t_errno ? (int)LD32(g_t_errno) : 0;
    char line[512];
    int n = snprintf(line, sizeof line, "%s%s%s", msg && *msg ? msg : "", msg && *msg ? ": " : "",
                     te >= 0 && te < 20 ? t_errs[te] : "Unknown error");
    if (te == TSYSERR && g_errno) {
        uint32_t e = LD32(g_errno);
        n += snprintf(line + n, sizeof line - n, ": error %u", e);
    }
    snprintf(line + n, sizeof line - n, "\n");
    rt_log("t_error: %s", line);
    if (write(2, line, strlen(line)) < 0) { /* stderr gone */ }
    RETURN(0);
}

static uint32_t t_t_strerror(CPU *C)
{
    static uint32_t buf;
    int te = A(0);
    if (!buf) buf = rt_gmalloc(64);
    snprintf((char *)G2H(buf), 64, "%s", te >= 0 && te < 20 ? t_errs[te] : "Unknown error");
    RETURN(buf);
}

/* ------------------------------------------------------------------ registration */
struct tthunk { const char *name; rt_thunk_fn fn; };
static const struct tthunk tthunks[] = {
    {"t_open", t_t_open}, {"t_close", t_t_close}, {"t_getinfo", t_t_getinfo}, {"t_getstate", t_t_getstate},
    {"t_sync", t_t_sync}, {"t_bind", t_t_bind}, {"t_unbind", t_t_unbind}, {"t_optmgmt", t_t_optmgmt},
    {"t_look", t_t_look}, {"t_sndudata", t_t_sndudata}, {"t_rcvudata", t_t_rcvudata},
    {"t_rcvuderr", t_t_rcvuderr}, {"t_listen", t_t_listen}, {"t_accept", t_t_accept},
    {"t_snddis", t_t_snddis}, {"t_rcvdis", t_t_rcvdis}, {"t_alloc", t_t_alloc}, {"t_free", t_t_free},
    {"t_error", t_t_error}, {"t_strerror", t_t_strerror}, {NULL, NULL}};

rt_thunk_fn rt_find_tli_thunk(const char *name)
{
    static int inited;
    if (!inited) {   /* the program's copy-relocated t_errno and errno */
        inited = 1;
        for (uint32_t i = 0; i < rt_ncopy; i++) {
            if (!strcmp(rt_copies[i].name, "t_errno")) g_t_errno = rt_copies[i].addr;
            if (!strcmp(rt_copies[i].name, "errno")) g_errno = rt_copies[i].addr;
        }
    }
    for (const struct tthunk *t = tthunks; t->name; t++)
        if (!strcmp(t->name, name)) return t->fn;
    return NULL;
}
