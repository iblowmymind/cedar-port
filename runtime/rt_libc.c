/*
 * rt_libc.c - Solaris 2.6 libc (and a little libX11) for dynamically linked SPARC
 * programs (gvx initiator, backstop_window, XIST/FlexLM helpers, filters...).
 *
 * Functions that are thin system-call wrappers in Solaris libc are implemented by
 * re-entering the Solaris system call layer (sol_syscall), so struct layouts, flag
 * values and errno are converted in exactly one place.  The rest (strings, stdio,
 * malloc, ctype, time, passwd...) operate directly on guest memory.
 */
#define _GNU_SOURCE
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <time.h>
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
static void set_gerrno(int solerr) { if (errno_addr) ST32(errno_addr, solerr); }
static uint32_t fail_errno(CPU *C, int e) { set_gerrno(linux2sol_errno(e)); RETURN(-1); }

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
static uint32_t t_msync(CPU *C) { RETURN(msync(G2H(A(0) & ~0xfffu), A(1) + (A(0) & 0xfff), MS_SYNC) < 0 ? -1 : 0); }
static uint32_t t_setpgrp(CPU *C) { uint32_t pc = C->w[7] + 8; C->w[0] = 1; sysc(C, 39, NULL); return pc; }
static uint32_t t_getpgid(CPU *C) { uint32_t pc = C->w[7] + 8; C->w[1] = C->w[0]; C->w[0] = 4; if (sysc(C, 39, NULL) < 0) C->w[0] = -1; return pc; }
static uint32_t t_seteuid(CPU *C) { if (seteuid(A(0)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_setegid(CPU *C) { if (setegid(A(0)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_truncate(CPU *C) { char b[4096]; if (truncate(rt_path(A(0), b, sizeof b), A(1)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_ftruncate(CPU *C) { if (ftruncate(SA(0), A(1)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_lockf(CPU *C) { if (lockf(SA(0), SA(1), SA(2)) < 0) return fail_errno(C, errno); RETURN(0); }
static uint32_t t_getcwd(CPU *C)
{
    char b[4096];
    if (!getcwd(b, sizeof b)) return fail_errno(C, errno);
    if (strlen(b) + 1 > A(1)) return fail_errno(C, ERANGE);
    strcpy((char *)G2H(A(0)), b);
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
    case 5: RETURN(SOL_NOFILE_CUR);
    case 6: case 7: RETURN(1);
    case 8: RETURN(199506);
    case 11: RETURN(8192);      /* PAGESIZE */
    case 14: case 15: RETURN(1);
    case 500: RETURN(sysconf(_SC_PHYS_PAGES) / 2);
    case 501: RETURN(sysconf(_SC_AVPHYS_PAGES) / 2);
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
    int r = select(n, g[0] ? &s[0] : NULL, g[1] ? &s[1] : NULL, g[2] ? &s[2] : NULL, tp);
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
static uint32_t freelist[32];   /* size classes: 16 << k */
static int sclass(uint32_t n) { int k = 0; while ((16u << k) < n + 8) k++; return k; }
uint32_t rt_gmalloc(uint32_t n)
{
    int k = sclass(n);
    if (k < 32 && freelist[k]) {
        uint32_t b = freelist[k];
        freelist[k] = LD32(b + 8);
        return b + 8;
    }
    uint32_t sz = k < 32 ? 16u << k : ((n + 8 + 4095) & ~4095u);
    if (heap_cur + sz > heap_end) {
        uint32_t chunk = sz > (16u << 20) ? sz : (16u << 20);
        uint32_t a = rt_find_free(chunk, 0xe0000000u, 1 << 16);
        if (!a || rt_map_fixed(a, chunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == (void *)-1)
            return 0;
        heap_cur = a; heap_end = a + chunk;
    }
    uint32_t b = heap_cur;
    heap_cur += sz;
    ST32(b, (uint32_t)k); ST32(b + 4, sz);
    return b + 8;
}
static void gfree(uint32_t p)
{
    if (!p) return;
    uint32_t b = p - 8, k = LD32(b);
    if (k < 32) { ST32(b + 8, freelist[k]); freelist[k] = b; }
}
static uint32_t gsize(uint32_t p) { return LD32(p - 8 + 4) - 8; }
static uint32_t gstrdup(const char *s) { uint32_t p = rt_gmalloc(strlen(s) + 1); strcpy((char *)G2H(p), s); return p; }
static uint32_t t_malloc(CPU *C) { uint32_t p = rt_gmalloc(A(0) ? A(0) : 1); if (!p) return fail_errno(C, ENOMEM); RETURN(p); }
static uint32_t t_calloc(CPU *C) { uint32_t n = A(0) * A(1), p = rt_gmalloc(n ? n : 1); if (p) memset(G2H(p), 0, n); RETURN(p); }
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
static uint32_t t_strcpy(CPU *C) { strcpy((char *)G2H(A(0)), gstr(A(1))); RETURN(A(0)); }
static uint32_t t_strncpy(CPU *C) { strncpy((char *)G2H(A(0)), gstr(A(1)), A(2)); RETURN(A(0)); }
static uint32_t t_strcat(CPU *C) { strcat((char *)G2H(A(0)), gstr(A(1))); RETURN(A(0)); }
static uint32_t t_strncat(CPU *C) { strncat((char *)G2H(A(0)), gstr(A(1)), A(2)); RETURN(A(0)); }
static uint32_t t_strcmp(CPU *C) { RETURN(strcmp(gstr(A(0)), gstr(A(1)))); }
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
    for (; env && LD32(env + 4 * i) && i < 1023; i++) e[i] = (char *)gstr(LD32(env + 4 * i));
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
static FILE *hf(uint32_t gfp) { int s = fslot(gfp); return (s >= 0 && s < MAXF) ? hfile[s] : NULL; }
static uint32_t gfp_of(int slot) { return slot < 20 ? iob_base + 16 * slot : extra_files + 16 * (slot - 20); }
static uint32_t t_fopen(CPU *C)
{
    char b[4096];
    const char *p = rt_path(A(0), b, sizeof b);
    extern int rt_open_special(const char *p);
    int sfd = rt_open_special(p);
    FILE *f = sfd >= 0 ? fdopen(sfd, "r") : fopen(p, gstr(A(1)));
    if (rt_trace & TR_FILES) rt_log("fopen(\"%s\", \"%s\") = %p", p, gstr(A(1)), (void *)f);
    if (!f) return fail_errno(C, errno);
    if (!extra_files) { extra_files = rt_gmalloc(16 * MAXF); memset(G2H(extra_files), 0, 16 * MAXF); }
    for (int s = 20; s < MAXF; s++) if (!hfile[s]) {
        hfile[s] = f;
        uint32_t g = gfp_of(s);
        memset(G2H(g), 0, 16);
        ST8(g + 12, 0x03); ST8(g + 13, fileno(f) & 0xff);
        RETURN(g);
    }
    fclose(f);
    return fail_errno(C, EMFILE);
}
static uint32_t t_fclose(CPU *C) { int s = fslot(A(0)); if (s < 0 || !hfile[s]) RETURN(-1); int r = fclose(hfile[s]); if (s >= 3) hfile[s] = 0; RETURN(r); }
static uint32_t t_fflush(CPU *C) { if (!A(0)) RETURN(fflush(NULL)); FILE *f = hf(A(0)); RETURN(f ? fflush(f) : 0); }
static uint32_t t_fgets(CPU *C) { FILE *f = hf(A(2)); if (!f || !fgets((char *)G2H(A(0)), SA(1), f)) RETURN(0); RETURN(A(0)); }
static uint32_t t_fputs(CPU *C) { FILE *f = hf(A(1)); RETURN(f ? fputs(gstr(A(0)), f) : -1); }
static uint32_t t_puts(CPU *C) { RETURN(puts(gstr(A(0)))); }
static uint32_t t_fputc(CPU *C) { FILE *f = hf(A(1)); RETURN(f ? fputc(SA(0), f) : -1); }
static uint32_t t_fgetc(CPU *C) { FILE *f = hf(A(0)); RETURN(f ? fgetc(f) : -1); }
static uint32_t t_fread(CPU *C) { FILE *f = hf(A(3)); RETURN(f ? fread(G2H(A(0)), A(1), A(2), f) : 0); }
static uint32_t t_fwrite(CPU *C) { FILE *f = hf(A(3)); RETURN(f ? fwrite(G2H(A(0)), A(1), A(2), f) : 0); }
static uint32_t t_fseek(CPU *C) { FILE *f = hf(A(0)); RETURN(f ? fseek(f, SA(1), SA(2)) : -1); }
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
        int skip = 0, width = 0, lng = 0;
        if (*f == '*') { skip = 1; f++; }
        while (isdigit((unsigned char)*f)) width = width * 10 + (*f++ - '0');
        while (*f == 'l' || *f == 'h') { if (*f == 'l') lng++; f++; }
        char cv = *f++;
        int c;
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
        } else {
            while (i < width && (c = GETC()) != EOF && !isspace(c)) tmp[i++] = c;
            UNGETC(c);
        }
        tmp[i] = 0;
        if (!i) break;
        if (cv == '%') continue;
        if (skip) continue;
        uint32_t dst = src(C, ctx, k++);
        char *e = tmp;
        switch (cv) {
        case 'd': case 'u': case 'i': { long v = strtol(tmp, &e, cv == 'i' ? 0 : 10); if (lng == 0 && (*f, 0)) {} if (cv == 'h') ST16(dst, v); else ST32(dst, (uint32_t)v); break; }
        case 'x': case 'X': ST32(dst, (uint32_t)strtoul(tmp, &e, 16)); break;
        case 'o': ST32(dst, (uint32_t)strtoul(tmp, &e, 8)); break;
        case 'f': case 'e': case 'g': {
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
static uint32_t t_fscanf(CPU *C) { FILE *f = hf(A(0)); if (!f) RETURN(-1); RETURN(gscan(C, NULL, f, gstr(A(1)), src_regs, 2)); }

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
static uint32_t t_mktime(CPU *C) { struct tm t; get_tm(A(0), &t); time_t r = mktime(&t); put_tm(A(0), &t); RETURN(r); }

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
static uint32_t t_getpwnam(CPU *C) { RETURN(put_passwd(getpwnam(gstr(A(0))))); }
static uint32_t t_getpwuid(CPU *C) { RETURN(put_passwd(getpwuid(A(0)))); }
static uint32_t t_getgrgid(CPU *C)
{
    struct group *g = getgrgid(A(0));
    if (!g) RETURN(0);
    if (!gr_buf) gr_buf = rt_gmalloc(16);
    int n = 0; while (g->gr_mem[n]) n++;
    uint32_t mem = rt_gmalloc(4 * (n + 1));
    for (int i = 0; i < n; i++) ST32(mem + 4 * i, gstrdup(g->gr_mem[i]));
    ST32(mem + 4 * n, 0);
    ST32(gr_buf, gstrdup(g->gr_name)); ST32(gr_buf + 4, gstrdup("")); ST32(gr_buf + 8, g->gr_gid); ST32(gr_buf + 12, mem);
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
    fflush(NULL);
    execve(p, argv, host_env_from_guest());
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
    fflush(NULL);
    execve(p, argv, host_env_from_guest());
    return fail_errno(C, errno);
}
static uint32_t t_system(CPU *C)
{
    if (!A(0)) RETURN(1);
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) { execle(rt_sol_exec_path("/bin/sh"), "sh", "-c", gstr(A(0)), (char *)0, host_env_from_guest()); _exit(127); }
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
static XrmDatabase xdb[256];
static int nxdb = 1;
static uint32_t t_XOpenDisplay(CPU *C)
{
    Display *d = XOpenDisplay(A(0) ? gstr(A(0)) : NULL);
    if (rt_trace & TR_THUNKS) rt_log("XOpenDisplay(%s) = %p", A(0) ? gstr(A(0)) : "(null)", (void *)d);
    if (!d) RETURN(0);
    for (int i = 1; i < 16; i++) if (!xdpy[i]) {
        xdpy[i] = d;
        uint32_t g = rt_gmalloc(1024);   /* opaque guest Display (fields zeroed) */
        memset(G2H(g), 0, 1024);
        ST32(g, i);
        ST32(g + 8, ConnectionNumber(d));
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

/* ------------------------------------------------------------------ registry */
struct lthunk { const char *name; rt_thunk_fn fn; };
static const struct lthunk lthunks[] = {
#define T(n) {#n, t_##n}
    T(access), T(chdir), T(chmod), T(chroot), T(close), T(creat), T(dup), T(fchmod), T(fchown), T(fstat),
    T(fstatvfs), T(getdents), T(ioctl), T(link), T(lseek), T(lstat), T(mkdir), T(mknod), T(mprotect), T(munmap),
    T(open), T(poll), T(read), T(readlink), T(rename), T(rmdir), T(stat), T(statvfs), T(symlink), T(umask),
    T(unlink), T(utime), T(write), T(kill), T(getpid), T(getuid), T(getgid), T(setuid), T(setgid), T(alarm),
    T(sync), T(fcntl), T(getrlimit), T(setrlimit), T(sysinfo), T(getgroups), T(setgroups), T(profil), T(execve),
    T(lchown), T(sigaction), T(sigprocmask), T(getppid), T(geteuid), T(getegid), T(fsync), T(pipe), T(fork),
    T(dup2), T(mmap), T(msync), T(setpgrp), T(getpgid), T(seteuid), T(setegid), T(truncate), T(ftruncate),
    T(lockf), T(getcwd), T(time), T(gettimeofday), T(settimeofday), T(adjtime), T(sleep), T(mount), T(umount),
    T(ttyname), T(sysconf), T(wait), T(waitpid), T(select), T(malloc), T(calloc), T(free), T(realloc),
    T(strlen), T(strcpy), T(strncpy), T(strcat), T(strncat), T(strcmp), T(strncmp), T(strcasecmp), T(strchr),
    T(strrchr), T(strpbrk), T(strstr), T(strdup), T(strtok), T(memcpy), T(memset), T(memcmp), T(bcopy), T(bzero),
    T(atoi), T(atol), T(strtol), T(tolower), T(toupper), T(getenv), T(putenv), T(fopen), T(fclose), T(fflush),
    T(fgets), T(fputs), T(puts), T(fputc), T(fgetc), T(fread), T(fwrite), T(fseek), T(ftell), T(fileno),
    T(fprintf), T(vfprintf), T(printf), T(sprintf), T(perror), T(sscanf), T(fscanf), T(localtime), T(gmtime),
    T(asctime), T(ctime), T(mktime), T(getpwnam), T(getpwuid), T(getgrgid), T(gethostname), T(gethostbyname),
    T(gethostbyaddr), T(getservbyname), T(execv), T(execl), T(system), T(signal), T(sigrelse), T(setitimer),
    T(abort), T(XOpenDisplay), T(XCloseDisplay), T(XrmInitialize), T(XrmGetFileDatabase), T(XrmMergeDatabases),
    T(XrmGetResource), T(XrmParseCommand),
    {".mul", t_mul}, {".umul", t_umul}, {".div", t_div}, {".rem", t_rem}, {".udiv", t_udiv}, {".urem", t_urem},
    {"__priocntl", t_priocntl}, {"__priocntlset", t_priocntl}, {"putc", t_fputc}, {"getc", t_fgetc},
    {"_filbuf", t_fgetc}, {"__filbuf", t_fgetc},
#undef T
    {0, 0}};

rt_thunk_fn rt_find_libc_thunk(const char *name)
{
    for (const struct lthunk *t = lthunks; t->name; t++)
        if (!strcmp(t->name, name)) return t->fn;
    return 0;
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
    }
    (void)C;
}
