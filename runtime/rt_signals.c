#include "host.h"
#include <execinfo.h>
/*
 * rt_signals.c - Solaris signal semantics for translated guests.
 *
 * Asynchronous host signals are recorded and delivered to the guest at safe points
 * (translated POLL sites at function entries and loop heads, and right after any
 * trap).  Delivery builds the frame the Solaris 2.6 kernel builds (register windows
 * flushed, siginfo_t + ucontext_t on the guest stack) and runs the guest handler; the
 * guest returns with setcontext(2), which we turn into "continue at uc PC".
 *
 * Synchronous faults raised by guest memory accesses (SIGSEGV/SIGBUS) are delivered on
 * the host signal stack.  If the guest handler fixes the cause and resumes at the
 * faulting block, the host access is retried; if it redirects control elsewhere
 * (Cedar address faults → exceptions), we siglongjmp to the innermost dispatcher.
 */
#include "rt.h"
#include <signal.h>
#include <poll.h>
#include <sys/select.h>
#include <fcntl.h>
#include <time.h>
#include <sys/resource.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>

#define NSOLSIG 46
static int nbrk;   /* CEDAR_BREAK breakpoints (see below) */
static int nwatch; /* CEDAR_WATCH watchpoints */
/* Solaris -> Linux signal numbers */
static const int s2l[NSOLSIG] = {
    0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, 0 /*EMT*/, SIGFPE, SIGKILL, SIGBUS, SIGSEGV,
    SIGSYS, SIGPIPE, SIGALRM, SIGTERM, SIGUSR1, SIGUSR2, SIGCHLD, SIGPWR, SIGWINCH, SIGURG, SIGIO,
    SIGSTOP, SIGTSTP, SIGCONT, SIGTTIN, SIGTTOU, SIGVTALRM, SIGPROF, SIGXCPU, SIGXFSZ,
    0 /*WAITING*/, 0 /*LWP*/, 0 /*FREEZE*/, 0 /*THAW*/, 0 /*CANCEL*/, 0 /*LOST*/,
    0, 0, 0, 0, 0, 0, 0, 0};

int sol2linux_sig(int s) { return (s > 0 && s < NSOLSIG) ? s2l[s] : 0; }
int linux2sol_sig(int l)
{
    if (l <= 0) return 0;
    for (int s = 1; s < NSOLSIG; s++) if (s2l[s] == l) return s;
    return 0;
}

struct gaction { uint32_t flags, handler, mask[4]; };
static struct gaction acts[NSOLSIG];
static uint32_t gmask[4];               /* guest blocked set */
/* The host signal handler returns before the emulated guest handler has finished
   running (PCR may even switch threads inside it).  Re-entering the asynchronous
   handler path re-enters PCR's scheduler while that first frame is live, so defer
   asynchronous signals until the emulated handler completes. */
static uint32_t handling[2];
static volatile uint32_t pending[2];    /* guest signals pending (bit s-1) */
static siginfo_t pinfo[NSOLSIG];
static uint32_t altstack_sp, altstack_size, altstack_flags;   /* guest sigaltstack */
static int on_altstack;
static int split_depth;   /* > 0 while neighbours' faults are being delivered (rt_resolve_split) */

#define SOL_SA_ONSTACK 1
#define SOL_SA_RESETHAND 2
#define SOL_SA_RESTART 4
#define SOL_SA_SIGINFO 8
#define SOL_SA_NODEFER 0x10
/* armed ucontexts: a setcontext() on one of these ends a delivery */
#define MAXARM 256
static uint32_t armed[MAXARM];
static int narmed;
static int narmed_now(void) { return narmed; }
uint32_t rt_sync_target;
static void arm(uint32_t uc) { if (narmed < MAXARM) armed[narmed++] = uc; else rt_fatal(&rt_cpu, "too many nested signal deliveries"); }
static int disarm(uint32_t uc)
{
    for (int i = narmed - 1; i >= 0; i--)
        if (armed[i] == uc) { armed[i] = armed[--narmed]; return 1; }
    return 0;
}

uint32_t rt_sig_mask_get(int w) { return gmask[w]; }
void rt_sig_mask_set(const uint32_t m[4])
{
    memcpy(gmask, m, sizeof gmask);
    gmask[0] &= ~((1u << (9 - 1)) | (1u << (23 - 1)));   /* KILL, STOP unblockable */
    if (pending[0] & ~gmask[0] || pending[1] & ~gmask[1]) rt_cpu.sigpending = 1;
}

static int blocked(int s) { return (gmask[(s - 1) / 32] >> ((s - 1) % 32)) & 1; }

/* Signals reach the guest at the next safe point, not inside a blocking host call: a
   signal that arrives just before the runtime blocks (in poll, select, sigsuspend, pause)
   would only be noticed after something else woke it.  Solaris runs the handler at once,
   so PCR relies on it (its virtual processor sleeps in sigsuspend until an I/O slave
   signals it).  Hence: sigsuspend/pause check and sleep with host signals blocked, and the
   handler writes a byte to a per-process "wake pipe" that every blocking poll/select also
   waits on (see rt_sig_wake_fd). */
static int wakefd[2] = {-1, -1};
static void wake_init(void)
{
    if (wakefd[0] >= 0) { close(wakefd[0]); close(wakefd[1]); wakefd[0] = wakefd[1] = -1; }
    const char *e = getenv("CEDAR_WAKE_PIPE");   /* CEDAR_WAKE_PIPE=0: none (for comparison) */
    if (e && *e == '0') return;
    int p[2];
    if (pipe(p) < 0) return;
    /* among the runtime's own descriptors, which the guest cannot see (above its soft
       limit, raised meanwhile): never on a number the guest may use itself */
    struct rlimit rl, rl0;
    getrlimit(RLIMIT_NOFILE, &rl0);
    rl = rl0; rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
    int h[2];
    for (int i = 0; i < 2; i++) h[i] = fcntl(p[i], F_DUPFD_CLOEXEC, RT_RESERVED_FD + 90 + i);
    setrlimit(RLIMIT_NOFILE, &rl0);
    close(p[0]); close(p[1]);
    if (h[0] < 0 || h[1] < 0) {
        if (h[0] >= 0) close(h[0]);
        if (h[1] >= 0) close(h[1]);
        rt_log("signal wake pipe: %s (blocking waits may miss a signal)", strerror(errno));
        return;
    }
    for (int i = 0; i < 2; i++) {
        fcntl(h[i], F_SETFL, fcntl(h[i], F_GETFL) | O_NONBLOCK);
        wakefd[i] = h[i];
    }
    rt_sig_wake_prime();
}
/* macOS: poll() registers a kevent for each descriptor, and the kernel refuses to grow the
   process's per-descriptor knote table for a descriptor at or above the soft
   RLIMIT_NOFILE (kq_add_knote: EINVAL, which poll reports as POLLNVAL).  The wake pipe is
   above the guest's soft limit on purpose, so poll it once under the hard limit: the table
   then covers it, and it is never shrunk.  A forked child starts with an empty table
   (wake_init runs again there).  Returns 0 if poll accepts the pipe. */
int rt_sig_wake_prime(void)
{
    if (wakefd[0] < 0) return -1;
    struct rlimit rl, rl0;
    if (getrlimit(RLIMIT_NOFILE, &rl0) < 0) return -1;
    rl = rl0; rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
    struct pollfd pf = {wakefd[0], POLLIN, 0};
    int r = poll(&pf, 1, 0);
    setrlimit(RLIMIT_NOFILE, &rl0);
    return r >= 0 && !(pf.revents & POLLNVAL) ? 0 : -1;
}
static volatile int wake_lastsig;   /* the last signal that wrote the pipe (diagnostics) */
/* stop using the pipe in this process (it misbehaves here: see the log) */
void rt_sig_wake_disable(const char *why)
{
    if (wakefd[0] < 0) return;
    rt_log("signal wake pipe disabled in this process: %s (last signal %d)", why, wake_lastsig);
    close(wakefd[0]); close(wakefd[1]);
    wakefd[0] = wakefd[1] = -1;
}
/* a wake-up ended a blocking poll/select: one too many per second means something floods
   the process with signals, and the waits would turn into a busy loop */
void rt_sig_wake_hit(void)
{
    static struct timespec t0;
    static int n;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (t.tv_sec != t0.tv_sec) { t0 = t; n = 0; }
    if (++n > 500) rt_sig_wake_disable("more than 500 wake-ups in a second");
}
/* the read end, for a blocking poll/select to wait on too (-1: none); drains it first */
int rt_sig_wake_fd(void)
{
    if (wakefd[0] < 0 || fcntl(wakefd[0], F_GETFD) < 0) return -1;
    char b[64];
    while (read(wakefd[0], b, sizeof b) > 0) {}
    return wakefd[0];
}
/* a signal the guest does not block is waiting for delivery */
int rt_sig_unmasked_pending(void) { return (pending[0] & ~gmask[0]) || (pending[1] & ~gmask[1]); }
/* sleep until such a signal arrives (it may already have) */
static void wait_unmasked(void)
{
    sigset_t all, prev;
    sigfillset(&all);
    sigdelset(&all, SIGSEGV); sigdelset(&all, SIGBUS); sigdelset(&all, SIGILL); sigdelset(&all, SIGFPE);
    sigprocmask(SIG_BLOCK, &all, &prev);
    while (!rt_sig_unmasked_pending()) sigsuspend(&prev);
    sigprocmask(SIG_SETMASK, &prev, NULL);
}
void rt_sig_pause(void) { wait_unmasked(); }
/* select() that a signal the guest does not block also ends, with EINTR, even one that
   came just before: the check and the wait are atomic (host signals blocked in between,
   pselect lets them in again).  No descriptor is needed, unlike for poll. */
int rt_sig_select(int n, fd_set *r, fd_set *w, fd_set *x, struct timeval *tv)
{
    sigset_t all, prev;
    struct timespec ts, *tp = NULL;
    if (tv) { ts.tv_sec = tv->tv_sec; ts.tv_nsec = tv->tv_usec * 1000; tp = &ts; }
    sigfillset(&all);
    sigdelset(&all, SIGSEGV); sigdelset(&all, SIGBUS); sigdelset(&all, SIGILL); sigdelset(&all, SIGFPE);
    sigprocmask(SIG_BLOCK, &all, &prev);
    int res, e;
    fd_set r0, w0, x0;
    if (r) r0 = *r;
    if (w) w0 = *w;
    if (x) x0 = *x;
    struct timespec end = {0, 0}, now;
    if (tp) {
        clock_gettime(CLOCK_MONOTONIC, &end);
        end.tv_sec += ts.tv_sec; end.tv_nsec += ts.tv_nsec;
        if (end.tv_nsec >= 1000000000L) { end.tv_sec++; end.tv_nsec -= 1000000000L; }
    }
    for (;;) {
        if (rt_sig_unmasked_pending()) { res = -1; e = EINTR; break; }
        res = pselect(n, r, w, x, tp, &prev); e = errno;
        if (res >= 0 || e != EINTR) break;
        /* a signal the guest blocks: it stays pending, the wait goes on */
        if (r) *r = r0;
        if (w) *w = w0;
        if (x) *x = x0;
        if (tp) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            ts.tv_sec = end.tv_sec - now.tv_sec; ts.tv_nsec = end.tv_nsec - now.tv_nsec;
            if (ts.tv_nsec < 0) { ts.tv_sec--; ts.tv_nsec += 1000000000L; }
            if (ts.tv_sec < 0) { ts.tv_sec = 0; ts.tv_nsec = 0; }
        }
    }
    sigprocmask(SIG_SETMASK, &prev, NULL);
    errno = e;
    return res;
}

/* ------------------------------------------------------------------ host side */
static void host_handler(int hs, siginfo_t *si, void *uc);

static void install_host(int s)
{
    int l = sol2linux_sig(s);
    if (!l || l == SIGKILL || l == SIGSTOP) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    if (acts[s].handler == 0) sa.sa_handler = SIG_DFL;
    else if (acts[s].handler == 1) sa.sa_handler = SIG_IGN;
    else {
        sa.sa_sigaction = host_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | ((acts[s].flags & SOL_SA_RESTART) ? SA_RESTART : 0);
        /* a fault inside a handler (or while the runtime writes a signal frame) must reach
           us again: the guest's mask is the runtime's business */
        if (l == SIGSEGV || l == SIGBUS) sa.sa_flags |= SA_NODEFER;
    }
    /* SEGV/BUS always go through us so faults are diagnosed */
    if ((l == SIGSEGV || l == SIGBUS || l == SIGILL || l == SIGFPE) && acts[s].handler <= 1) {
        sa.sa_sigaction = host_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    }
    sigemptyset(&sa.sa_mask);
    sigaction(l, &sa, NULL);
}

/* jump buffers of nested dispatchers for fault redirection */
#define MAXJB 64
static sigjmp_buf *jbstack[MAXJB];
static int jbtop;
static uint32_t jb_target;
int rt_push_jb(sigjmp_buf *jb) { int l = jbtop; if (jbtop < MAXJB) jbstack[jbtop++] = jb; return l; }
void rt_set_jb_level(int l) { jbtop = l; }
uint32_t rt_jb_target(void) { return jb_target; }

static uint32_t deliver(CPU *C, int s, siginfo_t *si, uint32_t resume_pc, uint32_t fault_addr, int sync);

/* recent signal activity, dumped when a guest fault hits a wild address (cheap enough to
   keep on in every run; the full TR_SIGNALS trace is too slow for PCR's fault traffic) */
#define SIGRING 64
static struct sigev { char kind; uint8_t sig; uint32_t pc, o0, o7, sp; int depth, armed; void *nfp; } sigring[SIGRING];
static CPU *sigring_cpu = &rt_cpu;
static int narmed_now(void);
static unsigned sigring_n;
static void sigrec(char kind, int s, uint32_t pc, uint32_t o0, uint32_t o7, uint32_t sp)
{
    struct sigev *e = &sigring[sigring_n++ % SIGRING];
    e->kind = kind; e->sig = s; e->pc = pc; e->o0 = o0; e->o7 = o7; e->sp = sp;
    e->depth = sigring_cpu ? sigring_cpu->depth : -1; e->armed = narmed_now(); e->nfp = __builtin_frame_address(0);
}
static void sigring_dump(const char *why)
{
    rt_log("recent signal activity (%s), oldest first:", why);
    unsigned n = sigring_n < SIGRING ? sigring_n : SIGRING;
    for (unsigned i = sigring_n - n; i != sigring_n; i++) {
        struct sigev *e = &sigring[i % SIGRING];
        rt_log("  %s sig %2d pc %08x o0 %08x o7 %08x sp %08x  depth %d armed %d nstack %p",
               e->kind == 'D' ? "deliver   " : e->kind == 'R' ? "returned  " : "setcontext", e->sig, e->pc, e->o0, e->o7, e->sp,
               e->depth, e->armed, e->nfp);
    }
    /* the native frames (translated functions) leading to the fault: resolve the
       "(+offset)" entries with nm/addr2line against the executable */
    void *bt[48];
    int nb = backtrace(bt, 48);
    char **sy = backtrace_symbols(bt, nb);
    for (int i = 0; sy && i < nb; i++) rt_log("  native #%d %s", i, sy[i]);
    free(sy);
}

static void host_handler(int hs, siginfo_t *si, void *ucv)
{
    int s = linux2sol_sig(hs);
    CPU *C = &rt_cpu;
    int saved_errno = errno;
#if HOST_MACOS
    /* macOS raises SIGBUS for an access a page's protection forbids; Solaris (and Linux)
       raise SIGSEGV/SEGV_ACCERR, which is what the guest's write barrier handles */
    if (hs == SIGBUS && si->si_code > 0) s = 11;
#endif
    if ((hs == SIGSEGV || hs == SIGBUS) && si->si_code > 0 && si->si_code < 0x10000) {
        uint64_t a = (uint64_t)si->si_addr;
        if (a >= GUEST_BASE && a < GUEST_BASE + (1ull << 32)) {
            uint32_t ga = (uint32_t)(a - GUEST_BASE);
            if (rt_trace & TR_SIGNALS) rt_log("guest fault sig %d addr %08x near pc %08x", s, ga, C->pc);
            if (ga < 0x1000 || ga >= 0xfffff000u) {
                rt_log("guest fault at wild address %08x near pc %08x (o0 %08x o7 %08x sp %08x)", ga, C->pc, C->w[0], C->w[7], C->w[6]);
                sigring_dump("wild fault");
            }
            uint32_t fpc = C->pc;
            uint32_t *w0 = C->w;
            uint32_t r = fpc;
            /* host pages larger than the guest's: a write the guest allows, held up by a
               read-only neighbour in the same host page (see rt_split_fault) */
            uint32_t nb[8];
            int nn = s == 11 ? rt_split_fault(ga, nb, 8) : 0;
            if (nn) {
                if (rt_trace & TR_SIGNALS) rt_log("split fault at %08x: %d read-only neighbour(s)", ga, nn > 0 ? nn : 0);
                if (nn > 0) {
                    rt_force_writable(ga);
                    if (!split_depth) {
                        split_depth++;
                        for (int i = 0; i < nn && r == fpc; i++)
                            if (acts[s].handler > 1) r = deliver(C, s, si, fpc, nb[i], 1);
                        split_depth--;
                        if (r == fpc) rt_split_done(ga);
                    }
                }
            } else {
                if (acts[s].handler <= 1)
                    rt_fatal(C, "unhandled guest %s at address %08x (pc near %08x)", s == 11 ? "SIGSEGV" : "SIGBUS", ga, C->pc);
                r = deliver(C, s, si, fpc, ga, 1);
            }
            if (r == fpc) {   /* retry the host access */
                /* The translated code resumes with its own window pointer (w0), but a
                   handler that resumed through setcontext() rebuilt the context in the
                   window it called from (deeper).  Move that window back to w0: otherwise
                   w0's outs keep the handler's arguments, overlaid with the context's ins
                   (%sp becomes %fp, and the next save tramples the caller's frame). */
                if (C->w != w0) {
                    memmove(w0, C->w, 24 * sizeof *w0);
                    C->w = w0;
                    C->wtop = w0;
                }
                C->pc = fpc; errno = saved_errno; return;
            }
            jb_target = r;
            if (jbtop) siglongjmp(*jbstack[jbtop - 1], 1);
            rt_fatal(C, "fault redirect without dispatcher");
        }
        rt_fatal(C, "host fault at %p (signal %d) – translator/runtime bug", si->si_addr, hs);
    }
    if (hs == SIGILL || hs == SIGFPE)
        rt_fatal(C, "host signal %d inside runtime", hs);
    if (!s) return;
    pinfo[s] = *si;
    __atomic_or_fetch(&pending[(s - 1) / 32], 1u << ((s - 1) % 32), __ATOMIC_SEQ_CST);
    if (!blocked(s)) {
        C->sigpending = 1;
        if (wakefd[1] >= 0) { char c = 0; wake_lastsig = s; if (write(wakefd[1], &c, 1) < 0) {} }
    }
    errno = saved_errno;
}

void rt_sig_after_fork(void) { pending[0] = pending[1] = 0; rt_cpu.sigpending = (nbrk || nwatch) ? 1 : 0; wake_init(); }

/* ------------------------------------------------------------------ guest frame */
/* ucontext offsets (Solaris 2.6, 32-bit SPARC) */
#define UC_FLAGS 0x00
#define UC_LINK 0x04
#define UC_SIGMASK 0x08
#define UC_STACK 0x18
#define UC_GREGS 0x28
#define UC_GWINS 0x74
#define UC_FPREGS 0x78
#define UC_FSR 0xfc
#define UC_FPQCNT 0x100
#define UC_FPEN 0x102
#define UC_SIZE 0x1d0
#define SI_SIZE 128
enum { REG_PSR, REG_PC, REG_nPC, REG_Y, REG_G1 };
#define UCF_SIGMASK 1
#define UCF_STACK 2
#define UCF_CPU 4
#define UCF_FPU 8

void rt_getcontext(CPU *C, uint32_t uc, uint32_t resume_pc)
{
    /* like the Solaris kernel: flush the register windows to the stack so that a later
       setcontext can refill the context's frame (locals/ins) from its %sp */
    rt_flush_windows(C);
    memset(G2H(uc), 0, UC_SIZE);
    ST32(uc + UC_FLAGS, UCF_SIGMASK | UCF_STACK | UCF_CPU | UCF_FPU);
    for (int i = 0; i < 4; i++) ST32(uc + UC_SIGMASK + 4 * i, gmask[i]);
    ST32(uc + UC_STACK, altstack_sp);
    ST32(uc + UC_STACK + 4, altstack_size);
    ST32(uc + UC_STACK + 8, on_altstack ? 1 : (altstack_flags & 2));
    uint32_t g = uc + UC_GREGS;
    ST32(g + 4 * REG_PSR, icc_flags(C) << 20);
    ST32(g + 4 * REG_PC, resume_pc);
    ST32(g + 4 * REG_nPC, resume_pc + 4);
    ST32(g + 4 * REG_Y, C->y);
    for (int i = 1; i < 8; i++) ST32(g + 4 * (REG_G1 + i - 1), C->g[i]);
    for (int i = 0; i < 8; i++) ST32(g + 4 * (11 + i), C->w[i]);
    ST32(uc + UC_GWINS, 0);
    for (int i = 0; i < 32; i++) ST32(uc + UC_FPREGS + 4 * i, C->f[i]);
    ST32(uc + UC_FSR, C->fsr);
    ST8(uc + UC_FPEN, 1);
}

uint32_t rt_setcontext(CPU *C, uint32_t uc)
{
    uint32_t fl = LD32(uc + UC_FLAGS);
    uint32_t g = uc + UC_GREGS;
    if (fl & UCF_SIGMASK) {
        uint32_t m[4];
        for (int i = 0; i < 4; i++) m[i] = LD32(uc + UC_SIGMASK + 4 * i);
        rt_sig_mask_set(m);
    }
    if (fl & UCF_STACK) on_altstack = LD32(uc + UC_STACK + 8) & 1;
    uint32_t pc = LD32(g + 4 * REG_PC);
    sigrec('S', 0, pc, LD32(g + 4 * 11), LD32(g + 4 * 18), LD32(g + 4 * 17));
    if (fl & UCF_CPU) {
        icc_set(C, LD32(g + 4 * REG_PSR) >> 20);
        C->y = LD32(g + 4 * REG_Y);
        for (int i = 1; i < 8; i++) C->g[i] = LD32(g + 4 * (REG_G1 + i - 1));
        /* the current window becomes the context's window: outs from gregs, locals and
         * ins refilled from the stack frame at its %sp (as the kernel does) */
        rt_flush_windows(C);
        uint32_t *w = C->w;
        for (int i = 0; i < 8; i++) w[i] = LD32(g + 4 * (11 + i));
        if (LD32(uc + UC_GWINS)) rt_log("warning: setcontext with gwins (ignored)");
        uint32_t sp = w[6];
        for (int i = 0; i < 16; i++) w[8 + i] = LD32(sp + 4 * i);
        C->wtop = w;
        uint32_t npc = LD32(g + 4 * REG_nPC);
        if (npc != pc + 4) rt_log("warning: setcontext npc %08x != pc+4 (%08x)", npc, pc);
    }
    if (fl & UCF_FPU) {
        for (int i = 0; i < 32; i++) C->f[i] = LD32(uc + UC_FPREGS + 4 * i);
        rt_set_fsr(C, LD32(uc + UC_FSR));
    }
    if (rt_trace & TR_SIGNALS) {
        int k = -1;
        for (int i = 0; i < narmed; i++) if (armed[i] == uc) k = i;
        rt_log("setcontext uc %08x -> pc %08x sp %08x o0 %08x o7 %08x (armed slot %d of %d)", uc, pc, C->w[6], C->w[0], C->w[7], k, narmed);
    }
    if (disarm(uc)) { rt_sync_target = pc; return SYNC_DONE; }
    return pc;
}

static void fill_siginfo(uint32_t a, int s, siginfo_t *si, uint32_t fault_addr)
{
    memset(G2H(a), 0, SI_SIZE);
    ST32(a, s);
    int code = si ? si->si_code : 0;
    if (si && si->si_code == SI_USER) code = 0;          /* SI_USER is 0 on Solaris */
    else if (si && si->si_code == SI_QUEUE) code = -2;
#if HOST_MACOS
    else if (code > 0x10000) code = 0;                   /* other SI_* (SI_TIMER, SI_MESGQ ...) */
#endif
    /* a fault in the guest window: SEGV_MAPERR where the guest has nothing mapped (page 0,
       holes), SEGV_ACCERR where its protection forbids the access (PCR's write barrier) -
       the host sees PROT_NONE reservation everywhere and says ACCERR (or, on macOS, SIGBUS) */
    if (si && s == 11 && code > 0) code = rt_is_mapped(fault_addr, 1) ? 2 : 1;
    ST32(a + 4, (uint32_t)code);
    ST32(a + 8, si ? linux2sol_errno(si->si_errno) : 0);
    if (s == 11 || s == 10 || s == 4 || s == 8) ST32(a + 12, fault_addr);
    else if (si) {
        ST32(a + 12, si->si_pid);
        ST32(a + 16, si->si_uid);
        if (s == 18) {   /* SIGCHLD: pid, status at +20 */
            ST32(a + 20, si->si_status);
        }
    }
}

/* Host pages larger than the guest's: before the runtime itself writes guest memory
 * (a signal frame, a syscall's buffer), a page the guest may write but which is held
 * read-only by a neighbour gets the neighbours' write faults delivered first, as if the
 * guest had written it (see rt_split_fault).  Returns the number of pages resolved. */
int rt_resolve_split(CPU *C, uint32_t a, uint32_t len, uint32_t resume_pc)
{
    if (rt_hps <= 4096 || !len || acts[11].handler <= 1) return 0;
    int done = 0;
    uint64_t end = (uint64_t)a + len;
    for (uint64_t q = a & ~0xfffu; q < end; q += 4096) {
        uint32_t nb[8];
        int n = rt_split_fault((uint32_t)q, nb, 8);
        if (n <= 0) continue;
        /* the page stays writable while the faults are delivered (their frames may be on
           it); a resolution already under way finishes the job (rt_split_done) */
        rt_force_writable((uint32_t)q);
        done++;
        if (split_depth) continue;
        split_depth++;
        siginfo_t si;
        memset(&si, 0, sizeof si);
        si.si_signo = SIGSEGV; si.si_code = SEGV_ACCERR;
        for (int i = 0; i < n; i++) {
            if (rt_trace & TR_SIGNALS) rt_log("split page %08x: write fault for read-only neighbour %08x", (uint32_t)q, nb[i]);
            uint32_t r = deliver(C, 11, &si, resume_pc, nb[i], 1);
            if (r != resume_pc) rt_log("split page %08x: the guest's fault handler for %08x went to %08x", (uint32_t)q, nb[i], r);
        }
        split_depth--;
        rt_split_done((uint32_t)q);
    }
    return done;
}

/* SunOS 4 signal frames are the old sigvec/sigtramp ABI, not Solaris ucontext:
   the kernel calls the libc sigtramp with (sig, code, scp, addr) in the stack
   argument area, and sigtramp returns through sigreturn(scp).  Only the small
   fixed prefix of struct sigcontext is needed; sigtramp itself preserves the
   floating-point registers and g2-g7 around the user handler. */
#define SC4_ONSTACK 0x00
#define SC4_MASK 0x04
#define SC4_SP 0x08
#define SC4_PC 0x0c
#define SC4_NPC 0x10
#define SC4_PSR 0x14
#define SC4_G1 0x18
#define SC4_O0 0x1c
struct ctx4save { uint32_t scp, y, fsr, icc, g[8], o[8], f[32]; };
static struct ctx4save ctx4s[64];

static uint32_t deliver4(CPU *C, int s, siginfo_t *si, uint32_t resume_pc, uint32_t fault_addr, int sync)
{
    struct gaction *a = &acts[s];
    if (rt_trace & TR_SIGNALS) rt_log("deliver SunOS signal %d sigtramp %08x resume %08x sp %08x", s, a->handler, resume_pc, C->w[6]);
    sigrec('D', s, resume_pc, C->w[0], C->w[7], C->w[6]);
    rt_flush_windows(C);
    uint32_t sp = C->w[6];
    uint32_t sf = (sp - 0xa00) & ~15u;
    uint32_t scp = sf + 16;
    uint32_t frame = sf - 64;   /* sigtramp's %fp + 0x40 is the kernel frame */
    memset(G2H(frame), 0, 0xa00);
    ST32(sf, s);
    int code = si ? si->si_code : 0;
    if (s == 11) code = code == SEGV_ACCERR ? 4 : code == SEGV_MAPERR ? 5 : code;  /* FC_PROT/FC_NOMAP */
    if (s == 10) code = code == BUS_ADRALN ? 2 : code == BUS_ADRERR ? 5 : code;
    ST32(sf + 4, code);
    ST32(sf + 8, scp);
    ST32(sf + 12, fault_addr);
    ST32(frame + 88, sp);   /* rwindow rw_in[6]: chain to the interrupted frame */
    ST32(scp + SC4_ONSTACK, on_altstack);
    ST32(scp + SC4_MASK, gmask[0]);
    ST32(scp + SC4_SP, sp);
    ST32(scp + SC4_PC, resume_pc);
    ST32(scp + SC4_NPC, resume_pc + 4);
    ST32(scp + SC4_PSR, (icc_flags(C) << 20) | 0x1000);   /* PSR_EF: sigtramp saves the FPU */
    ST32(scp + SC4_G1, C->g[1]);
    ST32(scp + SC4_O0, C->w[0]);
    for (int i = 0; i < (int)(sizeof ctx4s / sizeof ctx4s[0]); i++) {
        if (!ctx4s[i].scp) {
            ctx4s[i].scp = scp; ctx4s[i].y = C->y; ctx4s[i].fsr = C->fsr; ctx4s[i].icc = icc_flags(C);
            memcpy(ctx4s[i].g, C->g, sizeof ctx4s[i].g);
            memcpy(ctx4s[i].o, C->w, sizeof ctx4s[i].o);
            memcpy(ctx4s[i].f, C->f, sizeof ctx4s[i].f);
            break;
        }
    }
    uint32_t nm[4];
    for (int i = 0; i < 4; i++) nm[i] = gmask[i] | a->mask[i];
    if (!(a->flags & SOL_SA_NODEFER)) nm[(s - 1) / 32] |= 1u << ((s - 1) % 32);
    rt_sig_mask_set(nm);
    C->w[6] = frame;
    C->w[7] = SIG_RET_SENTINEL - 8;
    arm(scp);
    if (sync) {
        /* Memory-error handlers must complete before the faulting host access is
           retried, so synchronous faults remain a nested activation. */
        rt_run_until(C, a->handler, SYNC_DONE);
        sigrec('R', s, rt_sync_target, C->w[0], C->w[7], C->w[6]);
        return rt_sync_target;
    }
    /* Asynchronous SunOS sigreturn is a one-way context restore, including PCR's
       deliberate thread switches.  Do not run the handler as a nested host
       activation: enter it through the ordinary dispatcher and let sigreturn
       propagate back the same way, exactly as a kernel-mediated continuation. */
    sigrec('D', s, a->handler, C->w[0], C->w[7], C->w[6]);
    return a->handler;
}

uint32_t rt_sigreturn4(CPU *C, uint32_t scp)
{
    uint32_t sp = LD32(scp + SC4_SP), pc = LD32(scp + SC4_PC);
    if (rt_trace & TR_SIGNALS) rt_log("sigreturn4 scp %08x -> pc %08x sp %08x fp %08x i7 %08x narmed %d", scp, pc, sp, rt_is_mapped(sp + 56, 4) ? LD32(sp + 56) : 0, rt_is_mapped(sp + 60, 4) ? LD32(sp + 60) : 0, narmed);
    uint32_t m[4] = {LD32(scp + SC4_MASK), 0, 0, 0};
    rt_sig_mask_set(m);
    struct ctx4save save;
    memset(&save, 0, sizeof save);
    /* PCR copies complete sigcontexts for saved thread states, so a resumed SCP
       may not be the address originally armed.  Match a copy by its resume
       frame/PC to recover the host-side output registers the kernel keeps. */
    for (int i = 0; i < (int)(sizeof ctx4s / sizeof ctx4s[0]); i++)
        if (ctx4s[i].scp == scp) { save = ctx4s[i]; break; }
    if (!save.scp)
        for (int i = 0; i < (int)(sizeof ctx4s / sizeof ctx4s[0]); i++)
            if (ctx4s[i].scp && LD32(ctx4s[i].scp + SC4_SP) == sp && LD32(ctx4s[i].scp + SC4_PC) == pc) { save = ctx4s[i]; break; }
    if (save.scp) {
        C->y = save.y; C->fsr = save.fsr;
        memcpy(C->g, save.g, sizeof C->g);
        memcpy(C->w, save.o, 8 * 4);
        memcpy(C->f, save.f, sizeof C->f);
        icc_set(C, save.icc);
    } else {
        icc_set(C, LD32(scp + SC4_PSR) >> 20);
        C->g[1] = LD32(scp + SC4_G1);
        C->w[0] = LD32(scp + SC4_O0);
    }
    /* sigtramp/sigreturn may change sc_sp/sc_pc for a thread switch.  Refill the
       current window from that frame exactly as the register-window restore would. */
    C->w[6] = sp;
    for (int i = 0; i < 16; i++) C->w[8 + i] = LD32(sp + 4 * i);
    C->wtop = C->w;
    /* sigreturn is a one-way kernel return.  PCR uses it not only to finish
       the current handler but also to switch to another thread's saved context;
       in either case the sigtramp activation that made the call is abandoned,
       so the innermost armed delivery is complete. */
    if (narmed) narmed--;
    rt_sync_target = pc;
    return SYNC_DONE;
}

static uint32_t deliver(CPU *C, int s, siginfo_t *si, uint32_t resume_pc, uint32_t fault_addr, int sync)
{
    if (rt_sunos4_abi) return deliver4(C, s, si, resume_pc, fault_addr, sync);

    struct gaction *a = &acts[s];
    if (rt_hps > 4096) {   /* the frame's pages must be writable before we build it */
        uint32_t sp0 = C->w[6];
        if ((a->flags & SOL_SA_ONSTACK) && altstack_sp && !on_altstack && !(altstack_flags & 2)) sp0 = altstack_sp + altstack_size;
        rt_resolve_split(C, (sp0 - (96 + SI_SIZE + UC_SIZE + 64 + 64)) & ~15u, 96 + SI_SIZE + UC_SIZE + 64 + 64, resume_pc);
    }
    if (rt_trace & TR_SIGNALS) rt_log("deliver signal %d handler %08x resume %08x o0 %08x sp %08x depth %d", s, a->handler, resume_pc, C->w[0], C->w[6], narmed);
    if (!sync) sigrec('D', s, resume_pc, C->w[0], C->w[7], C->w[6]);
    rt_flush_windows(C);
    uint32_t sp = C->w[6];
    int use_alt = (a->flags & SOL_SA_ONSTACK) && altstack_sp && !on_altstack && !(altstack_flags & 2 /*SS_DISABLE*/);
    if (use_alt) sp = altstack_sp + altstack_size;
    uint32_t frame = (sp - (96 + SI_SIZE + UC_SIZE + 64)) & ~15u;
    uint32_t sia = frame + 96, uca = sia + SI_SIZE;
    rt_getcontext(C, uca, resume_pc);
    if (use_alt) ST32(uca + UC_STACK + 8, 0);
    fill_siginfo(sia, s, si, fault_addr);
    /* new mask */
    uint32_t nm[4];
    for (int i = 0; i < 4; i++) nm[i] = gmask[i] | a->mask[i];
    if (!(a->flags & SOL_SA_NODEFER)) nm[(s - 1) / 32] |= 1u << ((s - 1) % 32);
    rt_sig_mask_set(nm);
    uint32_t handler = a->handler;
    if (a->flags & SOL_SA_RESETHAND) { a->handler = 0; install_host(s); }
    int was_alt = on_altstack;
    if (use_alt) on_altstack = 1;
    /* kernel-style entry: %o0 sig, %o1 siginfo, %o2 ucontext, %sp frame */
    C->w[0] = s;
    C->w[1] = (a->flags & SOL_SA_SIGINFO) ? sia : 0;
    C->w[2] = uca;
    C->w[6] = frame;
    C->w[7] = SIG_RET_SENTINEL - 8;
    /* run the handler until it setcontext()s this frame (or returns to the sentinel) */
    arm(uca);
    rt_run_until(C, handler, SYNC_DONE);
    on_altstack = was_alt;
    (void)sync;
    if (rt_trace & TR_SIGNALS) rt_log("signal %d handled, continue at %08x", s, rt_sync_target);
    if (!sync) sigrec('R', s, rt_sync_target, C->w[0], C->w[7], C->w[6]);
    return rt_sync_target;
}

/* CEDAR_BREAK=sym|0xaddr[,...]: log a guest backtrace whenever execution reaches one of
 * these addresses at a translated safe point (function entries, loop heads). */
#define MAXBRK 16
static uint32_t brk_pc[MAXBRK];
static void break_init(void)
{
    extern const uint32_t rt_nsym;
    extern const struct rt_sym rt_syms[];
    const char *b = getenv("CEDAR_BREAK");
    if (!b) return;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", b);
    for (char *t = strtok(buf, ","); t && nbrk < MAXBRK; t = strtok(NULL, ",")) {
        uint32_t a = 0;
        if (t[0] == '0' && t[1] == 'x') a = strtoul(t, NULL, 16);
        else for (uint32_t i = 0; i < rt_nsym; i++) if (!strcmp(rt_syms[i].name, t)) { a = rt_syms[i].pc; break; }
        if (a) { brk_pc[nbrk++] = a; rt_log("breakpoint %s at %08x", t, a); }
    }
    if (nbrk) rt_cpu.sigpending = 1;
}

/* CEDAR_BREAK_PEEK="chain[;chain...]": at a breakpoint, follow pointer chains and log
 * each word.  A chain is START:off:off..., START a hex address or a register name
 * (o0-o7, l0-l7, i0-i7, g1-g7); each step loads the word at (value + off).  A trailing
 * "+N" dumps N words at the final address. */
static uint32_t reg_by_name(CPU *C, const char *t, int *ok)
{
    *ok = 1;
    if (t[0] && t[1] >= '0' && t[1] <= '7' && !t[2]) {
        int n = t[1] - '0';
        switch (t[0]) {
        case 'g': return n ? C->g[n] : 0;
        case 'o': return C->w[n];
        case 'l': return C->w[8 + n];
        case 'i': return C->w[16 + n];
        }
    }
    if (!strcmp(t, "sp")) return C->w[6];
    if (!strcmp(t, "fp")) return C->w[22];
    *ok = 0;
    return 0;
}
static void break_peek(CPU *C)
{
    const char *spec = getenv("CEDAR_BREAK_PEEK");
    if (!spec) return;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", spec);
    char *save1;
    for (char *chain = strtok_r(buf, ";", &save1); chain; chain = strtok_r(NULL, ";", &save1)) {
        char *dump = strchr(chain, '+');
        int ndump = 0;
        if (dump) { *dump = 0; ndump = atoi(dump + 1); }
        char *save2, *t = strtok_r(chain, ":", &save2);
        int ok;
        uint32_t v = reg_by_name(C, t, &ok);
        if (!ok) v = strtoul(t, NULL, 16);
        char line[512];
        int n = snprintf(line, sizeof line, "peek %s=%08x", t, v);
        for (t = strtok_r(NULL, ":", &save2); t; t = strtok_r(NULL, ":", &save2)) {
            uint32_t a = v + strtoul(t, NULL, 16);
            if (!rt_is_mapped(a, 4)) { n += snprintf(line + n, sizeof line - n, " [%08x]=unmapped", a); v = 0; break; }
            v = LD32(a);
            uint32_t off;
            n += snprintf(line + n, sizeof line - n, " [%08x]=%08x(%s+%#x)", a, v, rt_symname(v, &off), off);
            if (n > 400) break;
        }
        rt_log("%s", line);
        for (int k = 0; k < ndump && k < 64; k += 4) {
            char l2[256]; int m = snprintf(l2, sizeof l2, "  %08x:", v + 4 * k);
            for (int j = k; j < k + 4 && j < ndump; j++)
                m += snprintf(l2 + m, sizeof l2 - m, rt_is_mapped(v + 4 * j, 4) ? " %08x" : " ????????", rt_is_mapped(v + 4 * j, 4) ? LD32(v + 4 * j) : 0);
            rt_log("%s", l2);
        }
    }
}

/* CEDAR_WATCH=0xaddr[,0xaddr...]: check guest words at every safe point and log a
 * backtrace whenever one changes (cheap data watchpoints for heap corruption hunts). */
#define MAXWATCH 8
static uint32_t watch_a[MAXWATCH], watch_v[MAXWATCH];
static void watch_init(void)
{
    const char *w = getenv("CEDAR_WATCH");
    if (!w) return;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", w);
    for (char *t = strtok(buf, ","); t && nwatch < MAXWATCH; t = strtok(NULL, ",")) {
        watch_a[nwatch] = strtoul(t, NULL, 16);
        watch_v[nwatch] = rt_is_mapped(watch_a[nwatch], 4) ? LD32(watch_a[nwatch]) : 0xdeadbeef;
        rt_log("watch %08x = %08x", watch_a[nwatch], watch_v[nwatch]);
        nwatch++;
    }
    if (nwatch) { nbrk = nbrk ? nbrk : -1; rt_cpu.sigpending = 1; }
}
static void watch_check(CPU *C, uint32_t pc)
{
    for (int i = 0; i < nwatch; i++) {
        uint32_t v = rt_is_mapped(watch_a[i], 4) ? LD32(watch_a[i]) : 0xdeadbeef;
        if (v != watch_v[i]) {
            uint32_t off;
            rt_log("watch %08x: %08x -> %08x (noticed at %08x %s+%#x)", watch_a[i], watch_v[i], v, pc, rt_symname(pc, &off), off);
            watch_v[i] = v;
            C->pc = pc;
            rt_backtrace(C, "watch");
        }
    }
}

/* the handler last run was installed with SA_RESTART */
int rt_sig_restart;
uint32_t rt_deliver_signals(CPU *C, uint32_t resume_pc)
{
    C->sigpending = 0;
    if (nwatch) { watch_check(C, resume_pc); C->sigpending = 1; }
    if (nbrk > 0) {
        C->sigpending = 1;   /* keep polling */
        for (int i = 0; i < nbrk; i++)
            if (resume_pc == brk_pc[i]) {
                C->pc = resume_pc;
                const char *filt = getenv("CEDAR_BREAK_STR");
                uint32_t a = C->w[0];
                int printable = a > 0x10000 && rt_is_mapped(a, 1);
                for (int k = 0; printable && k < 64 && LDU8(a + k); k++) if (LDU8(a + k) < 32 || LDU8(a + k) > 126) printable = 0;
                if (filt && (!printable || !strstr(gstr(a), filt))) continue;
                if (printable) rt_log("breakpoint %08x: o0 = \"%.200s\"", resume_pc, gstr(a));
                break_peek(C);
                rt_backtrace(C, "breakpoint");
            }
    }
    for (int s = 1; s < NSOLSIG; s++) {
        uint32_t bit = 1u << ((s - 1) % 32);
        int wi = (s - 1) / 32;
        volatile uint32_t *pw = &pending[wi];
        if (!(*pw & bit) || blocked(s)) continue;
        if (handling[0] || handling[1]) { C->sigpending = 1; continue; }
        __atomic_and_fetch(pw, ~bit, __ATOMIC_SEQ_CST);
        if (acts[s].handler <= 1) continue;
        rt_sig_restart = (acts[s].flags & SOL_SA_RESTART) != 0;
        handling[wi] |= bit;
        uint32_t r = deliver(C, s, &pinfo[s], resume_pc, 0, 0);
        handling[wi] &= ~bit;
        if (r != resume_pc) return r;
    }
    if (pending[0] & ~gmask[0] || pending[1] & ~gmask[1] || nbrk || nwatch) C->sigpending = 1;
    return resume_pc;
}

uint32_t rt_raise_sync(CPU *C, int s, int code, uint32_t addr, uint32_t pc)
{
    if (acts[s].handler <= 1 || blocked(s))
        rt_fatal(C, "synchronous signal %d (code %d) at pc %08x addr %08x with no guest handler", s, code, pc, addr);
    siginfo_t si;
    memset(&si, 0, sizeof si);
    si.si_code = code;
    return deliver(C, s, &si, pc + 4, addr, 1);
}

/* the guest handler returned normally (no setcontext): emulate sigreturn */
uint32_t rt_sigreturn_sentinel(CPU *C)
{
    /* a handler returned without setcontext: return through the innermost frame */
    if (!narmed) rt_fatal(C, "signal return with no active delivery");
    return rt_setcontext(C, armed[narmed - 1]);
}

/* ------------------------------------------------------------------ syscalls */
uint32_t sol_sigaction(CPU *C, int s, uint32_t act, uint32_t oact)
{
    if (s <= 0 || s >= NSOLSIG) return 22;
    if (oact) {
        ST32(oact, acts[s].flags);
        ST32(oact + 4, acts[s].handler);
        for (int i = 0; i < 4; i++) ST32(oact + 8 + 4 * i, acts[s].mask[i]);
        ST32(oact + 24, 0); ST32(oact + 28, 0);
    }
    if (act) {
        if (s == 9 || s == 23) return 22;
        acts[s].flags = LD32(act);
        acts[s].handler = LD32(act + 4);
        for (int i = 0; i < 4; i++) acts[s].mask[i] = LD32(act + 8 + 4 * i);
        if (rt_trace & TR_SIGNALS) rt_log("sigaction(%d) handler=%08x flags=%x", s, acts[s].handler, acts[s].flags);
        install_host(s);
    }
    return 0;
}

uint32_t sol_sigaltstack(CPU *C, uint32_t ss, uint32_t oss)
{
    if (oss) {
        ST32(oss, altstack_sp); ST32(oss + 4, altstack_size);
        ST32(oss + 8, (altstack_flags & 2) | (on_altstack ? 1 : 0));
    }
    if (ss) {
        altstack_sp = LD32(ss); altstack_size = LD32(ss + 4); altstack_flags = LD32(ss + 8);
    }
    return 0;
}

uint32_t sol_sigpending_set(uint32_t set)
{
    ST32(set, pending[0]); ST32(set + 4, pending[1]); ST32(set + 8, 0); ST32(set + 12, 0);
    return 0;
}

/* sigsuspend: wait until a signal that the temporary mask does not block arrives */
/* sigsuspend(2).  *redirect is set when a handler did not return to this call but
   resumed another context (PCR's scheduler switching threads from its SIGALRM/SIGUSR1
   handlers): the CPU then holds that context, and the syscall must continue at its pc
   instead of returning EINTR into it - which would put -1 in the other thread's %o0 and
   "return" through its %o7. */
uint32_t sol_sigsuspend(CPU *C, uint32_t maskp, uint32_t *redirect)
{
    uint32_t old[4], nm[4];
    memcpy(old, gmask, sizeof old);
    for (int i = 0; i < 4; i++) nm[i] = LD32(maskp + 4 * i);
    rt_sig_mask_set(nm);
    wait_unmasked();
    /* deliver with the temporary mask in effect, then restore */
    uint32_t resume = C->pc + 4;
    uint32_t r = rt_deliver_signals(C, resume);
    if (r != resume) { *redirect = r; return 0; }   /* the mask is the resumed context's */
    rt_sig_mask_set(old);
    return 4;   /* EINTR */
}

static uint8_t hstack[1 << 20];
void rt_signals_init(CPU *C)
{
    stack_t ss = {.ss_sp = hstack, .ss_size = sizeof hstack, .ss_flags = 0};
    sigaltstack(&ss, NULL);
    wake_init();
    for (int s = 1; s < NSOLSIG; s++) install_host(s);
    break_init();
    watch_init();
}
