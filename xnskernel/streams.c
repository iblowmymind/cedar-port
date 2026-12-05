/*
 * streams.c - the parts of the Solaris 2.6 kernel the Mentat XNS drivers call: STREAMS
 * message and queue management, put/service scheduling, timeouts, Mentat mi_timer, the
 * module framework (mod_install, attach, minor nodes) and a few libc-like helpers.
 * Every structure lives in guest memory with the Solaris ILP32 layout, so the translated
 * driver code reads and writes it directly.
 */
#include "xnsk.h"
#include <time.h>
#include <stdarg.h>

CPU *KC;

/* ------------------------------------------------------------------ guest helpers */
static uint32_t kmalloc(uint32_t n) { uint32_t a = rt_gmalloc(n ? n : 1); memset(G2H(a), 0, n ? n : 1); return a; }
static void kfree(uint32_t a) { if (a) rt_gfree(a); }
uint32_t k_gstr(const char *s) { uint32_t a = kmalloc(strlen(s) + 1); strcpy((char *)G2H(a), s); return a; }
static const char *gs(uint32_t a) { return a ? (const char *)G2H(a) : "(null)"; }

/* call a guest function (put/service/open/close procedures, timeout callbacks) */
static uint32_t gcall(uint32_t fn, int n, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4)
{
    if (!fn) return 0;
    rt_thunk_fn nat = rt_import_at(fn);
    if (nat) {   /* a native procedure (stream head, loopback driver) */
        uint32_t s[8];
        memcpy(s, KC->w, sizeof s);
        KC->w[0] = a0; KC->w[1] = a1; KC->w[2] = a2; KC->w[3] = a3; KC->w[4] = a4;
        KC->w[7] = 0xfffff000u;
        nat(KC);
        uint32_t r = KC->w[0];
        memcpy(KC->w, s, sizeof s);
        return r;
    }
    return rt_call_guest(KC, fn, n, a0, a1, a2, a3, a4);
}

/* ------------------------------------------------------------------ time */
static struct timespec boot;
static uint32_t lbolt_addr, time_addr;
uint32_t kern_ticks(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((t.tv_sec - boot.tv_sec) * 100 + (t.tv_nsec - boot.tv_nsec) / 10000000);
}
void kern_tick_update(void)
{
    if (lbolt_addr) ST32(lbolt_addr, kern_ticks());
    if (time_addr) ST32(time_addr, (uint32_t)time(NULL));
}

/* ------------------------------------------------------------------ messages */
uint32_t k_allocb(uint32_t size, uint32_t type)
{
    uint32_t mp = kmalloc(MBLK_SIZE);
    uint32_t sz = (size + 7) & ~7u;
    uint32_t db = kmalloc(DBLK_SIZE + (sz ? sz : 8));
    uint32_t base = db + DBLK_SIZE;
    ST32(db + DB_BASE, base);
    ST32(db + DB_LIM, base + size);
    ST8(db + DB_REF, 1);
    ST8(db + DB_TYPE, type);
    ST32(db + DB_SIZE, size);
    ST32(mp + B_RPTR, base);
    ST32(mp + B_WPTR, base);
    ST32(mp + B_DATAP, db);
    return mp;
}
static void freeb1(uint32_t mp)
{
    uint32_t db = LD32(mp + B_DATAP);
    if (db) {
        uint32_t ref = LDU8(db + DB_REF);
        if (ref <= 1) kfree(db); else ST8(db + DB_REF, ref - 1);
    }
    kfree(mp);
}
void k_freemsg(uint32_t mp)
{
    while (mp) { uint32_t n = LD32(mp + B_CONT); freeb1(mp); mp = n; }
}
uint32_t k_msgdsize(uint32_t mp)
{
    uint32_t n = 0;
    for (; mp; mp = LD32(mp + B_CONT))
        if (LDU8(LD32(mp + B_DATAP) + DB_TYPE) == M_DATA) n += LD32(mp + B_WPTR) - LD32(mp + B_RPTR);
    return n;
}
static uint32_t msgsize(uint32_t mp)
{
    uint32_t n = 0;
    for (; mp; mp = LD32(mp + B_CONT)) n += LD32(mp + B_WPTR) - LD32(mp + B_RPTR);
    return n;
}
static uint32_t dupb(uint32_t mp)
{
    uint32_t n = kmalloc(MBLK_SIZE);
    memcpy(G2H(n), G2H(mp), MBLK_SIZE);
    ST32(n + B_NEXT, 0); ST32(n + B_PREV, 0); ST32(n + B_CONT, 0);
    uint32_t db = LD32(mp + B_DATAP);
    ST8(db + DB_REF, LDU8(db + DB_REF) + 1);
    return n;
}
static uint32_t dupmsg(uint32_t mp)
{
    uint32_t head = 0, tail = 0;
    for (; mp; mp = LD32(mp + B_CONT)) {
        uint32_t n = dupb(mp);
        if (tail) ST32(tail + B_CONT, n); else head = n;
        tail = n;
    }
    return head;
}
static uint32_t copyb(uint32_t mp)
{
    uint32_t db = LD32(mp + B_DATAP);
    uint32_t base = LD32(db + DB_BASE), lim = LD32(db + DB_LIM);
    uint32_t n = k_allocb(lim - base, LDU8(db + DB_TYPE));
    uint32_t nb = LD32(LD32(n + B_DATAP) + DB_BASE);
    memcpy(G2H(nb), G2H(base), lim - base);
    ST32(n + B_RPTR, nb + (LD32(mp + B_RPTR) - base));
    ST32(n + B_WPTR, nb + (LD32(mp + B_WPTR) - base));
    ST8(n + B_BAND, LDU8(mp + B_BAND));
    return n;
}
static uint32_t copymsg(uint32_t mp)
{
    uint32_t head = 0, tail = 0;
    for (; mp; mp = LD32(mp + B_CONT)) {
        uint32_t n = copyb(mp);
        if (tail) ST32(tail + B_CONT, n); else head = n;
        tail = n;
    }
    return head;
}
static void linkb(uint32_t mp, uint32_t bp)
{
    while (LD32(mp + B_CONT)) mp = LD32(mp + B_CONT);
    ST32(mp + B_CONT, bp);
}
static uint32_t rmvb(uint32_t mp, uint32_t bp)
{
    uint32_t prev = 0, head = mp;
    for (; mp; prev = mp, mp = LD32(mp + B_CONT)) {
        if (mp != bp) continue;
        if (prev) ST32(prev + B_CONT, LD32(mp + B_CONT)); else head = LD32(mp + B_CONT);
        ST32(bp + B_CONT, 0);
        return head;
    }
    return 0xffffffffu;
}
/* concatenate the first len bytes (-1: all) of same-typed blocks into the first block */
static int pullupmsg(uint32_t mp, int32_t len)
{
    uint32_t total = 0, type = LDU8(LD32(mp + B_DATAP) + DB_TYPE);
    for (uint32_t b = mp; b && LDU8(LD32(b + B_DATAP) + DB_TYPE) == type; b = LD32(b + B_CONT))
        total += LD32(b + B_WPTR) - LD32(b + B_RPTR);
    if (len == -1) len = total;
    if ((uint32_t)len > total) return 0;
    uint32_t have = LD32(mp + B_WPTR) - LD32(mp + B_RPTR);
    if (have >= (uint32_t)len && !(LD32(mp + B_RPTR) & 3)) return 1;
    uint32_t nb = kmalloc(DBLK_SIZE + ((len + 7) & ~7) + 8), base = nb + DBLK_SIZE;
    ST32(nb + DB_BASE, base); ST32(nb + DB_LIM, base + len); ST8(nb + DB_REF, 1); ST8(nb + DB_TYPE, type);
    uint32_t w = base, need = len, b = mp;
    while (need && b) {
        uint32_t r = LD32(b + B_RPTR), n = LD32(b + B_WPTR) - r;
        if (n > need) n = need;
        memcpy(G2H(w), G2H(r), n);
        w += n; need -= n;
        ST32(b + B_RPTR, r + n);
        if (b != mp && LD32(b + B_RPTR) == LD32(b + B_WPTR)) {   /* consumed: unlink and free */
            uint32_t nx = LD32(b + B_CONT);
            ST32(mp + B_CONT, nx);
            freeb1(b);
            b = nx;
            continue;
        }
        b = b == mp ? LD32(mp + B_CONT) : b;
    }
    /* the remainder of the original first block (if any) is lost only if it was consumed */
    uint32_t odb = LD32(mp + B_DATAP);
    uint32_t ref = LDU8(odb + DB_REF);
    if (ref <= 1) kfree(odb); else ST8(odb + DB_REF, ref - 1);
    ST32(mp + B_DATAP, nb);
    ST32(mp + B_RPTR, base);
    ST32(mp + B_WPTR, base + len);
    return 1;
}
static int adjmsg(uint32_t mp, int32_t len)
{
    if (len >= 0) {
        uint32_t need = len;
        for (uint32_t b = mp; b && need; b = LD32(b + B_CONT)) {
            uint32_t n = LD32(b + B_WPTR) - LD32(b + B_RPTR);
            if (n > need) n = need;
            ST32(b + B_RPTR, LD32(b + B_RPTR) + n);
            need -= n;
        }
        return need == 0;
    }
    uint32_t need = -len, total = msgsize(mp);
    if (need > total) return 0;
    uint32_t keep = total - need;
    for (uint32_t b = mp; b; b = LD32(b + B_CONT)) {
        uint32_t n = LD32(b + B_WPTR) - LD32(b + B_RPTR);
        if (n <= keep) { keep -= n; continue; }
        ST32(b + B_WPTR, LD32(b + B_RPTR) + keep);
        keep = 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ queues and scheduling */
static uint32_t runq[4096];
static int nrunq;
static struct { uint32_t q, prev; } backs[4096];
static int nbacks;
static void qenable(uint32_t q);

static uint32_t qinfo_minfo(uint32_t q) { uint32_t qi = LD32(q + Q_QINFO); return qi ? LD32(qi + QI_MINFO) : 0; }
static void q_limits(uint32_t q)
{
    uint32_t mi = qinfo_minfo(q);
    if (!mi) return;
    ST32(q + Q_MINPSZ, LD32(mi + MI_MINPSZ)); ST32(q + Q_MAXPSZ, LD32(mi + MI_MAXPSZ));
    ST32(q + Q_HIWAT, LD32(mi + MI_HIWAT)); ST32(q + Q_LOWAT, LD32(mi + MI_LOWAT));
}
void k_setq(uint32_t rq, uint32_t rinit, uint32_t winit)
{
    ST32(rq + Q_QINFO, rinit);
    ST32(rq + Q_SIZE + Q_QINFO, winit);
    q_limits(rq); q_limits(rq + Q_SIZE);
}
uint32_t k_allocq_pair(uint32_t rinit, uint32_t winit)
{
    uint32_t q = kmalloc(2 * Q_SIZE);
    ST32(q + Q_FLAG, QREADR | QUSE);
    ST32(q + Q_SIZE + Q_FLAG, QUSE);
    k_setq(q, rinit, winit);
    return q;
}
static void qenable(uint32_t q)
{
    uint32_t qi = LD32(q + Q_QINFO);
    if (!qi || !LD32(qi + QI_SRVP)) return;
    uint32_t fl = LD32(q + Q_FLAG);
    if (fl & QENAB) return;
    ST32(q + Q_FLAG, fl | QENAB);
    if (nrunq < 4096) runq[nrunq++] = q;
}
void kern_run_queues(void)
{
    int guard = 0;
    while (nrunq && guard++ < 100000) {
        uint32_t q = runq[0];
        memmove(runq, runq + 1, --nrunq * 4);
        ST32(q + Q_FLAG, LD32(q + Q_FLAG) & ~QENAB);
        uint32_t qi = LD32(q + Q_QINFO);
        if (qi && LD32(qi + QI_SRVP)) gcall(LD32(qi + QI_SRVP), 1, q, 0, 0, 0, 0);
    }
}
static int canput(uint32_t q)
{
    if (!q) return 0;
    /* find the nearest queue with a service procedure */
    while (LD32(q + Q_NEXT) && !(LD32(q + Q_QINFO) && LD32(LD32(q + Q_QINFO) + QI_SRVP))) q = LD32(q + Q_NEXT);
    uint32_t hi = LD32(q + Q_HIWAT);
    if (hi && LD32(q + Q_COUNT) >= hi) {
        ST32(q + Q_FLAG, LD32(q + Q_FLAG) | QWANTW | QFULL);
        return 0;
    }
    return 1;
}
static void q_account(uint32_t q, int32_t delta)
{
    uint32_t c = LD32(q + Q_COUNT) + delta;
    ST32(q + Q_COUNT, c);
    uint32_t hi = LD32(q + Q_HIWAT), lo = LD32(q + Q_LOWAT), fl = LD32(q + Q_FLAG);
    if (hi && c >= hi) fl |= QFULL;
    if (c <= lo) {
        fl &= ~QFULL;
        if (fl & QWANTW) {   /* back-enable the nearest upstream queue with a service procedure */
            fl &= ~QWANTW;
            ST32(q + Q_FLAG, fl);
            uint32_t b = q;
            for (int guard = 0; guard < 16; guard++) {
                uint32_t p = 0;
                for (int i = 0; i < nbacks; i++) if (backs[i].q == b && backs[i].prev) { p = backs[i].prev; break; }
                if (!p) break;
                uint32_t qi = LD32(p + Q_QINFO);
                if (qi && LD32(qi + QI_SRVP)) { qenable(p); break; }
                b = p;
            }
            return;
        }
    }
    ST32(q + Q_FLAG, fl);
}
static int putq(uint32_t q, uint32_t mp)
{
    uint32_t type = LDU8(LD32(mp + B_DATAP) + DB_TYPE);
    ST32(mp + B_NEXT, 0); ST32(mp + B_PREV, 0);
    if (type >= QPCTL) {   /* high priority: ahead of normal messages */
        uint32_t m = LD32(q + Q_FIRST), prev = 0;
        while (m && LDU8(LD32(m + B_DATAP) + DB_TYPE) >= QPCTL) { prev = m; m = LD32(m + B_NEXT); }
        ST32(mp + B_NEXT, m); ST32(mp + B_PREV, prev);
        if (prev) ST32(prev + B_NEXT, mp); else ST32(q + Q_FIRST, mp);
        if (m) ST32(m + B_PREV, mp); else ST32(q + Q_LAST, mp);
        q_account(q, msgsize(mp));
        qenable(q);
        return 1;
    }
    uint32_t last = LD32(q + Q_LAST);
    ST32(mp + B_PREV, last);
    if (last) ST32(last + B_NEXT, mp); else ST32(q + Q_FIRST, mp);
    ST32(q + Q_LAST, mp);
    q_account(q, msgsize(mp));
    if (!(LD32(q + Q_FLAG) & QNOENB)) qenable(q);
    return 1;
}
static int putbq(uint32_t q, uint32_t mp)
{
    uint32_t first = LD32(q + Q_FIRST);
    ST32(mp + B_PREV, 0); ST32(mp + B_NEXT, first);
    if (first) ST32(first + B_PREV, mp); else ST32(q + Q_LAST, mp);
    ST32(q + Q_FIRST, mp);
    q_account(q, msgsize(mp));
    if (LDU8(LD32(mp + B_DATAP) + DB_TYPE) >= QPCTL) qenable(q);
    return 1;
}
static uint32_t getq(uint32_t q)
{
    uint32_t mp = LD32(q + Q_FIRST);
    if (!mp) { ST32(q + Q_FLAG, LD32(q + Q_FLAG) | QWANTR); return 0; }
    uint32_t nx = LD32(mp + B_NEXT);
    ST32(q + Q_FIRST, nx);
    if (nx) ST32(nx + B_PREV, 0); else ST32(q + Q_LAST, 0);
    ST32(mp + B_NEXT, 0); ST32(mp + B_PREV, 0);
    q_account(q, -(int32_t)msgsize(mp));
    ST32(q + Q_FLAG, LD32(q + Q_FLAG) & ~QWANTR);
    return mp;
}
static void rmvq(uint32_t q, uint32_t mp)
{
    uint32_t p = LD32(mp + B_PREV), n = LD32(mp + B_NEXT);
    if (p) ST32(p + B_NEXT, n); else ST32(q + Q_FIRST, n);
    if (n) ST32(n + B_PREV, p); else ST32(q + Q_LAST, p);
    q_account(q, -(int32_t)msgsize(mp));
}
static void flushq(uint32_t q, int flag)
{
    uint32_t mp = LD32(q + Q_FIRST);
    while (mp) {
        uint32_t nx = LD32(mp + B_NEXT);
        uint32_t type = LDU8(LD32(mp + B_DATAP) + DB_TYPE);
        /* FLUSHDATA (0) keeps control messages; FLUSHALL (1) drops everything */
        if (flag == 1 || type == M_DATA || type == M_PROTO || type == M_PCPROTO) {
            rmvq(q, mp);
            k_freemsg(mp);
        }
        mp = nx;
    }
}
/* XNSK_MSGTRACE=1: every message put to a queue (module, side, type, size, first bytes) */
static void msg_trace(uint32_t q, uint32_t mp)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("XNSK_MSGTRACE"); on = e && *e && *e != '0'; }
    if (!on || !mp) return;
    uint32_t mi = qinfo_minfo(q), nm = mi ? LD32(mi + 4) : 0;
    uint32_t db = LD32(mp + B_DATAP), rp = LD32(mp + B_RPTR), wp = LD32(mp + B_WPTR);
    char hex[3 * 24 + 1] = "";
    uint32_t n = wp > rp ? wp - rp : 0;
    for (uint32_t i = 0; i < n && i < 24; i++) sprintf(hex + 3 * i, " %02x", LDU8(rp + i));
    rt_log("xnsk: msg -> %s %s q %08x: type %02x len %u total %u:%s", nm ? gs(nm) : "?",
           (LD32(q + Q_FLAG) & QREADR) ? "rd" : "wr", q, db ? LDU8(db + DB_TYPE) : 0xff, n, k_msgdsize(mp), hex);
}
void k_put(uint32_t q, uint32_t mp)
{
    msg_trace(q, mp);
    uint32_t qi = LD32(q + Q_QINFO);
    if (!qi || !LD32(qi + QI_PUTP)) {
        rt_log("xnsk: put to queue %08x without put procedure; message dropped", q);
        k_freemsg(mp);
        return;
    }
    gcall(LD32(qi + QI_PUTP), 2, q, mp, 0, 0, 0);
}
void k_putnext(uint32_t q, uint32_t mp)
{
    uint32_t n = LD32(q + Q_NEXT);
    if (!n) { rt_log("xnsk: putnext from %08x with no next queue; message dropped", q); k_freemsg(mp); return; }
    k_put(n, mp);
}
void k_qreply(uint32_t q, uint32_t mp) { k_putnext(OTHQ(q), mp); }

/* native put/service procedures are reached through qinit structures that point at
   import stubs */
static uint32_t native_pc = 0;
static uint32_t native_stub(rt_thunk_fn fn)
{
    if (!native_pc) {
        native_pc = rt_find_free(0x10000, 0x40000000u, 0x10000);
        rt_map_fixed(native_pc, 0x10000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    static uint32_t used;
    uint32_t a = native_pc + 0x8000 + 8 * used++;
    rt_add_import(a, fn);
    return a;
}
uint32_t k_native_qinit(rt_thunk_fn put, rt_thunk_fn srv, const char *name)
{
    uint32_t qi = kmalloc(0x20);
    ST32(qi + QI_PUTP, put ? native_stub(put) : 0);
    ST32(qi + QI_SRVP, srv ? native_stub(srv) : 0);
    uint32_t mi = kmalloc(0x18);
    ST32(mi + MI_MAXPSZ, 0x7fffffff);
    ST32(mi + MI_HIWAT, 0x10000);
    ST32(mi + MI_LOWAT, 0x400);
    /* mi_idname: modules look at their neighbours' names (courmux's dispmod checks the
       queue above it) */
    uint32_t nm = kmalloc(strlen(name) + 1);
    strcpy((char *)G2H(nm), name);
    ST32(mi + 4, nm);
    ST32(qi + QI_MINFO, mi);
    return qi;
}

uint32_t k_cred(uint32_t uid, uint32_t gid)
{
    uint32_t c = kmalloc(0x60);
    ST16(c, 1); ST32(c + 4, uid); ST32(c + 8, gid); ST32(c + 12, uid); ST32(c + 16, gid);
    ST32(c + 20, uid); ST32(c + 24, gid);
    return c;
}

/* ------------------------------------------------------------------ timeouts */
struct ktimer { int id; uint32_t when_ms; uint32_t fn, arg; uint32_t mtb; int active; };
static struct ktimer timers[1024];
static int ntimers, next_tid = 1;
static uint32_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((t.tv_sec - boot.tv_sec) * 1000 + (t.tv_nsec - boot.tv_nsec) / 1000000);
}
static int add_timer(uint32_t ms, uint32_t fn, uint32_t arg, uint32_t mtb)
{
    int slot = -1;
    for (int i = 0; i < ntimers; i++) if (!timers[i].active) { slot = i; break; }
    if (slot < 0) { if (ntimers == 1024) return 0; slot = ntimers++; }
    timers[slot] = (struct ktimer){next_tid++, now_ms() + ms, fn, arg, mtb, 1};
    return timers[slot].id;
}
static int cancel_timer(int id)
{
    for (int i = 0; i < ntimers; i++) if (timers[i].active && timers[i].id == id) { timers[i].active = 0; return 1; }
    return 0;
}

/* Mentat mi_timer: a timer message (M_PCSIG) that is put to a queue when it expires */
struct mtimer { uint32_t mp, q; int tid; int state; };   /* state: 0 idle, 1 running, 2 fired, 3 cancelled, 4 free */
static struct mtimer mts[2048];
static int nmts;
static struct mtimer *mt_find(uint32_t mp)
{
    for (int i = 0; i < nmts; i++) if (mts[i].mp == mp) return &mts[i];
    return NULL;
}
static void mt_fire(struct mtimer *t)
{
    if (rt_trace & TR_SIGNALS) rt_log("xnsk: mi_timer %08x fires to queue %08x", t->mp, t->q);
    t->state = 2;
    t->tid = 0;
    /* Mentat: the expired timer's message is putq()'d, so the queue's service procedure
       handles it (xr's routing timer is not handled by its put procedure) */
    uint32_t qi = LD32(t->q + Q_QINFO);
    if (qi && LD32(qi + QI_SRVP)) putq(t->q, t->mp);
    else k_put(t->q, t->mp);
}

int kern_run_timers(void)
{
    kern_tick_update();
    uint32_t now = now_ms();
    int next = -1;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < ntimers; i++) {
            struct ktimer *t = &timers[i];
            if (!t->active) continue;
            if ((int32_t)(t->when_ms - now) <= 0) {
                t->active = 0;
                if (t->mtb) { struct mtimer *m = mt_find(t->mtb); if (m && m->tid == t->id) mt_fire(m); }
                else gcall(t->fn, 1, t->arg, 0, 0, 0, 0);
                kern_run_queues();
            }
        }
    }
    now = now_ms();
    for (int i = 0; i < ntimers; i++) {
        if (!timers[i].active) continue;
        int d = (int32_t)(timers[i].when_ms - now);
        if (d < 0) d = 0;
        if (next < 0 || d < next) next = d;
    }
    return next;
}

/* ------------------------------------------------------------------ module framework */
struct kdriver kdrivers[64];
int nkdrivers;
struct kfmod kfmods[64];
int nkfmods;
static uint32_t mod_driverops_addr, mod_strmodops_addr;
static struct kmod *installing;

struct kdriver *kern_driver(const char *name)
{
    for (int i = 0; i < nkdrivers; i++) if (!strcmp(kdrivers[i].name, name)) return &kdrivers[i];
    return NULL;
}
struct kdriver *kern_driver_major(int major)
{
    for (int i = 0; i < nkdrivers; i++) if (kdrivers[i].major == major) return &kdrivers[i];
    return NULL;
}
struct kfmod *kern_fmod(const char *name)
{
    for (int i = 0; i < nkfmods; i++) if (!strcmp(kfmods[i].name, name)) return &kfmods[i];
    return NULL;
}
int kern_add_native_driver(const char *name, uint32_t streamtab)
{
    struct kdriver *d = &kdrivers[nkdrivers];
    memset(d, 0, sizeof *d);
    snprintf(d->name, sizeof d->name, "%s", name);
    d->streamtab = streamtab;
    d->major = 100 + nkdrivers;
    nkdrivers++;
    return d->major;
}

static uint32_t kt_mod_install(CPU *C)
{
    uint32_t ml = A(0);
    struct kmod *m = installing;
    for (int i = 0; i < 16; i++) {     /* ml_linkage[] is NULL terminated (Mentat uses more than 4) */
        uint32_t l = LD32(ml + 4 + 4 * i);
        if (!l) break;
        uint32_t ops = LD32(l);
        if (ops == mod_driverops_addr) {
            uint32_t devops = LD32(l + 8);
            uint32_t cb = LD32(devops + 32);
            struct kdriver *d = &kdrivers[nkdrivers];
            memset(d, 0, sizeof *d);
            snprintf(d->name, sizeof d->name, "%s", m ? m->name : "?");
            d->devops = devops;
            d->streamtab = cb ? LD32(cb + 52) : 0;
            d->major = 50 + nkdrivers;
            d->mod = m;
            nkdrivers++;
            rt_log("xnsk: driver %s (major %d) streamtab %08x: %s", d->name, d->major, d->streamtab, gs(LD32(l + 4)));
        } else if (ops == mod_strmodops_addr) {
            uint32_t fm = LD32(l + 8);
            struct kfmod *f = &kfmods[nkfmods++];
            snprintf(f->name, sizeof f->name, "%.9s", (const char *)G2H(fm));
            f->streamtab = LD32(fm + 12);
            rt_log("xnsk: STREAMS module %s streamtab %08x: %s", f->name, f->streamtab, gs(LD32(l + 4)));
        } else rt_log("xnsk: mod_install: unknown linkage ops %08x", ops);
    }
    RETURN(0);
}

/* dev_info: name (guest string) at +0 for ddi_get_name */
static uint32_t kt_ddi_get_name(CPU *C) { RETURN(LD32(A(0))); }
static uint32_t kt_ddi_create_minor_node(CPU *C)
{
    rt_log("xnsk: minor node %s (minor %u%s) for %s", gs(A(1)), A(3), A(5) ? ", clone" : "", gs(LD32(A(0))));
    RETURN(0);
}

int kern_install_module(struct kmod *m)
{
    uint32_t init = kobj_modsym(m, "_init");
    if (!init) { rt_log("xnsk: %s has no _init", m->name); return -1; }
    int before = nkdrivers;
    installing = m;
    int32_t r = (int32_t)rt_call_guest(KC, init, 0);
    installing = NULL;
    kern_run_queues();
    if (r) { rt_log("xnsk: %s: _init failed (%d)", m->name, r); return -1; }
    /* attach the drivers it installed (DDI_ATTACH) */
    for (int i = before; i < nkdrivers; i++) {
        struct kdriver *d = &kdrivers[i];
        if (!d->devops) continue;
        d->dip = kmalloc(0x40);
        ST32(d->dip, k_gstr(d->name));
        uint32_t ident = LD32(d->devops + 12), attach = LD32(d->devops + 20);
        if (ident && rt_import_at(ident) == NULL) gcall(ident, 1, d->dip, 0, 0, 0, 0);
        if (attach) {
            int32_t ar = (int32_t)gcall(attach, 2, d->dip, 0, 0, 0, 0);
            if (ar) rt_log("xnsk: attach %s returned %d", d->name, ar);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ kernel entry points */
#define K(name) static uint32_t kt_##name(CPU *C)
K(allocb) { RETURN(k_allocb(A(0), M_DATA)); }
K(freeb) { freeb1(A(0)); RETURN(0); }
K(freemsg) { k_freemsg(A(0)); RETURN(0); }
K(dupb) { RETURN(dupb(A(0))); }
K(dupmsg) { RETURN(dupmsg(A(0))); }
K(copyb) { RETURN(copyb(A(0))); }
K(copymsg) { RETURN(copymsg(A(0))); }
K(linkb) { linkb(A(0), A(1)); RETURN(0); }
K(rmvb) { RETURN(rmvb(A(0), A(1))); }
K(msgdsize) { RETURN(k_msgdsize(A(0))); }
K(pullupmsg) { RETURN(pullupmsg(A(0), (int32_t)A(1))); }
K(adjmsg) { RETURN(adjmsg(A(0), (int32_t)A(1))); }
K(putq) { uint32_t q = A(0), mp = A(1); RETURN(putq(q, mp)); }
K(putbq) { uint32_t q = A(0), mp = A(1); RETURN(putbq(q, mp)); }
K(getq) { RETURN(getq(A(0))); }
K(flushq) { uint32_t q = A(0), f = A(1); flushq(q, f); RETURN(0); }
K(qenable) { qenable(A(0)); RETURN(0); }
K(enableok) { ST32(A(0) + Q_FLAG, LD32(A(0) + Q_FLAG) & ~QNOENB); RETURN(0); }
K(noenable) { ST32(A(0) + Q_FLAG, LD32(A(0) + Q_FLAG) | QNOENB); RETURN(0); }
K(canput) { RETURN(canput(A(0))); }
K(qsize) { int n = 0; for (uint32_t m = LD32(A(0) + Q_FIRST); m; m = LD32(m + B_NEXT)) n++; RETURN(n); }
K(putnext) { uint32_t q = A(0), mp = A(1); k_putnext(q, mp); RETURN(0); }
K(qreply) { uint32_t q = A(0), mp = A(1); k_qreply(q, mp); RETURN(0); }
K(putctl1)
{
    uint32_t q = A(0), type = A(1), p = A(2);
    uint32_t mp = k_allocb(1, type);
    ST8(LD32(mp + B_WPTR), p);
    ST32(mp + B_WPTR, LD32(mp + B_WPTR) + 1);
    k_put(q, mp);
    RETURN(1);
}
K(OTHERQ) { RETURN(OTHQ(A(0))); }
K(RD) { RETURN(RDQ(A(0))); }
K(WR) { RETURN(WRQ(A(0))); }
/* q_next back pointers, recorded whenever the host links queues (kern_set_next) */
void kern_set_next(uint32_t q, uint32_t next)
{
    for (int i = 0; i < nbacks; i++) if (backs[i].prev == q) { backs[i].prev = 0; backs[i].q = 0; }
    ST32(q + Q_NEXT, next);
    if (!next) return;
    for (int i = 0; i < nbacks; i++) if (!backs[i].prev) { backs[i].q = next; backs[i].prev = q; return; }
    if (nbacks < 4096) { backs[nbacks].q = next; backs[nbacks].prev = q; nbacks++; }
}
void kern_forget_queue(uint32_t q)
{
    for (int i = 0; i < nbacks; i++) if (backs[i].q == q || backs[i].prev == q) { backs[i].q = 0; backs[i].prev = 0; }
    for (int i = 0; i < nrunq; i++) if (runq[i] == q) { memmove(runq + i, runq + i + 1, (--nrunq - i) * 4); i--; }
}
K(backq)
{
    for (int i = 0; i < nbacks; i++) if (backs[i].q == A(0) && backs[i].prev) RETURN(backs[i].prev);
    RETURN(0);
}
K(allocq) { RETURN(k_allocq_pair(0, 0)); }
K(qprocson) { RETURN(0); }
K(qprocsoff) { RETURN(0); }
K(timeout) { uint32_t fn = A(0), arg = A(1), ticks = A(2); RETURN(add_timer(ticks * 10, fn, arg, 0)); }
K(untimeout) { RETURN(cancel_timer(A(0)) ? 0 : -1); }
K(bufcall) { uint32_t fn = A(2), arg = A(3); RETURN(add_timer(1, fn, arg, 0)); }
K(drv_usectohz) { RETURN((A(0) + 9999) / 10000); }
K(drv_hztousec) { RETURN(A(0) * 10000u); }   /* hz = 100 (the Solaris 2.6 drivers use it) */
K(kmem_alloc) { RETURN(kmalloc(A(0))); }
K(kmem_free) { kfree(A(0)); RETURN(0); }
K(mutex_enter) { RETURN(0); }
K(mutex_exit) { RETURN(0); }
K(splstr) { RETURN(0); }
K(splx) { RETURN(0); }
/* curthread: kthread_t (t_procp at 0xa0) -> proc_t (p_lock 0x1c, p_cred 0x24, p_pidp 0x60)
   describing the process whose request is being handled (kern_set_curproc) */
static uint32_t cur_thr, cur_proc, cur_cred, cur_pid;
void kern_set_curproc(uint32_t uid, uint32_t gid, uint32_t pid)
{
    if (!cur_thr) {
        cur_thr = kmalloc(0x200); cur_proc = kmalloc(0x400); cur_cred = kmalloc(0x60); cur_pid = kmalloc(0x20);
        ST32(cur_thr + 0xa0, cur_proc);
        ST32(cur_proc + 0x24, cur_cred);
        ST32(cur_proc + 0x60, cur_pid);
        ST16(cur_cred, 1);
    }
    ST32(cur_cred + 4, uid); ST32(cur_cred + 8, gid); ST32(cur_cred + 12, uid); ST32(cur_cred + 16, gid);
    ST32(cur_cred + 20, uid); ST32(cur_cred + 24, gid);
    ST32(cur_pid + 4, pid);
}
K(threadp) { if (!cur_thr) kern_set_curproc(0, 0, getpid()); RETURN(cur_thr); }
K(getminor) { RETURN(A(0) & MAXMIN); }
K(geteminor) { RETURN(A(0) & MAXMIN); }
K(getemajor) { RETURN(A(0) >> NMINORBITS); }
K(makedevice) { RETURN((A(0) << NMINORBITS) | (A(1) & MAXMIN)); }
K(nodev) { RETURN(19); }      /* ENXIO */
K(nulldev) { RETURN(0); }
K(nochpoll) { RETURN(19); }
K(ddi_prop_op) { RETURN(1); }   /* DDI_PROP_NOT_FOUND */
K(ddi_remove_minor_node) { RETURN(0); }
K(mod_remove) { RETURN(16); }   /* EBUSY: never unloaded */
K(mod_info) { RETURN(0); }
K(mi_timer_alloc)
{
    uint32_t mp = k_allocb(A(0), M_PCSIG);
    ST32(mp + B_WPTR, LD32(mp + B_RPTR) + A(0));
    struct mtimer *t = NULL;
    for (int i = 0; i < nmts; i++) if (mts[i].state == 4) { t = &mts[i]; break; }
    if (!t && nmts < 2048) t = &mts[nmts++];
    if (t) *t = (struct mtimer){mp, 0, 0, 0};
    RETURN(mp);
}
K(mi_timer)
{
    uint32_t q = A(0), mp = A(1);
    int32_t ms = (int32_t)A(2);
    struct mtimer *t = mt_find(mp);
    if (!t) RETURN(0);
    if (t->tid) { cancel_timer(t->tid); t->tid = 0; }
    if (ms < 0) {                     /* stop */
        if (t->state == 2) t->state = 3;   /* already queued: becomes invalid */
        else t->state = 0;
        RETURN(0);
    }
    if (q) t->q = q;
    if (t->state == 2) {              /* rescheduled while the expired message is queued */
        t->state = 3;
    }
    t->tid = add_timer(ms, 0, 0, mp);
    if (rt_trace & TR_SIGNALS) rt_log("xnsk: mi_timer %08x armed: %d ms (state %d)", mp, ms, t->state);
    if (t->state != 3) t->state = 1;
    else t->state = 1;
    RETURN(0);
}
K(mi_timer_valid)
{
    struct mtimer *t = mt_find(A(0));
    if (!t) RETURN(0);
    switch (t->state) {
    case 2: t->state = 0; RETURN(1);
    case 4: RETURN(0);
    case 1: RETURN(0);                /* rescheduled: the pending timer will deliver it again */
    default: t->state = 0; RETURN(0);
    }
}
K(mi_timer_free)
{
    struct mtimer *t = mt_find(A(0));
    if (!t) { k_freemsg(A(0)); RETURN(0); }
    if (t->tid) { cancel_timer(t->tid); t->tid = 0; }
    if (t->state == 2) { t->state = 4; RETURN(0); }   /* still queued somewhere; freed on delivery */
    k_freemsg(t->mp);
    t->mp = 0; t->state = 4;
    RETURN(0);
}
static uint32_t src_kregs(CPU *C, uintptr_t first, int k)
{
    int i = (int)first + k;
    return i < 6 ? C->w[i] : LD32(C->w[6] + 68 + 4 * i);
}
K(printf)
{
    char buf[1024];
    size_t n = gformat(C, buf, sizeof buf, gs(A(0)), src_kregs, 1);
    while (n && (buf[n - 1] == '\n')) buf[--n] = 0;
    rt_log("xns kernel: %s", buf);
    RETURN(n);
}
K(strlog)
{
    char buf[1024];
    gformat(C, buf, sizeof buf, gs(A(4)), src_kregs, 5);
    if (rt_trace & TR_SYSCALLS) rt_log("xns strlog(mid %u sid %u level %u): %s", A(0), A(1), A(2), buf);
    RETURN(0);
}
K(strchr) { const char *s = gs(A(0)); const char *p = strchr(s, (int)A(1)); RETURN(p ? A(0) + (p - s) : 0); }
K(strcmp) { RETURN(strcmp(gs(A(0)), gs(A(1)))); }
K(strlen) { RETURN(strlen(gs(A(0)))); }
K(bcopy) { memmove(G2H(A(1)), G2H(A(0)), A(2)); RETURN(0); }
K(bzero) { memset(G2H(A(0)), 0, A(1)); RETURN(0); }

struct kentry { const char *name; rt_thunk_fn fn; };
static const struct kentry kentries[] = {
#define E(n) {#n, kt_##n}
    E(allocb), E(freeb), E(freemsg), E(dupb), E(dupmsg), E(copyb), E(copymsg), E(linkb), E(rmvb), E(msgdsize),
    E(pullupmsg), E(adjmsg), E(putq), E(putbq), E(getq), E(flushq), E(qenable), E(enableok), E(noenable),
    E(canput), E(qsize), E(putnext), E(qreply), E(putctl1), E(OTHERQ), E(RD), E(WR), E(backq), E(allocq),
    E(qprocson), E(qprocsoff), E(timeout), E(untimeout), E(bufcall), E(drv_usectohz), E(drv_hztousec), E(kmem_alloc),
    E(kmem_free), E(mutex_enter), E(mutex_exit), E(splstr), E(splx), E(threadp), E(getminor), E(geteminor),
    E(getemajor), E(makedevice), E(nodev), E(nulldev), E(nochpoll), E(ddi_prop_op), E(ddi_remove_minor_node),
    E(ddi_create_minor_node), E(ddi_get_name), E(mod_install), E(mod_remove), E(mod_info), E(mi_timer_alloc),
    E(mi_timer), E(mi_timer_valid), E(mi_timer_free), E(printf), E(strlog), E(strchr), E(strcmp), E(strlen),
    E(bcopy), E(bzero),
#undef E
    {0, 0}};

static uint32_t kstub_base;
static int nkstub;

/* address of a kernel symbol for the module loader: function stubs and data objects */
uint32_t kern_symbol(const char *name)
{
    uint32_t a = kobj_lookup(name);
    if (a) return a;
    for (const struct kentry *e = kentries; e->name; e++)
        if (!strcmp(e->name, name)) {
            a = kstub_base + 8 * nkstub++;
            rt_add_import(a, e->fn);
            kobj_define(name, a);
            return a;
        }
    /* millicode (.div, .umul, ...) from the runtime's libc */
    extern rt_thunk_fn rt_find_libc_thunk(const char *name);
    rt_thunk_fn lf = rt_find_libc_thunk(name);
    if (lf) {
        a = kstub_base + 8 * nkstub++;
        rt_add_import(a, lf);
        kobj_define(name, a);
        return a;
    }
    rt_log("xnsk: kernel symbol %s not provided", name);
    return 0;
}

void kern_init(void)
{
    clock_gettime(CLOCK_MONOTONIC, &boot);
    kstub_base = rt_find_free(0x10000, 0x40000000u, 0x10000);
    rt_map_fixed(kstub_base, 0x10000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    /* data objects */
    lbolt_addr = kmalloc(4); kobj_define("lbolt", lbolt_addr);
    time_addr = kmalloc(4); kobj_define("time", time_addr);
    mod_driverops_addr = kmalloc(16); kobj_define("mod_driverops", mod_driverops_addr);
    mod_strmodops_addr = kmalloc(16); kobj_define("mod_strmodops", mod_strmodops_addr);
    uint32_t uts = kmalloc(5 * 257);
    char host[256] = "localhost";
    gethostname(host, sizeof host);
    strcpy((char *)G2H(uts), "SunOS");
    snprintf((char *)G2H(uts + 257), 257, "%s", host);
    strcpy((char *)G2H(uts + 514), "5.6");
    strcpy((char *)G2H(uts + 771), "Generic_105181-05");
    strcpy((char *)G2H(uts + 1028), "sun4u");
    kobj_define("utsname", uts);
    kern_tick_update();
}
