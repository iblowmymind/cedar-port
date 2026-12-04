/*
 * rt_core.c - runtime core for statically translated SPARC/Solaris programs.
 *
 *  - reserves the 4 GB guest address space and loads the original ELF image's
 *    PT_LOAD segments into it (the image bytes are linked into the native binary),
 *  - builds the initial Solaris process stack (argc/argv/envp/auxv),
 *  - dispatches guest PCs to translated functions,
 *  - implements register-window spill/fill, multiply/divide, FPU compare, traps,
 *  - diagnostics: GVX_TRACE=calls,syscalls,signals,mmap,thunks,all ; GVX_LOG=file
 */
#include "host.h"
#include "cpu.h"
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fenv.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#if defined(RT_UCONTEXT_STACK)
#include <ucontext.h>
#endif
#include <sys/stat.h>
#include <time.h>
#include <fcntl.h>

extern const uint32_t rt_ntab;
extern const struct rt_entry rt_tab[];
extern const uint32_t rt_nsym;
extern const struct rt_sym rt_syms[];
extern const uint8_t rt_image[];
extern const uint8_t rt_image_end[];

CPU rt_cpu;
unsigned rt_trace;
FILE *rt_logf;
const char *rt_progname = "gvx";
uint32_t rt_brk_start, rt_brk_cur, rt_brk_mapped;

/* ------------------------------------------------------------------ logging */
void rt_log(const char *fmt, ...)
{
    va_list ap;
    FILE *f = rt_logf ? rt_logf : stderr;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv;
    localtime_r(&ts.tv_sec, &tmv);
    fprintf(f, "%02d:%02d:%02d.%03ld [%s %d] ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000,
            rt_progname, (int)getpid());
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fflush(f);
}

const char *rt_symname(uint32_t pc, uint32_t *off)
{
    long lo = 0, hi = (long)rt_nsym - 1, best = -1;
    while (lo <= hi) {
        long m = (lo + hi) / 2;
        if (rt_syms[m].pc <= pc) { best = m; lo = m + 1; } else hi = m - 1;
    }
    uint32_t moff;
    const char *mn = rt_mod_symname(pc, &moff, NULL);
    if (mn && (best < 0 || pc - rt_syms[best].pc > moff)) { *off = moff; return mn; }
    if (best < 0) { *off = pc; return "?"; }
    *off = pc - rt_syms[best].pc;
    return rt_syms[best].name;
}

void rt_backtrace(CPU *C, const char *why)
{
    uint32_t off;
    rt_log("---- guest state (%s) ----", why);
    for (int i = 0; i < 8; i++)
        rt_log("  g%d=%08x o%d=%08x l%d=%08x i%d=%08x", i, C->g[i], i, C->w[i], i, C->w[8 + i], i, C->w[16 + i]);
    rt_log("  y=%08x icc=%x fsr=%08x pc=%08x (%s+%#x)", C->y, icc_flags(C), C->fsr, C->pc,
           rt_symname(C->pc, &off), off);
    /* walk frames: flush windows so the stack holds every frame */
    rt_flush_windows(C);
    uint32_t sp = C->w[6], ret = C->w[7];
    rt_log("  #0 %08x %s+%#x", C->pc, rt_symname(C->pc, &off), off);
    const char *n = rt_symname(ret, &off);
    rt_log("  #1 %08x %s+%#x (o7)", ret, n, off);
    for (int d = 2; d < 40 && sp && !(sp & 3); d++) {
        uint32_t fp = LD32(sp + 14 * 4), i7 = LD32(sp + 15 * 4);
        if (!i7) break;
        n = rt_symname(i7, &off);
        rt_log("  #%d %08x %s+%#x  sp=%08x", d, i7, n, off, sp);
        if (fp <= sp) break;
        sp = fp;
    }
}

void rt_fatal(CPU *C, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("FATAL: %s", buf);
    if (C) rt_backtrace(C, buf);
    fflush(NULL);
    _exit(127);
}

/* ------------------------------------------------------------------ address space */
static uint8_t gmap[1u << 20];   /* per 4 KB host page: 0 free, 1 mapped */

void rt_mark(uint32_t a, uint32_t len, int v)
{
    uint64_t s = a >> 12, e = ((uint64_t)a + len + 4095) >> 12;
    for (uint64_t p = s; p < e && p < (1u << 20); p++) gmap[p] = (uint8_t)v;
}

int rt_is_mapped(uint32_t a, uint32_t len)
{
    uint64_t s = a >> 12, e = ((uint64_t)a + len + 4095) >> 12;
    for (uint64_t p = s; p < e; p++) if (!gmap[p]) return 0;
    return 1;
}

/* find a free guest range of len bytes, searching downward from `below` (Solaris places
 * mappings below the stack, growing down) */
uint32_t rt_find_free(uint32_t len, uint32_t below, uint32_t align)
{
    if (align < 8192) align = 8192;
    uint64_t pages = ((uint64_t)len + 4095) >> 12;
    uint64_t top = (below & ~(uint64_t)(align - 1));
    while (top >= pages * 4096 + 0x10000000ULL) {
        uint64_t start = (top - pages * 4096) & ~(uint64_t)(align - 1);
        uint64_t p;
        for (p = start >> 12; p < (start >> 12) + pages; p++) if (gmap[p]) break;
        if (p == (start >> 12) + pages) return (uint32_t)start;
        top = (p << 12) & ~(uint64_t)(align - 1);
    }
    return 0;
}

void *rt_map_fixed(uint32_t a, uint32_t len, int prot, int flags, int fd, off_t off)
{
    void *r = mmap(G2H(a), len, prot, flags | MAP_FIXED, fd, off);
    if (r == MAP_FAILED) return r;
    rt_mark(a, len, 1);
    return r;
}

static void reserve_space(void)
{
#ifdef MAP_FIXED_NOREPLACE
    void *r = mmap((void *)GUEST_BASE, 1ULL << 32, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
#else
    /* macOS: ask for the address as a hint; it is free in a fresh process */
    void *r = mmap((void *)GUEST_BASE, 1ULL << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
#endif
    if (r != (void *)GUEST_BASE) {
        perror("reserve guest address space");
        _exit(127);
    }
}

/* ------------------------------------------------------------------ ELF image */
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t rt_entry_pc;

static void load_image(void)
{
    const uint8_t *e = rt_image;
    if (rt_image_end - rt_image < 52) {   /* native host program (no SPARC executable) */
        rt_brk_start = rt_brk_cur = rt_brk_mapped = 0x00100000;
        return;
    }
    uint32_t phoff = be32(e + 28);
    uint16_t phentsize = be16(e + 42), phnum = be16(e + 44);
    rt_entry_pc = be32(e + 24);
    uint32_t maxend = 0;
    for (int i = 0; i < phnum; i++) {
        const uint8_t *ph = e + phoff + i * phentsize;
        uint32_t type = be32(ph), off = be32(ph + 4), va = be32(ph + 8), fsz = be32(ph + 16), msz = be32(ph + 20),
                 flg = be32(ph + 24);
        if (type != 1) continue;
        /* Solaris sun4u uses 8 KB pages: segments extend to 8 KB boundaries */
        uint32_t start = va & ~0x1fffu, end = (va + msz + 0x1fff) & ~0x1fffu;
        if (rt_is_mapped(start, 1)) start += 0x2000;   /* shared page with previous segment */
        if (rt_map_fixed(start, end - start, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
            rt_fatal(NULL, "cannot map segment %08x", va);
        memcpy(G2H(va), e + off, fsz);
        if (!(flg & 2)) mprotect(G2H(start), end - start, PROT_READ);
        if (rt_trace & TR_MMAP) rt_log("segment %08x-%08x %c%c%c file %u", va, va + msz, flg & 4 ? 'r' : '-', flg & 2 ? 'w' : '-', flg & 1 ? 'x' : '-', fsz);
        if (va + msz > maxend) maxend = va + msz;
    }
    rt_brk_start = rt_brk_cur = (maxend + 7) & ~7u;
    rt_brk_mapped = (maxend + 0x1fff) & ~0x1fffu;
}

/* ------------------------------------------------------------------ dispatch */
gfn rt_lookup(uint32_t pc)
{
    long lo = 0, hi = (long)rt_ntab - 1;
    while (lo <= hi) {
        long m = (lo + hi) / 2;
        if (rt_tab[m].pc == pc) return rt_tab[m].fn;
        if (rt_tab[m].pc < pc) lo = m + 1; else hi = m - 1;
    }
    return rt_dyn_lookup(pc);
}

#define SENTINEL_BASE 0xfffff000u   /* host-call return addresses (never mapped); SYNC_DONE/SIG_RET below */

uint32_t rt_call(CPU *C, uint32_t t)
{
    if (t >= SYNC_DONE) return t;
    gfn f = rt_lookup(t);
    if (!f) {
        rt_thunk_fn th = rt_import_at(t);
        if (th) return th(C);
        C->pc = t;
        rt_fatal(C, "call to untranslated guest address %08x", t);
    }
    if (rt_trace & TR_CALLS) { uint32_t o; rt_log("call %08x %s+%#x", t, rt_symname(t, &o), o); }
    if (++C->depth > RT_MAX_DEPTH) { C->depth--; return t; }
    uint32_t r = f(C, t);
    C->depth--;
    return r;
}

uint32_t rt_tail(CPU *C, uint32_t t) { return rt_call(C, t); }

uint32_t rt_tail_miss(CPU *C, uint32_t ep, uint32_t region)
{
    gfn f = rt_lookup(ep);
    uint32_t o;
    if (f) return rt_call(C, ep);
    C->pc = ep;
    rt_fatal(C, "jump to %08x (%s+%#x) which has no translated entry (from region %08x)", ep,
             rt_symname(ep, &o), o, region);
    return 0;
}

uint32_t rt_illegal(CPU *C, uint32_t pc, uint32_t word)
{
    C->pc = pc;
    return rt_raise_sync(C, 4 /* SIGILL */, 2 /* ILL_ILLOPN */, pc, pc);
}

uint32_t rt_dcti(CPU *C, uint32_t pc)
{
    C->pc = pc;
    rt_fatal(C, "unsupported DCTI couple at %08x", pc);
    return 0;
}

/* Run guest code starting at pc until control reaches stop. */
void rt_run_until(CPU *C, uint32_t pc0, uint32_t stop)
{
    int saved = C->depth;
    sigjmp_buf jb;
    volatile uint32_t vpc = pc0;
    int lvl = rt_push_jb(&jb);
    if (sigsetjmp(jb, 1)) {
        rt_set_jb_level(lvl + 1);
        vpc = rt_jb_target();
        if (rt_trace & TR_SIGNALS) rt_log("fault redirect: dispatcher level %d continues at %08x", lvl, vpc);
    }
    uint32_t pc = vpc;
    while (pc != stop) {
        if (pc >= SYNC_DONE) {
            if (pc == SYNC_DONE) { pc = rt_sync_target; continue; }
            if (pc == SIG_RET_SENTINEL) { pc = rt_sigreturn_sentinel(C); continue; }
        }
        gfn f = rt_lookup(pc);
        if (!f) {
            rt_thunk_fn th = rt_import_at(pc);
            if (th) { pc = th(C); continue; }
            C->pc = pc;
            rt_fatal(C, "dispatch to untranslated guest address %08x", pc);
        }
        C->depth = saved;
        pc = f(C, pc);
    }
    C->depth = saved;
    rt_set_jb_level(lvl);
}

static uint32_t sentinel_next = SENTINEL_BASE;

/* Call a guest function from host code with up to 6 args, return o0. */
uint32_t rt_call_guest(CPU *C, uint32_t fn, int nargs, ...)
{
    va_list ap;
    uint32_t sent = sentinel_next;
    sentinel_next += 8;
    if (sentinel_next >= 0xfffffff0u) sentinel_next = SENTINEL_BASE;
    va_start(ap, nargs);
    for (int i = 0; i < nargs && i < 6; i++) C->w[i] = va_arg(ap, uint32_t);
    va_end(ap);
    uint32_t saved_o7 = C->w[7];
    C->w[7] = sent - 8;
    rt_run_until(C, fn, sent);
    C->w[7] = saved_o7;
    return C->w[0];
}

/* ------------------------------------------------------------------ windows */
static inline void spill(uint32_t *b)
{
    uint32_t sp = b[6];
    for (int i = 0; i < 16; i++) ST32(sp + 4 * i, b[8 + i]);
}

void rt_flush_windows(CPU *C)
{
    if (rt_trace & TR_WINDOWS) {
        char buf[512]; int n = 0;
        for (uint32_t *b = C->w + 16; b <= C->wtop && n < 480; b += 16) n += snprintf(buf + n, sizeof buf - n, " %08x", b[6]);
        rt_log("flush at pc %08x (o7 %08x sp %08x fp %08x): w=%ld wtop=%ld spill sp:%s", C->pc, C->w[7], C->w[6], C->w[22], (long)(C->w - C->rbase), (long)(C->wtop - C->rbase), n ? buf : " (none)");
    }
    /* ST_FLUSH_WINDOWS: on SPARC V8 the trap itself rotates CWP, so the user's *current*
     * window is flushed as well (PCR's XR_longjmp relies on this when entered through a
     * `call XR_longjmp; restore` tail call). */
    uint32_t csp = C->w[6];
    if (!(csp & 7) && rt_is_mapped(csp, 64)) spill(C->w);
    for (uint32_t *b = C->w + 16; b <= C->wtop; b += 16) spill(b);
    C->wtop = C->w;
}

uint32_t *rt_save_slow(CPU *C, uint32_t *w)
{
    C->w = w;
    rt_flush_windows(C);
    uint32_t *nw = C->rend - 24 - 16;
    memmove(nw, w, 24 * 4);
    C->wtop = nw;
    return nw;
}

uint32_t *rt_fill(CPU *C, uint32_t *w)
{
    if (w + 24 > C->rend) {
        uint32_t *old = w - 16;
        uint32_t *nw = C->rbase + ((C->rend - C->rbase) / 32) * 16;
        memmove(nw, old, 24 * 4);
        w = nw + 16;
    }
    uint32_t sp = w[6];
    for (int i = 0; i < 16; i++) w[8 + i] = LD32(sp + 4 * i);
    if (rt_trace & TR_WINDOWS) rt_log("fill at pc %08x from sp %08x: fp=%08x i7=%08x", C->pc, sp, w[22], w[23]);
    C->wtop = w;
    return w;
}

/* ------------------------------------------------------------------ ALU helpers */
uint32_t rt_addx(CPU *C, uint32_t a, uint32_t b, uint32_t pc) { return a + b + CARRY(C); }
uint32_t rt_subx(CPU *C, uint32_t a, uint32_t b, uint32_t pc) { return a - b - CARRY(C); }
uint32_t rt_addxcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    uint32_t c = CARRY(C), r = a + b + c;
    uint32_t v = ((a & b & ~r) | (~a & ~b & r)) >> 31;
    uint32_t cy = ((a & b) | ((a | b) & ~r)) >> 31;
    icc_set(C, ((r >> 31) << 3) | ((r == 0) << 2) | (v << 1) | cy);
    return r;
}
uint32_t rt_subxcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    uint32_t c = CARRY(C), r = a - b - c;
    uint32_t v = ((a & ~b & ~r) | (~a & b & r)) >> 31;
    uint32_t cy = ((~a & b) | ((~a | b) & r)) >> 31;
    icc_set(C, ((r >> 31) << 3) | ((r == 0) << 2) | (v << 1) | cy);
    return r;
}
uint32_t rt_umul(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    uint64_t p = (uint64_t)a * b; C->y = (uint32_t)(p >> 32); return (uint32_t)p;
}
uint32_t rt_smul(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    int64_t p = (int64_t)(int32_t)a * (int32_t)b; C->y = (uint32_t)((uint64_t)p >> 32); return (uint32_t)p;
}
uint32_t rt_umulcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    uint32_t r = rt_umul(C, a, b, pc); C->cc_op = CC_LOGIC; C->cc_r = r; return r;
}
uint32_t rt_smulcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    uint32_t r = rt_smul(C, a, b, pc); C->cc_op = CC_LOGIC; C->cc_r = r; return r;
}
static uint32_t divzero(CPU *C, uint32_t pc)
{
    C->pc = pc;
    rt_raise_sync(C, 8 /* SIGFPE */, 1 /* FPE_INTDIV */, pc, pc);
    return 0;
}
uint32_t rt_udiv(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    if (!b) return divzero(C, pc);
    uint64_t d = ((uint64_t)C->y << 32 | a) / b;
    return d > 0xffffffffu ? 0xffffffffu : (uint32_t)d;
}
uint32_t rt_sdiv(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    if (!b) return divzero(C, pc);
    int64_t n = (int64_t)((uint64_t)C->y << 32 | a), d = n / (int32_t)b;
    if (d > 0x7fffffffLL) return 0x7fffffffu;
    if (d < -0x80000000LL) return 0x80000000u;
    return (uint32_t)d;
}
uint32_t rt_udivcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    if (!b) return divzero(C, pc);
    uint64_t d = ((uint64_t)C->y << 32 | a) / b;
    uint32_t v = d > 0xffffffffu, r = v ? 0xffffffffu : (uint32_t)d;
    icc_set(C, ((r >> 31) << 3) | ((r == 0) << 2) | (v << 1));
    return r;
}
uint32_t rt_sdivcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    if (!b) return divzero(C, pc);
    int64_t n = (int64_t)((uint64_t)C->y << 32 | a), d = n / (int32_t)b;
    uint32_t v = 0, r;
    if (d > 0x7fffffffLL) { r = 0x7fffffffu; v = 1; }
    else if (d < -0x80000000LL) { r = 0x80000000u; v = 1; }
    else r = (uint32_t)d;
    icc_set(C, ((r >> 31) << 3) | ((r == 0) << 2) | (v << 1));
    return r;
}
uint32_t rt_mulscc(CPU *C, uint32_t a, uint32_t b, uint32_t pc)
{
    uint32_t f = icc_flags(C);
    uint32_t nv = ((f >> 3) ^ (f >> 1)) & 1;
    uint32_t op1 = (nv << 31) | (a >> 1);
    uint32_t op2 = (C->y & 1) ? b : 0;
    uint32_t r = op1 + op2;
    uint32_t v = ((op1 & op2 & ~r) | (~op1 & ~op2 & r)) >> 31;
    uint32_t cy = ((op1 & op2) | ((op1 | op2) & ~r)) >> 31;
    C->y = (C->y >> 1) | (a << 31);
    icc_set(C, ((r >> 31) << 3) | ((r == 0) << 2) | (v << 1) | cy);
    return r;
}
static uint32_t tagged(CPU *C, uint32_t a, uint32_t b, int sub, int trap, uint32_t pc)
{
    uint32_t r = sub ? a - b : a + b;
    uint32_t v = sub ? ((a & ~b & ~r) | (~a & b & r)) >> 31 : ((a & b & ~r) | (~a & ~b & r)) >> 31;
    uint32_t cy = sub ? a < b : r < a;
    if ((a | b) & 3) v = 1;
    if (trap && v) { C->pc = pc; rt_raise_sync(C, 4, 3, pc, pc); return a; }
    icc_set(C, ((r >> 31) << 3) | ((r == 0) << 2) | (v << 1) | cy);
    return r;
}
uint32_t rt_taddcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc) { return tagged(C, a, b, 0, 0, pc); }
uint32_t rt_tsubcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc) { return tagged(C, a, b, 1, 0, pc); }
uint32_t rt_taddcctv(CPU *C, uint32_t a, uint32_t b, uint32_t pc) { return tagged(C, a, b, 0, 1, pc); }
uint32_t rt_tsubcctv(CPU *C, uint32_t a, uint32_t b, uint32_t pc) { return tagged(C, a, b, 1, 1, pc); }

/* ------------------------------------------------------------------ FPU */
#if QUAD_NATIVE
QUAD sqrtq_(QUAD q) { return (QUAD)sqrtl((long double)q); }
#else
QUAD sqrtq_(QUAD q) { return sqrt(q); }
#endif

void rt_fcmp(CPU *C, double a, double b, int sig)
{
    uint32_t fcc = (a != a || b != b) ? 3 : a < b ? 1 : a > b ? 2 : 0;
    C->fsr = (C->fsr & ~(3u << 10)) | (fcc << 10);
}

void rt_set_fsr(CPU *C, uint32_t v)
{
    static const int modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    C->fsr = v;
    fesetround(modes[v >> 30]);
}

/* ------------------------------------------------------------------ traps */
uint32_t rt_trap(CPU *C, uint32_t tn, uint32_t pc)
{
    C->pc = pc;
    switch (tn) {
    case 8:   /* ST_SYSCALL */
        return sol_syscall(C, pc);
    case 3:   /* ST_FLUSH_WINDOWS */
        rt_flush_windows(C);
        return pc + 4;
    case 2:   /* ST_DIV0 */
        return rt_raise_sync(C, 8, 1, pc, pc);
    case 0x20: /* ST_GETCC: icc -> %g1 (as in PSR bits 23:20 >> 20) */
        C->g[1] = icc_flags(C);
        return pc + 4;
    case 0x21: /* ST_SETCC */
        icc_set(C, C->g[1]);
        return pc + 4;
    case 0x27: { /* ST_GETHRESTIME: %o0 secs, %o1 nsecs */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        C->w[0] = (uint32_t)ts.tv_sec;
        C->w[1] = (uint32_t)ts.tv_nsec;
        return pc + 4;
    }
    case 0x24: case 0x25: { /* gethrtime / gethrvtime: %o0:%o1 = ns */
        struct timespec ts;
        clock_gettime(tn == 0x24 ? CLOCK_MONOTONIC : CLOCK_PROCESS_CPUTIME_ID, &ts);
        uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
        C->w[0] = (uint32_t)(ns >> 32);
        C->w[1] = (uint32_t)ns;
        return pc + 4;
    }
    case 7:   /* ST_INT_OVERFLOW (tvc) */
        return rt_raise_sync(C, 8, 2 /* FPE_INTOVF */, pc, pc);
    default:
        rt_fatal(C, "unhandled software trap %#x at %08x", tn, pc);
    }
    return pc + 4;
}

/* ------------------------------------------------------------------ startup */
static uint32_t push_str(uint32_t *sp, const char *s)
{
    size_t n = strlen(s) + 1;
    *sp -= n;
    memcpy(G2H(*sp), s, n);
    return *sp;
}

#define WINDOW_WORDS (16 * 8192 + 64)
static uint32_t window_file[WINDOW_WORDS];

void rt_init_cpu(CPU *C)
{
    memset(C, 0, sizeof *C);
    C->rbase = window_file;
    C->rend = window_file + WINDOW_WORDS;
    C->w = C->rend - 24 - 16 * 4;
    C->wtop = C->w;
}

static void parse_trace(void)
{
    const char *t = getenv("GVX_TRACE");
    if (!t) return;
    char tb[256];
    snprintf(tb, sizeof tb, ",%s,", t);
    if (strstr(tb, ",calls,")) rt_trace |= TR_CALLS;
    if (strstr(tb, ",syscalls,")) rt_trace |= TR_SYSCALLS;
    if (strstr(t, "signals")) rt_trace |= TR_SIGNALS;
    if (strstr(t, "mmap")) rt_trace |= TR_MMAP;
    if (strstr(t, "thunks")) rt_trace |= TR_THUNKS;
    if (strstr(t, "files")) rt_trace |= TR_FILES;
    if (strstr(t, "windows")) rt_trace |= TR_WINDOWS;
    if (strstr(t, "all")) rt_trace = ~0u;
}

static int g_argc;
static char **g_argv, **g_envp;

static void *guest_main(void *unused);
/* call fn() on the stack whose top is `top` (16-byte aligned), and come back */
static __attribute__((noinline)) void run_on_stack(void *top, void (*fn)(void))
{
    top = (void *)((uintptr_t)top & ~(uintptr_t)15);
#if defined(__x86_64__)
    __asm__ volatile(
        "mov %%rsp, %%rbx\n\t"
        "mov %0, %%rsp\n\t"
        "call *%1\n\t"
        "mov %%rbx, %%rsp\n\t"
        : : "r"(top), "r"(fn)
        : "rbx", "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
          "xmm12", "xmm13", "xmm14", "xmm15");
#elif defined(__aarch64__)
    __asm__ volatile(
        "mov x19, sp\n\t"
        "mov sp, %0\n\t"
        "blr %1\n\t"
        "mov sp, x19\n\t"
        : : "r"(top), "r"(fn)
        : "x19", "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
          "x15", "x16", "x17",
#if !defined(__APPLE__)
          "x18",          /* the platform register on Apple systems: never touched */
#endif
          "x30", "memory", "cc",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
#else
#error "run_on_stack: unsupported host architecture"
#endif
}

__attribute__((weak)) int rt_has_native_main = 0;
__attribute__((weak)) void rt_native_main(CPU *C, int argc, char **argv) { (void)C; (void)argc; (void)argv; }

static void guest_main_uc(void) { guest_main(NULL); }

static void *guest_main(void *unused)
{
    CPU *C = &rt_cpu;
    rt_init_cpu(C);
    /* stack: top at 0xF0000000 like Solaris 2.6 sun4u (USRSTACK), 64 MB reserved */
    uint32_t stop = 0xf0000000u, ssize = 64u << 20;
    if (rt_map_fixed(stop - ssize, ssize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        rt_fatal(NULL, "cannot map stack");
    uint32_t sp = stop - 16;
    int envc = 0;
    while (g_envp[envc]) envc++;
    uint32_t *ga = calloc(g_argc + 1, 4), *ge = calloc(envc + 1, 4);
    uint32_t platform = push_str(&sp, "SUNW,Ultra-1");
    uint32_t execname = push_str(&sp, rt_guest_execname ? rt_guest_execname : g_argv[0]);
    for (int i = envc - 1; i >= 0; i--) ge[i] = push_str(&sp, g_envp[i]);
    for (int i = g_argc - 1; i >= 0; i--) ga[i] = push_str(&sp, g_argv[i]);
    sp &= ~7u;
    /* auxv (type,value) pairs */
    uint32_t aux[] = {6 /*AT_PAGESZ*/, 8192, 9 /*AT_ENTRY*/, rt_entry_pc, 2008 /*AT_SUN_PLATFORM*/, platform,
                      2014 /*AT_SUN_EXECNAME*/, execname, 0, 0};
    int nwords = 1 + g_argc + 1 + envc + 1 + (int)(sizeof aux / 4);
    sp -= nwords * 4;
    sp &= ~7u;
    uint32_t p = sp;
    ST32(p, g_argc); p += 4;
    for (int i = 0; i < g_argc; i++, p += 4) ST32(p, ga[i]);
    ST32(p, 0); p += 4;
    for (int i = 0; i < envc; i++, p += 4) ST32(p, ge[i]);
    ST32(p, 0); p += 4;
    for (unsigned i = 0; i < sizeof aux / 4; i++, p += 4) ST32(p, aux[i]);
    sp -= 64;            /* register window save area; argc at %sp+64 */
    C->w[6] = sp;        /* %sp */
    C->w[16 + 6] = 0;    /* %fp */
    C->g[1] = 0;         /* no rtld cleanup function */
    rt_signals_init(C);
    rt_imports_init(C);
    if (rt_trace) rt_log("starting guest at %08x, sp=%08x, %u translated entries", rt_entry_pc, sp, rt_ntab);
    rt_precall(C);
    if (rt_has_native_main) { rt_native_main(C, g_argc, g_argv); return NULL; }
    rt_run_until(C, rt_entry_pc, 0xffffffffu);
    return NULL;
}

int main(int argc, char **argv, char **envp)
{
    /* the runtime's own descriptors live at >= RT_RESERVED_FD: open them under the hard
       limit, then give the guest a Solaris-like soft limit (see rt_apply_nofile) */
    struct rlimit nrl;
    if (getrlimit(RLIMIT_NOFILE, &nrl) == 0 && nrl.rlim_cur >= 64 && nrl.rlim_cur <= SOL_NOFILE_MAX)
        rt_nofile_cur = nrl.rlim_cur;   /* inherited across exec, as on Solaris */
    if (getrlimit(RLIMIT_NOFILE, &nrl) == 0 && nrl.rlim_cur < nrl.rlim_max) {
        nrl.rlim_cur = nrl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &nrl);
    }
    const char *lf = getenv("GVX_LOG");
    if (lf) {
        /* keep the runtime's log on a descriptor the guest cannot see or close */
        int fd = open(lf, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0) fchmod(fd, 0666);   /* shared by root and xwssysu processes */
        if (fd >= 0) {
            int hi = fcntl(fd, F_DUPFD_CLOEXEC, RT_RESERVED_FD);
            close(fd);
            if (hi >= 0) rt_logf = fdopen(hi, "a");
        }
    }
    const char *pn = strrchr(argv[0], '/');
    rt_progname = pn ? pn + 1 : argv[0];
    parse_trace();
    reserve_space();
    load_image();
    g_argc = argc; g_argv = argv; g_envp = envp;
    rt_host_init(argc, argv);
    rt_apply_nofile();
    /* Run the guest on a large native stack (translated calls nest deeply) in the main
     * thread itself: a single host thread keeps Unix signal and fork() semantics exact. */
    size_t ssz = (size_t)1 << 30;
    void *stk = mmap(NULL, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (stk == MAP_FAILED) { perror("guest stack"); return 127; }
#if !defined(RT_UCONTEXT_STACK)
    /* switch stacks directly (the ucontext routines are deprecated on macOS) */
    run_on_stack((char *)stk + ssz - 64, guest_main_uc);
#else
    static ucontext_t host_uc, guest_uc;
    getcontext(&guest_uc);
    guest_uc.uc_stack.ss_sp = stk;
    guest_uc.uc_stack.ss_size = ssz;
    guest_uc.uc_link = &host_uc;
    makecontext(&guest_uc, (void (*)(void))guest_main_uc, 0);
    swapcontext(&host_uc, &guest_uc);
#endif
    return 0;
}
