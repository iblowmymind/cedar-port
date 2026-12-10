/*
 * rt_libc.c - Solaris 2.6 libc (and a little libX11) for dynamically linked SPARC
 * programs (gvx initiator, backstop_window, XIST/FlexLM helpers, filters...).
 *
 * Functions that are thin system-call wrappers in Solaris libc are implemented by
 * re-entering the Solaris system call layer (sol_syscall), so struct layouts, flag
 * values and errno are converted in exactly one place.  The rest (strings, stdio,
 * malloc, ctype, time, passwd...) operate directly on guest memory.
 */
#include "host.h"
#include "rt.h"
#include <sys/uio.h>
#include <sys/utsname.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <sys/times.h>
#include <pwd.h>
#include <grp.h>
#include <netdb.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>

#define A(i) (C->w[i])
#define SA(i) ((int32_t)C->w[i])
#define RETURN(v) do { C->w[0] = (uint32_t)(v); return C->w[7] + 8; } while (0)

extern const uint32_t rt_ncopy;
extern const struct rt_copy { uint32_t addr, size; const char *name; } rt_copies[];
size_t gformat(CPU *C, char *out, size_t cap, const char *f, uint32_t (*src)(CPU *, uintptr_t, int), uintptr_t ctx);

static uint32_t garg(CPU *C, int k) { return k < 6 ? C->w[k] : LD32(C->w[6] + 68 + 4 * k); }
static uint32_t src_regs(CPU *C, uintptr_t first, int k) { return garg(C, (int)first + k); }
static uint32_t src_mem(CPU *C, uintptr_t ap, int k) { return LD32((uint32_t)ap + 4 * k); }

/* ------------------------------------------------------------------ errno */
static uint32_t errno_addr;
uint32_t rt_gmalloc(uint32_t n);
/* the guest's errno: its libc's (copy-relocated) variable, or, in a program that only
   reaches it through ___errno() (xnstime), a word of its own */
static uint32_t gerrno(void)
{
    if (!errno_addr) { errno_addr = rt_gmalloc(4); if (errno_addr) ST32(errno_addr, 0); }
    return errno_addr;
}
static void set_gerrno(int solerr) { if (gerrno()) ST32(errno_addr, solerr); }
static uint32_t fail_errno(CPU *C, int e) { set_gerrno(linux2sol_errno(e)); RETURN(-1); }
/* (functions that return a pointer: NULL, not -1) */
static uint32_t fail_null(CPU *C, int e) { set_gerrno(linux2sol_errno(e)); RETURN(0); }

/* Call a Solaris system call through the syscall layer with the current %o args. */
static int sysc(CPU *C, uint32_t nr, uint32_t *r1)
{
    uint32_t g1 = C->g[1];
    C->g[1] = nr;
    sol_syscall(C, C->pc);
    C->g[1] = g1;
    if (icc_flags(C) & 1) { set_gerrno(C->w[0]); return -1; }
    if (r1) *r1 = C->w[1];
    return 0;
}
#define SYSW(name, nr) static uint32_t t_##name(CPU *C) { uint32_t pc = C->w[7] + 8; if (sysc(C, nr, NULL) < 0) C->w[0] = (uint32_t)-1; return pc; }
SYSW(access, 33) SYSW(chdir, 12) SYSW(chmod, 15) SYSW(chroot, 61) SYSW(close, 6) SYSW(creat, 8) SYSW(dup, 41)
SYSW(fchmod, 93) SYSW(fchown, 94) SYSW(fstat, 28) SYSW(fstatvfs, 104) SYSW(getdents, 81) SYSW(ioctl, 54)
SYSW(link, 9) SYSW(lseek, 19) SYSW(lstat, 88) SYSW(mkdir, 80) SYSW(mknod, 14) SYSW(mprotect, 116)
SYSW(munmap, 117) SYSW(open, 5) SYSW(poll, 87) SYSW(read, 3) SYSW(readlink, 90) SYSW(rename, 134) SYSW(rmdir, 79)
SYSW(stat, 18) SYSW(statvfs, 103) SYSW(symlink, 89) SYSW(umask, 60) SYSW(unlink, 10) SYSW(utime, 30)
SYSW(write, 4) SYSW(kill, 37) SYSW(getpid, 20) SYSW(getuid, 24) SYSW(getgid, 47) SYSW(setuid, 23)
SYSW(setgid, 46) SYSW(alarm, 27) SYSW(sync, 36) SYSW(fcntl, 62) SYSW(getrlimit, 129) SYSW(setrlimit, 128)
SYSW(sysinfo, 139) SYSW(getgroups, 92) SYSW(setgroups, 91) SYSW(profil, 44) SYSW(execve, 59)
SYSW(lchown, 130) SYSW(sigaction, 98) SYSW(sigprocmask, 95)

uint32_t sol_sigsuspend(CPU *C, uint32_t maskp, uint32_t *redirect);
static uint32_t t_sigsuspend(CPU *C)
{
    uint32_t rd = 0, ret = C->w[7] + 8;
    C->pc = C->w[7] + 4;
    int e = sol_sigsuspend(C, A(0), &rd);
    if (rd) return rd;
    set_gerrno(e);
    C->w[0] = (uint32_t)-1;
    return ret;
}
static uint32_t t_getppid(CPU *C) { uint32_t r1, pc = C->w[7] + 8; sysc(C, 20, &r1); C->w[0] = r1; return pc; }
static uint32_t t_geteuid(CPU *C) { uint32_t r1, pc = C->w[7] + 8; sysc(C, 24, &r1); C->w[0] = r1; return pc; }
static uint32_t t_getegid(CPU *C) { uint32_t r1, pc = C->w[7] + 8; sysc(C, 47, &r1); C->w[0] = r1; return pc; }
static uint32_t t_fsync(CPU *C) { uint32_t pc = C->w[7] + 8; C->w[1] = 0x10; if (sysc(C, 58, NULL) < 0) C->w[0] = -1; return pc; }
static uint32_t t_pipe(CPU *C)
{
    uint32_t arr = A(0), r1, pc = C->w[7] + 8;
    if (sysc(C, 42, &r1) < 0) { C->w[0] = -1; return pc; }
    ST32(arr, C->w[0]); ST32(arr + 4, r1);
    C->w[0] = 0;
    return pc;
}
static uint32_t t_fork(CPU *C)
{
    uint32_t r1, pc = C->w[7] + 8;
    if (sysc(C, 2, &r1) < 0) { C->w[0] = -1; return pc; }
    if (r1) C->w[0] = 0;
    return pc;
}
static uint32_t t_dup2(CPU *C)
{
    uint32_t pc = C->w[7] + 8;
    C->w[2] = C->w[1]; C->w[1] = 9;
    if (sysc(C, 62, NULL) < 0) C->w[0] = -1;
    return pc;
}
static uint32_t t_mmap(CPU *C)
{
    uint32_t pc = C->w[7] + 8;
    C->w[3] |= 0x80000000u;
    if (sysc(C, 115, NULL) < 0) C->w[0] = -1;
    return pc;
}
static uint32_t t_msync(CPU *C) { rt_sync_shared(A(0), A(1), 0); RETURN(msync(G2H(A(0) & ~(rt_hps - 1)), A(1) + (A(0) & (rt_hps - 1)), MS_SYNC) < 0 ? -1 : 0); }
static uint32_t t_setpgrp(CPU *C) { uint32_t pc = C->w[7] + 8; C->w[0] = 1; sysc(C, 39, NULL); return pc; }
static uint32_t t_getpgid(CPU *C) { uint32_t pc = C->w[7] + 8; C->w[1] = C->w[0]; C->w[0] = 4; if (sysc(C, 39, NULL) < 0) C->w[0] = -1; return pc; }
static uint32_t t_seteuid(CPU *C) { if (rt_seteuid(A(0)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_setegid(CPU *C) { if (rt_setegid(A(0)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_truncate(CPU *C) { char b[4096]; if (truncate(rt_path(A(0), b, sizeof b), A(1)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_ftruncate(CPU *C) { if (ftruncate(SA(0), A(1)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_lockf(CPU *C) { if (lockf(SA(0), SA(1), SA(2)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_getcwd(CPU *C)
{
    char b[4096];
    if (!getcwd(b, sizeof b)) return fail_null(C, errno);
    /* in a relocatable install, the Solaris view: inside the install root, the path below
       it (the File Service's VCS names files in its verifiers from the working directory) */
    const char *r = b, *root = getenv("GVX_ROOT");
    char rr[4096];
    if (root && *root && realpath(root, rr)) {
        size_t l = strlen(rr);
        if (!strncmp(b, rr, l) && (b[l] == '/' || !b[l])) r = b[l] ? b + l : "/";
    }
    if (strlen(r) + 1 > A(1)) return fail_null(C, ERANGE);
    strcpy((char *)G2H(A(0)), r);
    RETURN(A(0));
}
static uint32_t t_time(CPU *C) { time_t t = time(NULL); if (A(0)) ST32(A(0), t); RETURN(t); }
static uint32_t t_gettimeofday(CPU *C)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    ST32(A(0), tv.tv_sec); ST32(A(0) + 4, tv.tv_usec);
    RETURN(0);
}
static uint32_t t_settimeofday(CPU *C) { return fail_errno(C, EPERM); }
static uint32_t t_adjtime(CPU *C) { if (A(1)) { ST32(A(1), 0); ST32(A(1) + 4, 0); } RETURN(0); }
static uint32_t t_sleep(CPU *C) { RETURN(sleep(A(0))); }
static uint32_t t_priocntl(CPU *C) { return fail_errno(C, EPERM); }
static uint32_t t_mount(CPU *C) { return fail_errno(C, EPERM); }
static uint32_t t_umount(CPU *C) { return fail_errno(C, EPERM); }
static uint32_t t_ttyname(CPU *C)
{
    static uint32_t buf;
    extern uint32_t rt_gmalloc(uint32_t);
    char *n = ttyname(SA(0));
    if (!n) RETURN(0);
    if (!buf) buf = rt_gmalloc(128);
    snprintf((char *)G2H(buf), 128, "%s", n);
    RETURN(buf);
}
static uint32_t t_sysconf(CPU *C)
{
    switch (SA(0)) {
    case 1: RETURN(1048320);    /* ARG_MAX */
    case 2: RETURN(999);        /* CHILD_MAX */
    case 3: RETURN(100);        /* CLK_TCK */
    case 4: RETURN(16);         /* NGROUPS_MAX */
    case 5: RETURN(rt_nofile_cur);
    case 6: case 7: RETURN(1);
    case 8: RETURN(199506);
    case 11: RETURN(rt_gps);    /* PAGESIZE */
    case 14: case 15: RETURN(1);
    case 500: RETURN(sysconf(_SC_PHYS_PAGES) / 2);
#ifdef _SC_AVPHYS_PAGES
    case 501: RETURN(sysconf(_SC_AVPHYS_PAGES) / 2);
#else
    case 501: RETURN(sysconf(_SC_PHYS_PAGES) / 4);   /* macOS: no "available pages" */
#endif
    }
    return fail_errno(C, EINVAL);
}
static uint32_t t_wait(CPU *C)
{
    int st;
    pid_t p = wait(&st);
    if (p < 0) return fail_errno(C, errno);
    if (A(0)) ST32(A(0), WIFSIGNALED(st) ? ((st & ~0x7f) | linux2sol_sig(WTERMSIG(st))) : st);
    RETURN(p);
}
static uint32_t t_waitpid(CPU *C)
{
    int st, opt = 0;
    if (A(2) & 0x40) opt |= WNOHANG;
    if (A(2) & 0x04) opt |= WUNTRACED;
    pid_t p = waitpid(SA(0), &st, opt);
    if (p < 0) return fail_errno(C, errno);
    if (A(1) && p > 0) ST32(A(1), WIFSIGNALED(st) ? ((st & ~0x7f) | linux2sol_sig(WTERMSIG(st))) : st);
    RETURN(p);
}
static uint32_t t_select(CPU *C)
{
    int n = SA(0);
    fd_set s[3];
    uint32_t g[3] = {A(1), A(2), A(3)};
    for (int k = 0; k < 3; k++) {
        FD_ZERO(&s[k]);
        if (g[k]) for (int fd = 0; fd < n && fd < 1024; fd++) if (LD32(g[k] + 4 * (fd / 32)) >> (fd % 32) & 1) FD_SET(fd, &s[k]);
    }
    struct timeval tv, *tp = NULL;
    if (A(4)) { tv.tv_sec = LD32(A(4)); tv.tv_usec = LD32(A(4) + 4); tp = &tv; }
    /* a blocking select also ends for a signal (see rt_sig_select in rt_signals.c) */
    int r;
    if (!tp || tv.tv_sec || tv.tv_usec)
        r = rt_sig_select(n, g[0] ? &s[0] : NULL, g[1] ? &s[1] : NULL, g[2] ? &s[2] : NULL, tp);
    else
        r = select(n, g[0] ? &s[0] : NULL, g[1] ? &s[1] : NULL, g[2] ? &s[2] : NULL, tp);
    if (r < 0) return fail_errno(C, errno);
    for (int k = 0; k < 3; k++) {
        if (!g[k]) continue;
        for (int wd = 0; wd < (n + 31) / 32; wd++) {
            uint32_t v = 0;
            for (int b = 0; b < 32 && wd * 32 + b < n; b++) if (FD_ISSET(wd * 32 + b, &s[k])) v |= 1u << b;
            ST32(g[k] + 4 * wd, v);
        }
    }
    RETURN(r);
}

/* ------------------------------------------------------------------ guest heap */
static uint32_t heap_cur, heap_end;
#define FREEMARK 0x100u   /* in a block header's size class while the block is free */
static uint32_t freelist[32];
static struct { uint32_t lo, hi; } heaps[256];   /* chunks the guest heap was carved from */
static int nheaps;
/* GVX_HEAPWATCH=addr: log allocation and release of that block with the guest caller */
static uint32_t heapwatch = 1;
static void hw(const char *what, uint32_t p, uint32_t n)
{
    if (heapwatch == 1) { const char *e = getenv("GVX_HEAPWATCH"); heapwatch = e ? strtoul(e, NULL, 16) : 0; }
    if (heapwatch && p == heapwatch) {
        uint32_t off = 0;
        const char *fn = rt_symname(rt_cpu.w[15], &off);
        rt_log("heapwatch: %s %08x (%u) from %08x (%s+%#x)", what, p, n, rt_cpu.w[15], fn ? fn : "?", off);
    }
}
static int in_heap(uint32_t a)
{
    for (int i = 0; i < nheaps; i++) if (a >= heaps[i].lo && a + 16 <= heaps[i].hi) return 1;
    return 0;
}   /* size classes: 16 << k */
static int sclass(uint32_t n) { int k = 0; while ((16u << k) < n + 8) k++; return k; }
uint32_t rt_gmalloc(uint32_t n)
{
    if (n > 0x40000000u) {   /* more than the guest address space can hold: fail like Solaris */
        rt_log("malloc(%u): refused (too large)", n);
        return 0;
    }
    int k = sclass(n);
    if (k < 32 && freelist[k]) {
        uint32_t b = freelist[k], nb = LD32(b + 8);
        /* the link lives in the freed block's data: a program that writes to memory it
           already freed (harmless with Solaris malloc's layout) breaks it.  Check the next
           block's header before trusting it, and drop the rest of the list if it is bad. */
        if (nb && (!in_heap(nb) || LD32(nb) != ((uint32_t)k | FREEMARK) || LD32(nb + 4) != 16u << k)) {
            rt_log("malloc: free list %d damaged after block %08x (link %08x; write after free?) - dropped", k, b + 8, nb);
            nb = 0;
        }
        freelist[k] = nb;
        ST32(b, (uint32_t)k);
        hw("malloc (reused)", b + 8, n);
        return b + 8;
    }
    uint32_t sz = k < 32 ? 16u << k : ((n + 8 + 4095) & ~4095u);
    for (;;) {
        /* Solaris malloc returns large blocks page-aligned.  PPCR's dirty-bit
           implementation requires its heap sections to be aligned to the physical
           page size it reads with sysconf(), not merely to its 4 KB logical pages. */
        uint32_t b0 = heap_cur;
        if (sz >= rt_gps) b0 = ((b0 + 8 + rt_gps - 1) & ~(rt_gps - 1)) - 8;
        if (b0 + sz <= heap_end) { heap_cur = b0; break; }
        uint32_t chunk = sz > (16u << 20) ? sz : (16u << 20);
        /* Solaris malloc memory is in the positive signed 32-bit range; PPCR checks
           some pointers with signed branches and treats high memory as an error. */
        uint32_t a = rt_find_free(chunk, 0x80000000u, 1 << 16);
        if (!a || rt_map_fixed(a, chunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == (void *)-1)
            return 0;
        heap_cur = a; heap_end = a + chunk;
        if (nheaps < 256) { heaps[nheaps].lo = a; heaps[nheaps].hi = a + chunk; nheaps++; }
    }
    uint32_t b = heap_cur;
    heap_cur += sz;
    ST32(b, (uint32_t)k); ST32(b + 4, sz);
    hw("malloc", b + 8, n);
    return b + 8;
}
static void gfree(uint32_t p)
{
    if (!p) return;
    if (!in_heap(p - 8)) { rt_log("free(%08x): not in the heap - ignored", p); return; }
    uint32_t b = p - 8, k = LD32(b);
    if (k & FREEMARK) {   /* Solaris malloc ignores freeing a free block; so must we */
        static int nd;
        if (nd++ < 20) rt_log("free(%08x): block is already free - ignored", p);
        return;
    }
    /* only blocks rt_gmalloc made go back on a free list (a bad free would corrupt it) */
    if (k >= 32 ? LD32(b + 4) < 4096 || (LD32(b + 4) & 4095) : LD32(b + 4) != 16u << k) {
        rt_log("free(%08x): not a heap block (header %08x %08x) - ignored", p, k, LD32(b + 4));
        return;
    }
    hw("free", p, 0);
    if (k < 32) { ST32(b, k | FREEMARK); ST32(b + 8, freelist[k]); freelist[k] = b; }
}
static uint32_t gsize(uint32_t p) { return LD32(p - 8 + 4) - 8; }
static uint32_t gstrdup(const char *s) { uint32_t p = rt_gmalloc(strlen(s) + 1); strcpy((char *)G2H(p), s); return p; }
static uint32_t t_malloc(CPU *C) { uint32_t p = rt_gmalloc(A(0) ? A(0) : 1); if (!p) return fail_null(C, ENOMEM); RETURN(p); }
static uint32_t t_calloc(CPU *C) { uint32_t n = A(0) * A(1), p = rt_gmalloc(n ? n : 1); if (p) memset(G2H(p), 0, n); RETURN(p); }
void rt_gfree(uint32_t p) { gfree(p); }
static uint32_t t_free(CPU *C) { gfree(A(0)); RETURN(0); }
static uint32_t t_realloc(CPU *C)
{
    uint32_t old = A(0), n = A(1);
    if (!old) RETURN(rt_gmalloc(n));
    uint32_t os = gsize(old);
    if (n <= os) RETURN(old);
    uint32_t p = rt_gmalloc(n);
    memcpy(G2H(p), G2H(old), os);
    gfree(old);
    RETURN(p);
}

/* ------------------------------------------------------------------ strings */
static uint32_t t_strlen(CPU *C) { RETURN(strlen(gstr(A(0)))); }
/* String copies byte by byte, front to back, as Solaris' libc does: programs that copy a
   string onto an overlapping part of itself (e.g. strcpy(p, p + 1) to delete a character)
   get what they got on Solaris, not what an optimised host strcpy happens to do. */
static uint32_t t_strcpy(CPU *C)
{
    char *d = (char *)G2H(A(0)); const char *s = gstr(A(1));
    while ((*d++ = *s++)) ;
    RETURN(A(0));
}
static uint32_t t_strncpy(CPU *C)
{
    char *d = (char *)G2H(A(0)); const char *s = gstr(A(1)); uint32_t n = A(2);
    for (; n && *s; n--) *d++ = *s++;
    for (; n; n--) *d++ = 0;
    RETURN(A(0));
}
static uint32_t t_strcat(CPU *C)
{
    char *d = (char *)G2H(A(0)); const char *s = gstr(A(1));
    while (*d) d++;
    while ((*d++ = *s++)) ;
    RETURN(A(0));
}
static uint32_t t_strncat(CPU *C)
{
    char *d = (char *)G2H(A(0)); const char *s = gstr(A(1)); uint32_t n = A(2);
    while (*d) d++;
    for (; n && *s; n--) *d++ = *s++;
    *d = 0;
    RETURN(A(0));
}
static uint32_t t_strcmp(CPU *C) { RETURN(strcmp(gstr(A(0)), gstr(A(1)))); }
static uint32_t t_strerror(CPU *C) { RETURN(gstrdup(strerror(SA(0)))); }
static uint32_t t_strncmp(CPU *C) { RETURN(strncmp(gstr(A(0)), gstr(A(1)), A(2))); }
static uint32_t t_strcasecmp(CPU *C) { RETURN(strcasecmp(gstr(A(0)), gstr(A(1)))); }
static uint32_t t_strchr(CPU *C) { const char *s = gstr(A(0)), *r = strchr(s, (int)(A(1) & 0xff)); RETURN(r ? A(0) + (r - s) : 0); }
static uint32_t t_strrchr(CPU *C) { const char *s = gstr(A(0)), *r = strrchr(s, (int)(A(1) & 0xff)); RETURN(r ? A(0) + (r - s) : 0); }
static uint32_t t_strpbrk(CPU *C) { const char *s = gstr(A(0)), *r = strpbrk(s, gstr(A(1))); RETURN(r ? A(0) + (r - s) : 0); }
static uint32_t t_strstr(CPU *C) { const char *s = gstr(A(0)), *r = strstr(s, gstr(A(1))); RETURN(r ? A(0) + (r - s) : 0); }
static uint32_t t_strdup(CPU *C) { RETURN(gstrdup(gstr(A(0)))); }
static uint32_t strtok_last;
static uint32_t t_strtok(CPU *C)
{
    uint32_t s = A(0) ? A(0) : strtok_last;
    const char *d = gstr(A(1));
    if (!s) RETURN(0);
    while (LDU8(s) && strchr(d, LDU8(s))) s++;
    if (!LDU8(s)) { strtok_last = 0; RETURN(0); }
    uint32_t t = s;
    while (LDU8(t) && !strchr(d, LDU8(t))) t++;
    if (LDU8(t)) { ST8(t, 0); strtok_last = t + 1; } else strtok_last = 0;
    RETURN(s);
}
static uint32_t t_memcpy(CPU *C) { memmove(G2H(A(0)), G2H(A(1)), A(2)); RETURN(A(0)); }
static uint32_t t_memset(CPU *C) { memset(G2H(A(0)), (int)A(1), A(2)); RETURN(A(0)); }
static uint32_t t_memcmp(CPU *C) { RETURN(memcmp(G2H(A(0)), G2H(A(1)), A(2))); }
static uint32_t t_bcopy(CPU *C) { memmove(G2H(A(1)), G2H(A(0)), A(2)); RETURN(0); }
static uint32_t t_bzero(CPU *C) { memset(G2H(A(0)), 0, A(1)); RETURN(0); }
static uint32_t t_atoi(CPU *C) { RETURN(atoi(gstr(A(0)))); }
static uint32_t t_atol(CPU *C) { RETURN(atol(gstr(A(0)))); }
static uint32_t t_strtol(CPU *C)
{
    char *e; long v = strtol(gstr(A(0)), &e, SA(2));
    if (A(1)) ST32(A(1), A(0) + (e - gstr(A(0))));
    RETURN(v > 0x7fffffffL ? 0x7fffffff : v < -0x80000000L ? 0x80000000u : (uint32_t)v);
}
static uint32_t t_tolower(CPU *C) { RETURN(tolower(SA(0))); }
static uint32_t t_toupper(CPU *C) { RETURN(toupper(SA(0))); }

/* ------------------------------------------------------------------ millicode */
static uint32_t t_mul(CPU *C) { int64_t p = (int64_t)SA(0) * SA(1); C->w[0] = (uint32_t)p; C->w[1] = (uint32_t)((uint64_t)p >> 32); return C->w[7] + 8; }
static uint32_t t_umul(CPU *C) { uint64_t p = (uint64_t)A(0) * A(1); C->w[0] = (uint32_t)p; C->w[1] = (uint32_t)(p >> 32); return C->w[7] + 8; }
static uint32_t t_div(CPU *C) { if (!A(1)) rt_raise_sync(C, 8, 1, 0, C->w[7]); RETURN(SA(1) == -1 ? (uint32_t)-SA(0) : (uint32_t)(SA(0) / SA(1))); }
static uint32_t t_rem(CPU *C) { if (!A(1)) rt_raise_sync(C, 8, 1, 0, C->w[7]); RETURN(SA(1) == -1 ? 0 : (uint32_t)(SA(0) % SA(1))); }
static uint32_t t_udiv(CPU *C) { if (!A(1)) rt_raise_sync(C, 8, 1, 0, C->w[7]); RETURN(A(0) / A(1)); }
static uint32_t t_urem(CPU *C) { if (!A(1)) rt_raise_sync(C, 8, 1, 0, C->w[7]); RETURN(A(0) % A(1)); }

/* ------------------------------------------------------------------ ctype / environ */
static uint32_t environ_addr;   /* address of the guest's _environ variable */
static uint32_t t_getenv(CPU *C)
{
    const char *n = gstr(A(0));
    size_t l = strlen(n);
    uint32_t env = environ_addr ? LD32(environ_addr) : 0;
    for (uint32_t i = 0; env && LD32(env + 4 * i); i++) {
        uint32_t s = LD32(env + 4 * i);
        if (!strncmp(gstr(s), n, l) && gstr(s)[l] == '=') RETURN(s + l + 1);
    }
    RETURN(0);
}
static uint32_t t_putenv(CPU *C)
{
    uint32_t s = A(0);
    const char *eq = strchr(gstr(s), '=');
    size_t l = eq ? (size_t)(eq - gstr(s)) : strlen(gstr(s));
    uint32_t env = environ_addr ? LD32(environ_addr) : 0;
    uint32_t i;
    for (i = 0; env && LD32(env + 4 * i); i++)
        if (!strncmp(gstr(LD32(env + 4 * i)), gstr(s), l) && gstr(LD32(env + 4 * i))[l] == '=') { ST32(env + 4 * i, s); RETURN(0); }
    uint32_t ne = rt_gmalloc(4 * (i + 2));
    for (uint32_t k = 0; k < i; k++) ST32(ne + 4 * k, LD32(env + 4 * k));
    ST32(ne + 4 * i, s); ST32(ne + 4 * i + 4, 0);
    if (environ_addr) ST32(environ_addr, ne);
    RETURN(0);
}
static char **host_env_from_guest(void)
{
    static char *e[1024];
    uint32_t env = environ_addr ? LD32(environ_addr) : 0;
    int i = 0;
    for (; env && LD32(env + 4 * i) && i < 1020; i++) e[i] = (char *)gstr(LD32(env + 4 * i));
    e[i] = 0;
    return e;
}
static void init_ctype(uint32_t a)
{
    /* Solaris __ctype[0] is EOF; then 256 entries; followed by upper/lower tables */
    for (int c = 0; c < 256; c++) {
        uint8_t v = 0;
        if (c < 128) {
            if (isupper(c)) v |= 01;
            if (islower(c)) v |= 02;
            if (isdigit(c)) v |= 04;
            if (isspace(c)) v |= 010;
            if (ispunct(c)) v |= 020;
            if (iscntrl(c)) v |= 040;
            if (c == ' ') v |= 0100;
            if (isxdigit(c)) v |= 0200;
        }
        ST8(a + 1 + c, v);
    }
    ST8(a, 0);
}

/* ------------------------------------------------------------------ stdio */
/* Solaris 32-bit FILE: {int _cnt; uchar *_ptr; uchar *_base; uchar _flag; uchar _file; pad} */
#define MAXF 256
static FILE *hfile[MAXF];       /* indexed by slot; guest FILE at iob_base + 16*slot */
static uint32_t iob_base;       /* guest __iob (slots 0..2 are stdin/out/err) */
static uint32_t extra_files;    /* guest array for further FILE structs */
static int fslot(uint32_t gfp)
{
    if (iob_base && gfp >= iob_base && gfp < iob_base + 16 * 20) return (gfp - iob_base) / 16;
    if (extra_files && gfp >= extra_files && gfp < extra_files + 16 * MAXF) return 20 + (gfp - extra_files) / 16;
    return -1;
}
/* Solaris programs (FLEXlm's l_lfseek, for one) reposition a stream behind stdio's back:
 * lseek(fp->_file, ...) and then clear _IOEOF|_IOERR (0x10|0x20) in fp->_flag.  The host
 * FILE mirrors those bits into the guest FILE; when the guest has cleared them, the host
 * stream drops its EOF/error state and buffer and continues at the descriptor's offset. */
#define G_IOEOF 0x10
#define G_IOERR 0x20
static FILE *hf(uint32_t gfp)
{
    int s = fslot(gfp);
    FILE *f = (s >= 0 && s < MAXF) ? hfile[s] : NULL;
    if (f && s > 2 && (feof(f) || ferror(f)) && !(LDU8(gfp + 12) & (G_IOEOF | G_IOERR))) {
        off_t o = lseek(fileno(f), 0, SEEK_CUR);
        clearerr(f);
        if (o >= 0) fseeko(f, o, SEEK_SET);
    }
    return f;
}
/* after a read: reflect the host stream's EOF/error state in the guest FILE flags */
static void gfl(uint32_t gfp, FILE *f)
{
    if (!f) return;
    uint32_t fl = LDU8(gfp + 12) & ~(G_IOEOF | G_IOERR);
    if (feof(f)) fl |= G_IOEOF;
    if (ferror(f)) fl |= G_IOERR;
    ST8(gfp + 12, fl);
}
static uint32_t gfp_of(int slot) { return slot < 20 ? iob_base + 16 * slot : extra_files + 16 * (slot - 20); }
static uint32_t t_fopen(CPU *C)
{
    char b[4096];
    const char *p = rt_path(A(0), b, sizeof b);
    char ob[4096];
    p = rt_original_for_read(p, ob, sizeof ob);
    extern int rt_open_special(const char *p);
    int sfd = rt_open_special(p);
    FILE *f = sfd >= 0 ? fdopen(sfd, "r") : fopen(p, gstr(A(1)));
    if (rt_trace & TR_FILES) rt_log("fopen(\"%s\", \"%s\") = %p", p, gstr(A(1)), (void *)f);
    if (!f) return fail_null(C, errno);
    if (!extra_files) { extra_files = rt_gmalloc(16 * MAXF); memset(G2H(extra_files), 0, 16 * MAXF); }
    for (int s = 20; s < MAXF; s++) if (!hfile[s]) {
        hfile[s] = f;
        uint32_t g = gfp_of(s);
        memset(G2H(g), 0, 16);
        ST8(g + 12, 0x03); ST8(g + 13, fileno(f) & 0xff);
        RETURN(g);
    }
    fclose(f);
    return fail_null(C, EMFILE);
}
static uint32_t t_fclose(CPU *C) { int s = fslot(A(0)); if (s < 0 || !hfile[s]) RETURN(-1); int r = fclose(hfile[s]); if (s >= 3) hfile[s] = 0; RETURN(r); }
static uint32_t t_fflush(CPU *C) { if (!A(0)) RETURN(fflush(NULL)); FILE *f = hf(A(0)); RETURN(f ? fflush(f) : 0); }
static uint32_t t_fgets(CPU *C)
{
    FILE *f = hf(A(2));
    char *r = f ? fgets((char *)G2H(A(0)), SA(1), f) : NULL;
    gfl(A(2), f);
    RETURN(r ? A(0) : 0);
}
static uint32_t t_fputs(CPU *C) { FILE *f = hf(A(1)); RETURN(f ? fputs(gstr(A(0)), f) : -1); }
static uint32_t t_puts(CPU *C) { RETURN(puts(gstr(A(0)))); }
static uint32_t t_fputc(CPU *C) { FILE *f = hf(A(1)); RETURN(f ? fputc(SA(0), f) : -1); }
static uint32_t t_fgetc(CPU *C) { FILE *f = hf(A(0)); int c = f ? fgetc(f) : -1; gfl(A(0), f); RETURN(c); }
static uint32_t t_fread(CPU *C) { FILE *f = hf(A(3)); size_t n = f ? fread(G2H(A(0)), A(1), A(2), f) : 0; gfl(A(3), f); RETURN(n); }
static uint32_t t_fwrite(CPU *C) { FILE *f = hf(A(3)); RETURN(f ? fwrite(G2H(A(0)), A(1), A(2), f) : 0); }
static uint32_t t_fseek(CPU *C) { FILE *f = hf(A(0)); int r = f ? fseek(f, SA(1), SA(2)) : -1; gfl(A(0), f); RETURN(r); }
static uint32_t t_ftell(CPU *C) { FILE *f = hf(A(0)); RETURN(f ? ftell(f) : -1); }
static uint32_t t_fileno(CPU *C) { FILE *f = hf(A(0)); RETURN(f ? fileno(f) : -1); }
static uint32_t t_fprintf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(1)), src_regs, 2);
    FILE *f = hf(A(0));
    if (f) { fwrite(buf, 1, n, f); if (f == stderr || f == stdout) fflush(f); }
    RETURN(n);
}
static uint32_t t_vfprintf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(1)), src_mem, A(2));
    FILE *f = hf(A(0));
    if (f) { fwrite(buf, 1, n, f); fflush(f); }
    RETURN(n);
}
static uint32_t t_printf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(0)), src_regs, 1);
    fwrite(buf, 1, n, stdout); fflush(stdout);
    RETURN(n);
}
static uint32_t t_sprintf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(1)), src_regs, 2);
    memcpy(G2H(A(0)), buf, n + 1);
    RETURN(n);
}
static uint32_t t_perror(CPU *C) { fprintf(stderr, "%s: %s\n", A(0) ? gstr(A(0)) : "", strerror(errno)); RETURN(0); }

/* scanf engine: conversion results stored through guest pointers from src */
static int gscan(CPU *C, const char *in, FILE *fin, const char *f, uint32_t (*src)(CPU *, uintptr_t, int), uintptr_t ctx)
{
    int k = 0, n = 0;
    char tmp[4096];
    const char *p = in;
#define GETC() (fin ? fgetc(fin) : (*p ? (unsigned char)*p++ : EOF))
#define UNGETC(c) do { if ((c) != EOF) { if (fin) ungetc((c), fin); else p--; } } while (0)
    while (*f) {
        if (isspace((unsigned char)*f)) { int c; while ((c = GETC()) != EOF && isspace(c)); UNGETC(c); f++; continue; }
        if (*f != '%') { int c = GETC(); if (c != (unsigned char)*f) { UNGETC(c); break; } f++; continue; }
        f++;
        int skip = 0, width = 0, lng = 0, half = 0;
        if (*f == '*') { skip = 1; f++; }
        while (isdigit((unsigned char)*f)) width = width * 10 + (*f++ - '0');
        while (*f == 'l' || *f == 'h' || *f == 'L') { if (*f == 'h') half = 1; else lng++; f++; }
        char cv = *f++;
        int c;
        if (cv == '%') {   /* literal percent */
            while ((c = GETC()) != EOF && isspace(c));
            if (c != '%') { UNGETC(c); break; }
            continue;
        }
        if (cv == 'n') { if (!skip) ST32(src(C, ctx, k++), fin ? 0 : (uint32_t)(p - in)); continue; }
        if (cv != 'c' && cv != '[') { while ((c = GETC()) != EOF && isspace(c)); UNGETC(c); }
        int i = 0;
        if (!width) width = cv == 'c' ? 1 : (int)sizeof tmp - 1;
        if (cv == '[') {
            int neg = 0; char set[256] = {0};
            if (*f == '^') { neg = 1; f++; }
            if (*f == ']') { set[']'] = 1; f++; }
            while (*f && *f != ']') set[(unsigned char)*f++] = 1;
            if (*f) f++;
            while (i < width && (c = GETC()) != EOF && (set[c] ^ neg)) tmp[i++] = c;
            if (c != EOF && !(set[c] ^ neg)) UNGETC(c);
        } else if (cv == 'c') {
            while (i < width && (c = GETC()) != EOF) tmp[i++] = c;
        } else if (cv == 's') {
            while (i < width && (c = GETC()) != EOF && !isspace(c)) tmp[i++] = c;
            UNGETC(c);
        } else {
            /* numeric field: consume only characters that can extend the number */
            int base = cv == 'x' || cv == 'X' || cv == 'p' ? 16 : cv == 'o' ? 8 : cv == 'i' ? 0 : 10;
            int flt = cv == 'f' || cv == 'e' || cv == 'g' || cv == 'E' || cv == 'G';
            int ndig = 0, dot = 0, exp = 0;
            c = GETC();
            if (i < width && (c == '+' || c == '-')) { tmp[i++] = c; c = GETC(); }
            if (!flt && (base == 0 || base == 16) && c == '0' && i < width) {
                tmp[i++] = c; ndig++; c = GETC();
                if ((c == 'x' || c == 'X') && i < width) { tmp[i++] = c; c = GETC(); base = 16; ndig = 0; }
                else if (base == 0) base = 8;
            }
            if (base == 0) base = 10;
            while (i < width && c != EOF) {
                int ok;
                if (flt) {
                    ok = isdigit(c) || (c == '.' && !dot && !exp) ||
                         ((c == 'e' || c == 'E') && ndig && !exp) ||
                         ((c == '+' || c == '-') && i && (tmp[i - 1] == 'e' || tmp[i - 1] == 'E'));
                    if (c == '.') dot = 1;
                    if (c == 'e' || c == 'E') exp = 1;
                } else ok = base == 16 ? isxdigit(c) : base == 8 ? (c >= '0' && c <= '7') : isdigit(c);
                if (!ok) break;
                if (isdigit(c) || isxdigit(c)) ndig++;
                tmp[i++] = c;
                c = GETC();
            }
            UNGETC(c);
            if (!ndig) i = 0;
        }
        tmp[i] = 0;
        if (!i) { if (n == 0 && c == EOF) n = -1; break; }
        if (skip) continue;
        uint32_t dst = src(C, ctx, k++);
        char *e = tmp;
        switch (cv) {
        case 'd': case 'u': case 'i': case 'x': case 'X': case 'o': case 'p': {
            int b = cv == 'x' || cv == 'X' || cv == 'p' ? 16 : cv == 'o' ? 8 : cv == 'i' ? 0 : 10;
            unsigned long long v = (cv == 'd' || cv == 'i') ? (unsigned long long)strtoll(tmp, &e, b) : strtoull(tmp, &e, b);
            if (half) ST16(dst, (uint32_t)v); else ST32(dst, (uint32_t)v);
            break;
        }
        case 'f': case 'e': case 'g': case 'E': case 'G': {
            double d = strtod(tmp, &e);
            if (lng) { uint64_t u; memcpy(&u, &d, 8); ST32(dst, u >> 32); ST32(dst + 4, (uint32_t)u); }
            else { float fl = (float)d; uint32_t u; memcpy(&u, &fl, 4); ST32(dst, u); }
            break;
        }
        case 's': case '[': memcpy(G2H(dst), tmp, i + 1); break;
        case 'c': memcpy(G2H(dst), tmp, i); break;
        default: k--; continue;
        }
        n++;
    }
    return n;
#undef GETC
#undef UNGETC
}
static uint32_t t_sscanf(CPU *C) { RETURN(gscan(C, gstr(A(0)), NULL, gstr(A(1)), src_regs, 2)); }
static uint32_t t_fscanf(CPU *C) { FILE *f = hf(A(0)); if (!f) RETURN(-1); int r = gscan(C, NULL, f, gstr(A(1)), src_regs, 2); gfl(A(0), f); RETURN(r); }

/* ------------------------------------------------------------------ time */
static uint32_t tm_buf, asc_buf;
static void put_tm(uint32_t a, struct tm *t)
{
    int v[9] = {t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst};
    for (int i = 0; i < 9; i++) ST32(a + 4 * i, v[i]);
}
static void get_tm(uint32_t a, struct tm *t)
{
    memset(t, 0, sizeof *t);
    t->tm_sec = LD32(a); t->tm_min = LD32(a + 4); t->tm_hour = LD32(a + 8); t->tm_mday = LD32(a + 12);
    t->tm_mon = LD32(a + 16); t->tm_year = LD32(a + 20); t->tm_wday = LD32(a + 24); t->tm_yday = LD32(a + 28);
    t->tm_isdst = LD32(a + 32);
}
static uint32_t t_localtime(CPU *C)
{
    time_t tt = (int32_t)LD32(A(0));
    struct tm t; localtime_r(&tt, &t);
    if (!tm_buf) tm_buf = rt_gmalloc(64);
    put_tm(tm_buf, &t);
    RETURN(tm_buf);
}
static uint32_t t_gmtime(CPU *C)
{
    time_t tt = (int32_t)LD32(A(0));
    struct tm t; gmtime_r(&tt, &t);
    if (!tm_buf) tm_buf = rt_gmalloc(64);
    put_tm(tm_buf, &t);
    RETURN(tm_buf);
}
static uint32_t t_asctime(CPU *C)
{
    struct tm t; get_tm(A(0), &t);
    char b[64]; asctime_r(&t, b);
    if (!asc_buf) asc_buf = rt_gmalloc(64);
    strcpy((char *)G2H(asc_buf), b);
    RETURN(asc_buf);
}
static uint32_t t_ctime(CPU *C)
{
    time_t tt = (int32_t)LD32(A(0));
    char b[64]; ctime_r(&tt, b);
    if (!asc_buf) asc_buf = rt_gmalloc(64);
    strcpy((char *)G2H(asc_buf), b);
    RETURN(asc_buf);
}
/* tzset(3C): the zone variables of the guest's libc (timezone, altzone, daylight, tzname),
   from the host's zone (standard and summer offsets of this year) */
static uint32_t tz_timezone, tz_altzone, tz_daylight, tz_tzname;
static uint32_t t_tzset(CPU *C)
{
    tzset();
    time_t now = time(NULL);
    struct tm t; localtime_r(&now, &t);
    long std = 0, dst = 0; int has_dst = 0;
    char sn[16] = "GMT", dn[16] = "GMT";
    for (int m = 0; m < 12; m++) {     /* a day in each month: standard and summer time */
        struct tm q = {.tm_year = t.tm_year, .tm_mon = m, .tm_mday = 15, .tm_hour = 12, .tm_isdst = -1};
        time_t tt = mktime(&q);
        struct tm r; localtime_r(&tt, &r);
        if (r.tm_isdst > 0) { dst = -r.tm_gmtoff; has_dst = 1; strftime(dn, sizeof dn, "%Z", &r); }
        else { std = -r.tm_gmtoff; strftime(sn, sizeof sn, "%Z", &r); }
    }
    if (!has_dst) { dst = std; snprintf(dn, sizeof dn, "%s", sn); }
    if (tz_timezone) ST32(tz_timezone, (uint32_t)std);
    if (tz_altzone) ST32(tz_altzone, (uint32_t)dst);
    if (tz_daylight) ST32(tz_daylight, has_dst);
    if (tz_tzname) {
        static uint32_t names;
        if (!names) names = rt_gmalloc(32);
        memcpy(G2H(names), sn, 16); memcpy(G2H(names + 16), dn, 16);
        ST32(tz_tzname, names); ST32(tz_tzname + 4, names + 16);
    }
    (void)C;
    RETURN(0);
}
static uint32_t t_mktime(CPU *C) { struct tm t; get_tm(A(0), &t); time_t r = mktime(&t); put_tm(A(0), &t); RETURN(r); }
static uint32_t t_clock(CPU *C) { RETURN((uint32_t)clock()); }
static uint32_t t_strftime(CPU *C)
{
    struct tm t;
    char b[1024];
    get_tm(A(3), &t);
    size_t n = strftime(b, sizeof b, gstr(A(2)), &t);
    if (n >= A(1)) n = A(1) ? A(1) - 1 : 0;
    memcpy(G2H(A(0)), b, n + 1);
    RETURN(n);
}
static uint32_t t_times(CPU *C)
{
    struct tms t;
    clock_t r = times(&t);
    if (A(0)) {
        ST32(A(0), (uint32_t)t.tms_utime); ST32(A(0) + 4, (uint32_t)t.tms_stime);
        ST32(A(0) + 8, (uint32_t)t.tms_cutime); ST32(A(0) + 12, (uint32_t)t.tms_cstime);
    }
    RETURN((uint32_t)r);
}

/* ------------------------------------------------------------------ users / hosts */
static uint32_t pw_buf, gr_buf, he_buf;
static uint32_t put_passwd(struct passwd *p)
{
    if (!p) return 0;
    if (!pw_buf) pw_buf = rt_gmalloc(64);
    ST32(pw_buf, gstrdup(p->pw_name)); ST32(pw_buf + 4, gstrdup(p->pw_passwd ? p->pw_passwd : "x"));
    ST32(pw_buf + 8, p->pw_uid); ST32(pw_buf + 12, p->pw_gid); ST32(pw_buf + 16, gstrdup(""));
    ST32(pw_buf + 20, gstrdup("")); ST32(pw_buf + 24, gstrdup(p->pw_gecos ? p->pw_gecos : ""));
    ST32(pw_buf + 28, gstrdup(p->pw_dir)); ST32(pw_buf + 32, gstrdup(p->pw_shell));
    return pw_buf;
}
/* the synthesized account database (rt_accounts, sol_syscall.c): one line split at ':'
   into at most 7 fields; key matches field kf (name 0, number 2) */
static int acct_find(int group, int kf, const char *key, char f[7][256])
{
    const char *d = rt_accounts(group);
    while (*d) {
        const char *e = strchr(d, '\n');
        size_t l = e ? (size_t)(e - d) : strlen(d);
        char line[1024];
        snprintf(line, sizeof line, "%.*s", (int)l, d);
        int nf = 0;
        char *q = line;
        for (; nf < 7; nf++) {
            char *c = strchr(q, ':');
            if (c) *c = 0;
            snprintf(f[nf], 256, "%s", q);
            if (!c) { nf++; break; }
            q = c + 1;
        }
        for (int i = nf; i < 7; i++) f[i][0] = 0;
        if (!strcmp(f[kf], key)) return 1;
        if (!e) break;
        d = e + 1;
    }
    return 0;
}
static uint32_t put_pwfields(char f[7][256])
{
    struct passwd p = {0};
    p.pw_name = f[0]; p.pw_passwd = f[1]; p.pw_uid = (uid_t)strtoul(f[2], NULL, 10);
    p.pw_gid = (gid_t)strtoul(f[3], NULL, 10); p.pw_gecos = f[4]; p.pw_dir = f[5]; p.pw_shell = f[6];
    return put_passwd(&p);
}
static uint32_t t_getpwnam(CPU *C) { char f[7][256]; RETURN(acct_find(0, 0, gstr(A(0)), f) ? put_pwfields(f) : 0); }
static uint32_t t_getpwuid(CPU *C)
{
    char f[7][256], k[16];
    snprintf(k, sizeof k, "%u", A(0));
    RETURN(acct_find(0, 2, k, f) ? put_pwfields(f) : 0);
}
static uint32_t t_getgrgid(CPU *C)
{
    char f[7][256], k[16];
    snprintf(k, sizeof k, "%u", A(0));
    if (!acct_find(1, 2, k, f)) RETURN(0);
    if (!gr_buf) gr_buf = rt_gmalloc(16);
    char *mems[64]; int n = 0;
    for (char *t = strtok(f[3], ","); t && n < 63; t = strtok(NULL, ",")) mems[n++] = t;
    uint32_t mem = rt_gmalloc(4 * (n + 1));
    for (int i = 0; i < n; i++) ST32(mem + 4 * i, gstrdup(mems[i]));
    ST32(mem + 4 * n, 0);
    ST32(gr_buf, gstrdup(f[0])); ST32(gr_buf + 4, gstrdup("")); ST32(gr_buf + 8, (uint32_t)strtoul(f[2], NULL, 10)); ST32(gr_buf + 12, mem);
    RETURN(gr_buf);
}
static uint32_t t_getgrnam(CPU *C)
{
    char f[7][256];
    if (!acct_find(1, 0, gstr(A(0)), f)) RETURN(0);
    if (!gr_buf) gr_buf = rt_gmalloc(16);
    char *mems[64]; int n = 0;
    for (char *t = strtok(f[3], ","); t && n < 63; t = strtok(NULL, ",")) mems[n++] = t;
    uint32_t mem = rt_gmalloc(4 * (n + 1));
    for (int i = 0; i < n; i++) ST32(mem + 4 * i, gstrdup(mems[i]));
    ST32(mem + 4 * n, 0);
    ST32(gr_buf, gstrdup(f[0])); ST32(gr_buf + 4, gstrdup("")); ST32(gr_buf + 8, (uint32_t)strtoul(f[2], NULL, 10)); ST32(gr_buf + 12, mem);
    RETURN(gr_buf);
}
static uint32_t t_gethostname(CPU *C)
{
    char b[256]; gethostname(b, sizeof b);
    snprintf((char *)G2H(A(0)), A(1), "%s", b);
    RETURN(0);
}
static uint32_t put_hostent(struct hostent *h)
{
    if (!h) return 0;
    if (!he_buf) he_buf = rt_gmalloc(20);
    int na = 0; while (h->h_aliases && h->h_aliases[na]) na++;
    int nd = 0; while (h->h_addr_list[nd]) nd++;
    uint32_t al = rt_gmalloc(4 * (na + 1)), ad = rt_gmalloc(4 * (nd + 1));
    for (int i = 0; i < na; i++) ST32(al + 4 * i, gstrdup(h->h_aliases[i]));
    ST32(al + 4 * na, 0);
    for (int i = 0; i < nd; i++) { uint32_t a = rt_gmalloc(h->h_length); memcpy(G2H(a), h->h_addr_list[i], h->h_length); ST32(ad + 4 * i, a); }
    ST32(ad + 4 * nd, 0);
    ST32(he_buf, gstrdup(h->h_name)); ST32(he_buf + 4, al); ST32(he_buf + 8, h->h_addrtype);
    ST32(he_buf + 12, h->h_length); ST32(he_buf + 16, ad);
    return he_buf;
}
static uint32_t t_gethostbyname(CPU *C) { RETURN(put_hostent(gethostbyname(gstr(A(0))))); }
static uint32_t t_gethostbyaddr(CPU *C) { RETURN(put_hostent(gethostbyaddr(G2H(A(0)), A(1), A(2)))); }
static uint32_t t_getservbyname(CPU *C)
{
    struct servent *s = getservbyname(gstr(A(0)), A(1) ? gstr(A(1)) : NULL);
    if (!s) RETURN(0);
    uint32_t b = rt_gmalloc(16), al = rt_gmalloc(4);
    ST32(al, 0);
    ST32(b, gstrdup(s->s_name)); ST32(b + 4, al); ST32(b + 8, ntohs(s->s_port)); ST32(b + 12, gstrdup(s->s_proto));
    RETURN(b);
}
static uint32_t t_getprotobyname(CPU *C)
{
    struct protoent *p = getprotobyname(gstr(A(0)));
    if (!p) RETURN(0);
    int na = 0;
    while (p->p_aliases && p->p_aliases[na]) na++;
    uint32_t b = rt_gmalloc(12), al = rt_gmalloc(4 * (na + 1));
    for (int i = 0; i < na; i++) ST32(al + 4 * i, gstrdup(p->p_aliases[i]));
    ST32(al + 4 * na, 0);
    ST32(b, gstrdup(p->p_name)); ST32(b + 4, al); ST32(b + 8, (uint32_t)p->p_proto);
    RETURN(b);
}
static uint32_t t_inet_netof(CPU *C)
{
    uint32_t h = ntohl(A(0));
    if (!(h & 0x80000000)) RETURN((h & 0xff000000) >> 24);
    if ((h & 0xc0000000) == 0x80000000) RETURN((h & 0xffff0000) >> 16);
    RETURN((h & 0xffffff00) >> 8);
}
static uint32_t t_inet_makeaddr(CPU *C)
{
    uint32_t net = A(0), host = A(1), a;
    if (net < 256) a = (net << 24) | (host & 0xffffff);
    else if (net < 65536) a = (net << 16) | (host & 0xffff);
    else a = (net << 8) | (host & 0xff);
    RETURN(htonl(a));
}

/* ------------------------------------------------------------------ process and terminal odds and ends */
static uint32_t t_getlogin(CPU *C)
{
    const char *u = getlogin();
    if (!u) u = getenv("USER");
    RETURN(gstrdup(u ? u : ""));
}
static uint32_t t_getpgrp(CPU *C) { RETURN((uint32_t)getpgrp()); }
static uint32_t t_mkfifo(CPU *C)
{
    char b[4096];
    if (mkfifo(rt_path(A(0), b, sizeof b), A(1)) < 0) return fail_errno(C, errno);
    RETURN(0);
}
static uint32_t t_cfgetispeed(CPU *C) { RETURN(LD32(A(0) + 8) & 017); }
static uint32_t t_cfgetospeed(CPU *C) { RETURN(LD32(A(0) + 8) & 017); }
static uint32_t t_cfsetispeed(CPU *C) { ST32(A(0) + 8, (LD32(A(0) + 8) & ~017u) | (A(1) & 017)); RETURN(0); }
static uint32_t t_cfsetospeed(CPU *C) { ST32(A(0) + 8, (LD32(A(0) + 8) & ~017u) | (A(1) & 017)); RETURN(0); }

/* ------------------------------------------------------------------ processes */
const char *rt_sol_exec_path(const char *p);
static uint32_t t_execv(CPU *C)
{
    char b[4096];
    char *argv[256];
    int i;
    for (i = 0; i < 255 && LD32(A(1) + 4 * i); i++) argv[i] = (char *)gstr(LD32(A(1) + 4 * i));
    argv[i] = 0;
    const char *p = rt_sol_exec_path(rt_path(A(0), b, sizeof b));
    if (rt_trace) rt_log("execv(\"%s\")", p);
    rt_host_exec(p, argv, host_env_from_guest());
    return fail_errno(C, errno);
}
static uint32_t t_execl(CPU *C)
{
    char b[4096];
    char *argv[256];
    int i;
    for (i = 0; i < 255; i++) { uint32_t a = garg(C, 1 + i); if (!a) break; argv[i] = (char *)gstr(a); }
    argv[i] = 0;
    const char *p = rt_sol_exec_path(rt_path(A(0), b, sizeof b));
    if (rt_trace) rt_log("execl(\"%s\")", p);
    rt_host_exec(p, argv, host_env_from_guest());
    return fail_errno(C, errno);
}
static uint32_t t_system(CPU *C)
{
    if (!A(0)) RETURN(1);
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) {
        char *av[] = {"sh", "-c", (char *)gstr(A(0)), 0};
        rt_host_exec(rt_sol_exec_path("/bin/sh"), av, host_env_from_guest());
        _exit(127);
    }
    int st;
    waitpid(p, &st, 0);
    RETURN(st);
}
static uint32_t t_signal(CPU *C)
{
    /* sigaction(sig, {SA_RESETHAND|SA_NODEFER, handler, 0}, &old) on the guest stack */
    uint32_t sp = C->w[6] - 128;
    uint32_t act = sp + 64, oact = sp + 96;
    ST32(act, 0x12); ST32(act + 4, A(1)); for (int i = 0; i < 6; i++) ST32(act + 8 + 4 * i, 0);
    uint32_t sig = A(0), save6 = C->w[6];
    C->w[6] = sp;
    C->w[0] = sig; C->w[1] = act; C->w[2] = oact;
    int r = sysc(C, 98, NULL);
    C->w[6] = save6;
    RETURN(r < 0 ? (uint32_t)-1 : LD32(oact + 4));
}
/* sigset(sig, disp): System V signals - the handler stays installed; SIG_HOLD (2) adds the
   signal to the mask, any other disposition removes it.  Returns the previous disposition
   (SIG_HOLD if the signal was held). */
static uint32_t t_sigset(CPU *C)
{
    uint32_t sp = C->w[6] - 160, act = sp + 64, oact = sp + 96, set = sp + 128, oset = sp + 144;
    uint32_t sig = A(0), disp = A(1), save6 = C->w[6], pc = C->w[7] + 8;
    C->w[6] = sp;
    for (int i = 0; i < 4; i++) { ST32(set + 4 * i, 0); ST32(oset + 4 * i, 0); }
    ST32(set + 4 * ((sig - 1) / 32), 1u << ((sig - 1) % 32));
    uint32_t prev;
    if (disp == 2) {   /* SIG_HOLD */
        C->w[0] = sig; C->w[1] = 0; C->w[2] = oact;
        sysc(C, 98, NULL);
        prev = LD32(oact + 4);
        C->w[0] = 1 /* SIG_BLOCK */; C->w[1] = set; C->w[2] = oset;
        sysc(C, 95, NULL);
    } else {
        ST32(act, 0); ST32(act + 4, disp); for (int i = 0; i < 6; i++) ST32(act + 8 + 4 * i, 0);
        C->w[0] = sig; C->w[1] = act; C->w[2] = oact;
        if (sysc(C, 98, NULL) < 0) { C->w[6] = save6; C->w[0] = (uint32_t)-1; return pc; }
        prev = LD32(oact + 4);
        C->w[0] = 2 /* SIG_UNBLOCK */; C->w[1] = set; C->w[2] = oset;
        sysc(C, 95, NULL);
    }
    if (LD32(oset + 4 * ((sig - 1) / 32)) & (1u << ((sig - 1) % 32))) prev = 2;
    C->w[6] = save6;
    C->w[0] = prev;
    return pc;
}

/* System V IPC: libc wrappers of the shmsys(52) and semsys(53) system calls, which take a
   subcode first (shmsys: 0 shmat, 1 shmctl, 2 shmdt, 3 shmget; semsys: 0 semctl, 1 semget,
   2 semop) */
static uint32_t ipc_call(CPU *C, uint32_t nr, uint32_t sub, int nargs)
{
    uint32_t pc = C->w[7] + 8, save[5];
    for (int i = 0; i < 5; i++) save[i] = C->w[i];
    for (int i = nargs; i > 0; i--) C->w[i] = C->w[i - 1];
    C->w[0] = sub;
    int r = sysc(C, nr, NULL);
    uint32_t v = C->w[0];
    for (int i = 1; i < 5; i++) C->w[i] = save[i];
    C->w[0] = r < 0 ? (uint32_t)-1 : v;
    return pc;
}
static uint32_t t_shmat(CPU *C) { return ipc_call(C, 52, 0, 3); }
static uint32_t t_shmctl(CPU *C) { return ipc_call(C, 52, 1, 3); }
static uint32_t t_shmdt(CPU *C) { return ipc_call(C, 52, 2, 1); }
static uint32_t t_shmget(CPU *C) { return ipc_call(C, 52, 3, 3); }
/* (SPARC passes a union by reference: libc's semctl gets the address of the caller's union
   semun and hands its value to the system call; a small number can only be a plain int) */
static uint32_t t_semctl(CPU *C)
{
    uint32_t cmd = C->w[2];
    if ((cmd == 6 || cmd == 8 || cmd == 9 || cmd == 11 || cmd == 12) && C->w[3] >= 0x2000) C->w[3] = LD32(C->w[3]);
    return ipc_call(C, 53, 0, 4);
}
static uint32_t t_semget(CPU *C) { return ipc_call(C, 53, 1, 3); }
static uint32_t t_semop(CPU *C) { return ipc_call(C, 53, 2, 3); }

static uint32_t t_sigrelse(CPU *C)
{
    uint32_t sp = C->w[6] - 64, set = sp + 32;
    for (int i = 0; i < 4; i++) ST32(set + 4 * i, 0);
    ST32(set + 4 * ((A(0) - 1) / 32), 1u << ((A(0) - 1) % 32));
    uint32_t save6 = C->w[6];
    C->w[6] = sp; C->w[0] = 2; C->w[1] = set; C->w[2] = 0;
    sysc(C, 95, NULL);
    C->w[6] = save6;
    RETURN(0);
}
static uint32_t t_setitimer(CPU *C) { uint32_t pc = C->w[7] + 8; if (sysc(C, 158, NULL) < 0) C->w[0] = -1; return pc; }
static uint32_t t_abort(CPU *C) { rt_fatal(C, "guest abort()"); }

/* ------------------------------------------------------------------ X11 (display checks, resources) */
static Display *xdpy[16];
static void fill_guest_display(uint32_t g, Display *d, int idx);
static uint32_t gstrdup(const char *s);
static XrmDatabase xdb[256];
static int nxdb = 1;
static uint32_t t_XOpenDisplay(CPU *C)
{
    /* "unix:N" (the Solaris form of the local display, which GlobalView's initiator asks
       for) is ":N" to the host's Xlib: XQuartz's libxcb takes "unix" for a host name */
    const char *name = A(0) ? gstr(A(0)) : getenv("DISPLAY");
    char nb[256];
    if (name && !strncmp(name, "unix:", 5)) { snprintf(nb, sizeof nb, "%s", name + 4); name = nb; }
    Display *d = XOpenDisplay(name);
    if (rt_trace & TR_THUNKS) rt_log("XOpenDisplay(%s) = %p", A(0) ? gstr(A(0)) : "(null)", (void *)d);
    if (!d) RETURN(0);
    for (int i = 1; i < 16; i++) if (!xdpy[i]) {
        xdpy[i] = d;
        uint32_t g = rt_gmalloc(1024);   /* guest Display: Solaris ILP32 public fields */
        memset(G2H(g), 0, 1024);
        fill_guest_display(g, d, i);
        RETURN(g);
    }
    XCloseDisplay(d);
    RETURN(0);
}
static Display *gdpy(uint32_t g) { uint32_t i = g ? LD32(g) : 0; return i < 16 ? xdpy[i] : NULL; }
static uint32_t t_XCloseDisplay(CPU *C) { uint32_t i = A(0) ? LD32(A(0)) : 0; if (i < 16 && xdpy[i]) { XCloseDisplay(xdpy[i]); xdpy[i] = 0; } RETURN(0); }
static uint32_t t_XrmInitialize(CPU *C) { XrmInitialize(); RETURN(0); }
static uint32_t newdb(XrmDatabase d) { if (!d) return 0; if (nxdb < 256) { xdb[nxdb] = d; return nxdb++; } return 0; }
static uint32_t t_XrmGetFileDatabase(CPU *C)
{
    char b[4096];
    RETURN(newdb(XrmGetFileDatabase(rt_path(A(0), b, sizeof b))));
}
static uint32_t t_XrmMergeDatabases(CPU *C)
{
    uint32_t src = A(0), dstp = A(1);
    uint32_t dst = LD32(dstp);
    if (src >= 256) RETURN(0);
    if (!dst) { ST32(dstp, src); RETURN(0); }
    XrmMergeDatabases(xdb[src], &xdb[dst]);
    xdb[src] = 0;
    RETURN(0);
}
static uint32_t t_XrmGetResource(CPU *C)
{
    uint32_t db = A(0);
    if (!db || db >= 256 || !xdb[db]) RETURN(0);
    char *type = NULL;
    XrmValue v;
    if (!XrmGetResource(xdb[db], gstr(A(1)), gstr(A(2)), &type, &v)) RETURN(0);
    if (A(3)) ST32(A(3), gstrdup(type ? type : "String"));
    uint32_t s = rt_gmalloc(v.size + 1);
    memcpy(G2H(s), v.addr, v.size); ST8(s + v.size, 0);
    ST32(A(4), v.size); ST32(A(4) + 4, s);
    RETURN(1);
}
static uint32_t t_XrmParseCommand(CPU *C)
{
    /* (XrmDatabase *db, XrmOptionDescList table, int n, char *name, int *argc, char **argv) */
    uint32_t dbp = A(0), tab = A(1), n = A(2), argcp = A(4), argvp = A(5);
    XrmOptionDescRec *opts = calloc(n, sizeof *opts);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t r = tab + 16 * i;
        opts[i].option = (char *)gstr(LD32(r));
        opts[i].specifier = (char *)gstr(LD32(r + 4));
        opts[i].argKind = LD32(r + 8);
        opts[i].value = LD32(r + 12) ? (XPointer)gstr(LD32(r + 12)) : NULL;
    }
    int argc = LD32(argcp);
    char **argv = calloc(argc + 1, sizeof *argv);
    uint32_t *gargv = calloc(argc + 1, 4);
    for (int i = 0; i < argc; i++) { gargv[i] = LD32(argvp + 4 * i); argv[i] = (char *)gstr(gargv[i]); }
    uint32_t dbi = LD32(dbp);
    XrmDatabase d = dbi && dbi < 256 ? xdb[dbi] : NULL;
    XrmParseCommand(&d, opts, n, gstr(A(3)), &argc, argv);
    if (!dbi) { dbi = newdb(d); ST32(dbp, dbi); } else xdb[dbi] = d;
    for (int i = 0; i < argc; i++) {
        uint32_t g = 0;
        for (int j = 0; j < LD32(argcp) || j == 0; j++) if (argv[i] == gstr(gargv[j])) { g = gargv[j]; break; }
        ST32(argvp + 4 * i, g ? g : gstrdup(argv[i]));
    }
    ST32(argvp + 4 * argc, 0);
    ST32(argcp, argc);
    free(opts); free(argv); free(gargv);
    RETURN(0);
}

/* ------------------------------------------------------------------ X11 drawing (backstop_window)
 * The guest sees ILP32 Solaris Xlib structures.  Display/Screen are mirrored into guest
 * memory at the Solaris offsets; GCs and fonts are small handles; XEvents are converted. */
#define GDPY_SIZE 0x100
#define GSCR_SIZE 80
static GC xgc[256];
static int nxgc = 1;
static uint32_t gc_handle(GC g) { for (int i = 1; i < nxgc; i++) if (xgc[i] == g) return i; if (nxgc < 256) { xgc[nxgc] = g; return nxgc++; } return 0; }
static GC hgc(uint32_t h) { return h && h < 256 ? xgc[h] : NULL; }
static void fill_guest_display(uint32_t g, Display *d, int idx)
{
    ST32(g, idx);
    ST32(g + 8, ConnectionNumber(d));
    ST32(g + 16, ProtocolVersion(d)); ST32(g + 20, ProtocolRevision(d));
    ST32(g + 24, gstrdup(ServerVendor(d)));
    ST32(g + 48, ImageByteOrder(d)); ST32(g + 52, BitmapUnit(d)); ST32(g + 56, BitmapPad(d));
    ST32(g + 60, BitmapBitOrder(d)); ST32(g + 76, VendorRelease(d));
    ST32(g + 116, XMaxRequestSize(d));
    ST32(g + 128, gstrdup(DisplayString(d)));
    int ns = ScreenCount(d);
    ST32(g + 132, DefaultScreen(d)); ST32(g + 136, ns);
    uint32_t scr = rt_gmalloc(GSCR_SIZE * ns);
    memset(G2H(scr), 0, GSCR_SIZE * ns);
    ST32(g + 140, scr);
    for (int i = 0; i < ns; i++) {
        Screen *s = ScreenOfDisplay(d, i);
        uint32_t o = scr + GSCR_SIZE * i;
        ST32(o + 4, g); ST32(o + 8, RootWindowOfScreen(s));
        ST32(o + 12, WidthOfScreen(s)); ST32(o + 16, HeightOfScreen(s));
        ST32(o + 20, WidthMMOfScreen(s)); ST32(o + 24, HeightMMOfScreen(s));
        ST32(o + 36, DefaultDepthOfScreen(s));
        ST32(o + 40, 0);   /* root_visual: opaque, unused by guests here */
        ST32(o + 44, gc_handle(DefaultGCOfScreen(s)));
        ST32(o + 48, DefaultColormapOfScreen(s));
        ST32(o + 52, WhitePixelOfScreen(s)); ST32(o + 56, BlackPixelOfScreen(s));
        ST32(o + 60, MaxCmapsOfScreen(s)); ST32(o + 64, MinCmapsOfScreen(s));
        ST32(o + 68, DoesBackingStore(s)); ST32(o + 72, DoesSaveUnders(s));
        ST32(o + 76, EventMaskOfScreen(s));
    }
}
static uint32_t t_XDefaultScreenOfDisplay(CPU *C) { uint32_t g = A(0); RETURN(LD32(g + 140) + GSCR_SIZE * LD32(g + 132)); }
static uint32_t t_XCreateSimpleWindow(CPU *C)
{
    /* (dpy, parent, x, y, w, h, border_width, border, background) */
    uint32_t sp = C->w[6];
    Window w = XCreateSimpleWindow(gdpy(A(0)), A(1), (int)A(2), (int)A(3), A(4), A(5),
                                   LD32(sp + 92), LD32(sp + 96), LD32(sp + 100));
    if (rt_trace & TR_THUNKS) rt_log("XCreateSimpleWindow(%d,%d %ux%u) = 0x%lx", (int)A(2), (int)A(3), A(4), A(5), w);
    RETURN(w);
}
static uint32_t t_XCreateBitmapFromData(CPU *C) { RETURN(XCreateBitmapFromData(gdpy(A(0)), A(1), (const char *)G2H(A(2)), A(3), A(4))); }
static uint32_t t_XCreateGC(CPU *C)
{
    /* XGCValues (ILP32): function, plane_mask, foreground, background, line_width, line_style,
       cap_style, join_style, fill_style, fill_rule, arc_mode, tile, stipple, ts_x, ts_y, font,
       subwindow_mode, graphics_exposures, clip_x, clip_y, clip_mask, dash_offset, dashes(char) */
    XGCValues v; memset(&v, 0, sizeof v);
    uint32_t m = A(2), p = A(3);
    if (p) {
        v.function = LD32(p); v.plane_mask = LD32(p + 4); v.foreground = LD32(p + 8); v.background = LD32(p + 12);
        v.line_width = LD32(p + 16); v.line_style = LD32(p + 20); v.cap_style = LD32(p + 24); v.join_style = LD32(p + 28);
        v.fill_style = LD32(p + 32); v.fill_rule = LD32(p + 36); v.arc_mode = LD32(p + 40); v.tile = LD32(p + 44);
        v.stipple = LD32(p + 48); v.ts_x_origin = LD32(p + 52); v.ts_y_origin = LD32(p + 56); v.font = LD32(p + 60);
        v.subwindow_mode = LD32(p + 64); v.graphics_exposures = LD32(p + 68); v.clip_x_origin = LD32(p + 72);
        v.clip_y_origin = LD32(p + 76); v.clip_mask = LD32(p + 80); v.dash_offset = LD32(p + 84); v.dashes = *G2H(p + 88);
    } else m = 0;
    RETURN(gc_handle(XCreateGC(gdpy(A(0)), A(1), m, &v)));
}
static uint32_t t_XFreeGC(CPU *C) { GC g = hgc(A(1)); if (g) { XFreeGC(gdpy(A(0)), g); xgc[A(1)] = 0; } RETURN(0); }
static uint32_t t_XSetForeground(CPU *C) { RETURN(XSetForeground(gdpy(A(0)), hgc(A(1)), A(2))); }
static uint32_t t_XSetFont(CPU *C) { RETURN(XSetFont(gdpy(A(0)), hgc(A(1)), A(2))); }
static uint32_t t_XSetLineAttributes(CPU *C) { RETURN(XSetLineAttributes(gdpy(A(0)), hgc(A(1)), A(2), A(3), A(4), A(5))); }
static uint32_t t_XSetDashes(CPU *C) { RETURN(XSetDashes(gdpy(A(0)), hgc(A(1)), A(2), (const char *)G2H(A(3)), A(4))); }
static uint32_t t_XDrawString(CPU *C)
{
    uint32_t sp = C->w[6];
    RETURN(XDrawString(gdpy(A(0)), A(1), hgc(A(2)), (int)A(3), (int)A(4), (const char *)G2H(A(5)), (int)LD32(sp + 92)));
}
static uint32_t t_XMapWindow(CPU *C) { RETURN(XMapWindow(gdpy(A(0)), A(1))); }
static uint32_t t_XMoveWindow(CPU *C) { RETURN(XMoveWindow(gdpy(A(0)), A(1), (int)A(2), (int)A(3))); }
static uint32_t t_XSelectInput(CPU *C) { RETURN(XSelectInput(gdpy(A(0)), A(1), A(2))); }
static uint32_t t_XListFonts(CPU *C)
{
    int n = 0;
    char **l = XListFonts(gdpy(A(0)), gstr(A(1)), (int)A(2), &n);
    ST32(A(3), n);
    if (!l) RETURN(0);
    uint32_t g = rt_gmalloc(4 * (n + 1));
    for (int i = 0; i < n; i++) ST32(g + 4 * i, gstrdup(l[i]));
    ST32(g + 4 * n, 0);
    XFreeFontNames(l);
    RETURN(g);
}
static void put_charstruct(uint32_t g, const XCharStruct *c)
{
    ST16(g, c->lbearing); ST16(g + 2, c->rbearing); ST16(g + 4, c->width);
    ST16(g + 6, c->ascent); ST16(g + 8, c->descent); ST16(g + 10, c->attributes);
}
static XFontStruct *xfont[256];
static uint32_t gfont[256];
static uint32_t t_XLoadQueryFont(CPU *C)
{
    XFontStruct *f = XLoadQueryFont(gdpy(A(0)), gstr(A(1)));
    if (rt_trace & TR_THUNKS) rt_log("XLoadQueryFont(%s) = %p", gstr(A(1)), (void *)f);
    if (!f) RETURN(0);
    /* XFontStruct (ILP32): ext_data, fid, direction, min_char_or_byte2, max_char_or_byte2,
       min_byte1, max_byte1, all_chars_exist, default_char, n_properties, properties,
       min_bounds@44, max_bounds@56, per_char@68, ascent@72, descent@76 */
    uint32_t g = rt_gmalloc(80);
    memset(G2H(g), 0, 80);
    ST32(g + 4, f->fid); ST32(g + 8, f->direction); ST32(g + 12, f->min_char_or_byte2); ST32(g + 16, f->max_char_or_byte2);
    ST32(g + 20, f->min_byte1); ST32(g + 24, f->max_byte1); ST32(g + 28, f->all_chars_exist); ST32(g + 32, f->default_char);
    put_charstruct(g + 44, &f->min_bounds); put_charstruct(g + 56, &f->max_bounds);
    if (f->per_char) {
        int n = (f->max_char_or_byte2 - f->min_char_or_byte2 + 1) * (f->max_byte1 - f->min_byte1 + 1);
        uint32_t pc = rt_gmalloc(12 * n);
        for (int i = 0; i < n; i++) put_charstruct(pc + 12 * i, &f->per_char[i]);
        ST32(g + 68, pc);
    }
    ST32(g + 72, f->ascent); ST32(g + 76, f->descent);
    for (int i = 0; i < 256; i++) if (!xfont[i]) { xfont[i] = f; gfont[i] = g; break; }
    RETURN(g);
}
static XFontStruct *hfont(uint32_t g) { for (int i = 0; i < 256; i++) if (gfont[i] == g && xfont[i]) return xfont[i]; return NULL; }
static uint32_t t_XTextWidth(CPU *C) { XFontStruct *f = hfont(A(0)); RETURN(f ? XTextWidth(f, gstr(A(1)), (int)A(2)) : 0); }
static uint32_t t_XUnloadFont(CPU *C) { RETURN(XUnloadFont(gdpy(A(0)), A(1))); }
static uint32_t t_XStringListToTextProperty(CPU *C)
{
    int n = (int)A(1);
    char **l = calloc(n + 1, sizeof *l);
    for (int i = 0; i < n; i++) l[i] = (char *)gstr(LD32(A(0) + 4 * i));
    XTextProperty tp;
    Status s = XStringListToTextProperty(l, n, &tp);
    free(l);
    if (!s) RETURN(0);
    /* XTextProperty (ILP32): value, encoding, format, nitems */
    uint32_t v = rt_gmalloc(tp.nitems + 1);
    memcpy(G2H(v), tp.value, tp.nitems); ST8(v + tp.nitems, 0);
    ST32(A(2), v); ST32(A(2) + 4, tp.encoding); ST32(A(2) + 8, tp.format); ST32(A(2) + 12, tp.nitems);
    XFree(tp.value);
    RETURN(1);
}
static int get_textprop(uint32_t g, XTextProperty *tp)
{
    if (!g) return 0;
    tp->value = (unsigned char *)G2H(LD32(g)); tp->encoding = LD32(g + 4); tp->format = LD32(g + 8); tp->nitems = LD32(g + 12);
    return 1;
}
static uint32_t t_XSetWMProperties(CPU *C)
{
    /* (dpy, w, window_name, icon_name, argv, argc, normal_hints, wm_hints, class_hints) */
    uint32_t sp = C->w[6];
    uint32_t nh = LD32(sp + 92), wh = LD32(sp + 96), ch = LD32(sp + 100);
    XTextProperty wn, in;
    int hw = get_textprop(A(2), &wn), hi = get_textprop(A(3), &in);
    int argc = A(5);
    char **argv = argc > 0 ? calloc(argc + 1, sizeof *argv) : NULL;
    for (int i = 0; i < argc; i++) argv[i] = (char *)gstr(LD32(A(4) + 4 * i));
    XSizeHints sh, *psh = NULL;
    if (nh) {
        psh = &sh; memset(&sh, 0, sizeof sh);
        sh.flags = LD32(nh); sh.x = LD32(nh + 4); sh.y = LD32(nh + 8); sh.width = LD32(nh + 12); sh.height = LD32(nh + 16);
        sh.min_width = LD32(nh + 20); sh.min_height = LD32(nh + 24); sh.max_width = LD32(nh + 28); sh.max_height = LD32(nh + 32);
        sh.width_inc = LD32(nh + 36); sh.height_inc = LD32(nh + 40);
        sh.min_aspect.x = LD32(nh + 44); sh.min_aspect.y = LD32(nh + 48); sh.max_aspect.x = LD32(nh + 52); sh.max_aspect.y = LD32(nh + 56);
        sh.base_width = LD32(nh + 60); sh.base_height = LD32(nh + 64); sh.win_gravity = LD32(nh + 68);
    }
    XWMHints wm, *pwm = NULL;
    if (wh) {
        pwm = &wm; memset(&wm, 0, sizeof wm);
        wm.flags = LD32(wh); wm.input = LD32(wh + 4); wm.initial_state = LD32(wh + 8); wm.icon_pixmap = LD32(wh + 12);
        wm.icon_window = LD32(wh + 16); wm.icon_x = LD32(wh + 20); wm.icon_y = LD32(wh + 24); wm.icon_mask = LD32(wh + 28);
        wm.window_group = LD32(wh + 32);
    }
    XClassHint cl, *pcl = NULL;
    if (ch) { pcl = &cl; cl.res_name = (char *)gstr(LD32(ch)); cl.res_class = (char *)gstr(LD32(ch + 4)); }
    XSetWMProperties(gdpy(A(0)), A(1), hw ? &wn : NULL, hi ? &in : NULL, argv, argc, psh, pwm, pcl);
    free(argv);
    RETURN(0);
}
static uint32_t t_XNextEvent(CPU *C)
{
    /* XEvent (ILP32, 96 bytes): type, serial, send_event, display, window, ... */
    uint32_t gd = A(0), g = A(1);
    XEvent e;
    XNextEvent(gdpy(gd), &e);
    memset(G2H(g), 0, 96);
    ST32(g, e.type); ST32(g + 4, e.xany.serial); ST32(g + 8, e.xany.send_event); ST32(g + 12, gd); ST32(g + 16, e.xany.window);
    switch (e.type) {
    case KeyPress: case KeyRelease: case ButtonPress: case ButtonRelease: case MotionNotify:
    case EnterNotify: case LeaveNotify: {
        XKeyEvent *k = &e.xkey;
        ST32(g + 20, k->root); ST32(g + 24, k->subwindow); ST32(g + 28, k->time); ST32(g + 32, k->x); ST32(g + 36, k->y);
        ST32(g + 40, k->x_root); ST32(g + 44, k->y_root); ST32(g + 48, k->state);
        if (e.type == EnterNotify || e.type == LeaveNotify) {
            ST32(g + 52, e.xcrossing.mode); ST32(g + 56, e.xcrossing.detail);
            ST32(g + 60, e.xcrossing.same_screen); ST32(g + 64, e.xcrossing.focus); ST32(g + 68, e.xcrossing.state);
        } else if (e.type == MotionNotify) { ST8(g + 52, e.xmotion.is_hint); ST32(g + 56, e.xmotion.same_screen); }
        else { ST32(g + 52, k->keycode); ST32(g + 56, k->same_screen); }
        break;
    }
    case Expose:
        ST32(g + 20, e.xexpose.x); ST32(g + 24, e.xexpose.y); ST32(g + 28, e.xexpose.width);
        ST32(g + 32, e.xexpose.height); ST32(g + 36, e.xexpose.count);
        break;
    case ConfigureNotify:
        ST32(g + 20, e.xconfigure.window); ST32(g + 24, e.xconfigure.x); ST32(g + 28, e.xconfigure.y);
        ST32(g + 32, e.xconfigure.width); ST32(g + 36, e.xconfigure.height); ST32(g + 40, e.xconfigure.border_width);
        ST32(g + 44, e.xconfigure.above); ST32(g + 48, e.xconfigure.override_redirect);
        break;
    case MapNotify: case UnmapNotify: case DestroyNotify:
        ST32(g + 20, e.xmap.window); ST32(g + 24, e.xmap.override_redirect);
        break;
    case ClientMessage:
        ST32(g + 20, e.xclient.message_type); ST32(g + 24, e.xclient.format);
        for (int i = 0; i < 5; i++) ST32(g + 28 + 4 * i, e.xclient.data.l[i]);
        break;
    }
    RETURN(0);
}

/* ------------------------------------------------------------------ directories */
/* DIR is a guest handle: { int dd_fd; int dd_loc; int dd_size; char *dd_buf } with the host DIR*
   kept here; readdir returns a Solaris struct dirent (d_ino, d_off, d_reclen, d_name[]). */
#include <dirent.h>
static DIR *hdir[256];
static uint32_t t_opendir(CPU *C)
{
    char b[4096];
    DIR *d = opendir(rt_path(A(0), b, sizeof b));
    if (!d) { set_gerrno(linux2sol_errno(errno)); RETURN(0); }
    for (int i = 0; i < 256; i++) if (!hdir[i]) {
        hdir[i] = d;
        uint32_t g = rt_gmalloc(16 + 1048);
        ST32(g, i); ST32(g + 4, 0); ST32(g + 8, 0); ST32(g + 12, g + 16);
        RETURN(g);
    }
    closedir(d);
    RETURN(0);
}
static uint32_t t_readdir(CPU *C)
{
    uint32_t g = A(0), i = LD32(g);
    if (i >= 256 || !hdir[i]) RETURN(0);
    struct dirent *de = readdir(hdir[i]);
    if (!de) RETURN(0);
    uint32_t o = g + 16;
    size_t n = strlen(de->d_name);
    if (n > 1023) n = 1023;
#if HOST_MACOS
    uint32_t doff = (uint32_t)telldir(hdir[i]);   /* no d_off: the position after this entry */
#else
    uint32_t doff = (uint32_t)de->d_off;
#endif
    ST32(o, (uint32_t)de->d_ino); ST32(o + 4, doff); ST16(o + 8, (10 + n + 1 + 3) & ~3u);
    memcpy(G2H(o + 10), de->d_name, n); ST8(o + 10 + n, 0);
    RETURN(o);
}
static uint32_t t_closedir(CPU *C)
{
    uint32_t g = A(0), i = LD32(g);
    if (i < 256 && hdir[i]) { closedir(hdir[i]); hdir[i] = 0; }
    gfree(g);
    RETURN(0);
}

/* ------------------------------------------------------------------ more libc (XNS / SDS tools) */
/* getmsg: a handler installed with SA_RESTART that interrupts the wait restarts it (setty
   reads the Services Executive's output in its SIGUSR1 handler while it waits for the reply) */
static uint32_t t_getmsg(CPU *C)
{
    uint32_t pc = C->w[7] + 8, a[4];
    memcpy(a, C->w, sizeof a);
    for (;;) {
        rt_sig_restart = 0;
        if (sysc(C, 85, NULL) >= 0) break;
        if (C->w[0] != 4 || !rt_sig_restart) { C->w[0] = (uint32_t)-1; break; }
        memcpy(C->w, a, sizeof a);
    }
    return pc;
}
SYSW(putmsg, 86) SYSW(pause, 29) SYSW(chown, 16)

/* setjmp/longjmp: jmp_buf {flag, sp, pc(o7 of the setjmp call), ...}.  longjmp makes the
   setjmp caller's frame current again exactly as setcontext does: outs from the buffer,
   locals/ins refilled from the frame at sp, continue at o7+8 with o0 = val. */
static uint32_t t_setjmp(CPU *C)
{
    uint32_t env = A(0);
    rt_flush_windows(C);
    ST32(env, 0); ST32(env + 4, C->w[6]); ST32(env + 8, C->w[7]);
    RETURN(0);
}
static uint32_t t_longjmp(CPU *C)
{
    uint32_t env = A(0), val = A(1) ? A(1) : 1;
    rt_flush_windows(C);
    uint32_t *w = C->w;
    w[6] = LD32(env + 4); w[7] = LD32(env + 8);
    for (int i = 0; i < 16; i++) w[8 + i] = LD32(w[6] + 4 * i);
    C->wtop = w;
    w[0] = val;
    return w[7] + 8;
}
/* .stret1/.stret4: called by a struct-returning function F with o0 = struct, o1 = size:
   copy into the caller's area ([%fp+64]) and return from F to its caller at i7+12 */
static uint32_t t_stret(CPU *C)
{
    uint32_t src = A(0), size = A(1);
    uint32_t dest = LD32(C->w[22] + 64), ret = C->w[23] + 12;
    if (dest && size) memmove(G2H(dest), G2H(src), size);
    uint32_t *w = rt_restore(C, C->w);
    w[0] = dest;
    return ret;
}
static uint32_t t_sigemptyset(CPU *C) { for (int i = 0; i < 4; i++) ST32(A(0) + 4 * i, 0); RETURN(0); }
static uint32_t t_sigfillset(CPU *C) { for (int i = 0; i < 4; i++) ST32(A(0) + 4 * i, 0xffffffff); RETURN(0); }
static uint32_t t_sigaddset(CPU *C)
{
    uint32_t s = A(1) - 1;
    if (s >= 128) RETURN(-1);
    ST32(A(0) + 4 * (s / 32), LD32(A(0) + 4 * (s / 32)) | 1u << (s % 32));
    RETURN(0);
}
static uint32_t t_sigdelset(CPU *C)
{
    uint32_t s = A(1) - 1;
    if (s >= 128) RETURN(-1);
    ST32(A(0) + 4 * (s / 32), LD32(A(0) + 4 * (s / 32)) & ~(1u << (s % 32)));
    RETURN(0);
}
static uint32_t t_sigismember(CPU *C) { uint32_t s = A(1) - 1; RETURN(s < 128 ? (LD32(A(0) + 4 * (s / 32)) >> (s % 32)) & 1 : 0); }
static uint32_t rand_next = 1;
static uint32_t t_rand(CPU *C) { rand_next = rand_next * 1103515245 + 12345; RETURN((rand_next >> 16) & 0x7fff); }
static uint32_t t_srand(CPU *C) { rand_next = A(0); RETURN(0); }
static uint32_t t_setbuf(CPU *C) { RETURN(0); }
static uint32_t t_isupper(CPU *C) { RETURN(isupper((int)A(0)) ? 1 : 0); }
static uint32_t t_rewind(CPU *C) { FILE *f = hf(A(0)); if (f) { rewind(f); gfl(A(0), f); } RETURN(0); }
static uint32_t t___flsbuf(CPU *C) { FILE *f = hf(A(1)); RETURN(f ? fputc((int)A(0) & 0xff, f) : -1); }
/* ulimit: 1 UL_GETFSIZE (512-byte blocks), 2 UL_SETFSIZE, 3 UL_GMEMLIM (highest brk),
   4 UL_GDESLIM (descriptor limit) */
static uint32_t t_ulimit(CPU *C)
{
    switch (A(0)) {
    case 1: RETURN(0x7fffffff / 512);
    case 2: RETURN(A(1));
    case 3: RETURN(0xdf000000u);
    case 4: RETURN(rt_nofile_cur);
    }
    return fail_errno(C, EINVAL);
}
static uint32_t t____errno(CPU *C) { RETURN(gerrno()); }
static uint32_t t_setlocale(CPU *C) { static uint32_t c; if (!c) c = gstrdup("C"); RETURN(c); }
static uint32_t t_vprintf(CPU *C)
{
    char buf[16384];
    size_t n = gformat(C, buf, sizeof buf, gstr(A(0)), src_mem, A(1));
    fwrite(buf, 1, n, stdout); fflush(stdout);
    RETURN(n);
}
static uint32_t t_openlog(CPU *C) { RETURN(0); }
static uint32_t t_syslog(CPU *C)
{
    char buf[2048];
    gformat(C, buf, sizeof buf, gstr(A(1)), src_regs, 2);
    rt_log("syslog(%u): %s", A(0), buf);
    RETURN(0);
}
/* single-threaded libthread stubs */
static uint32_t t__mutex_op(CPU *C) { RETURN(0); }
static uint32_t t__thr_main(CPU *C) { RETURN((uint32_t)-1); }
static uint32_t tsd[64];
static int ntsd;
static uint32_t t__thr_keycreate(CPU *C) { if (ntsd >= 64) RETURN(11); ST32(A(0), ntsd++); RETURN(0); }
static uint32_t t__thr_setspecific(CPU *C) { if (A(0) < 64) tsd[A(0)] = A(1); RETURN(0); }
static uint32_t t__thr_getspecific(CPU *C) { ST32(A(1), A(0) < 64 ? tsd[A(0)] : 0); RETURN(0); }
static uint32_t t__thr_sigsetmask(CPU *C) { uint32_t pc = C->w[7] + 8; if (sysc(C, 95, NULL) < 0) { C->w[0] = errno_addr ? LD32(errno_addr) : 22; return pc; } C->w[0] = 0; return pc; }
static uint32_t t_ether_hostton(CPU *C) { RETURN((uint32_t)-1); }
static uint32_t t_yp_get_default_domain(CPU *C) { RETURN(12); }   /* YPERR_NODOM */
static uint32_t t_yp_all(CPU *C) { RETURN(12); }
static uint32_t t_yperr_string(CPU *C) { static uint32_t s; if (!s) s = gstrdup("NIS (YP) is not in use"); RETURN(s); }
static uint32_t t_ypprot_err(CPU *C) { RETURN(A(0) == 1 ? 0 : 12); }
static uint32_t t_yp_match(CPU *C) { RETURN(12); }   /* YPERR_NODOM */
static uint32_t t_strtod(CPU *C)
{
    const char *s = gstr(A(0));
    char *e;
    double d = strtod(s, &e);
    if (A(1)) ST32(A(1), A(0) + (uint32_t)(e - s));
    uint64_t u; memcpy(&u, &d, 8);
    C->f[0] = (uint32_t)(u >> 32); C->f[1] = (uint32_t)u;   /* doubles return in %f0/%f1 */
    RETURN(0);
}
/* ---- imports of the online help reader (KnowledgeSet krsm) and other programs ---- */
static uint32_t t_abs(CPU *C) { RETURN((uint32_t)abs((int32_t)A(0))); }
static uint32_t t_isascii(CPU *C) { RETURN(A(0) < 128); }
static uint32_t t_isspace(CPU *C) { RETURN(A(0) < 256 && isspace((int)A(0))); }
static uint32_t t_atof(CPU *C)
{
    double d = atof(gstr(A(0)));
    uint64_t u; memcpy(&u, &d, 8);
    C->f[0] = (uint32_t)(u >> 32); C->f[1] = (uint32_t)u;
    RETURN(0);
}

/* ------------------------------------------------------------------ libm */
/* SPARC arguments are word pairs in the integer argument registers (hi,lo); doubles
   come back in %f0/%f1. */
static double math_arg(CPU *C, int k)
{
    uint64_t u = ((uint64_t)garg(C, k) << 32) | garg(C, k + 1);
    double d;
    memcpy(&d, &u, 8);
    return d;
}
static void math_ret(CPU *C, double d)
{
    uint64_t u;
    memcpy(&u, &d, 8);
    C->f[0] = (uint32_t)(u >> 32);
    C->f[1] = (uint32_t)u;
}
#define MATH1(n) static uint32_t t_##n(CPU *C) { math_ret(C, n(math_arg(C, 0))); RETURN(0); }
#define MATH2(n) static uint32_t t_##n(CPU *C) { math_ret(C, n(math_arg(C, 0), math_arg(C, 2))); RETURN(0); }
MATH1(acos) MATH1(asin) MATH1(atan) MATH1(cos) MATH1(sin) MATH1(tan)
MATH1(cosh) MATH1(sinh) MATH1(tanh) MATH1(exp) MATH1(log) MATH1(log10)
MATH1(sqrt) MATH1(ceil) MATH1(fabs) MATH1(floor) MATH1(erf) MATH1(erfc)
MATH1(j0) MATH1(j1) MATH1(y0) MATH1(y1) MATH1(lgamma) MATH1(acosh) MATH1(asinh) MATH1(atanh)
MATH2(atan2) MATH2(pow) MATH2(fmod) MATH2(hypot)
static uint32_t t_gamma(CPU *C) { math_ret(C, lgamma(math_arg(C, 0))); RETURN(0); }
static uint32_t t_ldexp(CPU *C) { math_ret(C, ldexp(math_arg(C, 0), SA(2))); RETURN(0); }
static uint32_t t_frexp(CPU *C)
{
    int e = 0;
    double r = frexp(math_arg(C, 0), &e);
    if (A(2)) ST32(A(2), (uint32_t)e);
    math_ret(C, r);
    RETURN(0);
}
static uint32_t t_modf(CPU *C)
{
    double ip = 0;
    double r = modf(math_arg(C, 0), &ip);
    if (A(2)) {
        uint64_t u;
        memcpy(&u, &ip, 8);
        ST32(A(2), (uint32_t)(u >> 32));
        ST32(A(2) + 4, (uint32_t)u);
    }
    math_ret(C, r);
    RETURN(0);
}
static uint32_t t_jn(CPU *C)
{
    /* The double second argument is eight-byte aligned in the parameter area, so an
       initial int occupies word 0 and the double is in words 2:3. */
    math_ret(C, jn(SA(0), math_arg(C, 2)));
    RETURN(0);
}
static uint32_t t_yn(CPU *C) { math_ret(C, yn(SA(0), math_arg(C, 2))); RETURN(0); }
static uint32_t t_finite(CPU *C) { RETURN(isfinite(math_arg(C, 0))); }
static uint32_t t_isnand(CPU *C) { RETURN(isnan(math_arg(C, 0))); }
static uint32_t t_fpclass(CPU *C)
{
    double d = math_arg(C, 0);
    int sign = signbit(d) != 0;
    switch (fpclassify(d)) {
    case FP_NAN: RETURN(1);       /* FP_QNAN */
    case FP_INFINITE: RETURN(sign ? 3 : 2);   /* FP_NEGINF/POSINF */
    case FP_ZERO: RETURN(sign ? 5 : 4);       /* FP_NZERO/PZERO */
    case FP_SUBNORMAL: RETURN(sign ? 9 : 8);  /* FP_NDENORM/PDENORM */
    default: RETURN(sign ? 7 : 6);            /* FP_NNORM/PNORM */
    }
}
/* __dtou(double in %o0:%o1) / __ftou(float in %o0): to unsigned */
static uint32_t t___dtou(CPU *C)
{
    uint64_t u = ((uint64_t)A(0) << 32) | A(1); double d; memcpy(&d, &u, 8);
    RETURN(d <= 0 ? 0u : d >= 4294967295.0 ? 0xffffffffu : (uint32_t)d);
}
static uint32_t t___ftou(CPU *C)
{
    uint32_t u = A(0); float f; memcpy(&f, &u, 4);
    RETURN(f <= 0 ? 0u : f >= 4294967295.0f ? 0xffffffffu : (uint32_t)f);
}
static uint32_t t___assert(CPU *C)
{
    rt_log("assertion failed: %s, file %s, line %u", gstr(A(0)), gstr(A(1)), A(2));
    rt_fatal(C, "guest assertion failed");
    RETURN(0);
}
/* libthread entry points of a single-threaded program */
static uint32_t t__thr_self(CPU *C) { RETURN(1); }
static uint32_t t__cond_ok(CPU *C) { RETURN(0); }
static uint32_t t__write(CPU *C) { ssize_t r = write(SA(0), G2H(A(1)), A(2)); if (r < 0) return fail_errno(C, errno); RETURN(r); }
static uint32_t t_memmove(CPU *C) { if (A(2)) memmove(G2H(A(0)), G2H(A(1)), A(2)); RETURN(A(0)); }
static uint32_t t_authdes_create(CPU *C) { RETURN(0); }
static uint32_t t_xdrmem_create(CPU *C) { memset(G2H(A(0)), 0, 24); RETURN(0); }
static uint32_t t_dlopen(CPU *C)
{
    /* PPCR uses dlopen on already-loaded guest ELF objects as a handle for its
       incremental-loader bookkeeping; the translated executable itself is already
       resident, so a nonzero cookie is sufficient for the base export path. */
    static uint32_t next_handle = 0x44000000;
    RETURN(next_handle += 0x1000);
}
extern const uint32_t rt_nsym;
extern const struct rt_sym rt_syms[];
extern const uint32_t rt_nimp;
extern const struct rt_imp { uint32_t pc; const char *name; } rt_imps[];
rt_thunk_fn rt_find_libc_thunk(const char *name);

static int symeq(const char *a, const char *b)
{
    if (!strcmp(a, b)) return 1;
    /* SunOS a.out and ELF practice differ in the leading underscore. */
    if (a[0] == '_' && !strcmp(a + 1, b)) return 1;
    if (a[0] != '_' && !strcmp(b + (b[0] == '_'), a)) return 1;
    return 0;
}

static uint32_t t_dlsym(CPU *C)
{
    const char *name = A(1) ? gstr(A(1)) : "";
    for (uint32_t i = 0; i < rt_nsym; i++)
        if (rt_syms[i].name && symeq(rt_syms[i].name, name)) RETURN(rt_syms[i].pc);
    for (uint32_t i = 0; i < rt_nimp; i++)
        if (rt_imps[i].name && symeq(rt_imps[i].name, name)) RETURN(rt_imps[i].pc);
    /* PPCR asks dlsym for libc/compiler-support routines that its own executable
       never imported.  Give those routines private synthetic PLT addresses. */
    const char *tn = name;
    rt_thunk_fn th = rt_find_libc_thunk(tn);
    if (!th && name[0] == '_') {
        if (!strncmp(name, "_f", 2)) {   /* a.out _ftou is libc __ftou */
            char b[64]; snprintf(b, sizeof b, "_%s", name);
            th = rt_find_libc_thunk(b);
        }
        if (!th) th = rt_find_libc_thunk(name + 1);
    }
    if (!th && name[0] != '_') {
        char b[64]; snprintf(b, sizeof b, "_%s", name);
        th = rt_find_libc_thunk(b);
    }
    if (th) {
        static uint32_t next_syn;
        if (!next_syn) next_syn = rt_nimp ? rt_imps[0].pc + 4 : 0x3000;
        uint32_t pc = next_syn;
        next_syn += 12;
        rt_add_import(pc, th);
        if (rt_trace & TR_THUNKS) rt_log("dlsym(%s) = synthetic %x", name, pc);
        RETURN(pc);
    }
    if (rt_trace & TR_THUNKS) rt_log("dlsym(%s): not found", name);
    RETURN(0);
}
static uint32_t t_dlclose(CPU *C) { RETURN(0); }
static uint32_t t_dlerror(CPU *C)
{
    static uint32_t msg;
    if (!msg) { const char *m = "dynamic loading is not available"; msg = rt_gmalloc(strlen(m) + 1); strcpy((char *)G2H(msg), m); }
    RETURN(msg);
}
static uint32_t t_uname(CPU *C)
{
    struct utsname u;
    uname(&u);
    uint32_t b = A(0);
    memset(G2H(b), 0, 257 * 5);
    strcpy((char *)G2H(b), "SunOS");
    snprintf((char *)G2H(b + 257), 257, "%s", u.nodename);
    strcpy((char *)G2H(b + 514), "5.6");
    strcpy((char *)G2H(b + 771), "Generic_105181-05");
    strcpy((char *)G2H(b + 1028), "sun4u");
    RETURN(1);
}
static uint32_t t_tempnam(CPU *C)
{
    static unsigned seq;
    const char *d = A(0) ? gstr(A(0)) : NULL, *pf = A(1) ? gstr(A(1)) : "tmp";
    const char *t = getenv("TMPDIR");
    if (!d || access(d, W_OK)) d = t && *t ? t : "/tmp";
    char buf[1024];
    snprintf(buf, sizeof buf, "%s/%.5s%d%u", d, pf, (int)getpid(), ++seq);
    uint32_t g = rt_gmalloc(strlen(buf) + 1);
    strcpy((char *)G2H(g), buf);
    RETURN(g);
}
static uint32_t t_tmpnam(CPU *C)
{
    static uint32_t buf;
    static unsigned seq;
    char name[64];
    snprintf(name, sizeof name, "/tmp/gvx%x%x", (unsigned)getpid() & 0xffff, ++seq);
    uint32_t dst = A(0);
    if (!dst) {
        if (!buf) buf = rt_gmalloc(64);
        dst = buf;
    }
    strcpy((char *)G2H(dst), name);
    RETURN(dst);
}
static uint32_t t__cleanup(CPU *C) { fflush(NULL); RETURN(0); }
static uint32_t t_iov(CPU *C, int wr)
{
    struct iovec v[64];
    int n = SA(2) > 64 ? 64 : SA(2);
    for (int i = 0; i < n; i++) { v[i].iov_base = G2H(LD32(A(1) + 8 * i)); v[i].iov_len = LD32(A(1) + 8 * i + 4); }
    ssize_t r = wr ? writev(SA(0), v, n) : readv(SA(0), v, n);
    if (r < 0) return fail_errno(C, errno);
    RETURN(r);
}
static uint32_t t_readv(CPU *C) { return t_iov(C, 0); }
static uint32_t t_writev(CPU *C) { return t_iov(C, 1); }
static uint32_t t_ungetc(CPU *C) { FILE *f = hf(A(1)); RETURN(f ? ungetc((int)A(0), f) : -1); }
static uint32_t t_fdopen(CPU *C)
{
    FILE *f = fdopen(dup(SA(0)), gstr(A(1)));
    if (!f) return fail_null(C, errno);
    if (!extra_files) { extra_files = rt_gmalloc(16 * MAXF); memset(G2H(extra_files), 0, 16 * MAXF); }
    for (int s = 20; s < MAXF; s++) if (!hfile[s]) {
        hfile[s] = f;
        uint32_t g = gfp_of(s);
        memset(G2H(g), 0, 16);
        ST8(g + 12, 0x03); ST8(g + 13, SA(0) & 0xff);
        RETURN(g);
    }
    fclose(f);
    return fail_null(C, EMFILE);
}
/* wide characters: the C locale (Solaris wchar_t is 32 bits) */
static uint32_t t_mblen(CPU *C) { RETURN(A(0) ? (LDU8(A(0)) ? 1 : 0) : 0); }
static uint32_t t_mbtowc(CPU *C)
{
    if (!A(1)) RETURN(0);
    uint32_t c = LDU8(A(1));
    if (A(0)) ST32(A(0), c);
    RETURN(c ? 1 : 0);
}
static uint32_t t_wctomb(CPU *C) { if (!A(0)) RETURN(0); ST8(A(0), A(1) & 0xff); RETURN(1); }
static uint32_t t_mbstowcs(CPU *C)
{
    uint32_t n = 0;
    for (; n < A(2) || !A(0); n++) { uint32_t c = LDU8(A(1) + n); if (A(0)) ST32(A(0) + 4 * n, c); if (!c) break; }
    RETURN(n);
}
static uint32_t t_wcstombs(CPU *C)
{
    uint32_t n = 0;
    for (; n < A(2) || !A(0); n++) { uint32_t c = LD32(A(1) + 4 * n); if (A(0)) ST8(A(0) + n, c); if (!c) break; }
    RETURN(n);
}
static uint32_t t_wslen(CPU *C) { uint32_t n = 0; while (LD32(A(0) + 4 * n)) n++; RETURN(n); }
static uint32_t t_wscpy(CPU *C) { uint32_t i = 0, c; do { c = LD32(A(1) + 4 * i); ST32(A(0) + 4 * i, c); i++; } while (c); RETURN(A(0)); }
/* qsort with the guest's comparison function (insertion merge sort on a host copy) */
static uint32_t t_qsort(CPU *C)
{
    uint32_t base = A(0), n = A(1), sz = A(2), cmp = A(3);
    if (n < 2 || !sz) RETURN(0);
    uint32_t tmp = rt_gmalloc(sz);
    for (uint32_t i = 1; i < n; i++) {           /* binary insertion sort: stable, few calls */
        uint32_t lo = 0, hi = i;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if ((int32_t)rt_call_guest(C, cmp, 2, base + mid * sz, base + i * sz) <= 0) lo = mid + 1; else hi = mid;
        }
        if (lo == i) continue;
        memcpy(G2H(tmp), G2H(base + i * sz), sz);
        memmove(G2H(base + (lo + 1) * sz), G2H(base + lo * sz), (size_t)(i - lo) * sz);
        memcpy(G2H(base + lo * sz), G2H(tmp), sz);
    }
    rt_gfree(tmp);
    RETURN(0);
}
/* ftw (Solaris: _xftw(version, path, fn, depth)): fn(name, stat, flag) for the directory and
   then what is in it; flag FTW_F 0, FTW_D 1, FTW_DNR 2, FTW_NS 3; a nonzero result ends it */
void rt_put_stat(uint32_t a, struct stat *st);
static int ftw_walk(CPU *C, uint32_t gname, uint32_t gst, uint32_t fn)
{
    char b[4096];
    struct stat st;
    const char *hp = rt_path(gname, b, sizeof b);
    if (lstat(hp, &st) < 0) return (int)rt_call_guest(C, fn, 3, gname, gst, 3);
    rt_put_stat(gst, &st);
    if (!S_ISDIR(st.st_mode)) return (int)rt_call_guest(C, fn, 3, gname, gst, 0);
    DIR *d = opendir(hp);
    int r = (int)rt_call_guest(C, fn, 3, gname, gst, d ? 1 : 2);
    if (!d) return r;
    size_t n = strlen((char *)G2H(gname)), cap = 256;
    char (*names)[256] = malloc(cap * 256);
    size_t cnt = 0;
    for (struct dirent *de; (de = readdir(d)); ) {      /* (the callback may remove entries) */
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (cnt == cap) names = realloc(names, (cap *= 2) * 256);
        snprintf(names[cnt++], 256, "%s", de->d_name);
    }
    closedir(d);
    for (size_t i = 0; i < cnt && !r; i++) {
        uint32_t g = rt_gmalloc((uint32_t)(n + strlen(names[i]) + 2));
        sprintf((char *)G2H(g), "%s/%s", (char *)G2H(gname), names[i]);
        r = ftw_walk(C, g, gst, fn);
        rt_gfree(g);
    }
    free(names);
    return r;
}
static uint32_t t__xftw(CPU *C)
{
    uint32_t gst = rt_gmalloc(256);
    int r = ftw_walk(C, A(1), gst, A(2));
    rt_gfree(gst);
    RETURN((uint32_t)r);
}
static uint32_t t_wait3(CPU *C)
{
    int st;
    pid_t p = waitpid(-1, &st, (A(1) & 0x40) ? WNOHANG : 0);   /* Solaris WNOHANG 0x40 */
    if (p < 0) return fail_errno(C, errno);
    if (A(0) && p > 0) ST32(A(0), (WIFEXITED(st) ? WEXITSTATUS(st) << 8 : 0) | (WIFSIGNALED(st) ? linux2sol_sig(WTERMSIG(st)) : 0));
    RETURN(p);
}

/* waitid(idtype, id, siginfo_t *, options): Solaris idtype P_PID 0, P_PGID 2, P_ALL 7;
   options WEXITED 1, WTRAPPED 2, WSTOPPED 4, WCONTINUED 8, WNOHANG 0x40, WNOWAIT 0x80;
   siginfo {si_signo, si_code, si_errno, si_pid @12, _cld {utime @16, status @20, stime @24}} */
static uint32_t t_waitid(CPU *C)
{
    uint32_t idt = A(0), id = A(1), sip = A(2), o = A(3);
    idtype_t lt = idt == 0 ? P_PID : idt == 2 ? P_PGID : P_ALL;
    int lo = (o & 1 ? WEXITED : 0) | (o & 6 ? WSTOPPED : 0) | (o & 8 ? WCONTINUED : 0) |
             (o & 0x40 ? WNOHANG : 0) | (o & 0x80 ? WNOWAIT : 0);
    siginfo_t si;
    memset(&si, 0, sizeof si);
    if (waitid(lt, id, &si, lo) < 0) return fail_errno(C, errno);
    if (sip) {
        memset(G2H(sip), 0, 128);
        if (si.si_pid) {
            ST32(sip, linux2sol_sig(si.si_signo));
            ST32(sip + 4, si.si_code);   /* CLD_* codes are the same */
            ST32(sip + 12, si.si_pid);
            ST32(sip + 20, si.si_code == CLD_KILLED || si.si_code == CLD_DUMPED ? (uint32_t)linux2sol_sig(si.si_status)
                                                                                  : (uint32_t)si.si_status);
        }
    }
    RETURN(0);
}

/* ------------------------------------------------------------------ FLEXlm Y2K fix */
/* FLEXlm 2.x l_date(char *expdate) checks a FEATURE expiration date "d-mon-y".  The
 * original takes a 2-digit year literally (05 -> 1905), so every expiring license written
 * with a 2-digit year after 1999 is reported expired (LM_LONGGONE).  This replacement keeps
 * its semantics (year 0 = permanent, 4-digit years, LM_BADDATE/LM_LONGGONE in
 * lm_cur_job->lm_errno) and windows 2-digit years: 00-69 -> 20xx, 70-99 -> 19xx.
 * sparc2c substitutes it for the guest l_date (see OVERRIDES in sparc2c.py). */
static uint32_t guest_sym(const char *n)
{
    extern const uint32_t rt_nsym;
    extern const struct rt_sym rt_syms[];
    for (uint32_t i = 0; i < rt_nsym; i++) if (!strcmp(rt_syms[i].name, n)) return rt_syms[i].pc;
    return 0;
}
static uint32_t flexlm_err(int e)
{
    static uint32_t cur_job;
    if (!cur_job) cur_job = guest_sym("lm_cur_job");
    uint32_t job = cur_job ? LD32(cur_job) : 0;
    if (job) { ST32(job + 0xc, (uint32_t)e); ST32(job + 0x10, 0); }
    return (uint32_t)e;
}
static uint32_t t_flexlm_l_date(CPU *C)
{
    static const char *mons[] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    const char *s = gstr(A(0));
    int day = 0, year = 0, m = -1;
    char mon[64] = "";
    int n = sscanf(s, "%d-%63[^-]-%d", &day, mon, &year);
    if (n == 3 && year == 0) RETURN(0);                  /* permanent */
    if (n != 3) RETURN(flexlm_err(-11));                 /* LM_BADDATE */
    if (year >= 1900) year -= 1900;
    else if (year < 70) year += 100;                     /* Y2K: 2-digit years 00-69 are 20xx */
    for (char *q = mon; *q; q++) *q = tolower((unsigned char)*q);
    for (int i = 0; i < 12; i++) if (!strcmp(mon, mons[i])) m = i;
    if (m < 0) RETURN(flexlm_err(-11));
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    long today = tmv.tm_year * 372L + tmv.tm_mon * 31L + tmv.tm_mday;
    long exp = year * 372L + m * 31L + day;
    if (rt_trace & TR_THUNKS) rt_log("l_date(\"%s\"): expires %04d-%02d-%02d -> %s", s, year + 1900, m + 1, day, today <= exp ? "valid" : "expired");
    if (today <= exp) RETURN(0);
    RETURN(flexlm_err(-10));                              /* LM_LONGGONE */
}

/* GVX license broker (gvx.initiator) visibility: every checkout it performs for
 * GlobalView is logged with its FLEXlm result, and the broker's grace fallback (a failed
 * checkout is accepted for 6 days after installation) is logged loudly when used. */
static const char *flexlm_errname(int e)
{
    switch (e) {
    case 0: return "ok";
    case -1: return "LM_NOCONFFILE (no license file)";
    case -2: return "LM_BADFILE (bad license file)";
    case -3: return "LM_NOSERVER (cannot reach license server)";
    case -4: return "LM_MAXUSERS (all licenses in use)";
    case -5: return "LM_NOFEATURE (no such feature)";
    case -8: return "LM_BADCODE (license key invalid)";
    case -9: return "LM_NOTTHISHOST (wrong hostid)";
    case -10: return "LM_LONGGONE (license expired)";
    case -11: return "LM_BADDATE (bad date in license)";
    case -21: return "LM_OLDVER (version too old)";
    case -31: return "LM_NOTSTARTED (start date in the future)";
    default: return "FLEXlm error";
    }
}
void rt_hook_lm_checkout_demo(CPU *C, uint32_t pc)
{
    (void)pc;
    int r = (int32_t)C->w[0];
    if (r == -5) rt_log("license: no GVX_demo feature in the license file -> full (non-demo) product");
    else rt_log("license: checkout GVX_demo -> %d %s", r, flexlm_errname(r));
}
void rt_hook_lm_checkout(CPU *C, uint32_t pc)
{
    (void)pc;
    int r = (int32_t)C->w[0];
    rt_log("license: checkout %s -> %d %s", gstr(C->w[16]), r, flexlm_errname(r));
}
static uint32_t t_gvx_timeStamp(CPU *C)
{
    /* original: if time() < installationTime + 6 days, *status = 0 (accept failed checkout) */
    static uint32_t inst_sym;
    if (!inst_sym) inst_sym = guest_sym("installationTime");
    uint32_t inst = inst_sym ? LD32(inst_sym) : 0;
    uint32_t now = (uint32_t)time(NULL);
    int st = (int32_t)LD32(A(0));
    if ((int32_t)now < (int32_t)(inst + 0x7e900)) {
        rt_log("license: WARNING checkout failed (%d %s) - accepted under the 6-day post-install GRACE PERIOD "
               "(ends %u, now %u)", st, flexlm_errname(st), inst + 0x7e900, now);
        ST32(A(0), 0);
    } else
        rt_log("license: checkout failed (%d %s); grace period over - feature refused", st, flexlm_errname(st));
    RETURN(0);
}

/* shutdown(2) does not wait for output space, but PCR retries retryable shutdown
 * errors behind its output-readiness order.  On command channels whose peer has stopped
 * draining, that can suspend teardown indefinitely.  Use the original descriptor-transfer
 * machinery and shutdown worker, but make the result final instead of turning shutdown
 * into a peer-liveness rendezvous. */
static uint32_t t_pcr_XR_Shutdown(CPU *C)
{
    static uint32_t dofd, worker;
    if (!dofd) {
        dofd = guest_sym("XR_UIODoWithFDEAndFDC");
        worker = guest_sym("XR_ShutdownWorker");
    }
    if (!dofd || !worker) RETURN(-1);
    uint32_t how = A(1);
    A(1) = 0;          /* no output-readiness wait */
    A(2) = worker;
    A(3) = how;
    A(4) = 0;
    return dofd;       /* tail-call XR_UIODoWithFDEAndFDC with the caller's return address */
}

/* ------------------------------------------------------------------ registry */
/* getopt(argc, argv, optstring) with the program's copy-relocated optarg/optind/opterr/optopt */
static uint32_t optarg_addr, optind_addr, opterr_addr, optopt_addr;
static uint32_t t_getopt(CPU *C)
{
    static int sp = 1, own_ind = 1;   /* optind of a program that does not reference it */
    int argc = (int)A(0);
    uint32_t argv = A(1);
    const char *opts = (const char *)G2H(A(2));
    int ind = optind_addr ? (int)LD32(optind_addr) : own_ind;
    if (sp == 1) {
        if (ind >= argc || !LD32(argv + 4 * ind)) RETURN(-1);
        const char *a = (const char *)G2H(LD32(argv + 4 * ind));
        if (a[0] != '-' || a[1] == 0) RETURN(-1);
        if (!strcmp(a, "--")) { if (optind_addr) ST32(optind_addr, ind + 1); own_ind = ind + 1; RETURN(-1); }
    }
    uint32_t argp = LD32(argv + 4 * ind);
    const char *a = (const char *)G2H(argp);
    int c = (unsigned char)a[sp];
    if (optopt_addr) ST32(optopt_addr, c);
    const char *o = c == ':' ? NULL : strchr(opts, c);
    int err = !opterr_addr || LD32(opterr_addr);
    if (!o) {
        if (err && opts[0] != ':') fprintf(stderr, "%s: illegal option -- %c\n", (const char *)G2H(LD32(argv)), c);
        if (!a[++sp]) { ind++; sp = 1; }
        if (optind_addr) ST32(optind_addr, ind);
        own_ind = ind;
        RETURN('?');
    }
    if (o[1] == ':') {
        if (a[sp + 1]) { if (optarg_addr) ST32(optarg_addr, argp + sp + 1); ind++; }
        else if (++ind >= argc) {
            if (err && opts[0] != ':')
                fprintf(stderr, "%s: option requires an argument -- %c\n", (const char *)G2H(LD32(argv)), c);
            sp = 1;
            if (optind_addr) ST32(optind_addr, ind);
            own_ind = ind;
            RETURN(opts[0] == ':' ? ':' : '?');
        } else { if (optarg_addr) ST32(optarg_addr, LD32(argv + 4 * ind)); ind++; }
        sp = 1;
    } else {
        if (!a[++sp]) { sp = 1; ind++; }
        if (optarg_addr) ST32(optarg_addr, 0);
    }
    if (optind_addr) ST32(optind_addr, ind);
    own_ind = ind;
    RETURN(c);
}


/* ------------------------------------------------------------------ for the XNS File Service */
/* (the SDS File Service: the Siemens BS5800 Courier server and its tools) */

/* message catalogs: the Solaris gencat format (magic 0xff88ff89; set headers {set, nmsgs,
   first message header}, message headers {msg, len, offset}).  catopen(name): a name with
   a '/' is the file, else $NLSPATH (%N the name, %L/%l the language: C) */
#include <sys/ipc.h>
#include <sys/msg.h>
#include <limits.h>
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
struct gcat { uint8_t *d; size_t n; uint32_t strs[64][128]; };
static struct gcat *gcats[16];
static uint32_t t_catopen(CPU *C)
{
    const char *name = gstr(A(0));
    char cand[8][1024]; int nc = 0;
    if (strchr(name, '/')) snprintf(cand[nc++], 1024, "%s", name);
    else {
        const char *np = getenv("NLSPATH");
        char spec[2048];
        snprintf(spec, sizeof spec, "%s:/usr/lib/locale/C/LC_MESSAGES/%%N", np && *np ? np : "");
        for (char *t = strtok(spec, ":"); t && nc < 8; t = strtok(NULL, ":")) {
            char *o = cand[nc]; size_t k = 0;
            for (const char *p = t; *p && k < 1000; p++) {
                if (*p == '%' && p[1]) {
                    p++;
                    const char *r = *p == 'N' ? name : (*p == 'L' || *p == 'l') ? "C" : *p == '%' ? "%" : "";
                    while (*r && k < 1000) o[k++] = *r++;
                } else o[k++] = *p;
            }
            o[k] = 0;
            if (k) nc++;
        }
        /* the BS5800 tools look up their catalogs by name beside them ($NLSPATH is a directory) */
        if (np && *np && nc < 8 && !strchr(np, '%')) snprintf(cand[nc++], 1024, "%s/%s", np, name);
    }
    for (int i = 0; i < nc; i++) {
        char hb[4096];
        const char *hp = cand[i][0] == '/' ? rt_hpath(cand[i], hb, sizeof hb) : cand[i];
        FILE *f = fopen(hp, "rb");
        if (!f) continue;
        struct gcat *c = calloc(1, sizeof *c);
        fseek(f, 0, SEEK_END); c->n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
        c->d = malloc(c->n + 1);
        if (fread(c->d, 1, c->n, f) != c->n) c->n = 0;
        fclose(f);
        if (c->n < 20 || be32(c->d) != 0xff88ff89u) { free(c->d); free(c); continue; }
        for (int h = 0; h < 16; h++) if (!gcats[h]) { gcats[h] = c; RETURN(h + 1); }
        free(c->d); free(c);
        break;
    }
    set_gerrno(2);
    RETURN(-1);
}
static uint32_t t_catgets(CPU *C)
{
    int h = SA(0) - 1, set = SA(1), num = SA(2);
    uint32_t dflt = A(3);
    if (h < 0 || h >= 16 || !gcats[h]) RETURN(dflt);
    struct gcat *c = gcats[h];
    if (set > 0 && set < 64 && num > 0 && num < 128 && c->strs[set][num]) RETURN(c->strs[set][num]);
    /* (both offsets count from the end of the 20-byte file header) */
    uint32_t nsets = be32(c->d + 4), off_mh = 20 + be32(c->d + 12), off_msg = 20 + be32(c->d + 16);
    for (uint32_t s = 0; s < nsets && 20 + 12 * (s + 1) <= c->n; s++) {
        const uint8_t *sh = c->d + 20 + 12 * s;
        if ((int)be32(sh) != set) continue;
        uint32_t nm = be32(sh + 4), first = be32(sh + 8);
        for (uint32_t m = 0; m < nm; m++) {
            size_t o = off_mh + 12 * (first + m);
            if (o + 12 > c->n) break;
            const uint8_t *mh = c->d + o;
            if ((int)be32(mh) != num) continue;
            uint32_t len = be32(mh + 4), mo = off_msg + be32(mh + 8);
            if (mo + len > c->n) break;
            char *s2 = malloc(len + 1);
            memcpy(s2, c->d + mo, len); s2[len] = 0;
            uint32_t g = gstrdup(s2);
            free(s2);
            if (set > 0 && set < 64 && num > 0 && num < 128) c->strs[set][num] = g;
            RETURN(g);
        }
    }
    RETURN(dflt);
}
static uint32_t t_catclose(CPU *C)
{
    int h = SA(0) - 1;
    if (h >= 0 && h < 16 && gcats[h]) { free(gcats[h]->d); free(gcats[h]); gcats[h] = 0; }
    RETURN(0);
}

/* popen/pclose: the command runs as system() runs it (sh -c, through rt_host_exec) */
static pid_t popen_pid[MAXF];
static uint32_t t_popen(CPU *C)
{
    const char *cmd = gstr(A(0)), *mode = gstr(A(1));
    int rd = mode[0] == 'r', p[2];
    if (pipe(p) < 0) return fail_null(C, errno);
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return fail_null(C, errno); }
    if (pid == 0) {
        if (rd) { dup2(p[1], 1); } else { dup2(p[0], 0); }
        close(p[0]); close(p[1]);
        char *av[] = {"sh", "-c", (char *)cmd, 0};
        rt_host_exec(rt_sol_exec_path("/bin/sh"), av, host_env_from_guest());
        _exit(127);
    }
    int keep = rd ? p[0] : p[1];
    close(rd ? p[1] : p[0]);
    FILE *f = fdopen(keep, rd ? "r" : "w");
    if (!f) { close(keep); return fail_null(C, errno); }
    if (!extra_files) { extra_files = rt_gmalloc(16 * MAXF); memset(G2H(extra_files), 0, 16 * MAXF); }
    for (int s = 20; s < MAXF; s++) if (!hfile[s]) {
        hfile[s] = f; popen_pid[s] = pid;
        uint32_t g = gfp_of(s);
        memset(G2H(g), 0, 16);
        ST8(g + 12, rd ? 0x01 : 0x02); ST8(g + 13, keep & 0xff);
        RETURN(g);
    }
    fclose(f);
    return fail_null(C, EMFILE);
}
static uint32_t t_pclose(CPU *C)
{
    int s = fslot(A(0));
    if (s < 20 || s >= MAXF || !hfile[s] || !popen_pid[s]) RETURN(-1);
    fclose(hfile[s]); hfile[s] = 0;
    int st = 0;
    pid_t pid = popen_pid[s]; popen_pid[s] = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) ;
    RETURN(st);
}

/* execvp/execlp: the PATH of the program's environment */
static uint32_t exec_path_search(CPU *C, const char *file, char **argv)
{
    char b[4096];
    if (strchr(file, '/')) {
        rt_host_exec(rt_sol_exec_path(rt_hpath(file, b, sizeof b)), argv, host_env_from_guest());
        return fail_errno(C, errno);
    }
    char **env = host_env_from_guest();
    const char *path = "/usr/bin:/bin";
    for (int i = 0; env[i]; i++) if (!strncmp(env[i], "PATH=", 5)) { path = env[i] + 5; break; }
    char pc[4096];
    snprintf(pc, sizeof pc, "%s", path);
    for (char *d = pc, *e; d; d = e) {
        e = strchr(d, ':'); if (e) *e++ = 0;
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", *d ? d : ".", file);
        const char *hp = rt_hpath(full, b, sizeof b);
        if (access(hp, X_OK) == 0) {
            rt_host_exec(rt_sol_exec_path(hp), argv, env);
            return fail_errno(C, errno);
        }
    }
    return fail_errno(C, ENOENT);
}
static uint32_t t_execvp(CPU *C)
{
    char *argv[256];
    int i;
    for (i = 0; i < 255 && LD32(A(1) + 4 * i); i++) argv[i] = (char *)gstr(LD32(A(1) + 4 * i));
    argv[i] = 0;
    return exec_path_search(C, gstr(A(0)), argv);
}
static uint32_t t_execlp(CPU *C)
{
    char *argv[256];
    int i;
    for (i = 0; i < 255; i++) { uint32_t a = garg(C, 1 + i); if (!a) break; argv[i] = (char *)gstr(a); }
    argv[i] = 0;
    return exec_path_search(C, gstr(A(0)), argv);
}

/* telldir/seekdir on the directories of opendir */
static uint32_t t_telldir(CPU *C)
{
    uint32_t i = LD32(A(0));
    RETURN(i < 256 && hdir[i] ? (uint32_t)telldir(hdir[i]) : (uint32_t)-1);
}
static uint32_t t_seekdir(CPU *C)
{
    uint32_t i = LD32(A(0));
    if (i < 256 && hdir[i]) seekdir(hdir[i], (long)(int32_t)A(1));
    RETURN(0);
}

/* ndbm: a key/value file of its own (<file>.db: records of key length, value length, key,
   value), read whole and rewritten by every change.  The File Service keeps small tables in
   it.  datum results are returned like a struct (caller's [%sp+64]).  The handle is a guest
   DBM whose first words are dbm_dirf and dbm_pagf, as the File Service locks the database
   with fcntl on dbm_pagf: the descriptor of <file>.pag, an empty file that is never replaced.
   Another process may have rewritten the file, so it is read again when it has changed. */
struct dbent { uint8_t *k, *v; uint32_t kl, vl; };
struct gdbm { char path[2048]; struct dbent *e; int n, cap, it, ro, fd; uint32_t g; struct timespec mt; off_t sz; ino_t ino; };
static struct gdbm *gdbms[32];
static void dbm_save(struct gdbm *d)
{
    if (d->ro) return;
    char tmp[2100];
    snprintf(tmp, sizeof tmp, "%s.%d", d->path, (int)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    for (int i = 0; i < d->n; i++) {
        uint8_t h[8] = {d->e[i].kl >> 24, d->e[i].kl >> 16, d->e[i].kl >> 8, d->e[i].kl,
                        d->e[i].vl >> 24, d->e[i].vl >> 16, d->e[i].vl >> 8, d->e[i].vl};
        fwrite(h, 1, 8, f); fwrite(d->e[i].k, 1, d->e[i].kl, f); fwrite(d->e[i].v, 1, d->e[i].vl, f);
    }
    fclose(f);
    rename(tmp, d->path);
    struct stat st;
    if (!stat(d->path, &st)) { d->ino = st.st_ino; d->sz = st.st_size; d->mt = st.st_mtim; }
}
static int dbm_find(struct gdbm *d, const uint8_t *k, uint32_t kl)
{
    for (int i = 0; i < d->n; i++) if (d->e[i].kl == kl && !memcmp(d->e[i].k, k, kl)) return i;
    return -1;
}
static void dbm_load(struct gdbm *d)
{
    struct stat st;
    if (stat(d->path, &st) < 0) return;
    if (st.st_ino == d->ino && st.st_size == d->sz && st.st_mtim.tv_sec == d->mt.tv_sec && st.st_mtim.tv_nsec == d->mt.tv_nsec) return;
    FILE *f = fopen(d->path, "rb");
    if (!f) return;
    for (int i = 0; i < d->n; i++) { free(d->e[i].k); free(d->e[i].v); }
    d->n = 0; d->ino = st.st_ino; d->sz = st.st_size; d->mt = st.st_mtim;
    uint8_t h[8];
    while (fread(h, 1, 8, f) == 8) {
        uint32_t kl = (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3], vl = (uint32_t)h[4] << 24 | h[5] << 16 | h[6] << 8 | h[7];
        if (d->n == d->cap) { d->cap = d->cap ? 2 * d->cap : 64; d->e = realloc(d->e, d->cap * sizeof *d->e); }
        struct dbent *e = &d->e[d->n];
        e->k = malloc(kl + 1); e->v = malloc(vl + 1); e->kl = kl; e->vl = vl;
        if (fread(e->k, 1, kl, f) != kl || fread(e->v, 1, vl, f) != vl) { free(e->k); free(e->v); break; }
        d->n++;
    }
    fclose(f);
}
static struct gdbm *dbm_of(uint32_t h)
{
    for (int i = 0; h && i < 32; i++) if (gdbms[i] && gdbms[i]->g == h) { dbm_load(gdbms[i]); return gdbms[i]; }
    return NULL;
}
static uint32_t datum_ret(CPU *C, const uint8_t *p, uint32_t n)
{
    uint32_t dest = LD32(C->w[6] + 64), gp = 0;
    if (p) { gp = rt_gmalloc(n + 1); memcpy(G2H(gp), p, n); ST8(gp + n, 0); }
    if (dest) { ST32(dest, gp); ST32(dest + 4, p ? n : 0); }
    C->w[0] = dest;
    return C->w[7] + 12;
}
static uint32_t t_dbm_open(CPU *C)
{
    char gp[2048], hb[4096];
    snprintf(gp, sizeof gp, "%s.db", gstr(A(0)));
    int fl = SA(1);
    const char *hp = rt_hpath(gp, hb, sizeof hb);
    char pag[4100];
    if (access(hp, F_OK) < 0) {
        if (!(fl & 0x100 /* O_CREAT */)) return fail_null(C, ENOENT);
        int fd = open(hp, O_WRONLY | O_CREAT, SA(2) & 0777);
        if (fd < 0) return fail_null(C, errno);
        close(fd);
    }
    snprintf(pag, sizeof pag, "%.*s.pag", (int)strlen(hp) - 3, hp);
    int fd = open(pag, O_RDWR | O_CREAT, 0666);
    if (fd < 0) fd = open(pag, O_RDONLY);
    if (fd < 0) return fail_null(C, errno);
    struct gdbm *d = calloc(1, sizeof *d);
    snprintf(d->path, sizeof d->path, "%s", hp);
    d->ro = (fl & 3) == 0; d->fd = fd;
    for (int i = 0; i < 32; i++) if (!gdbms[i]) {
        gdbms[i] = d; d->g = rt_gmalloc(64);
        memset(G2H(d->g), 0, 64); ST32(d->g, (uint32_t)fd); ST32(d->g + 4, (uint32_t)fd);
        dbm_load(d);
        RETURN(d->g);
    }
    close(fd); free(d);
    return fail_null(C, EMFILE);
}
static uint32_t t_dbm_close(CPU *C)
{
    struct gdbm *d = dbm_of(A(0));
    if (!d) RETURN(0);
    for (int i = 0; i < d->n; i++) { free(d->e[i].k); free(d->e[i].v); }
    for (int i = 0; i < 32; i++) if (gdbms[i] == d) gdbms[i] = 0;
    close(d->fd); rt_gfree(d->g); free(d->e); free(d);
    RETURN(0);
}
static uint32_t t_dbm_fetch(CPU *C)
{
    struct gdbm *d = dbm_of(A(0));
    int i = d ? dbm_find(d, G2H(LD32(A(1))), LD32(A(1) + 4)) : -1;
    return i < 0 ? datum_ret(C, NULL, 0) : datum_ret(C, d->e[i].v, d->e[i].vl);
}
static uint32_t t_dbm_store(CPU *C)
{
    struct gdbm *d = dbm_of(A(0));
    if (!d || d->ro) RETURN(-1);
    uint32_t kl = LD32(A(1) + 4), vl = LD32(A(2) + 4);
    const uint8_t *k = G2H(LD32(A(1))), *v = G2H(LD32(A(2)));
    int i = dbm_find(d, k, kl);
    if (i >= 0 && A(3) == 0 /* DBM_INSERT */) RETURN(1);
    if (i < 0) {
        if (d->n == d->cap) { d->cap = d->cap ? 2 * d->cap : 64; d->e = realloc(d->e, d->cap * sizeof *d->e); }
        i = d->n++;
        d->e[i].k = malloc(kl + 1); memcpy(d->e[i].k, k, kl); d->e[i].kl = kl;
    } else free(d->e[i].v);
    d->e[i].v = malloc(vl + 1); memcpy(d->e[i].v, v, vl); d->e[i].vl = vl;
    dbm_save(d);
    RETURN(0);
}
static uint32_t t_dbm_delete(CPU *C)
{
    struct gdbm *d = dbm_of(A(0));
    int i = d ? dbm_find(d, G2H(LD32(A(1))), LD32(A(1) + 4)) : -1;
    if (i < 0) RETURN(-1);
    free(d->e[i].k); free(d->e[i].v);
    d->e[i] = d->e[--d->n];
    dbm_save(d);
    RETURN(0);
}
static uint32_t t_dbm_firstkey(CPU *C)
{
    struct gdbm *d = dbm_of(A(0));
    if (!d || !d->n) return datum_ret(C, NULL, 0);
    d->it = 1;
    return datum_ret(C, d->e[0].k, d->e[0].kl);
}
static uint32_t t_dbm_nextkey(CPU *C)
{
    struct gdbm *d = dbm_of(A(0));
    if (!d || d->it >= d->n) return datum_ret(C, NULL, 0);
    int i = d->it++;
    return datum_ret(C, d->e[i].k, d->e[i].kl);
}

/* msgsnd: a Solaris message (4-byte mtype) to the host's queue (a long mtype) */
static uint32_t t_msgsnd(CPU *C)
{
    uint32_t sz = A(2);
    struct { long mtype; char mtext[8192]; } m;
    if (sz > sizeof m.mtext) return fail_errno(C, EINVAL);
    m.mtype = (int32_t)LD32(A(1));
    memcpy(m.mtext, G2H(A(1) + 4), sz);
    int fl = (SA(3) & 04000) ? IPC_NOWAIT : 0;
    if (msgsnd(SA(0), &m, sz, fl) < 0) return fail_errno(C, errno);
    RETURN(0);
}
/* msgget, msgrcv, msgctl (setty, the Services Executive's terminal interface): the host's
   queues; the IPC_CREAT/IPC_EXCL/IPC_NOWAIT/MSG_NOERROR bits are the same on Solaris */
static uint32_t t_msgget(CPU *C)
{
    int r = msgget((key_t)SA(0), SA(1) & 07777);
    if (r < 0) return fail_errno(C, errno);
    RETURN(r);
}
static uint32_t t_msgrcv(CPU *C)
{
    uint32_t sz = A(2);
    struct { long mtype; char mtext[8192]; } m;
    if (sz > sizeof m.mtext) sz = sizeof m.mtext;
    int fl = ((SA(4) & 04000) ? IPC_NOWAIT : 0) | ((SA(4) & 010000) ? MSG_NOERROR : 0);
    long r = msgrcv(SA(0), &m, sz, (long)SA(3), fl);
    if (r < 0) return fail_errno(C, errno);
    ST32(A(1), (uint32_t)m.mtype);
    memcpy(G2H(A(1) + 4), m.mtext, r);
    RETURN(r);
}
static uint32_t t_msgctl(CPU *C)
{
    if (SA(1) != 10) return fail_errno(C, EINVAL);     /* only IPC_RMID */
    if (msgctl(SA(0), IPC_RMID, NULL) < 0) return fail_errno(C, errno);
    RETURN(0);
}
/* pathconf: Solaris names (_PC_LINK_MAX 1 .. _PC_VDISABLE 9) */
static uint32_t t_pathconf(CPU *C)
{
    static const int map[] = {0, _PC_LINK_MAX, _PC_MAX_CANON, _PC_MAX_INPUT, _PC_NAME_MAX, _PC_PATH_MAX,
                              _PC_PIPE_BUF, _PC_CHOWN_RESTRICTED, _PC_NO_TRUNC, _PC_VDISABLE};
    int n = SA(1);
    if (n < 1 || n > 9) return fail_errno(C, EINVAL);
    char b[4096];
    long r = pathconf(rt_path(A(0), b, sizeof b), map[n]);
    if (r < 0 && errno) return fail_errno(C, errno);
    RETURN((uint32_t)r);
}
static uint32_t t_fpathconf(CPU *C)
{
    static const int map[] = {0, _PC_LINK_MAX, _PC_MAX_CANON, _PC_MAX_INPUT, _PC_NAME_MAX, _PC_PATH_MAX,
                              _PC_PIPE_BUF, _PC_CHOWN_RESTRICTED, _PC_NO_TRUNC, _PC_VDISABLE};
    int n = SA(1);
    if (n < 1 || n > 9) return fail_errno(C, EINVAL);
    long r = fpathconf(SA(0), map[n]);
    if (r < 0 && errno) return fail_errno(C, errno);
    RETURN((uint32_t)r);
}
/* realpath: the Solaris path (the install root left out) */
static uint32_t t_realpath(CPU *C)
{
    char b[4096], r[PATH_MAX];
    if (!realpath(rt_path(A(0), b, sizeof b), r)) return fail_null(C, errno);
    const char *root = getenv("GVX_ROOT");
    const char *s = r;
    if (root && *root && !strncmp(r, root, strlen(root)) && r[strlen(root)] == '/') s = r + strlen(root);
    snprintf((char *)G2H(A(1)), 1024, "%s", s);
    RETURN(A(1));
}
/* sbrk: the program break of the brk system call */
static uint32_t t_sbrk(CPU *C)
{
    uint32_t old = rt_brk_cur;
    int32_t inc = SA(0);
    if (inc) {
        uint32_t pc = C->w[7] + 8, o7 = C->w[7];
        C->w[0] = old + (uint32_t)inc;
        if (sysc(C, 17, NULL) < 0) { C->w[7] = o7; C->w[0] = (uint32_t)-1; return pc; }
        C->w[7] = o7;
    }
    RETURN(old);
}
static uint32_t t_strncasecmp(CPU *C) { RETURN(strncasecmp(gstr(A(0)), gstr(A(1)), A(2))); }
static uint32_t t_strspn(CPU *C) { RETURN(strspn(gstr(A(0)), gstr(A(1)))); }
static uint32_t t_endpwent(CPU *C) { RETURN(0); }

struct lthunk { const char *name; rt_thunk_fn fn; };
static const struct lthunk lthunks[] = {
#define T(n) {#n, t_##n}
    T(access), T(chdir), T(chmod), T(chroot), T(close), T(creat), T(dup), T(fchmod), T(fchown), T(fstat),
    T(fstatvfs), T(getdents), T(ioctl), T(link), T(lseek), T(lstat), T(mkdir), T(mknod), T(mprotect), T(munmap),
    T(open), T(poll), T(read), T(readlink), T(rename), T(rmdir), T(stat), T(statvfs), T(symlink), T(umask),
    T(unlink), T(utime), T(write), T(kill), T(getpid), T(getuid), T(getgid), T(setuid), T(setgid), T(alarm),
    T(sync), T(fcntl), T(getrlimit), T(setrlimit), T(sysinfo), T(getgroups), T(setgroups), T(profil), T(execve),
    T(lchown), T(sigaction), T(sigprocmask), T(sigsuspend), T(getppid), T(geteuid), T(getegid), T(fsync), T(pipe), T(fork),
    T(dup2), T(mmap), T(msync), T(setpgrp), T(getpgid), T(seteuid), T(setegid), T(truncate), T(ftruncate),
    T(lockf), T(getcwd), T(time), T(gettimeofday), T(settimeofday), T(adjtime), T(sleep), T(mount), T(umount),
    T(ttyname), T(sysconf), T(wait), T(waitpid), T(select), T(malloc), T(calloc), T(free), T(realloc),
    T(strlen), T(strcpy), T(strncpy), T(strcat), T(strncat), T(strcmp), T(strncmp), T(strcasecmp), T(strchr),
    T(strrchr), T(strpbrk), T(strstr), T(strdup), T(strtok), T(memcpy), T(memset), T(memcmp), T(bcopy), T(bzero),
    T(atoi), T(atol), T(abs), T(isascii), T(isspace), T(atof), T(__dtou), T(__ftou), T(__assert), T(_thr_self), {"_cond_signal", t__cond_ok}, {"_cond_wait", t__cond_ok}, T(_write), T(memmove), T(authdes_create), T(xdrmem_create), T(dlopen), T(dlsym), T(dlclose), T(dlerror), T(uname), T(tempnam), T(tmpnam), T(_cleanup), T(readv), T(writev), T(ungetc), T(fdopen), T(mblen), T(mbtowc), T(wctomb), T(mbstowcs), T(wcstombs), T(wslen), T(wscpy), T(qsort), T(strtol), T(tolower), T(toupper), T(getenv), T(putenv), T(fopen), T(fclose), T(fflush),
    T(fgets), T(fputs), T(puts), T(fputc), T(fgetc), T(fread), T(fwrite), T(fseek), T(ftell), T(fileno),
    T(fprintf), T(vfprintf), T(printf), T(sprintf), T(perror), T(sscanf), T(fscanf), T(localtime), T(gmtime), T(tzset),
    T(asctime), T(ctime), T(mktime), T(clock), T(getpwnam), T(getpwuid), T(getgrgid), T(gethostname), T(gethostbyname),
    T(gethostbyaddr), T(getservbyname), T(execv), T(execl), T(system), T(signal), T(sigrelse), T(setitimer),
    T(abort), T(XOpenDisplay), T(XCloseDisplay), T(XrmInitialize), T(XrmGetFileDatabase), T(XrmMergeDatabases),
    T(XrmGetResource), T(XrmParseCommand), T(XDefaultScreenOfDisplay), T(XCreateSimpleWindow),
    T(XCreateBitmapFromData), T(XCreateGC), T(XFreeGC), T(XSetForeground), T(XSetFont), T(XSetLineAttributes),
    T(XSetDashes), T(XDrawString), T(XMapWindow), T(XMoveWindow), T(XSelectInput), T(XListFonts),
    T(XLoadQueryFont), T(XTextWidth), T(XUnloadFont), T(XStringListToTextProperty), T(XSetWMProperties),
    T(XNextEvent), T(opendir), T(_xftw), T(readdir), T(closedir), T(flexlm_l_date), T(gvx_timeStamp), T(pcr_XR_Shutdown),
    T(getmsg), T(putmsg), T(pause), T(chown), T(setjmp), T(longjmp), T(sigemptyset), T(sigfillset), T(sigaddset),
    T(sigdelset), T(sigismember), T(rand), T(srand), T(setbuf), T(isupper), T(rewind), T(__flsbuf), T(ulimit),
    T(___errno), T(setlocale), T(vprintf), T(openlog), T(syslog), T(_thr_main), T(_thr_keycreate),
    T(_thr_setspecific), T(_thr_getspecific), T(_thr_sigsetmask), T(ether_hostton), T(yp_get_default_domain),
    T(yp_all), T(yperr_string), T(ypprot_err), T(strtod), T(wait3),
    T(acos), T(asin), T(atan), T(atan2), T(cos), T(sin), T(tan), T(cosh), T(sinh), T(tanh),
    T(exp), T(frexp), T(ldexp), T(log), T(log10), T(modf), T(pow), T(sqrt), T(ceil), T(fabs),
    T(floor), T(fmod), T(finite), T(isnand), T(erf), T(erfc), T(gamma), T(hypot), T(j0), T(j1),
    T(jn), T(lgamma), T(y0), T(y1), T(yn), T(acosh), T(asinh), T(atanh), T(fpclass),
    T(strerror), T(strftime), T(getgrnam), T(cfgetispeed), T(cfgetospeed), T(cfsetispeed), T(cfsetospeed),
    T(times), T(getlogin), T(getpgrp), T(mkfifo), T(fpathconf), T(getprotobyname), T(inet_netof), T(inet_makeaddr), T(yp_match),
    {"getopt", t_getopt}, {"sigset", t_sigset}, {"shmat", t_shmat}, {"shmctl", t_shmctl}, {"shmdt", t_shmdt},
    {"shmget", t_shmget}, {"semctl", t_semctl}, {"semget", t_semget}, {"semop", t_semop}, {"waitid", t_waitid}, {".stret1", t_stret}, {".stret2", t_stret}, {".stret4", t_stret}, {".stret8", t_stret},
    {"_mutex_init", t__mutex_op}, {"_mutex_lock", t__mutex_op}, {"_mutex_unlock", t__mutex_op},
    {"_setjmp", t_setjmp}, {"_longjmp", t_longjmp}, {"sigsetjmp", t_setjmp}, {"siglongjmp", t_longjmp},
    {".mul", t_mul}, {".umul", t_umul}, {".div", t_div}, {".rem", t_rem}, {".udiv", t_udiv}, {".urem", t_urem},
    {"__priocntl", t_priocntl}, {"__priocntlset", t_priocntl}, {"putc", t_fputc}, {"getc", t_fgetc},
    {"_filbuf", t_fgetc}, {"__filbuf", t_fgetc},
    T(catopen), T(catgets), T(catclose), T(popen), T(pclose), T(execvp), T(execlp), T(telldir), T(seekdir),
    T(dbm_open), T(dbm_close), T(dbm_fetch), T(dbm_store), T(dbm_delete), T(dbm_firstkey), T(dbm_nextkey),
    T(msgsnd), T(msgget), T(msgrcv), T(msgctl), T(pathconf), T(realpath), T(sbrk), T(strncasecmp), T(strspn), T(endpwent),
#undef T
    {0, 0}};

rt_thunk_fn rt_find_tli_thunk(const char *name);
rt_thunk_fn rt_find_libc_thunk(const char *name)
{
    for (const struct lthunk *t = lthunks; t->name; t++)
        if (!strcmp(t->name, name)) return t->fn;
    return rt_find_tli_thunk(name);
}

void rt_libc_init(CPU *C)
{
    for (uint32_t i = 0; i < rt_ncopy; i++) {
        const struct rt_copy *c = &rt_copies[i];
        if (!strcmp(c->name, "_environ") || !strcmp(c->name, "environ")) environ_addr = c->addr;
        else if (!strcmp(c->name, "__iob")) {
            iob_base = c->addr;
            memset(G2H(iob_base), 0, c->size);
            for (int s = 0; s < 3; s++) { ST8(iob_base + 16 * s + 12, s == 0 ? 1 : s == 1 ? 2 : 6); ST8(iob_base + 16 * s + 13, s); }
            hfile[0] = stdin; hfile[1] = stdout; hfile[2] = stderr;
        } else if (!strcmp(c->name, "__ctype") || !strcmp(c->name, "_ctype")) init_ctype(c->addr);
        else if (!strcmp(c->name, "errno")) errno_addr = c->addr;
        else if (!strcmp(c->name, "optarg")) optarg_addr = c->addr;
        else if (!strcmp(c->name, "optind")) { optind_addr = c->addr; ST32(optind_addr, 1); }
        else if (!strcmp(c->name, "opterr")) { opterr_addr = c->addr; ST32(opterr_addr, 1); }
        else if (!strcmp(c->name, "optopt")) optopt_addr = c->addr;
        else if (!strcmp(c->name, "timezone")) tz_timezone = c->addr;
        else if (!strcmp(c->name, "altzone")) tz_altzone = c->addr;
        else if (!strcmp(c->name, "daylight")) tz_daylight = c->addr;
        else if (!strcmp(c->name, "tzname")) tz_tzname = c->addr;
    }
    (void)C;
}
