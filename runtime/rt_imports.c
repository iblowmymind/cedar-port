/*
 * rt_imports.c - native implementations of the shared-library functions that
 * dynamically linked Solaris binaries import through their PLT.
 *
 *  - libxnet (XPG4.2 sockets) for GVXPackage
 *  - a subset of libc for the small dynamically linked tools (gvx initiator,
 *    XIST helpers, license tools)
 *
 * A thunk receives the guest CPU with its arguments in %o0..%o5 (and the stack for
 * more), and returns the address to continue at (normally %o7 + 8, like a leaf
 * routine).  Errors set the guest's errno as Solaris libc would.
 */
#include "host.h"
#include "rt.h"
#include <stddef.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

extern const uint32_t rt_nimp;
extern const struct rt_imp { uint32_t pc; const char *name; } rt_imps[];
extern const uint32_t rt_ncopy;
extern const struct rt_copy { uint32_t addr, size; const char *name; } rt_copies[];

#define A(i) (C->w[i])
#define SA(i) ((int32_t)C->w[i])
#define RETURN(v) do { C->w[0] = (uint32_t)(v); return C->w[7] + 8; } while (0)

static uint32_t g_errno_addr;   /* guest errno variable, if the binary has one */
static void set_errno(CPU *C, int e)
{
    if (g_errno_addr) ST32(g_errno_addr, linux2sol_errno(e));
}
#define FAIL() do { set_errno(C, errno); RETURN(-1); } while (0)
#define CHKR(x) do { long _r = (long)(x); if (_r < 0) FAIL(); RETURN(_r); } while (0)

/* argument k (0-based) of the current call: %o0..%o5 then caller's stack at %sp+92 */
static uint32_t arg(CPU *C, int k) { return k < 6 ? C->w[k] : LD32(C->w[6] + 68 + 4 * k); }

/* ------------------------------------------------------------------ sockets */
static int sock_type(uint32_t t)
{
    int base = t & 0xff, lt;
    switch (base) { case 1: lt = SOCK_DGRAM; break; case 2: lt = SOCK_STREAM; break; case 4: lt = SOCK_RAW; break;
    case 5: lt = SOCK_RDM; break; case 6: lt = SOCK_SEQPACKET; break; default: lt = base; }
    return lt;
}
static int sol_level(int l) { return l == 0xffff ? SOL_SOCKET : l; }
static int sol_optname(int lvl, int o)
{
    if (lvl != 0xffff) return o;
    switch (o) {
    case 1: return SO_DEBUG; case 4: return SO_REUSEADDR; case 8: return SO_KEEPALIVE; case 0x10: return SO_DONTROUTE;
    case 0x20: return SO_BROADCAST; case 0x80: return SO_LINGER; case 0x100: return SO_OOBINLINE;
    case 0x1001: return SO_SNDBUF; case 0x1002: return SO_RCVBUF; case 0x1003: return SO_SNDLOWAT;
    case 0x1004: return SO_RCVLOWAT; case 0x1005: return SO_SNDTIMEO; case 0x1006: return SO_RCVTIMEO;
    case 0x1007: return SO_ERROR; case 0x1008: return SO_TYPE;
    }
    return -1;
}
static int msg_flags(uint32_t f)
{
    int l = f & 7;
    if (f & 0x80) l |= MSG_DONTWAIT;
    if (f & 0x40) l |= MSG_WAITALL;
    if (f & 0x10) l |= MSG_TRUNC;
    if (f & 0x8) l |= MSG_EOR;
    return l;
}
/* guest sockaddr -> host */
static socklen_t sa_in(uint32_t ga, socklen_t len, struct sockaddr_storage *h)
{
    memset(h, 0, sizeof *h);
    if (!ga) return 0;
    if (len > sizeof *h) len = sizeof *h;
    memcpy(h, G2H(ga), len);
    h->ss_family = LDU16(ga);
    if (h->ss_family == AF_UNIX) {
        struct sockaddr_un *u = (struct sockaddr_un *)h;
        /* the socket's file through the install overlay (GlobalView's command channels live
           in /opt/XSoft/GVX/misc); a path too long for sun_path gets a short alias in /tmp */
        char gp[sizeof u->sun_path + 1], hb[4096];
        size_t gl = len > 2 ? len - 2 : 0;
        if (gl > sizeof gp - 1) gl = sizeof gp - 1;
        memcpy(gp, G2H(ga + 2), gl); gp[gl] = 0;
        const char *hp = gp[0] ? rt_hpath(gp, hb, sizeof hb) : gp;
        if (hp != gp && strcmp(hp, gp)) {
            if (strlen(hp) >= sizeof u->sun_path) {
                uint32_t hsh = 2166136261u;
                for (const char *c = hp; *c; c++) hsh = (hsh ^ (uint8_t)*c) * 16777619u;
                char d[64];
                snprintf(d, sizeof d, "/tmp/.gvx-sock-%u", (unsigned)getuid());
                mkdir(d, 0700);
                snprintf(u->sun_path, sizeof u->sun_path, "%s/%08x", d, hsh);
            } else
                snprintf(u->sun_path, sizeof u->sun_path, "%s", hp);
            len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(u->sun_path) + 1);
        }
        if (rt_trace & TR_FILES) rt_log("unix socket address %s", u->sun_path);
    }
    return len;
}
static void sa_out(uint32_t ga, uint32_t glenp, struct sockaddr_storage *h, socklen_t hl)
{
    if (!ga || !glenp) return;
    socklen_t cap = LD32(glenp);
    socklen_t n = hl < cap ? hl : cap;
    uint8_t tmp[sizeof(struct sockaddr_storage)];
    memcpy(tmp, h, hl);
    tmp[0] = (uint8_t)(h->ss_family >> 8);
    tmp[1] = (uint8_t)h->ss_family;
    memcpy(G2H(ga), tmp, n);
    ST32(glenp, hl);
}

static uint32_t t_socket(CPU *C) { CHKR(socket(SA(0), sock_type(A(1)), SA(2))); }
static uint32_t t_socketpair(CPU *C)
{
    int sv[2];
    if (socketpair(SA(0), sock_type(A(1)), SA(2), sv) < 0) FAIL();
    ST32(A(3), sv[0]); ST32(A(3) + 4, sv[1]);
    RETURN(0);
}
static uint32_t t_connect(CPU *C)
{
    struct sockaddr_storage h;
    socklen_t l = sa_in(A(1), A(2), &h);
    long r = connect(SA(0), (struct sockaddr *)&h, l);
    if (rt_trace & TR_FILES) rt_log("connect(%d, family %d) = %ld (%s)", SA(0), h.ss_family, r, r < 0 ? strerror(errno) : "ok");
    CHKR(r);
}
static uint32_t t_bind(CPU *C)
{
    struct sockaddr_storage h;
    socklen_t l = sa_in(A(1), A(2), &h);
    CHKR(bind(SA(0), (struct sockaddr *)&h, l));
}
static uint32_t t_listen(CPU *C) { CHKR(listen(SA(0), SA(1))); }
static uint32_t t_accept(CPU *C)
{
    struct sockaddr_storage h;
    socklen_t hl = sizeof h;
    int r = accept(SA(0), (struct sockaddr *)&h, &hl);
    if (r < 0) FAIL();
    sa_out(A(1), A(2), &h, hl);
    RETURN(r);
}
static uint32_t t_getsockname(CPU *C)
{
    struct sockaddr_storage h;
    socklen_t hl = sizeof h;
    if (getsockname(SA(0), (struct sockaddr *)&h, &hl) < 0) FAIL();
    sa_out(A(1), A(2), &h, hl);
    RETURN(0);
}
static uint32_t t_getpeername(CPU *C)
{
    struct sockaddr_storage h;
    socklen_t hl = sizeof h;
    if (getpeername(SA(0), (struct sockaddr *)&h, &hl) < 0) FAIL();
    sa_out(A(1), A(2), &h, hl);
    RETURN(0);
}
static uint32_t t_send(CPU *C) { CHKR(send(SA(0), G2H(A(1)), A(2), msg_flags(A(3)) | MSG_NOSIGNAL * 0)); }
static uint32_t t_recv(CPU *C) { CHKR(recv(SA(0), G2H(A(1)), A(2), msg_flags(A(3)))); }
static uint32_t t_sendto(CPU *C)
{
    struct sockaddr_storage h;
    socklen_t l = sa_in(A(4), A(5), &h);
    CHKR(sendto(SA(0), G2H(A(1)), A(2), msg_flags(A(3)), A(4) ? (struct sockaddr *)&h : NULL, l));
}
static uint32_t t_recvfrom(CPU *C)
{
    struct sockaddr_storage h;
    socklen_t hl = sizeof h;
    long r = recvfrom(SA(0), G2H(A(1)), A(2), msg_flags(A(3)), (struct sockaddr *)&h, &hl);
    if (r < 0) FAIL();
    if (A(4)) sa_out(A(4), A(5), &h, hl);
    RETURN(r);
}
static int msghdr_in(uint32_t gm, struct msghdr *m, struct iovec *iv, struct sockaddr_storage *sa, uint8_t *ctl)
{
    memset(m, 0, sizeof *m);
    uint32_t name = LD32(gm), namelen = LD32(gm + 4), iov = LD32(gm + 8), iovlen = LD32(gm + 12);
    uint32_t control = LD32(gm + 16), controllen = LD32(gm + 20);
    if (iovlen > 64) return -1;
    for (uint32_t i = 0; i < iovlen; i++) { iv[i].iov_base = G2H(LD32(iov + 8 * i)); iv[i].iov_len = LD32(iov + 8 * i + 4); }
    m->msg_iov = iv;
    m->msg_iovlen = iovlen;
    if (name) { m->msg_namelen = sa_in(name, namelen, sa); m->msg_name = sa; }
    if (control && controllen) {
        /* SCM_RIGHTS: Solaris cmsghdr {len, level, type} 32-bit, same order; level SOL_SOCKET differs */
        uint32_t len = LD32(control), lvl = LD32(control + 4), type = LD32(control + 8);
        struct cmsghdr *c = (struct cmsghdr *)ctl;
        int nfd = (len - 12) / 4;
        c->cmsg_len = CMSG_LEN(nfd * sizeof(int));
        c->cmsg_level = lvl == 0xffff ? SOL_SOCKET : lvl;
        c->cmsg_type = type == 0x1010 ? SCM_RIGHTS : type;
        for (int i = 0; i < nfd; i++) ((int *)CMSG_DATA(c))[i] = LD32(control + 12 + 4 * i);
        m->msg_control = ctl;
        m->msg_controllen = CMSG_SPACE(nfd * sizeof(int));
    }
    return 0;
}
static uint32_t t_sendmsg(CPU *C)
{
    struct msghdr m; struct iovec iv[64]; struct sockaddr_storage sa; uint8_t ctl[256];
    if (msghdr_in(A(1), &m, iv, &sa, ctl) < 0) { errno = EINVAL; FAIL(); }
    CHKR(sendmsg(SA(0), &m, msg_flags(A(2))));
}
static uint32_t t_recvmsg(CPU *C)
{
    struct msghdr m; struct iovec iv[64]; struct sockaddr_storage sa; uint8_t ctl[256];
    if (msghdr_in(A(1), &m, iv, &sa, ctl) < 0) { errno = EINVAL; FAIL(); }
    uint32_t gctl = LD32(A(1) + 16), gctllen = LD32(A(1) + 20);
    if (gctl && gctllen) { m.msg_control = ctl; m.msg_controllen = sizeof ctl; }
    long r = recvmsg(SA(0), &m, msg_flags(A(2)));
    if (r < 0) FAIL();
    if (LD32(A(1))) { socklen_t hl = m.msg_namelen; uint32_t lp = A(1) + 4; ST32(lp, LD32(lp)); sa_out(LD32(A(1)), lp, &sa, hl); }
    uint32_t outlen = 0;
    if (gctl && m.msg_controllen) {
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        if (c && c->cmsg_type == SCM_RIGHTS) {
            int nfd = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            ST32(gctl, 12 + 4 * nfd); ST32(gctl + 4, 0xffff); ST32(gctl + 8, 0x1010);
            for (int i = 0; i < nfd; i++) ST32(gctl + 12 + 4 * i, ((int *)CMSG_DATA(c))[i]);
            outlen = 12 + 4 * nfd;
        }
    }
    ST32(A(1) + 20, outlen);
    ST32(A(1) + 24, 0);
    RETURN(r);
}
static uint32_t t_shutdown(CPU *C)
{
    int r;
    do r = shutdown(SA(0), SA(1)); while (r < 0 && errno == EINTR);
    CHKR(r);
}
static uint32_t t_setsockopt(CPU *C)
{
    int lvl = sol_level(SA(1)), on = sol_optname(SA(1), SA(2));
    if (on < 0) RETURN(0);
    uint8_t buf[64];
    socklen_t l = A(4) > sizeof buf ? sizeof buf : A(4);
    if (l == 4) { uint32_t v = LD32(A(3)); memcpy(buf, &v, 4); }
    else if (on == SO_LINGER && l == 8) { struct linger lg = {(int)LD32(A(3)), (int)LD32(A(3) + 4)}; memcpy(buf, &lg, 8); }
    else memcpy(buf, G2H(A(3)), l);
    CHKR(setsockopt(SA(0), lvl, on, buf, l));
}
static uint32_t t_getsockopt(CPU *C)
{
    int lvl = sol_level(SA(1)), on = sol_optname(SA(1), SA(2));
    uint8_t buf[64];
    socklen_t l = sizeof buf;
    if (on < 0) { errno = ENOPROTOOPT; FAIL(); }
    if (getsockopt(SA(0), lvl, on, buf, &l) < 0) FAIL();
    if (l == 4) {
        int v; memcpy(&v, buf, 4);
        if (on == SO_TYPE) v = v == SOCK_STREAM ? 2 : v == SOCK_DGRAM ? 1 : v;
        if (on == SO_ERROR) v = linux2sol_errno(v);
        ST32(A(3), v);
    } else memcpy(G2H(A(3)), buf, l);
    ST32(A(4), l);
    RETURN(0);
}
static uint32_t t_inet_addr(CPU *C)
{
    in_addr_t a = inet_addr(gstr(A(0)));
    RETURN(ntohl(a));
}

/* ------------------------------------------------------------------ libc subset */
#define MAXATEXIT 64
static uint32_t atexit_fns[MAXATEXIT];
static int natexit;
static uint32_t t_atexit(CPU *C)
{
    /* crt1 also registers the dynamic linker's finalizer, passed in %g1 on Solaris.
       These binaries are linked statically by the translator, so there is no rtld
       finalizer and that registration is null. */
    if (!A(0)) RETURN(0);
    if (natexit >= MAXATEXIT) RETURN(-1);
    atexit_fns[natexit++] = A(0);
    RETURN(0);
}
static uint32_t t_exit(CPU *C)
{
    int st = SA(0);
    while (natexit) rt_call_guest(C, atexit_fns[--natexit], 0);
    fflush(NULL);
    if (rt_trace) rt_log("exit(%d)", st);
    _exit(st);
}
static uint32_t t__exit(CPU *C) { fflush(NULL); _exit(SA(0)); }
static uint32_t t_time(CPU *C)
{
    time_t t = time(NULL);
    if (A(0)) ST32(A(0), (uint32_t)t);
    RETURN(t);
}

/* printf engine over guest arguments: src(k) yields argument word k */
typedef uint32_t (*argsrc)(CPU *C, uintptr_t ctx, int k);
static uint32_t src_regs(CPU *C, uintptr_t first, int k) { return arg(C, (int)first + k); }
static uint32_t src_mem(CPU *C, uintptr_t ap, int k) { return LD32((uint32_t)ap + 4 * k); }

size_t gformat(CPU *C, char *out, size_t cap, const char *f, argsrc src, uintptr_t ctx)
{
    size_t o = 0;
    int k = 0;
#define PUT(s, n) do { size_t _n = (n); if (o + _n >= cap) _n = cap - 1 - o; memcpy(out + o, s, _n); o += _n; } while (0)
    while (*f && o < cap - 1) {
        if (*f != '%') { out[o++] = *f++; continue; }
        const char *start = f++;
        char spec[64];
        while (*f && strchr("-+ #0'", *f)) f++;
        int star_w = 0, star_p = 0;
        uint32_t wv = 0, pv = 0;
        if (*f == '*') { star_w = 1; wv = src(C, ctx, k++); f++; } else while (*f >= '0' && *f <= '9') f++;
        if (*f == '.') { f++; if (*f == '*') { star_p = 1; pv = src(C, ctx, k++); f++; } else while (*f >= '0' && *f <= '9') f++; }
        int lng = 0;
        while (*f == 'l' || *f == 'h' || *f == 'L') { if (*f == 'l') lng++; if (*f == 'L') lng = 3; f++; }
        char conv = *f ? *f++ : 0;
        size_t sl = (size_t)(f - start);
        if (sl > sizeof spec - 4) sl = sizeof spec - 4;
        /* rebuild spec without length modifiers */
        size_t j = 0;
        for (size_t i = 0; i < sl; i++) { char c = start[i]; if (c == 'l' || c == 'h' || c == 'L') continue; spec[j++] = c; }
        spec[j] = 0;
        char tmp[512];
        int n = 0;
        switch (conv) {
        case '%': PUT("%", 1); continue;
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c': {
            if (lng == 2) {
                uint64_t v = ((uint64_t)src(C, ctx, k) << 32) | src(C, ctx, k + 1);
                k += 2;
                char sp2[72]; snprintf(sp2, sizeof sp2, "%.*sll%c", (int)(j - 1), spec, conv);
                n = star_w ? (star_p ? snprintf(tmp, sizeof tmp, sp2, (int)wv, (int)pv, v) : snprintf(tmp, sizeof tmp, sp2, (int)wv, v))
                           : star_p ? snprintf(tmp, sizeof tmp, sp2, (int)pv, v) : snprintf(tmp, sizeof tmp, sp2, v);
            } else {
                uint32_t v = src(C, ctx, k++);
                n = star_w ? (star_p ? snprintf(tmp, sizeof tmp, spec, (int)wv, (int)pv, v) : snprintf(tmp, sizeof tmp, spec, (int)wv, v))
                           : star_p ? snprintf(tmp, sizeof tmp, spec, (int)pv, v) : snprintf(tmp, sizeof tmp, spec, v);
            }
            break;
        }
        case 'p': { uint32_t v = src(C, ctx, k++); n = snprintf(tmp, sizeof tmp, "%x", v); break; }
        case 'e': case 'E': case 'f': case 'g': case 'G': {
            uint64_t u = ((uint64_t)src(C, ctx, k) << 32) | src(C, ctx, k + 1);
            k += 2;
            double d; memcpy(&d, &u, 8);
            n = star_w ? (star_p ? snprintf(tmp, sizeof tmp, spec, (int)wv, (int)pv, d) : snprintf(tmp, sizeof tmp, spec, (int)wv, d))
                       : star_p ? snprintf(tmp, sizeof tmp, spec, (int)pv, d) : snprintf(tmp, sizeof tmp, spec, d);
            break;
        }
        case 's': {
            uint32_t v = src(C, ctx, k++);
            const char *s = v ? gstr(v) : "(null)";
            char big[8192];
            n = star_w ? (star_p ? snprintf(big, sizeof big, spec, (int)wv, (int)pv, s) : snprintf(big, sizeof big, spec, (int)wv, s))
                       : star_p ? snprintf(big, sizeof big, spec, (int)pv, s) : snprintf(big, sizeof big, spec, s);
            if (n > (int)sizeof big - 1) n = sizeof big - 1;
            PUT(big, n);
            continue;
        }
        case 'n': { uint32_t v = src(C, ctx, k++); ST32(v, (uint32_t)o); continue; }
        default: PUT(start, f - start); continue;
        }
        if (n > (int)sizeof tmp - 1) n = sizeof tmp - 1;
        if (n > 0) PUT(tmp, n);
    }
    out[o] = 0;
    return o;
#undef PUT
}

static uint32_t t_printf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(0)), src_regs, 1);
    fwrite(buf, 1, n, stdout);
    fflush(stdout);
    RETURN(n);
}
static uint32_t t_sprintf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(1)), src_regs, 2);
    memcpy(G2H(A(0)), buf, n + 1);
    RETURN(n);
}
static uint32_t t_vsprintf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(1)), src_mem, A(2));
    memcpy(G2H(A(0)), buf, n + 1);
    RETURN(n);
}

/* ------------------------------------------------------------------ registry */
struct thunk { const char *name; rt_thunk_fn fn; };
static const struct thunk thunks[] = {
    {"socket", t_socket}, {"socketpair", t_socketpair}, {"connect", t_connect}, {"bind", t_bind},
    {"listen", t_listen}, {"accept", t_accept}, {"getsockname", t_getsockname}, {"getpeername", t_getpeername},
    {"send", t_send}, {"recv", t_recv}, {"sendto", t_sendto}, {"recvfrom", t_recvfrom}, {"sendmsg", t_sendmsg},
    {"recvmsg", t_recvmsg}, {"shutdown", t_shutdown}, {"setsockopt", t_setsockopt}, {"getsockopt", t_getsockopt},
    {"inet_addr", t_inet_addr},
    {"atexit", t_atexit}, {"exit", t_exit}, {"_exit", t__exit}, {"time", t_time}, {"printf", t_printf},
    {"sprintf", t_sprintf}, {"vsprintf", t_vsprintf},
    {0, 0}};

static uint32_t t_missing(CPU *C)
{
    uint32_t pc = C->pc;
    for (uint32_t i = 0; i < rt_nimp; i++) if (rt_imps[i].pc == pc) rt_fatal(C, "import %s not implemented", rt_imps[i].name);
    rt_fatal(C, "unknown import called");
}

rt_thunk_fn rt_find_libc_thunk(const char *name);
void rt_libc_init(CPU *C);

rt_thunk_fn rt_find_thunk(const char *name)
{
    for (const struct thunk *t = thunks; t->name; t++)
        if (!strcmp(t->name, name)) return t->fn;
    rt_thunk_fn f = rt_find_libc_thunk(name);
    if (f) return f;
    rt_log("warning: no implementation for imported function %s", name);
    return t_missing;
}

/* host functions callable from guest code at chosen addresses (native hosts such as
   xnskernel use them for kernel entry points) */
static struct { uint32_t pc; rt_thunk_fn fn; } *dimp;
static uint32_t ndimp, adimp;
void rt_add_import(uint32_t pc, rt_thunk_fn fn)
{
    if (ndimp == adimp) { adimp = adimp ? 2 * adimp : 256; dimp = realloc(dimp, adimp * sizeof *dimp); }
    dimp[ndimp].pc = pc; dimp[ndimp].fn = fn; ndimp++;
}

rt_thunk_fn rt_import_at(uint32_t pc)
{
    for (uint32_t i = 0; i < rt_nimp; i++)
        if (rt_imps[i].pc == pc) return rt_find_thunk(rt_imps[i].name);
    for (uint32_t i = 0; i < ndimp; i++)
        if (dimp[i].pc == pc) return dimp[i].fn;
    return 0;
}

void rt_imports_init(CPU *C)
{
    for (uint32_t i = 0; i < rt_ncopy; i++) {
        const struct rt_copy *c = &rt_copies[i];
        if (!strcmp(c->name, "errno")) g_errno_addr = c->addr;
        if (rt_trace & TR_THUNKS) rt_log("copy-relocated data %s at %08x (%u bytes)", c->name, c->addr, c->size);
    }
    rt_libc_init(C);
    for (uint32_t i = 0; i < rt_nimp; i++) {
        int found = rt_find_libc_thunk(rt_imps[i].name) != 0;
        for (const struct thunk *t = thunks; t->name; t++) if (!strcmp(t->name, rt_imps[i].name)) found = 1;
        if (!found) rt_log("note: import %s has no native implementation yet", rt_imps[i].name);
    }
    (void)C;
}
