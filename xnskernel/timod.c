/*
 * timod.c - the Solaris "timod" STREAMS module (TLI <-> TPI ioctl conversion), which the
 * TLI library pushes on every transport stream.  It turns TI_* I_STR ioctls carrying a
 * TPI request into M_PROTO/M_PCPROTO messages for the transport provider and the
 * provider's acknowledgement back into M_IOCACK, as SVR4 timod does.
 */
#include "xnsk.h"

#define TI_GETINFO 0x548c
#define TI_OPTMGMT 0x548d
#define TI_BIND 0x548e
#define TI_UNBIND 0x548f
#define TI_GETMYNAME 0x5490
#define TI_GETPEERNAME 0x5491
#define TI_SETMYNAME 0x5492
#define TI_SETPEERNAME 0x5493
#define TI_GETADDRS 0x548c   /* not used by the 2.6 TLI library */

#define T_CONN_CON 12
#define T_INFO_REQ 5
#define T_BIND_REQ 6
#define T_UNBIND_REQ 7
#define T_OPTMGMT_REQ 9
#define T_INFO_ACK 16
#define T_BIND_ACK 17
#define T_ERROR_ACK 18
#define T_OK_ACK 19
#define T_OPTMGMT_ACK 22

struct tim { int used; uint32_t ioc; uint32_t want; uint8_t myname[64]; uint32_t mylen; uint8_t peer[64]; uint32_t peerlen; };
static struct tim tims[256];

static struct tim *tim_of(uint32_t q) { int i = LD32(RDQ(q) + Q_PTR); return i > 0 && i < 256 ? &tims[i] : NULL; }

static uint32_t tim_open(CPU *C)
{
    uint32_t q = A(0);
    if (LD32(q + Q_PTR)) RETURN(0);     /* already open */
    for (int i = 1; i < 256; i++)
        if (!tims[i].used) {
            memset(&tims[i], 0, sizeof tims[i]);
            tims[i].used = 1;
            ST32(q + Q_PTR, i); ST32(q + Q_SIZE + Q_PTR, i);
            RETURN(0);
        }
    RETURN(12);
}
static uint32_t tim_close(CPU *C)
{
    struct tim *t = tim_of(A(0));
    if (t) { if (t->ioc) k_freemsg(t->ioc); memset(t, 0, sizeof *t); }
    RETURN(0);
}

static void ioc_ack(uint32_t q, uint32_t ioc_mp, uint32_t data_mp, uint32_t rval, uint32_t err)
{
    uint32_t ioc = LD32(ioc_mp + B_RPTR);
    ST8(LD32(ioc_mp + B_DATAP) + DB_TYPE, err ? M_IOCNAK : M_IOCACK);
    ST32(ioc + IOC_RVAL, rval);
    ST32(ioc + IOC_ERROR, err);
    if (LD32(ioc_mp + B_CONT)) k_freemsg(LD32(ioc_mp + B_CONT));
    ST32(ioc_mp + B_CONT, data_mp);
    ST32(ioc + IOC_COUNT, data_mp ? k_msgdsize(data_mp) : 0);
    k_putnext(q, ioc_mp);
}

static uint32_t mk(const uint8_t *p, uint32_t n)
{
    uint32_t mp = k_allocb(n, M_DATA);
    if (n) memcpy(G2H(LD32(mp + B_WPTR)), p, n);
    ST32(mp + B_WPTR, LD32(mp + B_WPTR) + n);
    return mp;
}

/* write side: TI_* ioctls become TPI requests */
static uint32_t tim_wput(CPU *C)
{
    uint32_t q = A(0), mp = A(1);
    struct tim *t = tim_of(q);
    uint32_t type = LDU8(LD32(mp + B_DATAP) + DB_TYPE);
    if (type != M_IOCTL || !t) { k_putnext(q, mp); RETURN(0); }
    uint32_t ioc = LD32(mp + B_RPTR), cmd = LD32(ioc + IOC_CMD);
    uint32_t want = 0;
    switch (cmd) {
    case TI_GETINFO: want = T_INFO_ACK; break;
    case TI_BIND: want = T_BIND_ACK; break;
    case TI_UNBIND: want = T_OK_ACK; break;
    case TI_OPTMGMT: want = T_OPTMGMT_ACK; break;
    case TI_GETMYNAME: case TI_GETPEERNAME: {
        uint32_t dmp = cmd == TI_GETMYNAME ? mk(t->myname, t->mylen) : mk(t->peer, t->peerlen);
        ioc_ack(OTHQ(q), mp, dmp, 0, 0);
        RETURN(0);
    }
    case TI_SETMYNAME: case TI_SETPEERNAME:
        ioc_ack(OTHQ(q), mp, 0, 0, 22);
        RETURN(0);
    default:
        k_putnext(q, mp);
        RETURN(0);
    }
    uint32_t req = LD32(mp + B_CONT);
    if (!req || t->ioc) { ioc_ack(OTHQ(q), mp, 0, 0, req ? 16 /* EBUSY */ : 22); RETURN(0); }
    ST32(mp + B_CONT, 0);
    t->ioc = mp;
    t->want = want;
    ST8(LD32(req + B_DATAP) + DB_TYPE, cmd == TI_GETINFO ? M_PCPROTO : M_PROTO);
    k_putnext(q, req);
    RETURN(0);
}

/* read side: acknowledgements complete the pending ioctl */
static uint32_t tim_rput(CPU *C)
{
    uint32_t q = A(0), mp = A(1);
    struct tim *t = tim_of(q);
    uint32_t type = LDU8(LD32(mp + B_DATAP) + DB_TYPE);
    if (!t || (type != M_PROTO && type != M_PCPROTO) || LD32(mp + B_WPTR) - LD32(mp + B_RPTR) < 4) {
        k_putnext(q, mp);
        RETURN(0);
    }
    uint32_t p = LD32(mp + B_RPTR), prim = LD32(p);
    if (prim == T_CONN_CON) {   /* remember the peer address for TI_GETPEERNAME */
        uint32_t len = LD32(p + 4), off = LD32(p + 8);
        if (len <= 64) { memcpy(t->peer, G2H(p + off), len); t->peerlen = len; }
    }
    if (!t->ioc) { k_putnext(q, mp); RETURN(0); }
    if (prim == t->want || (t->want == T_OK_ACK && prim == T_OK_ACK)) {
        if (prim == T_BIND_ACK) {
            uint32_t len = LD32(p + 8), off = LD32(p + 12);
            if (len <= 64) { memcpy(t->myname, G2H(p + off), len); t->mylen = len; }
        }
        if (prim == T_OK_ACK && t->want == T_OK_ACK) t->mylen = 0;
        uint32_t ioc = t->ioc;
        t->ioc = 0;
        ST8(LD32(mp + B_DATAP) + DB_TYPE, M_DATA);
        ioc_ack(q, ioc, mp, 0, 0);
        RETURN(0);
    }
    if (prim == T_ERROR_ACK) {
        /* struct T_error_ack {prim, ERROR_prim, TLI_error, UNIX_error}: rval carries both */
        uint32_t tli = LD32(p + 8), unx = LD32(p + 12);
        uint32_t ioc = t->ioc;
        t->ioc = 0;
        k_freemsg(mp);
        /* SVR4 timod: TLI error in the low byte of ioc_rval, UNIX errno above it; the
           ioctl itself succeeds so the library can read both */
        ioc_ack(q, ioc, 0, tli | (unx << 8), 0);
        RETURN(0);
    }
    k_putnext(q, mp);
    RETURN(0);
}

void timod_install(void)
{
    uint32_t rinit = k_native_qinit(tim_rput, NULL, "timod"), winit = k_native_qinit(tim_wput, NULL, "timod");
    uint32_t stub = rt_find_free(0x2000, 0x40000000u, 0x2000);
    rt_map_fixed(stub, 0x2000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    rt_add_import(stub, tim_open);
    rt_add_import(stub + 8, tim_close);
    ST32(rinit + QI_QOPEN, stub);
    ST32(rinit + QI_QCLOSE, stub + 8);
    uint32_t st = rt_gmalloc(16);
    memset(G2H(st), 0, 16);
    ST32(st + ST_RDINIT, rinit); ST32(st + ST_WRINIT, winit);
    struct kfmod *f = &kfmods[nkfmods++];
    snprintf(f->name, sizeof f->name, "timod");
    f->streamtab = st;
}
