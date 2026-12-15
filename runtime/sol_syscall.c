/*
 * sol_syscall.c - Solaris 2.6 (SPARC, 32-bit) system calls implemented on Linux.
 *
 * ABI: number in %g1, arguments %o0..%o5, results %o0 (and %o1); on error the
 * carry bit is set and %o0 holds the (Solaris) errno.
 */
#include "host.h"
#include "rt.h"
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <poll.h>
#include <sys/select.h>
#include <dirent.h>
#include <signal.h>
#include <termios.h>
#include <utime.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/syscall.h>
#if HOST_LINUX
#include <linux/falloc.h>
#endif
#include <ifaddrs.h>
#include <grp.h>
#include <pwd.h>

uint32_t sol_sigaction(CPU *C, int s, uint32_t act, uint32_t oact);
uint32_t sol_sigaltstack(CPU *C, uint32_t ss, uint32_t oss);
uint32_t sol_sigpending_set(uint32_t set);
uint32_t sol_sigsuspend(CPU *C, uint32_t maskp, uint32_t *redirect);
const char *rt_guest_execname;

/* Drain ordinary shared-memory stores before an inter-process signal.  A compiler
   fence/dmb orders only memory instructions; PCR's store-then-kill handshake needs
   the stores complete before the kernel is entered on weakly ordered hosts. */
static inline void rt_pre_signal_fence(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb ish" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("mfence" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* ------------------------------------------------------------------ errno */
/* host errno -> Solaris errno, by name (the numbers differ between Linux and macOS) */
int linux2sol_errno(int e)
{
    switch (e) {
    case 0: return 0;
#ifdef EPERM
    case EPERM: return 1;
#endif
#ifdef ENOENT
    case ENOENT: return 2;
#endif
#ifdef ESRCH
    case ESRCH: return 3;
#endif
#ifdef EINTR
    case EINTR: return 4;
#endif
#ifdef EIO
    case EIO: return 5;
#endif
#ifdef ENXIO
    case ENXIO: return 6;
#endif
#ifdef E2BIG
    case E2BIG: return 7;
#endif
#ifdef ENOEXEC
    case ENOEXEC: return 8;
#endif
#ifdef EBADF
    case EBADF: return 9;
#endif
#ifdef ECHILD
    case ECHILD: return 10;
#endif
#ifdef EAGAIN
    case EAGAIN: return 11;
#endif
#ifdef ENOMEM
    case ENOMEM: return 12;
#endif
#ifdef EACCES
    case EACCES: return 13;
#endif
#ifdef EFAULT
    case EFAULT: return 14;
#endif
#ifdef ENOTBLK
    case ENOTBLK: return 15;
#endif
#ifdef EBUSY
    case EBUSY: return 16;
#endif
#ifdef EEXIST
    case EEXIST: return 17;
#endif
#ifdef EXDEV
    case EXDEV: return 18;
#endif
#ifdef ENODEV
    case ENODEV: return 19;
#endif
#ifdef ENOTDIR
    case ENOTDIR: return 20;
#endif
#ifdef EISDIR
    case EISDIR: return 21;
#endif
#ifdef EINVAL
    case EINVAL: return 22;
#endif
#ifdef ENFILE
    case ENFILE: return 23;
#endif
#ifdef EMFILE
    case EMFILE: return 24;
#endif
#ifdef ENOTTY
    case ENOTTY: return 25;
#endif
#ifdef ETXTBSY
    case ETXTBSY: return 26;
#endif
#ifdef EFBIG
    case EFBIG: return 27;
#endif
#ifdef ENOSPC
    case ENOSPC: return 28;
#endif
#ifdef ESPIPE
    case ESPIPE: return 29;
#endif
#ifdef EROFS
    case EROFS: return 30;
#endif
#ifdef EMLINK
    case EMLINK: return 31;
#endif
#ifdef EPIPE
    case EPIPE: return 32;
#endif
#ifdef EDOM
    case EDOM: return 33;
#endif
#ifdef ERANGE
    case ERANGE: return 34;
#endif
#ifdef ENOMSG
    case ENOMSG: return 35;
#endif
#ifdef EIDRM
    case EIDRM: return 36;
#endif
#ifdef EDEADLK
    case EDEADLK: return 45;
#endif
#ifdef ENOLCK
    case ENOLCK: return 46;
#endif
#ifdef ENOSTR
    case ENOSTR: return 60;
#endif
#ifdef ENODATA
    case ENODATA: return 61;
#endif
#ifdef ETIME
    case ETIME: return 62;
#endif
#ifdef ENOSR
    case ENOSR: return 63;
#endif
#ifdef ENOLINK
    case ENOLINK: return 67;
#endif
#ifdef EPROTO
    case EPROTO: return 71;
#endif
#ifdef EMULTIHOP
    case EMULTIHOP: return 74;
#endif
#ifdef EBADMSG
    case EBADMSG: return 77;
#endif
#ifdef ENAMETOOLONG
    case ENAMETOOLONG: return 78;
#endif
#ifdef EOVERFLOW
    case EOVERFLOW: return 79;
#endif
#ifdef EILSEQ
    case EILSEQ: return 88;
#endif
#ifdef ENOSYS
    case ENOSYS: return 89;
#endif
#ifdef ELOOP
    case ELOOP: return 90;
#endif
#ifdef ERESTART
    case ERESTART: return 91;
#endif
#ifdef ENOTEMPTY
    case ENOTEMPTY: return 93;
#endif
#ifdef EUSERS
    case EUSERS: return 94;
#endif
#ifdef ENOTSOCK
    case ENOTSOCK: return 95;
#endif
#ifdef EDESTADDRREQ
    case EDESTADDRREQ: return 96;
#endif
#ifdef EMSGSIZE
    case EMSGSIZE: return 97;
#endif
#ifdef EPROTOTYPE
    case EPROTOTYPE: return 98;
#endif
#ifdef ENOPROTOOPT
    case ENOPROTOOPT: return 99;
#endif
#ifdef EPROTONOSUPPORT
    case EPROTONOSUPPORT: return 120;
#endif
#ifdef ESOCKTNOSUPPORT
    case ESOCKTNOSUPPORT: return 121;
#endif
#ifdef EOPNOTSUPP
    case EOPNOTSUPP: return 122;
#endif
#ifdef EPFNOSUPPORT
    case EPFNOSUPPORT: return 123;
#endif
#ifdef EAFNOSUPPORT
    case EAFNOSUPPORT: return 124;
#endif
#ifdef EADDRINUSE
    case EADDRINUSE: return 125;
#endif
#ifdef EADDRNOTAVAIL
    case EADDRNOTAVAIL: return 126;
#endif
#ifdef ENETDOWN
    case ENETDOWN: return 127;
#endif
#ifdef ENETUNREACH
    case ENETUNREACH: return 128;
#endif
#ifdef ENETRESET
    case ENETRESET: return 129;
#endif
#ifdef ECONNABORTED
    case ECONNABORTED: return 130;
#endif
#ifdef ECONNRESET
    case ECONNRESET: return 131;
#endif
#ifdef ENOBUFS
    case ENOBUFS: return 132;
#endif
#ifdef EISCONN
    case EISCONN: return 133;
#endif
#ifdef ENOTCONN
    case ENOTCONN: return 134;
#endif
#ifdef ESHUTDOWN
    case ESHUTDOWN: return 143;
#endif
#ifdef ETOOMANYREFS
    case ETOOMANYREFS: return 144;
#endif
#ifdef ETIMEDOUT
    case ETIMEDOUT: return 145;
#endif
#ifdef ECONNREFUSED
    case ECONNREFUSED: return 146;
#endif
#ifdef EHOSTDOWN
    case EHOSTDOWN: return 147;
#endif
#ifdef EHOSTUNREACH
    case EHOSTUNREACH: return 148;
#endif
#ifdef EALREADY
    case EALREADY: return 149;
#endif
#ifdef EINPROGRESS
    case EINPROGRESS: return 150;
#endif
#ifdef ESTALE
    case ESTALE: return 151;
#endif
#ifdef ECANCELED
    case ECANCELED: return 47;
#endif
#ifdef EDQUOT
    case EDQUOT: return 49;
#endif
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP: return 48;
#endif
#ifdef ECHRNG
    case ECHRNG: return 37;
#endif
#ifdef EL2NSYNC
    case EL2NSYNC: return 38;
#endif
#ifdef EL3HLT
    case EL3HLT: return 39;
#endif
#ifdef EL3RST
    case EL3RST: return 40;
#endif
#ifdef ELNRNG
    case ELNRNG: return 41;
#endif
#ifdef EUNATCH
    case EUNATCH: return 42;
#endif
#ifdef ENOCSI
    case ENOCSI: return 43;
#endif
#ifdef EL2HLT
    case EL2HLT: return 44;
#endif
#ifdef EBADE
    case EBADE: return 50;
#endif
#ifdef EBADR
    case EBADR: return 51;
#endif
#ifdef EXFULL
    case EXFULL: return 52;
#endif
#ifdef ENOANO
    case ENOANO: return 53;
#endif
#ifdef EBADRQC
    case EBADRQC: return 54;
#endif
#ifdef EBADSLT
    case EBADSLT: return 55;
#endif
#ifdef EBFONT
    case EBFONT: return 57;
#endif
#ifdef ENONET
    case ENONET: return 64;
#endif
#ifdef ENOPKG
    case ENOPKG: return 65;
#endif
#ifdef EREMOTE
    case EREMOTE: return 66;
#endif
#ifdef EADV
    case EADV: return 68;
#endif
#ifdef ESRMNT
    case ESRMNT: return 69;
#endif
#ifdef ECOMM
    case ECOMM: return 70;
#endif
#ifdef ENOTUNIQ
    case ENOTUNIQ: return 80;
#endif
#ifdef EBADFD
    case EBADFD: return 81;
#endif
#ifdef EREMCHG
    case EREMCHG: return 82;
#endif
#ifdef ELIBACC
    case ELIBACC: return 83;
#endif
#ifdef ELIBBAD
    case ELIBBAD: return 84;
#endif
#ifdef ELIBSCN
    case ELIBSCN: return 85;
#endif
#ifdef ELIBMAX
    case ELIBMAX: return 86;
#endif
#ifdef ELIBEXEC
    case ELIBEXEC: return 87;
#endif
#ifdef ESTRPIPE
    case ESTRPIPE: return 92;
#endif
    default: return 5;   /* EIO */
    }
}

/* ------------------------------------------------------------------ paths */

/* ------------------------------------------------------------------ accounts */
/* A Solaris 2.6 account database is synthesized, the same in every guest process:
   the fixed Solaris system accounts plus the invoking host user and primary group.
   The host's own databases are not consulted directly (macOS keeps its accounts in
   Open Directory).  The host user's entries replace fixed ones with the same name
   or number (macOS: staff = 20). */
static const char *const fixed_passwd[] = {
    "root:x:0:1:Super-User:/:/sbin/sh",
    "daemon:x:1:1::/:",
    "bin:x:2:2::/usr/bin:",
    "sys:x:3:3::/:",
    "adm:x:4:4:Admin:/var/adm:",
    "lp:x:71:8:Line Printer Admin:/usr/spool/lp:",
    "uucp:x:5:5:uucp Admin:/usr/lib/uucp:",
    "nuucp:x:9:9:uucp Admin:/var/spool/uucppublic:/usr/lib/uucp/uucico",
    "listen:x:37:4:Network Admin:/usr/net/nls:",
    "nobody:x:60001:60001:Nobody:/:",
    "noaccess:x:60002:60002:No Access User:/:",
    "nobody4:x:65534:65534:SunOS 4.x Nobody:/:",
};
static const char *const fixed_group[] = {
    "root::0:root", "other::1:", "bin::2:root,bin,daemon", "sys::3:root,bin,sys,adm",
    "adm::4:root,adm,daemon", "uucp::5:root,uucp", "mail::6:root", "tty::7:root,tty,adm",
    "lp::8:root,lp,adm", "nuucp::9:root,nuucp", "staff::10:", "daemon::12:root,daemon",
    "sysadmin::14:", "nobody::60001:", "noaccess::60002:", "nogroup::65534:",
};
static char acct_passwd[4096], acct_group[4096];
static int field_eq(const char *line, int idx, const char *v)
{
    for (int i = 0; i < idx && line; i++) { line = strchr(line, ':'); if (line) line++; }
    if (!line) return 0;
    size_t l = strcspn(line, ":");
    return strlen(v) == l && !strncmp(line, v, l);
}
static void acct_build(void)
{
    if (acct_passwd[0]) return;
    uid_t uid = getuid(); gid_t gid = getgid();
    char uname[64], gname[64], us[16], gs[16], home[512];
    struct passwd *pw = getpwuid(uid);
    struct group *gr = getgrgid(gid);
    snprintf(uname, sizeof uname, "%s", pw && pw->pw_name && *pw->pw_name ? pw->pw_name : "user");
    snprintf(gname, sizeof gname, "%s", gr && gr->gr_name && *gr->gr_name ? gr->gr_name : "users");
    if (uid != 0 && !strcmp(uname, "root")) snprintf(uname, sizeof uname, "user%u", (unsigned)uid);
    const char *h = getenv("HOME");
    snprintf(home, sizeof home, "%s", h && *h ? h : pw && pw->pw_dir ? pw->pw_dir : "/tmp");
    snprintf(us, sizeof us, "%u", (unsigned)uid); snprintf(gs, sizeof gs, "%u", (unsigned)gid);
    size_t o = 0;
    for (unsigned i = 0; i < sizeof fixed_passwd / sizeof *fixed_passwd; i++) {
        const char *l = fixed_passwd[i];
        if (field_eq(l, 0, uname) || field_eq(l, 2, us)) continue;
        o += snprintf(acct_passwd + o, sizeof acct_passwd - o, "%s\n", l);
    }
    snprintf(acct_passwd + o, sizeof acct_passwd - o, "%s:x:%s:%s:Cedar user:%s:/bin/csh\n", uname, us, gs, home);
    o = 0;
    for (unsigned i = 0; i < sizeof fixed_group / sizeof *fixed_group; i++) {
        const char *l = fixed_group[i];
        if (field_eq(l, 0, gname) || field_eq(l, 2, gs)) continue;
        o += snprintf(acct_group + o, sizeof acct_group - o, "%s\n", l);
    }
    snprintf(acct_group + o, sizeof acct_group - o, "%s::%s:%s\n", gname, gs, uname);
}
const char *rt_accounts(int group) { acct_build(); return group ? acct_group : acct_passwd; }
/* the database as a file (for programs that read /etc/passwd themselves): kept per host
   user in the temporary directory, rewritten when its content differs */
static const char *acct_file(int group)
{
    static char path[2][512];
    if (path[group][0]) return path[group];
    const char *data = rt_accounts(group);
    const char *td = getenv("TMPDIR");
    char dir[400];
    snprintf(dir, sizeof dir, "%s/.cedar-accounts-%u", td && *td ? td : "/tmp", (unsigned)getuid());
    mkdir(dir, 0755);
    snprintf(path[group], sizeof path[group], "%s/%s", dir, group ? "group" : "passwd");
    char old[4096];
    int fd = open(path[group], O_RDONLY);
    ssize_t r = fd >= 0 ? read(fd, old, sizeof old - 1) : -1;
    if (fd >= 0) close(fd);
    if (r < 0 || (size_t)r != strlen(data) || memcmp(old, data, (size_t)r)) {
        char tmp[600];
        snprintf(tmp, sizeof tmp, "%s.%d", path[group], (int)getpid());
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            if (write(fd, data, strlen(data)) < 0) { /* reported by the reader */ }
            close(fd);
            rename(tmp, path[group]);
        }
    }
    return path[group];
}

/* Case-insensitive lookup for file systems that are case-insensitive to their
   clients (notably the Cedar CD's hsfs mount). */
static const char *casefold_path(const char *hp, char *buf, size_t n)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("CEDAR_CASEFOLD") != 0;
    if (!enabled) return hp;
    struct stat st;
    if (lstat(hp, &st) == 0) return hp;
    char cur[PATH_MAX] = "";
    if (hp[0] == '/') strcpy(cur, "/");
    const char *q = hp;
    int any = 0;
    while (*q) {
        while (*q == '/') q++;
        if (!*q) break;
        const char *e = strchr(q, '/');
        size_t l = e ? (size_t)(e - q) : strlen(q);
        size_t cl = strlen(cur), base = cl;
        if (cl + 1 + l >= sizeof cur) return hp;
        if (cl && cur[cl - 1] != '/') cur[cl++] = '/';
        memcpy(cur + cl, q, l);
        cur[cl + l] = 0;
        if (lstat(cur, &st) == 0) { q += l; continue; }
        cur[base] = 0;
        const char *dirn = cur[0] ? cur : ".";
        DIR *d = opendir(dirn);
        if (!d) return hp;
        struct dirent *de;
        const char *hit = 0;
        while ((de = readdir(d)))
            if (strlen(de->d_name) == l && !strncasecmp(de->d_name, q, l)) { hit = de->d_name; break; }
        if (!hit) { closedir(d); return hp; }
        char name[256];
        snprintf(name, sizeof name, "%s", hit);
        closedir(d);
        cl = strlen(cur);
        if (cl && cur[cl - 1] != '/') cur[cl++] = '/';
        memcpy(cur + cl, name, l);
        cur[cl + l] = 0;
        any = 1;
        q += l;
    }
    if (!any) return hp;
    snprintf(buf, n, "%s", cur);
    return buf;
}

static int rooted_at(const char *p, const char *root)
{
    size_t l;
    if (!root || !*root) return 0;
    l = strlen(root);
    return !strncmp(p, root, l) && (p[l] == '/' || p[l] == 0);
}

/* The Cedar root is presented to the guest through a short virtual path.  PCR
   and its symbol-table code use fixed-size path buffers; long extraction
   directories otherwise make perfectly valid installations fail to boot. */
static int cd_root_map(const char **virt, const char **real)
{
    const char *v = getenv("XeroxCedar"), *r = getenv("CEDAR_CDROOT");
    if (!v || !*v || !r || !*r || !strcmp(v, r)) return 0;
    *virt = v;
    *real = r;
    return 1;
}

/* a host path inside the Cedar tree -> the guest's short virtual path */
const char *rt_guest_hpath(const char *p, char *buf, size_t n)
{
    const char *v, *r;
    if (!cd_root_map(&v, &r) || !rooted_at(p, r)) return p;
    snprintf(buf, n, "%s%s", v, p + strlen(r));
    return buf;
}

/* Cedar's pseudo-terminal package scans the BSD/SunOS /dev/pty[pqrs][0-9a-f]
   namespace.  Modern hosts only have devpts, so the master-side open is
   interposed below and the corresponding slave name is rendered through a
   small cross-process registry.  Helper programs can then resolve the same
   legacy slave pathname even when they run as separate host processes. */
static int legacy_pty_unit(const char *p, int controller)
{
    const char *prefix = controller ? "/dev/pty" : "/dev/tty";
    if (strncmp(p, prefix, 8) || strlen(p) != 10) return -1;
    int g = strchr("pqrs", p[8]) ? strchr("pqrs", p[8]) - "pqrs" : -1;
    int l = strchr("0123456789abcdef", p[9]) ? strchr("0123456789abcdef", p[9]) - "0123456789abcdef" : -1;
    return g < 0 || l < 0 ? -1 : g * 16 + l;
}
static void legacy_pty_paths(int unit, char *dir, size_t dn, char *file, size_t fn)
{
    if (dir) snprintf(dir, dn, "/tmp/.cedar-pty-%u", (unsigned)getuid());
    if (file) snprintf(file, fn, "/tmp/.cedar-pty-%u/%02x", (unsigned)getuid(), unit);
}
static int legacy_pty_slave(int unit, char *slave, size_t n)
{
    char sp[128], data[160];
    legacy_pty_paths(unit, 0, 0, sp, sizeof sp);
    int fd = open(sp, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t nr = read(fd, data, sizeof data - 1);
    close(fd);
    if (nr <= 0) return 0;
    data[nr] = 0;
    int pid;
    char path[96];
    if (sscanf(data, "%d %95s", &pid, path) != 2) return 0;
    snprintf(slave, n, "%s", path);
    return 1;
}

/* a Solaris path (host string) -> the host path to use */
const char *rt_hpath(const char *p, char *buf, size_t n)
{
    const char *v, *r;
    char tilde_path[4096];
    const char *user = getenv("USER"), *home = getenv("HOME");
    if ((!user || !*user) && getpwuid(getuid())) user = getpwuid(getuid())->pw_name;
    if ((!home || !*home) && getpwuid(getuid())) home = getpwuid(getuid())->pw_dir;
    if (user && *user && home && *home) {
        size_t ul = strlen(user), l = 7 + ul;
        if (!strncmp(p, "/tilde/", 7) && !strncmp(p + 7, user, ul) && (p[l] == '/' || !p[l])) {
            snprintf(tilde_path, sizeof tilde_path, "%s%s", home, p + l);
            p = tilde_path;
        } else if (!strcmp(p, "/tilde") || !strcmp(p, "/tilde/")) {
            /* PARC machines had a real /tilde directory containing users' home
               directories.  Keep that intermediate component traversable so PFS
               can walk down to the user-specific mapping above. */
            char parent[4096];
            snprintf(parent, sizeof parent, "%s", home);
            size_t hl = strlen(parent);
            while (hl > 1 && parent[hl - 1] == '/') parent[--hl] = 0;
            char *slash = strrchr(parent, '/');
            if (slash == parent) slash[1] = 0;
            else if (slash) *slash = 0;
            else snprintf(parent, sizeof parent, "/");
            snprintf(tilde_path, sizeof tilde_path, "%s", parent);
            p = tilde_path;
        }
    }
    if (cd_root_map(&v, &r) && rooted_at(p, v)) {
        snprintf(buf, n, "%s%s", r, p + strlen(v));
        p = buf;
    }
    int pty_unit = legacy_pty_unit(p, 0);
    if (pty_unit >= 0) {
        char slave[96];
        if (legacy_pty_slave(pty_unit, slave, sizeof slave)) {
            snprintf(buf, n, "%s", slave);
            return buf;
        }
    }
    if (!strcmp(p, "/etc/passwd")) return acct_file(0);
    if (!strcmp(p, "/etc/group")) return acct_file(1);
    /* Solaris file locations that differ on the host */
    static const struct { const char *sol, *lin; } remap[] = {
        {"/usr/share/lib/zoneinfo/", "/usr/share/zoneinfo/"},
        {"/usr/lib/locale/", "/usr/share/i18n/locales/"},
    };
    for (unsigned i = 0; i < sizeof remap / sizeof remap[0]; i++) {
        size_t l = strlen(remap[i].sol);
        if (!strncmp(p, remap[i].sol, l)) {
            char t[4096];
            snprintf(t, sizeof t, "%s%s", remap[i].lin, p + l);
            struct stat st;
            if (stat(t, &st) == 0) { snprintf(buf, n, "%s", t); return buf; }
        }
    }
    return casefold_path(p, buf, n);
}

const char *rt_path(uint32_t gp, char *buf, size_t n) { return rt_hpath(gstr(gp), buf, n); }

uint32_t rt_nofile_cur = SOL_NOFILE_CUR;

/* Enforce the guest's RLIMIT_NOFILE on the host (EMFILE at the Solaris limit, which
   programs such as PCR size their descriptor tables by), without touching runtime
   descriptors opened earlier at >= RT_RESERVED_FD. */
void rt_apply_nofile(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0) return;
    rlim_t want = rt_nofile_cur;
    if (rl.rlim_max != RLIM_INFINITY && want > rl.rlim_max) want = rl.rlim_max;
    rl.rlim_cur = want;
    setrlimit(RLIMIT_NOFILE, &rl);
}

#define PATH(i) rt_path(A(i), pbuf##i, sizeof pbuf##i)

const char *rt_sol_exec_path(const char *p)
{
    /* PCR_ExecServer is a separate SPARC executable in the Cedar tree.  The port
       translates it beside xrpcr; the launchers point CEDAR_EXECSERVER at that
       native binary while PCR continues to construct and validate the original path. */
    const char *es = getenv("CEDAR_EXECSERVER");
    if (es && *es) {
        static const char suffix[] = "/exec/PCR_ExecServer";
        size_t n = strlen(p), l = strlen(suffix) - 1;   /* suffix without its leading slash */
        if (!strcmp(p, suffix + 1) || (n > l && p[n - l - 1] == '/' && !strcmp(p + n - l, suffix + 1))) return es;
    }
    return p;
}

/* The guest's own executable is the original SPARC ELF (embedded in this binary):
 * PCR's incremental loader reads its symbol table from argv[0]. */
extern const uint8_t rt_image[], rt_image_end[];
static int is_self_exe(const char *p)
{
    static char self[4096];
    static struct stat sst;
    if (!self[0]) {
        if (host_self_exe(self, sizeof self) < 0) { self[0] = 0; return 0; }
        stat(self, &sst);
    }
    struct stat st;
    return stat(p, &st) == 0 && st.st_ino == sst.st_ino && st.st_dev == sst.st_dev;
}
/* /etc/mnttab: Solaris mount table ("special\tmount_point\tfstype\toptions\ttime"),
 * generated from the live Linux mounts; local disk file systems appear as ufs. */
static const char *sol_fstype(const char *type)
{
    if (!strcmp(type, "ext2") || !strcmp(type, "ext3") || !strcmp(type, "ext4") || !strcmp(type, "xfs") ||
        !strcmp(type, "btrfs") || !strcmp(type, "overlay") || !strcmp(type, "zfs") || !strcmp(type, "virtiofs") ||
        !strcmp(type, "9p") || !strcmp(type, "apfs") || !strcmp(type, "hfs"))
        return "ufs";
    if (!strncmp(type, "nfs", 3)) return "nfs";
    if (!strcmp(type, "proc")) return "proc";
    if (!strcmp(type, "tmpfs")) return "tmpfs";
    return NULL;   /* sysfs, cgroup, devpts, devfs ... have no Solaris counterpart worth listing */
}
static int open_mnttab(void)
{
    int fd = memfd_create("mnttab", 0);
    if (fd < 0) return -1;
    char line[2048];
    long now = (long)time(NULL);
#if HOST_MACOS
    struct statfs *mt;
    int nm = getmntinfo(&mt, MNT_NOWAIT);
    for (int i = 0; i < nm; i++) {
        const char *st = sol_fstype(mt[i].f_fstypename);
        if (!st) continue;
        int n = snprintf(line, sizeof line, "%s\t%s\t%s\t%s\t%ld\n", mt[i].f_mntfromname, mt[i].f_mntonname, st,
                         (mt[i].f_flags & MNT_RDONLY) ? "ro" : "rw", now);
        if (write(fd, line, n) != n) break;
    }
#else
    FILE *m = fopen("/proc/self/mounts", "r");
    if (!m) { close(fd); return -1; }
    char dev[512], dir[512], type[64], opts[512];
    while (fscanf(m, "%511s %511s %63s %511s %*d %*d", dev, dir, type, opts) == 4) {
        const char *st = sol_fstype(type);
        if (!st) continue;
        int n = snprintf(line, sizeof line, "%s\t%s\t%s\t%s\t%ld\n", dev, dir, st, opts, now);
        if (write(fd, line, n) != n) break;
    }
    fclose(m);
#endif
    lseek(fd, 0, SEEK_SET);
    return fd;
}

int rt_open_special(const char *p)
{
    if (!strcmp(p, "/etc/mnttab")) return open_mnttab();
    return -1;
}

static int open_self_image(void)
{
    int fd = memfd_create("guest-image", 0);
    if (fd < 0) return -1;
    size_t n = rt_image_end - rt_image, o = 0;
    while (o < n) { ssize_t w = write(fd, rt_image + o, n - o); if (w <= 0) break; o += w; }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

/* ------------------------------------------------------------------ per-fd state */
/* Solaris pipes are bidirectional STREAMS that can carry descriptors (I_SENDFD); they
 * are implemented as AF_UNIX socket pairs and reported as FIFOs. */
#define MAXFD 1024
static uint8_t fd_is_pipe[MAXFD];
static uint8_t fd_pty[MAXFD];          /* legacy pty unit + 1 for the master owner */
static uint32_t fd_sockflags[MAXFD];   /* Solaris private SOL_SOCKET 0x2000 state */
static void fd_copy(int from, int to) { if (from >= 0 && from < MAXFD && to >= 0 && to < MAXFD) { fd_is_pipe[to] = fd_is_pipe[from]; fd_sockflags[to] = fd_sockflags[from]; } }
static void fd_clear(int fd) { if (fd >= 0 && fd < MAXFD) { fd_is_pipe[fd] = 0; fd_sockflags[fd] = 0; } }

static int legacy_pty_busy(int unit)
{
    char sp[128], data[160];
    legacy_pty_paths(unit, 0, 0, sp, sizeof sp);
    int fd = open(sp, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t nr = read(fd, data, sizeof data - 1);
    close(fd);
    if (nr <= 0) return 0;
    data[nr] = 0;
    int pid;
    char path[96];
    if (sscanf(data, "%d %95s", &pid, path) != 2 || pid <= 0) return 0;
    if (kill((pid_t)pid, 0) == 0 || errno == EPERM) return 1;
    return 0;
}

static void cleanup_legacy_pty_state(void)
{
    static int done;
    if (done) return;
    done = 1;
    for (int unit = 0; unit < 64; unit++) {
        char sp[128];
        legacy_pty_paths(unit, 0, 0, sp, sizeof sp);
        if (access(sp, F_OK) == 0 && !legacy_pty_busy(unit)) unlink(sp);
    }
}

static int open_legacy_pty_master(int unit)
{
    char dir[128], sp[128];
    cleanup_legacy_pty_state();
    legacy_pty_paths(unit, dir, sizeof dir, sp, sizeof sp);
    mkdir(dir, 0700);
    struct stat dst;
    if (lstat(dir, &dst) < 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != getuid()) { errno = EACCES; return -1; }
    chmod(dir, 0700);
    int sf = -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        sf = open(sp, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (sf >= 0) break;
        if (errno != EEXIST) return -1;
        if (legacy_pty_busy(unit)) { errno = EBUSY; return -1; }
        if (unlink(sp) < 0) return -1;
    }
    if (sf < 0) return -1;
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0 || !ptsname(m)) {
        int e = errno;
        if (m >= 0) close(m);
        close(sf);
        unlink(sp);
        errno = e ? e : ENXIO;
        return -1;
    }
    char record[160];
    int rl = snprintf(record, sizeof record, "%d %s\n", (int)getpid(), ptsname(m));
    if (write(sf, record, rl) != rl) {
        int e = errno;
        close(m);
        close(sf);
        unlink(sp);
        errno = e;
        return -1;
    }
    close(sf);
    if (m >= 0 && m < MAXFD) fd_pty[m] = (uint8_t)(unit + 1);
    return m;
}

static void close_legacy_pty_master(int fd)
{
    if (fd < 0 || fd >= MAXFD || !fd_pty[fd]) return;
    int unit = fd_pty[fd] - 1;
    fd_pty[fd] = 0;
    char sp[128], data[160];
    legacy_pty_paths(unit, 0, 0, sp, sizeof sp);
    int sf = open(sp, O_RDONLY);
    if (sf < 0) return;
    ssize_t nr = read(sf, data, sizeof data - 1);
    close(sf);
    if (nr <= 0) return;
    data[nr] = 0;
    int pid;
    char path[96];
    if (sscanf(data, "%d %95s", &pid, path) == 2 && pid == (int)getpid()) unlink(sp);
}

/* ------------------------------------------------------------------ helpers */
static int sol2linux_oflags(uint32_t f)
{
    int l = f & 3;
    if (f & 0x04) l |= O_NDELAY;
    if (f & 0x08) l |= O_APPEND;
    if (f & 0x10) l |= O_SYNC;
    if (f & 0x40) l |= O_DSYNC;
    if (f & 0x80) l |= O_NONBLOCK;
    if (f & 0x100) l |= O_CREAT;
    if (f & 0x200) l |= O_TRUNC;
    if (f & 0x400) l |= O_EXCL;
    if (f & 0x800) l |= O_NOCTTY;
    if (f & 0x2000) l |= O_LARGEFILE;
    if (f & 0x1000) l |= O_ASYNC;
    return l;
}
static uint32_t linux2sol_oflags(int l)
{
    uint32_t f = l & 3;
    if (l & O_APPEND) f |= 0x08;
    if (l & O_SYNC) f |= 0x10;
    if (l & O_NONBLOCK) f |= 0x80;
    if (l & O_LARGEFILE) f |= 0x2000;
    if (l & O_ASYNC) f |= 0x1000;
    return f;
}

static void put_ts(uint32_t a, struct timespec ts) { ST32(a, (uint32_t)ts.tv_sec); ST32(a + 4, (uint32_t)ts.tv_nsec); }

static uint32_t sol_dev(dev_t d) { return (uint32_t)((major(d) & 0x3fff) << 18 | (minor(d) & 0x3ffff)); }

static void put_stat(uint32_t a, struct stat *st);
void rt_put_stat(uint32_t a, struct stat *st) { put_stat(a, st); }
static void put_stat(uint32_t a, struct stat *st)
{
    memset(G2H(a), 0, 136);
    ST32(a + 0, sol_dev(st->st_dev));
    ST32(a + 16, (uint32_t)st->st_ino);
    ST32(a + 20, st->st_mode);
    ST32(a + 24, (uint32_t)st->st_nlink);
    ST32(a + 28, st->st_uid);
    ST32(a + 32, st->st_gid);
    ST32(a + 36, sol_dev(st->st_rdev));
    ST32(a + 48, st->st_size > 0x7fffffff ? 0x7fffffff : (uint32_t)st->st_size);
    put_ts(a + 56, st->st_atim);
    put_ts(a + 64, st->st_mtim);
    put_ts(a + 72, st->st_ctim);
    ST32(a + 80, (uint32_t)st->st_blksize);
    ST32(a + 84, (uint32_t)st->st_blocks);
    strcpy((char *)G2H(a + 88), "ufs");
}

static void put_stat64(uint32_t a, struct stat *st)
{
    memset(G2H(a), 0, 152);
    ST32(a + 0, sol_dev(st->st_dev));
    ST32(a + 16, (uint32_t)((uint64_t)st->st_ino >> 32)); ST32(a + 20, (uint32_t)st->st_ino);
    ST32(a + 24, st->st_mode);
    ST32(a + 28, (uint32_t)st->st_nlink);
    ST32(a + 32, st->st_uid);
    ST32(a + 36, st->st_gid);
    ST32(a + 40, sol_dev(st->st_rdev));
    ST32(a + 56, (uint32_t)((uint64_t)st->st_size >> 32)); ST32(a + 60, (uint32_t)st->st_size);
    put_ts(a + 64, st->st_atim);
    put_ts(a + 72, st->st_mtim);
    put_ts(a + 80, st->st_ctim);
    ST32(a + 88, (uint32_t)st->st_blksize);
    ST32(a + 96, (uint32_t)((uint64_t)st->st_blocks >> 32)); ST32(a + 100, (uint32_t)st->st_blocks);
    strcpy((char *)G2H(a + 104), "ufs");
}

/* Directory listing without getdents64 (macOS), or with CEDAR_DIR_SNAPSHOT=1 to test it
   elsewhere.  A DIR stream on a duplicate descriptor shares the descriptor's offset and
   reads ahead, so resuming from that offset can skip entries.  Instead the directory is
   listed once, when it is read from the start, and later calls continue in that snapshot:
   the offset kept in the descriptor (and in each entry's d_off) is an index into it, so
   seekdir/telldir work and entries removed meanwhile do not move the others. */
static int dir_snapshot_mode(void)
{
#if HOST_MACOS
    return 1;
#else
    static int on = -1;
    if (on < 0) { const char *e = getenv("CEDAR_DIR_SNAPSHOT"); on = e && *e == '1'; }
    return on;
#endif
}
static struct dsnap { dev_t dev; ino_t ino; int n; char **names; uint64_t *inos; } dsnaps[MAXFD];
static void dsnap_free(struct dsnap *d)
{
    for (int i = 0; i < d->n; i++) free(d->names[i]);
    free(d->names); free(d->inos);
    memset(d, 0, sizeof *d);
}
static long dir_snapshot_read(int fd, char *hb, size_t lim, off_t *posp)
{
    if (fd < 0 || fd >= MAXFD) { errno = EBADF; return -1; }
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    struct dsnap *d = &dsnaps[fd];
    off_t pos = *posp < 0 ? 0 : *posp;
    if (pos == 0 || !d->names || d->dev != st.st_dev || d->ino != st.st_ino) {
        dsnap_free(d);
        /* a descriptor of its own (openat "."), so the guest's offset is not disturbed */
        int dfd = openat(fd, ".", O_RDONLY | O_DIRECTORY);
        DIR *dp = dfd >= 0 ? fdopendir(dfd) : NULL;
        if (!dp) { if (dfd >= 0) close(dfd); return -1; }
        int cap = 0;
        struct dirent *de;
        while ((de = readdir(dp))) {
            if (d->n == cap) {
                cap = cap ? 2 * cap : 64;
                d->names = realloc(d->names, cap * sizeof *d->names);
                d->inos = realloc(d->inos, cap * sizeof *d->inos);
            }
            d->names[d->n] = strdup(de->d_name);
            d->inos[d->n++] = de->d_ino;
        }
        closedir(dp);
        if (!d->names) { d->names = malloc(sizeof *d->names); d->inos = malloc(sizeof *d->inos); }
        d->dev = st.st_dev; d->ino = st.st_ino;
    }
    long nr = 0;
    for (off_t i = pos; i < d->n; i++) {
        size_t nl = strlen(d->names[i]), rl = (19 + nl + 1 + 7) & ~(size_t)7;
        if (nr + rl > lim) break;
        char *q = hb + nr;
        uint64_t ino = d->inos[i]; int64_t off = i + 1; uint16_t rl16 = (uint16_t)rl;
        memcpy(q, &ino, 8); memcpy(q + 8, &off, 8); memcpy(q + 16, &rl16, 2); q[18] = 0;
        memcpy(q + 19, d->names[i], nl + 1);
        nr += rl;
    }
    return nr;
}

static void put_statvfs(uint32_t a, struct statvfs *v)
{
    memset(G2H(a), 0, 152);
    ST32(a + 0, (uint32_t)v->f_bsize);
    ST32(a + 4, (uint32_t)v->f_frsize);
    /* 1990s software often computes sizes as blocks * frsize in 32 bits, which wraps
       on today's disks and makes the volume look full.  Report at most 2 GB - 1 total
       and free, as a disk of that era would. */
    uint64_t fr = v->f_frsize ? v->f_frsize : (v->f_bsize ? v->f_bsize : 512);
    uint64_t cap = 0x7fffffffull / fr;
    uint64_t blocks = v->f_blocks > cap ? cap : v->f_blocks;
    uint64_t bfree = v->f_bfree > blocks ? blocks : v->f_bfree;
    uint64_t bavail = v->f_bavail > bfree ? bfree : v->f_bavail;
    ST32(a + 8, (uint32_t)blocks);
    ST32(a + 12, (uint32_t)bfree);
    ST32(a + 16, (uint32_t)bavail);
    ST32(a + 20, (uint32_t)v->f_files);
    ST32(a + 24, (uint32_t)v->f_ffree);
    ST32(a + 28, (uint32_t)v->f_favail);
    ST32(a + 32, (uint32_t)v->f_fsid);
    strcpy((char *)G2H(a + 36), "ufs");
    ST32(a + 52, (uint32_t)v->f_flag);
    ST32(a + 56, (uint32_t)v->f_namemax);
}

/* poll(2) for the host.  macOS's poll() does not support devices ("BUGS" in its manual):
   a terminal or /dev/null reports POLLNVAL instead of readiness, so a set with a character
   device in it is polled with select() there. */
static int host_poll(struct pollfd *pf, int nf, int timeout)
{
#if HOST_MACOS
    int chr = 0, maxfd = -1;
    for (int i = 0; i < nf; i++) {
        struct stat st;
        if (pf[i].fd < 0) continue;
        if (pf[i].fd >= FD_SETSIZE) return poll(pf, nf, timeout);
        if (fstat(pf[i].fd, &st) == 0 && S_ISCHR(st.st_mode)) chr = 1;
        if (pf[i].fd > maxfd) maxfd = pf[i].fd;
    }
    if (chr) {
        fd_set r, w, x;
        FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&x);
        for (int i = 0; i < nf; i++) {
            if (pf[i].fd < 0) continue;
            if (pf[i].events & (POLLIN | POLLRDNORM | POLLRDBAND)) FD_SET(pf[i].fd, &r);
            if (pf[i].events & (POLLOUT | POLLWRNORM | POLLWRBAND)) FD_SET(pf[i].fd, &w);
            if (pf[i].events & POLLPRI) FD_SET(pf[i].fd, &x);
        }
        struct timeval tv = {timeout / 1000, (timeout % 1000) * 1000};
        int n = select(maxfd + 1, &r, &w, &x, timeout < 0 ? NULL : &tv);
        if (n < 0) return errno == EBADF ? poll(pf, nf, timeout) : -1;
        n = 0;
        for (int i = 0; i < nf; i++) {
            pf[i].revents = 0;
            if (pf[i].fd < 0) continue;
            if (FD_ISSET(pf[i].fd, &r)) pf[i].revents |= pf[i].events & (POLLIN | POLLRDNORM | POLLRDBAND);
            if (FD_ISSET(pf[i].fd, &w)) pf[i].revents |= pf[i].events & (POLLOUT | POLLWRNORM | POLLWRBAND);
            if (FD_ISSET(pf[i].fd, &x)) pf[i].revents |= POLLPRI;
            if (pf[i].revents) n++;
        }
        return n;
    }
#endif
    return poll(pf, nf, timeout);
}

static int sol_poll_to_linux(int e)
{
    int l = e & (POLLIN | POLLPRI | POLLOUT | POLLERR | POLLHUP | POLLNVAL | POLLRDNORM);
    if (e & 0x80) l |= POLLRDBAND;
    if (e & 0x100) l |= POLLWRBAND;
    return l;
}
static int linux_poll_to_sol(int l)
{
    int e = l & (POLLIN | POLLPRI | POLLOUT | POLLERR | POLLHUP | POLLNVAL | POLLRDNORM);
    if (l & POLLWRNORM) e |= 4;
    if (l & POLLRDBAND) e |= 0x80;
    if (l & POLLWRBAND) e |= 0x100;
    return e;
}

/* termios: Solaris struct { u32 iflag, oflag, cflag, lflag; u8 cc[19]; } */
static const int cc_s2l[16] = {VINTR, VQUIT, VERASE, VKILL, VEOF, VEOL, VEOL2, -1, VSTART, VSTOP, VSUSP, -1, VREPRINT, VDISCARD, VWERASE, VLNEXT};
/* termios flags: Solaris (SVR4) values <-> the host's (Linux shares most of them; macOS
   has the BSD values), bit by bit */
struct tflag { uint32_t sol; tcflag_t host; };
#define TF(s, h) {s, h}
static const struct tflag tf_i[] = {
    TF(01, IGNBRK), TF(02, BRKINT), TF(04, IGNPAR), TF(010, PARMRK), TF(020, INPCK),
    TF(040, ISTRIP), TF(0100, INLCR), TF(0200, IGNCR), TF(0400, ICRNL),
#ifdef IUCLC
    TF(01000, IUCLC),
#endif
    TF(02000, IXON), TF(04000, IXANY), TF(010000, IXOFF),
#ifdef IMAXBEL
    TF(020000, IMAXBEL),
#endif
    {0, 0}};
static const struct tflag tf_o[] = {
    TF(01, OPOST),
#ifdef OLCUC
    TF(02, OLCUC),
#endif
    TF(04, ONLCR), TF(010, OCRNL), TF(020, ONOCR), TF(040, ONLRET),
#ifdef OFILL
    TF(0100, OFILL),
#endif
#ifdef OFDEL
    TF(0200, OFDEL),
#endif
#ifdef NL1
    TF(0400, NL1),
#endif
#if defined(CR1) && defined(CR2) && defined(CR3)
    TF(01000, CR1), TF(02000, CR2),
#endif
#if defined(TAB1) && defined(TAB2)
    TF(04000, TAB1), TF(010000, TAB2),
#endif
#ifdef BS1
    TF(020000, BS1),
#endif
#ifdef VT1
    TF(040000, VT1),
#endif
#ifdef FF1
    TF(0100000, FF1),
#endif
    {0, 0}};
static const struct tflag tf_c[] = {
    TF(0100, CSTOPB), TF(0200, CREAD), TF(0400, PARENB), TF(01000, PARODD), TF(02000, HUPCL),
    TF(04000, CLOCAL), {0, 0}};
static const struct tflag tf_l[] = {
    TF(01, ISIG), TF(02, ICANON),
#ifdef XCASE
    TF(04, XCASE),
#endif
    TF(010, ECHO), TF(020, ECHOE), TF(040, ECHOK), TF(0100, ECHONL), TF(0200, NOFLSH),
    TF(0400, TOSTOP), TF(01000, ECHOCTL), TF(02000, ECHOPRT), TF(04000, ECHOKE),
    TF(020000, FLUSHO), TF(040000, PENDIN), TF(0100000, IEXTEN), {0, 0}};
static const speed_t sol_speeds[] = {B0, B50, B75, B110, B134, B150, B200, B300, B600, B1200,
                                     B1800, B2400, B4800, B9600, B19200, B38400};
static tcflag_t tf_tohost(const struct tflag *t, uint32_t v, tcflag_t keep)
{
    tcflag_t r = keep;
    for (; t->sol; t++) { r &= ~t->host; if (v & t->sol) r |= t->host; }
    return r;
}
static uint32_t tf_tosol(const struct tflag *t, tcflag_t v)
{
    uint32_t r = 0;
    for (; t->sol; t++) if ((v & t->host) == t->host && t->host) r |= t->sol;
    return r;
}
static uint32_t cflag_tosol(const struct termios *t)
{
    uint32_t r = tf_tosol(tf_c, t->c_cflag);
    switch (t->c_cflag & CSIZE) { case CS6: r |= 020; break; case CS7: r |= 040; break; case CS8: r |= 060; break; }
    speed_t sp = cfgetospeed(t);
    for (unsigned i = 0; i < 16; i++) if (sol_speeds[i] == sp) { r |= i; break; }
    return r;
}
static void cflag_tohost(struct termios *t, uint32_t v)
{
    t->c_cflag = tf_tohost(tf_c, v, t->c_cflag & ~CSIZE);
    static const tcflag_t cs[4] = {CS5, CS6, CS7, CS8};
    t->c_cflag |= cs[(v >> 4) & 3];
    if ((v & 017) && (v & 017) < 16) { cfsetospeed(t, sol_speeds[v & 017]); cfsetispeed(t, sol_speeds[v & 017]); }
}
/* the (other) masks: all host bits a Solaris flag word controls */
static tcflag_t tf_mask(const struct tflag *t) { tcflag_t m = 0; for (; t->sol; t++) m |= t->host; return m; }

static void put_termios(uint32_t a, struct termios *t)
{
    ST32(a, tf_tosol(tf_i, t->c_iflag)); ST32(a + 4, tf_tosol(tf_o, t->c_oflag));
    ST32(a + 8, cflag_tosol(t)); ST32(a + 12, tf_tosol(tf_l, t->c_lflag));
    for (int i = 0; i < 19; i++) ST8(a + 16 + i, 0);
    for (int i = 0; i < 16; i++) if (cc_s2l[i] >= 0) ST8(a + 16 + i, t->c_cc[cc_s2l[i]]);
    if (!(t->c_lflag & ICANON)) { ST8(a + 16 + 4, t->c_cc[VMIN]); ST8(a + 16 + 5, t->c_cc[VTIME]); }
}
static void set_flags(struct termios *t, uint32_t i, uint32_t o, uint32_t c, uint32_t l)
{
    t->c_iflag = tf_tohost(tf_i, i, t->c_iflag & ~tf_mask(tf_i));
    t->c_oflag = tf_tohost(tf_o, o, t->c_oflag & ~tf_mask(tf_o));
    cflag_tohost(t, c);
    t->c_lflag = tf_tohost(tf_l, l, t->c_lflag & ~tf_mask(tf_l));
}
static void get_termios(uint32_t a, struct termios *t)
{
    set_flags(t, LD32(a), LD32(a + 4), LD32(a + 8), LD32(a + 12));
    for (int i = 0; i < 16; i++) if (cc_s2l[i] >= 0) t->c_cc[cc_s2l[i]] = LDU8(a + 16 + i);
    if (!(t->c_lflag & ICANON)) { t->c_cc[VMIN] = LDU8(a + 16 + 4); t->c_cc[VTIME] = LDU8(a + 16 + 5); }
}

static int fix_status(int st)
{
    if (WIFSIGNALED(st)) return (st & ~0x7f) | linux2sol_sig(WTERMSIG(st));
    if (WIFSTOPPED(st)) return (linux2sol_sig(WSTOPSIG(st)) << 8) | 0x7f;
    return st;
}

/* ------------------------------------------------------------------ the dispatcher */
#define A(i) (C->w[i])
#define SA(i) ((int32_t)C->w[i])
#define RET(v) do { r0 = (uint32_t)(v); goto ok; } while (0)
#define CHK(e) do { long _v = (long)(e); if (_v < 0) goto err; r0 = (uint32_t)_v; goto ok; } while (0)
static const char *scname(int n);

/* SysV shared memory as files: on macOS always (RT_FILE_SHM), elsewhere with
   CEDAR_FILE_SHM=1 (to test it).  PCR shares its heap and its data segment between its VP
   processes through SysV segments of up to 32 MB; macOS's SysV limits are a few MB in all,
   and its shmat() cannot map into the guest window.
   PCR attaches its segments back to back on 8 KB boundaries (the data segment at the end
   of its text, say 0xb2a000), so with 16 KB host pages one host page can hold the ends of
   two segments, or of a segment and private memory.  So the segments of a session live
   in one file, the arena, at the offsets of their guest addresses
   ($TMPDIR/.cedar-shm.<uid>/arena.<pid>, named by CEDAR_SHM_ARENA for the session's later
   programs): every process maps a host page of it from the same place, whatever segments
   share it.  A segment's metadata (size, address, the arena it lives in) is its own
   small file there; IPC_RMID removes it, and attached mappings (including those fork()
   copies) live on.  A segment made by another session with a key both know is mapped
   from that session's arena. */
#include <sys/ipc.h>
static char shm_dir[512];
static struct { uint32_t addr, len; } shm_att[256];
static int arena_fd = -1;
static uint32_t arena_pid;
struct shm_meta { uint32_t magic, size, home, arena; };   /* arena: the pid in its name, 0: unknown */
#define SHM_MAGIC 0x47534d31u
static int shm_high_fd(int fd)   /* out of the guest's descriptor range */
{
    struct rlimit rl, rl0;
    getrlimit(RLIMIT_NOFILE, &rl0);
    rl = rl0; rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
    int d2 = fcntl(fd, F_DUPFD, RT_RESERVED_FD + 99);
    setrlimit(RLIMIT_NOFILE, &rl0);
    if (d2 >= 0) { close(fd); fd = d2; }
    return fd;
}
/* is the arena of session pid the home of a segment with a key (one that other sessions
   can find) that still exists? */
static int arena_in_use(DIR *d, uint32_t pid)
{
    struct dirent *de;
    int used = 0;
    rewinddir(d);
    while (!used && (de = readdir(d))) {
        char p[700];
        struct shm_meta m;
        if (de->d_name[0] < '0' || de->d_name[0] > '9' || !(strtoul(de->d_name, NULL, 10) & 0x40000000)) continue;
        snprintf(p, sizeof p, "%s/%s", shm_dir, de->d_name);
        int fd = open(p, O_RDONLY);
        if (fd < 0) continue;
        used = pread(fd, &m, sizeof m, 0) == (ssize_t)sizeof m && m.magic == SHM_MAGIC && m.home && m.arena == pid;
        close(fd);
    }
    return used;
}
static const char *shm_path(int id, char *b, size_t n)
{
    if (!shm_dir[0]) {
        const char *t = getenv("TMPDIR");
        snprintf(shm_dir, sizeof shm_dir, "%s/.cedar-shm.%u", t && *t ? t : "/tmp", (unsigned)getuid());
        mkdir(shm_dir, 0700);
    }
    snprintf(b, n, "%s/%d", shm_dir, id);
    return b;
}
static int use_file_shm(void)
{
#if RT_FILE_SHM
    return 1;
#else
    static int on = -1;
    if (on < 0) { const char *e = getenv("CEDAR_FILE_SHM"); on = e && *e == '1'; }
    return on;
#endif
}

/* SysV IPC_PRIVATE segments do not disappear when their processes exit.  PCR never
   removes the session segment itself on Cedar's normal ExitWorld path, so remember
   segments created by the initial process and mark them removed when that process
   exits.  Existing forked attachments remain usable until they detach or exit. */
#define MAX_PRIV_SHM 256
static int priv_shm[MAX_PRIV_SHM];
static int npriv_shm;
static pid_t shm_owner;

static void note_private_shm(int key, int id)
{
    if (key) return;
    if (!shm_owner) shm_owner = getpid();
    if (shm_owner == getpid() && npriv_shm < MAX_PRIV_SHM) priv_shm[npriv_shm++] = id;
}

void rt_cleanup_ipc(void)
{
    /* Descriptors closed by process exit do not pass through the close syscall
       hook, so withdraw any legacy-pty registrations owned by this process. */
    for (int fd = 0; fd < MAXFD; fd++) close_legacy_pty_master(fd);
    if (!shm_owner || shm_owner != getpid()) return;
    for (int i = 0; i < npriv_shm; i++) {
        if (use_file_shm()) {
            char p[600];
            unlink(shm_path(priv_shm[i], p, sizeof p));
        } else shmctl(priv_shm[i], IPC_RMID, NULL);
    }
    npriv_shm = 0;
}
static int shm_arena(void)
{
    if (arena_fd >= 0) return arena_fd;
    char p[700], b[600];
    shm_path(0, b, sizeof b);
    const char *e = getenv("CEDAR_SHM_ARENA");
    if (e && *e) snprintf(p, sizeof p, "%s", e);
    else {
        /* a new session: remove the arenas of sessions that are gone, unless a segment
           that still exists lives there */
        DIR *d = opendir(shm_dir);
        struct dirent *de;
        int gone[64], ng = 0;
        while (d && (de = readdir(d))) {
            int pid;
            if (sscanf(de->d_name, "arena.%d", &pid) == 1 && pid > 0 && kill(pid, 0) < 0 && errno == ESRCH && ng < 64)
                gone[ng++] = pid;
            if (sscanf(de->d_name, "map.%d.", &pid) == 1 && pid > 0 && kill(-pid, 0) < 0 && errno == ESRCH) {
                char mp[700];
                snprintf(mp, sizeof mp, "%s/%s", shm_dir, de->d_name);
                unlink(mp);
            }
        }
        for (int k = 0; d && k < ng; k++)
            if (!arena_in_use(d, (uint32_t)gone[k])) {
                snprintf(p, sizeof p, "%s/arena.%d", shm_dir, gone[k]);
                unlink(p);
            }
        if (d) closedir(d);
        snprintf(p, sizeof p, "%s/arena.%d", shm_dir, (int)getpid());
        setenv("CEDAR_SHM_ARENA", p, 1);
    }
    int fd = open(p, O_RDWR | O_CREAT, 0600);
    if (fd < 0) { rt_log("shared memory arena %s: %s", p, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size < (off_t)0x100000000LL && ftruncate(fd, (off_t)0x100000000LL) < 0) {
        rt_log("shared memory arena %s: %s", p, strerror(errno)); close(fd); return -1;
    }
    fd = shm_high_fd(fd);
    const char *dot = strrchr(p, '.');
    arena_pid = dot ? (uint32_t)strtoul(dot + 1, NULL, 10) : 0;
    if (rt_trace & TR_MMAP) rt_log("shared memory arena %s", p);
    return arena_fd = fd;
}
/* the arena of another session (-1: it is gone) */
static int shm_other_arena(uint32_t pid)
{
    static struct { uint32_t pid; int fd; } o[8];
    char p[700];
    int k;
    for (k = 0; k < 8 && o[k].pid; k++) if (o[k].pid == pid) return o[k].fd;
    if (k == 8) return -1;
    snprintf(p, sizeof p, "%s/arena.%u", shm_dir, pid);
    int fd = open(p, O_RDWR);
    if (fd < 0) return -1;
    o[k].pid = pid;
    if (rt_trace & TR_MMAP) rt_log("shared memory arena %s (another session's)", p);
    return o[k].fd = shm_high_fd(fd);
}
static int meta_rw(int id, struct shm_meta *m, int wr)
{
    char p[600];
    int fd = open(shm_path(id, p, sizeof p), wr ? O_RDWR : O_RDONLY);
    if (fd < 0) { errno = EINVAL; return -1; }
    ssize_t r = wr ? pwrite(fd, m, sizeof *m, 0) : pread(fd, m, sizeof *m, 0);
    close(fd);
    if (r != (ssize_t)sizeof *m || m->magic != SHM_MAGIC) { errno = EINVAL; return -1; }
    return 0;
}
/* copy n bytes of arena sfd from offset s (0: zeros) to offset d of arena fd */
static void arena_copy(int fd, uint64_t d, int sfd, uint64_t s, uint32_t n)
{
    static char buf[65536];
    for (uint32_t k = 0; k < n; k += sizeof buf) {
        uint32_t c = n - k < sizeof buf ? n - k : sizeof buf;
        if (s) { if (pread(sfd, buf, c, s + k) != (ssize_t)c) memset(buf, 0, c); }
        else if (k == 0) memset(buf, 0, sizeof buf);
        if (pwrite(fd, buf, c, d + k) != (ssize_t)c) rt_log("shared memory arena: write at %#llx: %s", (unsigned long long)(d + k), strerror(errno));
    }
}
static long mac_shmsys(uint32_t op, uint32_t a1, uint32_t a2, uint32_t a3)
{
    char p[600];
    switch (op) {
    case 3: {   /* shmget(key, size, flg) */
        int key = (int)a1, flg = (int)a3, id, fd;
        shm_path(0, p, sizeof p);
        if (key != 0) {                       /* a named segment: id from the key */
            id = 0x40000000 | (key & 0x3fffffff);
            int ofl = O_RDWR | ((flg & 01000) ? O_CREAT : 0) | ((flg & 02000) ? O_EXCL : 0);
            fd = open(shm_path(id, p, sizeof p), ofl, 0600);
            if (fd < 0) return -1;
        } else {                              /* IPC_PRIVATE: a new id */
            static unsigned seq;
            for (;;) {
                id = (int)(((unsigned)getpid() & 0x7fff) << 12 | (++seq & 0xfff));
                fd = open(shm_path(id, p, sizeof p), O_RDWR | O_CREAT | O_EXCL, 0600);
                if (fd >= 0 || errno != EEXIST) break;
            }
            if (fd < 0) return -1;
        }
        struct shm_meta m;
        if (pread(fd, &m, sizeof m, 0) != (ssize_t)sizeof m || m.magic != SHM_MAGIC) {
            m.magic = SHM_MAGIC; m.size = a2; m.home = 0; m.arena = 0;
            if (pwrite(fd, &m, sizeof m, 0) != (ssize_t)sizeof m) { close(fd); return -1; }
        } else if (a2 > m.size) { close(fd); errno = EINVAL; return -1; }
        close(fd);
        note_private_shm(key, id);
        if (rt_trace & TR_MMAP) rt_log("shmget(key=%#x, size=%#x) = %d (arena)", key, a2, id);
        return id;
    }
    case 0: {   /* shmat(id, addr, flg) */
        struct shm_meta m;
        if (meta_rw((int)a1, &m, 0) < 0) return -1;
        int fd = shm_arena();
        if (fd < 0) { errno = ENOMEM; return -1; }
        uint32_t hm = rt_hps - 1;
        uint32_t len = (m.size + rt_gps - 1) & ~(rt_gps - 1), addr = a2;
        if (a3 & 020000 /*SHM_RND*/) addr &= ~(uint32_t)0xffff;
        if (!addr) addr = m.home ? m.home : rt_find_free(len, 0xef000000u, 1 << 16);
        if (!addr || (addr & 0xfff)) { errno = EINVAL; return -1; }
        uint64_t lo = addr & ~hm, hi = ((uint64_t)addr + len + hm) & ~(uint64_t)hm;
        int edges = (addr & hm) || ((addr + len) & hm);
        int sfd = fd;                         /* the arena it lives in */
        if (m.home && m.arena && m.arena != arena_pid && (sfd = shm_other_arena(m.arena)) < 0) {
            m.home = 0;                       /* (that arena is gone) */
            sfd = fd;
        }
        int edge_used = 0;                    /* is anything of this process in the edge host pages */
        for (uint64_t q = lo; q < hi; q += 4096)
            if ((q < addr || q >= (uint64_t)addr + len) && rt_is_mapped((uint32_t)q, 4096)) edge_used = 1;
        uint64_t base = m.home;               /* arena offset of the segment's first byte */
        if (!m.home) {                        /* first attach: a zero-filled segment here */
            arena_copy(fd, addr, fd, 0, len);
            base = m.home = addr;
            m.arena = arena_pid;
            meta_rw((int)a1, &m, 1);
        } else if (m.home == addr && sfd != fd && !edge_used) {
            /* another session's segment at its own address: mapped from that arena as it
               is, edge pages included (nothing of this process is in them), so that both
               sessions see one memory */
        } else if ((m.home != addr || sfd != fd) && (((m.home - addr) & hm) || edges)) {
            /* attached elsewhere (PCR fills its data segment through a temporary
               attachment, then attaches it over the data): its contents move here */
            arena_copy(fd, addr, sfd, m.home, len);
            if (rt_trace & TR_MMAP || sfd != fd) rt_log("shmat(%u): contents moved from %08x to %08x", a1, m.home, addr);
            base = m.home = addr;
            m.arena = arena_pid;
            sfd = fd;
            meta_rw((int)a1, &m, 1);
        }
        fd = sfd;
        /* what else lives in the edge host pages goes into the arena too (it is shared
           from now on: so it is in a SysV system with 16 KB pages) */
        for (uint64_t q = lo; q < hi; q += 4096)
            if ((q < addr || q >= (uint64_t)addr + len) && rt_is_mapped((uint32_t)q, 4096)) {
                char tmp[4096];
                int pr = 0;
                rt_force_writable((uint32_t)q);   /* (readable, whatever the guest's protection) */
                memcpy(tmp, G2H((uint32_t)q), 4096);
                if (pwrite(fd, tmp, 4096, base + (q - addr)) != 4096) pr = -1;
                if (pr) rt_log("shmat: edge page %08x: %s", (uint32_t)q, strerror(errno));
            }
        void *h = mmap(G2H((uint32_t)lo), hi - lo, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd,
                       (off_t)(base - (addr - lo)));
        if (h == MAP_FAILED) { rt_log("shmat(%u) at %08x: %s", a1, addr, strerror(errno)); return -1; }
        rt_mark(addr, len, 1);
        rt_protect(addr, len, (a3 & 010000) ? PROT_READ : PROT_READ | PROT_WRITE);
        for (int k = 0; k < 256; k++) if (!shm_att[k].len) { shm_att[k].addr = addr; shm_att[k].len = len; break; }
        if (rt_trace & TR_MMAP) rt_log("shmat(%u) at %08x len %#x (arena %#llx)", a1, addr, len, (unsigned long long)base);
        return addr;
    }
    case 2: {   /* shmdt(addr) */
        for (int k = 0; k < 256; k++)
            if (shm_att[k].len && shm_att[k].addr == a1) {
                rt_unmap(a1, shm_att[k].len);
                shm_att[k].len = 0;
                return 0;
            }
        errno = EINVAL; return -1;
    }
    case 1: {   /* shmctl(id, cmd, buf) */
        int cmd = (int)a2;
        struct shm_meta m;
        if (meta_rw((int)a1, &m, 0) < 0) return -1;
        shm_path((int)a1, p, sizeof p);
        struct stat st;
        if (stat(p, &st) < 0) { errno = EINVAL; return -1; }
        if (cmd == 10) return unlink(p);                       /* IPC_RMID */
        if (cmd == 12) {                                       /* IPC_STAT */
            memset(G2H(a3), 0, 112);
            ST32(a3 + 0, st.st_uid); ST32(a3 + 4, st.st_gid); ST32(a3 + 8, st.st_uid);
            ST32(a3 + 12, st.st_gid); ST32(a3 + 16, st.st_mode & 0777); ST32(a3 + 44, m.size);
            ST32(a3 + 60, (uint32_t)getpid()); ST32(a3 + 64, 1);
            return 0;
        }
        return 0;                                              /* IPC_SET, SHM_LOCK/UNLOCK */
    }
    }
    errno = EINVAL; return -1;
}


static char *replace_text(const char *s, const char *old, const char *newv)
{
    const char *hit = strstr(s, old);
    if (!hit) return (char *)s;
    size_t sl = strlen(s), ol = strlen(old), nl = strlen(newv);
    size_t count = 0;
    for (const char *p = s; (p = strstr(p, old)); p += ol) count++;
    char *out = malloc(sl + count * nl + 1), *w = out;
    const char *p = s;
    while ((hit = strstr(p, old))) {
        size_t n = (size_t)(hit - p);
        memcpy(w, p, n); w += n;
        memcpy(w, newv, nl); w += nl;
        p = hit + ol;
    }
    strcpy(w, p);
    return out;
}

/* Cedar's documented compile pipeline still names the historical SPARC compiler
 * (/project/cedar10.1/bin/ccc) or /bin/cc inside the shell script it asks PCR to
 * execute.  The process is a real host shell, so redirect those command words to
 * the port's SPARC cross-compiler driver before execing it. */
static void rewrite_cedar_cc(char **argv)
{
    const char *cc = getenv("CEDAR_SUNCC");
    if (!cc || !*cc) return;
    for (int i = 0; argv[i]; i++) {
        argv[i] = replace_text(argv[i], "/project/cedar10.1/bin/ccc", cc);
        argv[i] = replace_text(argv[i], "/project/pcedar2.0/bin/ccc", cc);
        argv[i] = replace_text(argv[i], "/bin/cc", cc);
    }
}

/* Run a host program for the guest.  Returns only on failure. */
int rt_host_exec(const char *p, char **argv, char **envp)
{
    if (rt_trace) {
        char ab[2048]; int o = 0;
        for (int k = 0; argv[k] && o < 2000; k++) o += snprintf(ab + o, sizeof ab - o, " '%s'", argv[k]);
        rt_log("execve(\"%s\")%s", p, ab);
    }
    fflush(NULL);
    execve(p, argv, envp);
    return -1;
}

int rt_sunos4_trap;
int rt_sunos4_abi;

uint32_t sol_syscall(CPU *C, uint32_t pc)
{
    uint32_t n = C->g[1], r0 = 0, r1 = C->w[1];
    int sunos4 = rt_sunos4_trap;
    rt_sunos4_trap = 0;
    if (sunos4) {
        switch (n) {
        case 7: n = 1006; break;                    /* wait4 */
        case 38: n = 18; break;                     /* stat */
        case 40: n = 88; break;                     /* lstat */
        case 62: n = 28; break;                     /* fstat */
        case 66: n = 119; break;                    /* vfork */
        case 57: n = 89; break;                     /* symlink */
        case 58: n = 90; break;                     /* readlink */
        case 73: n = 117; break;                    /* munmap */
        case 74: n = 116; break;                    /* mprotect */
        case 78: n = 114; break;                    /* mincore */
        case 79: n = 92; break;                     /* getgroups */
        case 81: C->w[0] = 0; n = 39; break;        /* getpgrp */
        case 82: C->w[0] = 1; n = 39; break;        /* setpgrp */
        case 83: n = 158; break;                    /* setitimer */
        case 87: n = 1000; break;                   /* gethostname */
        case 89: n = 1001; break;                   /* getdtablesize */
        case 90: n = 1007; break;                   /* dup2 */
        case 92: n = 62; break;                     /* fcntl */
        case 93: n = 1008; break;                   /* select */
        case 95: n = 58; break;                     /* fsync */
        case 97: n = 1019; break;                   /* socket */
        case 101: n = 1020; break;                  /* send */
        case 102: n = 1021; break;                  /* recv */
        case 108: n = 1002; break;                  /* sigvec */
        case 109: n = 1003; break;                  /* sigblock */
        case 110: n = 1004; break;                  /* sigsetmask */
        case 111: n = 1009; break;                  /* sigpause */
        case 112: n = 1010; break;                  /* sigstack */
        case 113: n = 1022; break;                  /* recvmsg */
        case 114: n = 1023; break;                  /* sendmsg */
        case 116: n = 156; break;                   /* gettimeofday */
        case 117: n = 1011; break;                  /* getrusage */
        case 120: n = 121; break;                   /* readv */
        case 121: n = 122; break;                   /* writev */
        case 124: n = 93; break;                    /* fchmod */
        case 128: n = 134; break;                   /* rename */
        case 129: n = 1012; break;                  /* truncate */
        case 130: n = 1013; break;                  /* ftruncate */
        case 131: n = 1005; break;                  /* flock */
        case 135: n = 1018; break;                  /* socketpair */
        case 136: n = 80; break;                    /* mkdir */
        case 137: n = 79; break;                    /* rmdir */
        case 134: n = 1024; break;                  /* shutdown */
        case 138: n = 1014; break;                  /* utimes */
        case 139: n = 1033; break;                  /* sigreturn */
        case 142: n = 1015; break;                  /* gethostid */
        case 144: n = 129; break;                   /* getrlimit */
        case 145: n = 128; break;                   /* setrlimit */
        case 146: n = 1016; break;                  /* killpg */
        case 157: n = 35; break;                    /* statfs */
        case 158: n = 38; break;                    /* fstatfs */
        case 162: n = 1017; break;                  /* getdomainname */
        case 169: n = 53; break;                    /* semsys */
        case 171: n = 52; break;                    /* shmsys */
        case 174: n = 81; break;                    /* getdents */
        }
    }
    if (sunos4 && n == 52 && A(0) == 1 && A(2) <= 2) C->w[2] += 10;   /* BSD IPC cmd */
    char pbuf0[4096], pbuf1[4096];
    int e = 0, split_retry = 0;
    off_t rw_pos = -2;
    if (rt_hps > 4096 && (n == 3 || n == 4))
        rw_pos = lseek((int)SA(0), 0, SEEK_CUR);
restart:
    if (rt_trace & TR_SYSCALLS)
        rt_log("syscall %u %s(%#x, %#x, %#x, %#x, %#x) pc=%08x", n, scname(n), A(0), A(1), A(2), A(3), A(4), pc);
    if (rt_trace & TR_FILES) {
        switch (n) {   /* path-taking calls not otherwise logged */
        case 8: case 9: case 10: case 12: case 14: case 15: case 16: case 33: case 59: case 61: case 79:
        case 80: case 89: case 90: case 103: case 134: case 224: {
            char cwd[512];
            if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "?");
            rt_log("%s(\"%s\"%s%s%s) cwd=%s", scname(n), gstr(A(0)),
                   (n == 9 || n == 89 || n == 134) ? ", \"" : "", (n == 9 || n == 89 || n == 134) ? gstr(A(1)) : "",
                   (n == 9 || n == 89 || n == 134) ? "\"" : "", cwd);
            break;
        }
        }
    }
    switch (n) {
    case 1000: {  /* SunOS gethostname(name, len) */
        char hn[256];
        if (gethostname(hn, sizeof hn) < 0) goto err;
        hn[sizeof hn - 1] = 0;
        size_t l = strlen(hn) + 1;
        if (l > A(1)) l = A(1);
        memcpy(G2H(A(0)), hn, l);
        RET(0);
    }
    case 1001: RET(rt_nofile_cur);   /* SunOS getdtablesize */
    case 1002: {  /* SunOS sigvec(sig, {handler,mask,flags}, old) */
        static uint32_t tmp;
        if (!tmp) tmp = rt_gmalloc(32);
        int s = SA(0), act = A(1), oact = A(2);
        if (act) {
            ST32(tmp, LD32(act + 8));       /* Solaris flags first */
            ST32(tmp + 4, LD32(act));       /* then handler */
            ST32(tmp + 8, LD32(act + 4));
            ST32(tmp + 12, 0); ST32(tmp + 16, 0); ST32(tmp + 20, 0);
        }
        int e2 = sol_sigaction(C, s, act ? tmp : 0, oact ? tmp : 0);
        if (e2) { errno = e2; goto errno_e; }
        if (oact) {
            ST32(oact, LD32(tmp + 4));
            ST32(oact + 4, LD32(tmp + 8));
            ST32(oact + 8, LD32(tmp));
        }
        RET(0);
    }
    case 1003: case 1004: {  /* SunOS sigblock / sigsetmask */
        uint32_t old = rt_sig_mask_get(0), m[4];
        for (int i = 0; i < 4; i++) m[i] = rt_sig_mask_get(i);
        m[0] = n == 1003 ? old | A(0) : A(0);
        rt_sig_mask_set(m);
        RET(old);
    }
    case 1005: RET(0);   /* SunOS flock: advisory only; not used for correctness here */
    case 1006: {  /* SunOS wait4(pid, statusp, options, rusage) */
        int st;
        struct rusage ru;
        pid_t p = wait4(SA(0), &st, SA(2), &ru);
        if (p < 0) goto err;
        if (A(1)) ST32(A(1), fix_status(st));
        RET(p);
    }
    case 1007: { int r = dup2(SA(0), SA(1)); if (r < 0) goto err; fd_copy(SA(0), r); RET(r); }
    case 1008: {  /* SunOS select(n, in, out, err, timeval) */
        fd_set r, w, x, *rp = 0, *wp = 0, *xp = 0;
        struct timeval tv, *tvp = 0;
        FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&x);
        for (int fd = 0; fd < SA(0) && fd < FD_SETSIZE; fd++) {
            uint32_t m = 1u << (fd & 31);
            if (A(1) && (LD32(A(1) + 4 * (fd / 32)) & m)) FD_SET(fd, &r);
            if (A(2) && (LD32(A(2) + 4 * (fd / 32)) & m)) FD_SET(fd, &w);
            if (A(3) && (LD32(A(3) + 4 * (fd / 32)) & m)) FD_SET(fd, &x);
        }
        rp = A(1) ? &r : 0; wp = A(2) ? &w : 0; xp = A(3) ? &x : 0;
        if (A(4)) { tv.tv_sec = LD32(A(4)); tv.tv_usec = LD32(A(4) + 4); tvp = &tv; }
        int rr = rt_sig_select(SA(0), rp, wp, xp, tvp);
        if (rr < 0) goto err;
        int nw = (SA(0) + 31) / 32;
        for (int i = 0; i < nw; i++) {
            if (A(1)) ST32(A(1) + 4 * i, 0);
            if (A(2)) ST32(A(2) + 4 * i, 0);
            if (A(3)) ST32(A(3) + 4 * i, 0);
        }
        for (int fd = 0; fd < SA(0) && fd < FD_SETSIZE; fd++) {
            uint32_t m = 1u << (fd & 31);
            if (A(1) && FD_ISSET(fd, &r)) ST32(A(1) + 4 * (fd / 32), LD32(A(1) + 4 * (fd / 32)) | m);
            if (A(2) && FD_ISSET(fd, &w)) ST32(A(2) + 4 * (fd / 32), LD32(A(2) + 4 * (fd / 32)) | m);
            if (A(3) && FD_ISSET(fd, &x)) ST32(A(3) + 4 * (fd / 32), LD32(A(3) + 4 * (fd / 32)) | m);
        }
        RET(rr);
    }
    case 1009: {  /* SunOS sigpause(mask): approximately sigsuspend */
        uint32_t old[4], m[4];
        for (int i = 0; i < 4; i++) { old[i] = rt_sig_mask_get(i); m[i] = old[i]; }
        m[0] = A(0);
        rt_sig_mask_set(m);
        rt_sig_pause();
        rt_sig_mask_set(old);
        errno = EINTR; goto err;
    }
    case 1010: RET(0);   /* SunOS sigstack: the emulator maintains its own alternate stack */
    case 1011: {  /* SunOS getrusage(who, rusage): first six words are enough for PCR */
        struct rusage ru;
        if (getrusage(SA(0), &ru) < 0) goto err;
        if (A(1)) {
            ST32(A(1), ru.ru_utime.tv_sec); ST32(A(1) + 4, ru.ru_utime.tv_usec);
            ST32(A(1) + 8, ru.ru_stime.tv_sec); ST32(A(1) + 12, ru.ru_stime.tv_usec);
            ST32(A(1) + 16, ru.ru_maxrss); ST32(A(1) + 20, ru.ru_minflt);
        }
        RET(0);
    }
    case 1012: CHK(truncate(PATH(0), (off_t)(int32_t)A(1)));
    case 1013: CHK(ftruncate(SA(0), (off_t)(int32_t)A(1)));
    case 1014: {  /* SunOS utimes(path, timeval[2]) */
        struct timeval tv[2];
        if (!A(1)) CHK(utimes(PATH(0), NULL));
        tv[0].tv_sec = LD32(A(1)); tv[0].tv_usec = LD32(A(1) + 4);
        tv[1].tv_sec = LD32(A(1) + 8); tv[1].tv_usec = LD32(A(1) + 12);
        CHK(utimes(PATH(0), tv));
    }
    case 1015: RET((uint32_t)gethostid());
    case 1016: rt_pre_signal_fence(); CHK(kill(-SA(0), sol2linux_sig(SA(1))));
    case 1017: {  /* SunOS getdomainname(name, len) */
        const char *d = "local";
        size_t l = strlen(d) + 1;
        if (l > A(1)) l = A(1);
        memcpy(G2H(A(0)), d, l);
        RET(0);
    }
    case 1033: return rt_sigreturn4(C, A(0));
    case 1018: {  /* SunOS socketpair(domain, type, protocol, sv[2]) */
        int fds[2];
        if (socketpair(SA(0), SA(1), SA(2), fds) < 0) goto err;
        fd_clear(fds[0]); fd_clear(fds[1]);
        ST32(A(3), fds[0]); ST32(A(3) + 4, fds[1]);
        RET(0);
    }
    case 1019: { int fd = socket(SA(0), SA(1), SA(2)); if (fd < 0) goto err; fd_clear(fd); RET(fd); }
    case 1020: CHK(send(SA(0), G2H(A(1)), A(2), SA(3) | MSG_NOSIGNAL));
    case 1021: CHK(recv(SA(0), G2H(A(1)), A(2), SA(3)));
    case 1022: case 1023: {  /* SunOS recvmsg/sendmsg, old msghdr with accrights */
        uint32_t mp = A(1);
        struct iovec iv[16];
        uint32_t iovp = LD32(mp + 8);
        int iovlen = (int32_t)LD32(mp + 12);
        if (iovlen < 0 || iovlen > 16) { errno = EINVAL; goto err; }
        for (int i = 0; i < iovlen; i++) {
            iv[i].iov_base = G2H(LD32(iovp + 8 * i));
            iv[i].iov_len = LD32(iovp + 8 * i + 4);
        }
        uint32_t acc = LD32(mp + 16), acclen = LD32(mp + 20);
        char cbuf[CMSG_SPACE(sizeof(int) * 16)];
        struct msghdr m;
        memset(&m, 0, sizeof m);
        m.msg_iov = iv; m.msg_iovlen = iovlen;
        if (n == 1023 && acc && acclen) {
            m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
            struct cmsghdr *c = CMSG_FIRSTHDR(&m);
            c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
            int nf = acclen / 4;
            if (nf > 16) nf = 16;
            for (int i = 0; i < nf; i++) memcpy(CMSG_DATA(c) + 4 * i, &(int){(int)LD32(acc + 4 * i)}, 4);
            c->cmsg_len = CMSG_LEN(nf * 4);
            m.msg_controllen = c->cmsg_len;
        }
        long rr = n == 1022 ? recvmsg(SA(0), &m, SA(2)) : sendmsg(SA(0), &m, SA(2) | MSG_NOSIGNAL);
        if (rr < 0) goto err;
        if (n == 1022 && acc && acclen) {
            struct cmsghdr *c = CMSG_FIRSTHDR(&m);
            int nf = 0;
            if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                nf = (c->cmsg_len - CMSG_LEN(0)) / 4;
                if (nf * 4 > (int)acclen) nf = acclen / 4;
                for (int i = 0; i < nf; i++) { int fd; memcpy(&fd, CMSG_DATA(c) + 4 * i, 4); ST32(acc + 4 * i, fd); }
            }
            ST32(mp + 20, nf * 4);
        }
        RET(rr);
    }
    case 1024: CHK(shutdown(SA(0), SA(1)));
    case 0: {   /* indirect syscall */
        C->g[1] = A(0);
        memmove(&C->w[0], &C->w[1], 5 * 4);
        rt_sunos4_trap = sunos4;
        return sol_syscall(C, pc);
    }
    case 1:     /* exit */
        if (rt_trace) rt_log("exit(%d)", SA(0));
        rt_sync_shared(0, 0xffffffffu, 0);
        rt_cleanup_ipc();
        fflush(NULL);
        _exit(SA(0));
    case 2: case 143: case 119: {   /* fork, fork1, vfork */
        fflush(NULL);
        pid_t p = fork();
        if (p < 0) goto err;
        if (p == 0) { rt_sig_after_fork(); r0 = getppid(); r1 = 1; goto ok2; }
        r0 = p; r1 = 0; goto ok2;
    }
    case 3:
        rt_shared_before_read(SA(0));
        CHK(read(SA(0), G2H(A(1)), A(2)));
    case 4: {
        off_t pos = lseek(SA(0), 0, SEEK_CUR);
        ssize_t v = write(SA(0), G2H(A(1)), A(2));
        if (v < 0) goto err;
        if (v > 0) rt_shared_after_write(SA(0), pos, G2H(A(1)), (size_t)v);
        RET(v);
    }
    case 5: case 225: {
        const char *p = PATH(0);
        int fl = sol2linux_oflags(A(1));
        int pty_master = legacy_pty_unit(p, 1);
        long r = pty_master >= 0 ? open_legacy_pty_master(pty_master)
               : ((fl & O_ACCMODE) == O_RDONLY && is_self_exe(p)) ? open_self_image()
               : ((fl & O_ACCMODE) == O_RDONLY && !strcmp(p, "/etc/mnttab")) ? open_mnttab()
               : open(p, fl, A(2));
        if (rt_trace & TR_FILES) rt_log("open(\"%s\", %#x) = %ld", p, A(1), r < 0 ? -(long)errno : r);
        CHK(r);
    }
    case 6:
        if (SA(0) >= RT_RESERVED_FD) RET(0);
        close_legacy_pty_master(SA(0));
        fd_clear(SA(0));
        CHK(close(SA(0)));
    case 7: {   /* wait */
        int st;
        pid_t p = wait(&st);
        if (p < 0) goto err;
        r0 = p; r1 = fix_status(st); goto ok2;
    }
    case 8: case 224: CHK(creat(PATH(0), A(1)));
    case 9: { const char *a = PATH(0), *b = PATH(1); CHK(link(a, b)); }
    case 10: CHK(unlink(PATH(0)));
    case 12: CHK(chdir(PATH(0)));
    case 13: RET(time(NULL));
    case 14: CHK(mknod(PATH(0), A(1), A(2)));
    case 15: CHK(chmod(PATH(0), A(1)));
    case 16: CHK(chown(PATH(0), SA(1), SA(2)));
    case 17: {  /* brk */
        uint32_t nb = A(0);
        if (nb < rt_brk_start) RET(0);
        uint32_t newp = (nb + rt_gps - 1) & ~(rt_gps - 1);
        if (newp > rt_brk_mapped) {
            for (uint32_t q = rt_brk_mapped; q < newp; q += 4096)
                if (rt_is_mapped(q, 1)) { errno = ENOMEM; goto err; }
            if (rt_map_fixed(rt_brk_mapped, newp - rt_brk_mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) {
                errno = ENOMEM; goto err;
            }
            rt_brk_mapped = newp;
        }
        rt_brk_cur = nb;
        RET(0);
    }
    case 18: case 88: case 28: {
        struct stat st;
        int r = n == 28 ? fstat(SA(0), &st) : n == 18 ? stat(PATH(0), &st) : lstat(PATH(0), &st);
        if (r == 0 && n != 28 && S_ISREG(st.st_mode) && is_self_exe(PATH(0))) st.st_size = rt_image_end - rt_image;
        if (rt_trace & TR_FILES && n != 28) rt_log("%sstat(\"%s\") = %d", n == 88 ? "l" : "", gstr(A(0)), r < 0 ? -errno : r);
        if (r < 0) goto err;
        if (n == 28 && SA(0) >= 0 && SA(0) < MAXFD && fd_is_pipe[SA(0)]) st.st_mode = (st.st_mode & ~S_IFMT) | S_IFIFO;
        put_stat(A(1), &st);
        RET(0);
    }
    case 215: case 216: case 217: {
        struct stat st;
        int r = n == 217 ? fstat(SA(0), &st) : n == 215 ? stat(PATH(0), &st) : lstat(PATH(0), &st);
        if (r == 0 && n != 217 && S_ISREG(st.st_mode) && is_self_exe(PATH(0))) st.st_size = rt_image_end - rt_image;
        if (r < 0) goto err;
        if (n == 217 && SA(0) >= 0 && SA(0) < MAXFD && fd_is_pipe[SA(0)]) st.st_mode = (st.st_mode & ~S_IFMT) | S_IFIFO;
        put_stat64(A(1), &st);
        RET(0);
    }
    case 19: CHK(lseek(SA(0), SA(1), SA(2)));
    case 175: {  /* llseek: fd, offset hi, offset lo, whence */
        off_t o = ((off_t)A(1) << 32) | A(2);
        off_t r = lseek(SA(0), o, SA(3));
        if (r < 0) goto err;
        r0 = (uint32_t)((uint64_t)r >> 32); r1 = (uint32_t)r; goto ok2;
    }
    case 20: r0 = getpid(); r1 = getppid(); goto ok2;
    case 23: CHK(setuid(A(0)));
    case 24: r0 = getuid(); r1 = geteuid(); goto ok2;
    case 47: r0 = getgid(); r1 = getegid(); goto ok2;
    case 46: CHK(setgid(A(0)));
    case 27: RET(alarm(A(0)));
    case 29: rt_sig_pause(); errno = EINTR; goto err;
    case 30: {
        if (A(1)) {
            struct utimbuf u = {.actime = LD32(A(1)), .modtime = LD32(A(1) + 4)};
            CHK(utime(PATH(0), &u));
        }
        CHK(utime(PATH(0), NULL));
    }
    case 33: CHK(access(PATH(0), A(1)));
    case 36: sync(); RET(0);
    case 37: {
        int s = sol2linux_sig(SA(1));
        if (A(1) && !s) { errno = EINVAL; goto err; }
        if (s == SIGKILL || s == SIGTERM || (int32_t)A(0) <= 0)
            rt_log("kill(%d, %s) at %08x", SA(0), strsignal(s), pc);
        /* PCR publishes the rescheduling/order word in shared memory immediately
           before signaling the other process.  Keep that SPARC TSO ordering on
           weakly ordered hosts: without the fence the signal can arrive first,
           be consumed, and the target then sleep on the still-stale word. */
        rt_pre_signal_fence();
        CHK(kill(SA(0), s));
    }
    case 39:    /* pgrpsys */
        switch (A(0)) {
        case 0: RET(getpgrp());
        case 1: CHK(setpgid(0, 0) == 0 ? getpgrp() : -1);
        case 2: CHK(getsid(SA(1)));
        case 3: CHK(setsid());
        case 4: CHK(getpgid(SA(1)));
        case 5: CHK(setpgid(SA(1), SA(2)));
        }
        errno = EINVAL; goto err;
    case 41: { int r = dup(SA(0)); if (r < 0) goto err; fd_copy(SA(0), r); RET(r); }
    case 42: {
        int fds[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) goto err;
        fd_clear(fds[0]); fd_clear(fds[1]);
        if (fds[0] < MAXFD) fd_is_pipe[fds[0]] = 1;
        if (fds[1] < MAXFD) fd_is_pipe[fds[1]] = 1;
        r0 = fds[0]; r1 = fds[1]; goto ok2;
    }
    case 43: {
        struct tms t;
        clock_t c = times(&t);
        if (A(0)) { ST32(A(0), t.tms_utime); ST32(A(0) + 4, t.tms_stime); ST32(A(0) + 8, t.tms_cutime); ST32(A(0) + 12, t.tms_cstime); }
        RET(c);
    }
    case 44: RET(0);    /* profil */
    case 52: {  /* shmsys */
        if (use_file_shm()) {
            long mr = mac_shmsys(A(0), A(1), A(2), A(3));
            if (mr < 0) goto err;
            RET((uint32_t)mr);
        }
        switch (A(0)) {
        case 0: {   /* shmat(id, addr, flg) */
            uint32_t addr = A(2);
            struct shmid_ds ds;
            if (shmctl(SA(1), IPC_STAT, &ds) < 0) goto err;
            uint32_t len = (ds.shm_segsz + rt_hps - 1) & ~(rt_hps - 1);
            if (!addr) addr = rt_find_free(len, 0xef000000u, 1 << 16);
            if (A(3) & 020000 /*SHM_RND*/) addr &= ~(uint32_t)0xffff;
#ifdef SHM_REMAP
            void *h = shmat(SA(1), G2H(addr), SHM_REMAP | ((A(3) & 010000) ? SHM_RDONLY : 0));
#else
            void *h = shmat(SA(1), G2H(addr), (A(3) & 010000) ? SHM_RDONLY : 0);
#endif
            if (h == (void *)-1) goto err;
            rt_mark(addr, len, 1);
            if (rt_trace & TR_MMAP) rt_log("shmat(%d) at %08x len %#x", SA(1), addr, len);
            RET(addr);
        }
        case 1: {   /* shmctl(id, cmd, buf) */
            int cmd = SA(2);
#ifdef SHM_LOCK
            int lc = cmd == 10 ? IPC_RMID : cmd == 11 ? IPC_SET : cmd == 12 ? IPC_STAT : cmd == 3 ? SHM_LOCK : cmd == 4 ? SHM_UNLOCK : -1;
#else
            int lc = cmd == 10 ? IPC_RMID : cmd == 11 ? IPC_SET : cmd == 12 ? IPC_STAT : -1;
#endif
            if (lc == IPC_STAT) {
                struct shmid_ds ds;
                if (shmctl(SA(1), IPC_STAT, &ds) < 0) goto err;
                uint32_t b = A(3);
                memset(G2H(b), 0, 112);
                ST32(b + 0, ds.shm_perm.uid); ST32(b + 4, ds.shm_perm.gid); ST32(b + 8, ds.shm_perm.cuid);
                ST32(b + 12, ds.shm_perm.cgid); ST32(b + 16, ds.shm_perm.mode);
                ST32(b + 24, HOST_IPC_KEY(ds.shm_perm));
                ST32(b + 44, (uint32_t)ds.shm_segsz);
                ST32(b + 56, ds.shm_lpid); ST32(b + 60, ds.shm_cpid); ST32(b + 64, (uint32_t)ds.shm_nattch);
                RET(0);
            }
            if (lc == IPC_SET) {
                struct shmid_ds ds;
                if (shmctl(SA(1), IPC_STAT, &ds) < 0) goto err;
                ds.shm_perm.uid = LD32(A(3)); ds.shm_perm.gid = LD32(A(3) + 4); ds.shm_perm.mode = LD32(A(3) + 16) & 0777;
                CHK(shmctl(SA(1), IPC_SET, &ds));
            }
            if (lc < 0) { errno = EINVAL; goto err; }
            CHK(shmctl(SA(1), lc, NULL));
        }
        case 2: {   /* shmdt(addr) */
            CHK(shmdt(G2H(A(1))));
        }
        case 3: {   /* shmget(key, size, flg) */
            long r = shmget(SA(1), A(2), SA(3));
            if (r >= 0) note_private_shm(SA(1), (int)r);
            if (rt_trace & TR_MMAP) rt_log("shmget(key=%#x, size=%#x, flg=%#o) = %ld", A(1), A(2), A(3), r);
            CHK(r);
        }
        }
        errno = EINVAL; goto err;
    }
    case 53: {  /* semsys */
        switch (A(0)) {
        case 0: {   /* semctl(id, num, cmd, arg) */
            int cmd = SA(3), lc;
            switch (cmd) {
            case 3: lc = GETNCNT; break; case 4: lc = GETPID; break; case 5: lc = GETVAL; break;
            case 6: lc = GETALL; break; case 7: lc = GETZCNT; break; case 8: lc = SETVAL; break;
            case 9: lc = SETALL; break; case 10: lc = IPC_RMID; break; case 11: lc = IPC_SET; break;
            case 12: lc = IPC_STAT; break; default: errno = EINVAL; goto err;
            }
            union semun { int val; struct semid_ds *buf; unsigned short *array; } u;
            uint32_t ga = A(4);
            if (lc == SETVAL) { u.val = (int)ga; CHK(semctl(SA(1), SA(2), SETVAL, u)); }
            if (lc == GETALL || lc == SETALL) {
                struct semid_ds ds; u.buf = &ds;
                if (semctl(SA(1), 0, IPC_STAT, u) < 0) goto err;
                unsigned short arr[1024]; int ns = ds.sem_nsems > 1024 ? 1024 : ds.sem_nsems;
                if (lc == SETALL) for (int i = 0; i < ns; i++) arr[i] = LDU16(ga + 2 * i);
                u.array = arr;
                if (semctl(SA(1), 0, lc, u) < 0) goto err;
                if (lc == GETALL) for (int i = 0; i < ns; i++) ST16(ga + 2 * i, arr[i]);
                RET(0);
            }
            if (lc == IPC_STAT) {
                struct semid_ds ds; u.buf = &ds;
                if (semctl(SA(1), 0, IPC_STAT, u) < 0) goto err;
                uint32_t b = ga;
                memset(G2H(b), 0, 80);
                ST32(b, ds.sem_perm.uid); ST32(b + 4, ds.sem_perm.gid); ST32(b + 8, ds.sem_perm.cuid);
                ST32(b + 12, ds.sem_perm.cgid); ST32(b + 16, ds.sem_perm.mode); ST32(b + 24, HOST_IPC_KEY(ds.sem_perm));
                ST16(b + 48, ds.sem_nsems);
                RET(0);
            }
            if (lc == IPC_SET) {
                struct semid_ds ds; u.buf = &ds;
                if (semctl(SA(1), 0, IPC_STAT, u) < 0) goto err;
                ds.sem_perm.uid = LD32(ga); ds.sem_perm.gid = LD32(ga + 4); ds.sem_perm.mode = LD32(ga + 16) & 0777;
                CHK(semctl(SA(1), 0, IPC_SET, u));
            }
            CHK(semctl(SA(1), SA(2), lc));
        }
        case 1: {
            long r = semget(SA(1), SA(2), SA(3));
            if (rt_trace & TR_MMAP) rt_log("semget(key=%#x, n=%d, flg=%#o) = %ld", A(1), SA(2), A(3), r);
            CHK(r);
        }
        case 2: {   /* semop(id, sops, nsops) */
            int ns = SA(3);
            struct sembuf b[64];
            if (ns > 64 || ns < 0) { errno = E2BIG; goto err; }
            for (int i = 0; i < ns; i++) {
                uint32_t a = A(2) + 6 * i;
                b[i].sem_num = LDU16(a); b[i].sem_op = (short)LDU16(a + 2); b[i].sem_flg = (short)LDU16(a + 4);
            }
            if (rt_trace & TR_MMAP)
                for (int i = 0; i < ns; i++) rt_log("semop(%d): sem %d op %d flg %#o", SA(1), b[i].sem_num, b[i].sem_op, b[i].sem_flg);
            CHK(semop(SA(1), b, ns));
        }
        }
        errno = EINVAL; goto err;
    }
    case 54: {  /* ioctl */
        int fd = SA(0);
        uint32_t req = A(1), arg = A(2);
        switch (req) {
        case 0x540d: case 0x5401: case 0x40125401: {   /* TCGETS / TCGETA (unencoded and encoded termio) */
            struct termios t;
            if (tcgetattr(fd, &t) < 0) goto err;
            if (req == 0x540d) put_termios(arg, &t);
            else { /* termio: u16 flags x4, u8 line, u8 cc[8] */
                ST16(arg, tf_tosol(tf_i, t.c_iflag)); ST16(arg + 2, tf_tosol(tf_o, t.c_oflag));
                ST16(arg + 4, cflag_tosol(&t)); ST16(arg + 6, tf_tosol(tf_l, t.c_lflag));
                ST8(arg + 8, 0);
                for (int i = 0; i < 8; i++) ST8(arg + 9 + i, cc_s2l[i] >= 0 ? t.c_cc[cc_s2l[i]] : 0);
            }
            RET(0);
        }
        case 0x540e: case 0x540f: case 0x5410: {
            struct termios t;
            if (tcgetattr(fd, &t) < 0) goto err;
            get_termios(arg, &t);
            CHK(tcsetattr(fd, req == 0x540e ? TCSANOW : req == 0x540f ? TCSADRAIN : TCSAFLUSH, &t));
        }
        case 0x5402: case 0x5403: case 0x5404: case 0x80125402: case 0x80125403: case 0x80125404: {   /* TCSETA / TCSETAW / TCSETAF (struct termio) */
            struct termios t;
            if (tcgetattr(fd, &t) < 0) goto err;
            set_flags(&t, LDU16(arg), LDU16(arg + 2), LDU16(arg + 4), LDU16(arg + 6));
            for (int i = 0; i < 8; i++) if (cc_s2l[i] >= 0) t.c_cc[cc_s2l[i]] = LDU8(arg + 9 + i);
            if (!(t.c_lflag & ICANON)) { t.c_cc[VMIN] = LDU8(arg + 9 + 4); t.c_cc[VTIME] = LDU8(arg + 9 + 5); }
            CHK(tcsetattr(fd, (req == 0x5402 || req == 0x80125402) ? TCSANOW : (req == 0x5403 || req == 0x80125403) ? TCSADRAIN : TCSAFLUSH, &t));
        }
        case 0x5468: {  /* TIOCGWINSZ */
            struct winsize ws;
            if (ioctl(fd, TIOCGWINSZ, &ws) < 0) goto err;
            ST16(arg, ws.ws_row); ST16(arg + 2, ws.ws_col); ST16(arg + 4, ws.ws_xpixel); ST16(arg + 6, ws.ws_ypixel);
            RET(0);
        }
        case 0x5467: {  /* TIOCSWINSZ */
            struct winsize ws = {LDU16(arg), LDU16(arg + 2), LDU16(arg + 4), LDU16(arg + 6)};
            CHK(ioctl(fd, TIOCSWINSZ, &ws));
        }
        case 0x7414: case 0x5414: { /* TIOCGPGRP */
            pid_t p = tcgetpgrp(fd);
            if (p < 0) goto err;
            ST32(arg, p); RET(0);
        }
        case 0x7415: case 0x5415: CHK(tcsetpgrp(fd, LD32(arg)));
        case 0x7471:    /* TIOCNOTTY: give up the controlling terminal (a helper about to run detached) */
            if (!isatty(fd)) { errno = ENOTTY; goto err; }
            CHK(ioctl(fd, TIOCNOTTY, 0));
        case 0x4004667f: {  /* FIONREAD */
            int v;
            if (ioctl(fd, FIONREAD, &v) < 0) goto err;
            ST32(arg, v); RET(0);
        }
        case 0x8004667e: { int v = LD32(arg); CHK(ioctl(fd, FIONBIO, &v)); }
        case 0x8004667d: { int v = LD32(arg); CHK(ioctl(fd, FIOASYNC, &v)); }
        case 0x40047307: {  /* SIOCATMARK */
            int v;
            if (ioctl(fd, SIOCATMARK, &v) < 0) goto err;
            RET(v);
        }
        case 0x8004667c: case 0x80047308: {  /* FIOSETOWN / SIOCSPGRP */
            int v = LD32(arg);
            CHK(fcntl(fd, F_SETOWN, v));
        }
        case 0x4004667b: case 0x40047309: { /* FIOGETOWN / SIOCGPGRP */
            int v = fcntl(fd, F_GETOWN);
            ST32(arg, v); RET(0);
        }
        case 0x20006601: CHK(fcntl(fd, F_SETFD, FD_CLOEXEC));   /* FIOCLEX */
        case 0x20006602: CHK(fcntl(fd, F_SETFD, 0));            /* FIONCLEX */
        case 0xc020690d: case 0xc0206911: case 0xc0206919: case 0xc0206917: {
            /* SIOCGIFADDR / SIOCGIFFLAGS / SIOCGIFNETMASK / SIOCGIFBRDADDR on struct ifreq
               {char name[16]; union {struct sockaddr; short flags;}} (big-endian sockaddr) */
            struct ifreq r; memset(&r, 0, sizeof r);
            memcpy(r.ifr_name, G2H(arg), 16); r.ifr_name[15] = 0;
            int s2 = socket(AF_INET, SOCK_DGRAM, 0);
            unsigned long hreq = req == 0xc020690d ? SIOCGIFADDR : req == 0xc0206911 ? SIOCGIFFLAGS :
                                 req == 0xc0206919 ? SIOCGIFNETMASK : SIOCGIFBRDADDR;
            int rr = ioctl(s2, hreq, &r);
            int e = errno;
            close(s2);
            if (rr < 0) { errno = e; goto err; }
            if (req == 0xc0206911) { ST16(arg + 16, r.ifr_flags); RET(0); }
            struct sockaddr_in *sin = (struct sockaddr_in *)&r.ifr_addr;
            ST16(arg + 16, 2); memcpy(G2H(arg + 18), &sin->sin_port, 2); memcpy(G2H(arg + 20), &sin->sin_addr, 4);
            memset(G2H(arg + 24), 0, 8);
            RET(0);
        }
        case 0xc0086914: {  /* SIOCGIFCONF: struct ifconf {int len; char *buf} of 32-byte ifreqs */
            uint32_t len = LD32(arg), buf = LD32(arg + 4), out = 0;
            struct ifaddrs *ifs, *i;
            if (getifaddrs(&ifs) < 0) goto err;
            for (i = ifs; i && out + 32 <= len; i = i->ifa_next) {
                if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
                memset(G2H(buf + out), 0, 32);
                snprintf((char *)G2H(buf + out), 16, "%s", i->ifa_name);
                ST16(buf + out + 16, 2);
                memcpy(G2H(buf + out + 20), &((struct sockaddr_in *)i->ifa_addr)->sin_addr, 4);
                out += 32;
            }
            freeifaddrs(ifs);
            ST32(arg, out);
            RET(0);
        }
        case 0x5309: {  /* I_SETSIG: emulate SIGPOLL via O_ASYNC */
            int fl = fcntl(fd, F_GETFL);
            fcntl(fd, F_SETOWN, getpid());
            CHK(fcntl(fd, F_SETFL, arg ? (fl | O_ASYNC) : (fl & ~O_ASYNC)));
        }
        case 0x5301: {  /* I_NREAD */
            int v;
            if (ioctl(fd, FIONREAD, &v) < 0) goto err;
            ST32(arg, v); RET(v > 0 ? 1 : 0);
        }
        case 0x5311: {  /* I_SENDFD: pass descriptor `arg` to the other end of a pipe */
            char b = 0;
            struct iovec iv = {&b, 1};
            char cbuf[CMSG_SPACE(sizeof(int))];
            struct msghdr m = {.msg_iov = &iv, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
            struct cmsghdr *c = CMSG_FIRSTHDR(&m);
            c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
            int sfd = (int)arg;
            memcpy(CMSG_DATA(c), &sfd, sizeof(int));
            if (rt_trace & TR_FILES) rt_log("I_SENDFD fd %d over %d", sfd, fd);
            CHK(sendmsg(fd, &m, MSG_NOSIGNAL) < 0 ? -1 : 0);
        }
        case 0x530e: {  /* I_RECVFD -> struct strrecvfd {fd, uid, gid, fill[8]} */
            char b;
            struct iovec iv = {&b, 1};
            char cbuf[CMSG_SPACE(sizeof(int))];
            struct msghdr m = {.msg_iov = &iv, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
            long r = recvmsg(fd, &m, 0);
            if (r < 0) goto err;
            struct cmsghdr *c = CMSG_FIRSTHDR(&m);
            if (!c || c->cmsg_type != SCM_RIGHTS) { errno = EBADMSG; goto err; }
            int rfd;
            memcpy(&rfd, CMSG_DATA(c), sizeof(int));
            ST32(arg, rfd); ST32(arg + 4, getuid()); ST32(arg + 8, getgid());
            if (rt_trace & TR_FILES) rt_log("I_RECVFD got fd %d over %d", rfd, fd);
            RET(0);
        }
        case 0x5307: {  /* I_GRDOPT: succeeds only on STREAMS (sockets, pipes, ttys on Solaris) */
            struct stat st;
            if (fstat(fd, &st) < 0) goto err;
            if (S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode) || isatty(fd)) { ST32(arg, 0 /*RNORM*/); RET(0); }
            errno = ENOTTY; goto err;
        }
        case 0x5308: {  /* I_STR: struct strioctl {cmd, timeout, len, dp} */
            uint32_t icmd = LD32(arg), dp = LD32(arg + 12);
            if (rt_trace & TR_FILES) rt_log("I_STR(%d) cmd %#x len %d", fd, icmd, LD32(arg + 8));
            if (icmd == 0x540d || icmd == 0x5401 || icmd == 0x40125401 || icmd == 0x5468) {
                C->w[1] = icmd; C->w[2] = dp;
                uint32_t rr = sol_syscall(C, pc);   /* reissue as a plain ioctl */
                if (icc_flags(C) & 1) return rr;
                ST32(arg + 8, icmd == 0x5468 ? 8 : 36);
                return rr;
            }
            errno = EINVAL; goto err;
        }
        case 0x5305: case 0x530b: case 0x5302: case 0x5303: case 0x5306:   /* I_FLUSH, I_FIND, I_PUSH, I_POP, I_SRDOPT */
            if (req == 0x530b) RET(1);
            RET(0);
        case 0x5304:    /* I_LOOK: name of the topmost module */
            strcpy((char *)G2H(arg), "sockmod");
            RET(0);
        }
        rt_log("unimplemented ioctl(%d, %#x, %#x)", fd, req, arg);
        errno = EINVAL; goto err;
    }
    case 58: CHK(A(1) & 0x40 ? fdatasync(SA(0)) : fsync(SA(0)));
    case 59: {  /* execve */
        char *argv[256], *envp[512];
        int i;
        for (i = 0; i < 255 && LD32(A(1) + 4 * i); i++) argv[i] = (char *)gstr(LD32(A(1) + 4 * i));
        argv[i] = 0;
        for (i = 0; i < 511 && A(2) && LD32(A(2) + 4 * i); i++) envp[i] = (char *)gstr(LD32(A(2) + 4 * i));
        envp[i] = 0;
        const char *p = rt_sol_exec_path(PATH(0));
        if (!strcmp(p, "/bin/csh")) {
            p = "/bin/sh";
            for (int j = 0; argv[j]; j++) if (!strcmp(argv[j], "-f -c")) argv[j] = (char *)"-c";
        }
        if (!strcmp(p, "/bin/sh")) rewrite_cedar_cc(argv);
        rt_host_exec(p, argv, envp);
        goto err;
    }
    case 60: RET(umask(A(0)));
    case 61: CHK(chroot(PATH(0)));
    case 64: RET(4096);   /* SunOS getpagesize: the guest logical page size */
    case 62: {  /* fcntl */
        int fd = SA(0), cmd = SA(1);
        switch (cmd) {
        case 0: { int r = fcntl(fd, F_DUPFD, SA(2)); if (r < 0) goto err; fd_copy(fd, r); RET(r); }
        case 1: CHK(fcntl(fd, F_GETFD));
        case 2: CHK(fcntl(fd, F_SETFD, SA(2)));
        case 3: { int r = fcntl(fd, F_GETFL); if (r < 0) goto err; RET(linux2sol_oflags(r)); }
        case 4: {
            int lf = sol2linux_oflags(A(2));
            int old = fcntl(fd, F_GETFL);
            if (old >= 0 && (old & O_ASYNC)) lf |= O_ASYNC;
            if (lf & O_ASYNC) fcntl(fd, F_SETOWN, getpid());
            CHK(fcntl(fd, F_SETFL, lf));
        }
        case 9: { int r = dup2(fd, SA(2)); if (r < 0) goto err; fd_copy(fd, r); RET(r); }   /* F_DUP2FD */
        case 23: CHK(fcntl(fd, F_GETOWN));
        case 24: CHK(fcntl(fd, F_SETOWN, SA(2)));
        case 10: case 11: case 27: case 28: {
            /* F_ALLOCSP / F_FREESP (and 64-bit forms): set or free file space.  Solaris
             * ftruncate() is F_FREESP with l_len == 0 at the new size. */
            uint32_t a = A(2);
            int whence = (short)LDU16(a + 2);
            int64_t start, len;
            if (cmd == 27 || cmd == 28) {   /* flock64: type, whence, pad, start64, len64 */
                start = (int64_t)(((uint64_t)LD32(a + 4) << 32) | LD32(a + 8));
                len = (int64_t)(((uint64_t)LD32(a + 12) << 32) | LD32(a + 16));
            } else {
                start = (int32_t)LD32(a + 4);
                len = (int32_t)LD32(a + 8);
            }
            struct stat st;
            if (fstat(fd, &st) < 0) goto err;
            if (whence == SEEK_CUR) start += lseek(fd, 0, SEEK_CUR);
            else if (whence == SEEK_END) start += st.st_size;
            int freesp = (cmd == 11 || cmd == 27);
            if (rt_trace & TR_FILES) rt_log("fcntl(%d, %s, start %lld, len %lld) size %lld", fd, freesp ? "F_FREESP" : "F_ALLOCSP",
                                            (long long)start, (long long)len, (long long)st.st_size);
            if (len == 0 || start + len >= st.st_size) {
                if (freesp || start + len > st.st_size) CHK(ftruncate(fd, freesp ? start : start + len));
                RET(0);
            }
#if HOST_MACOS
            if (freesp) {
                struct fpunchhole ph = {.fp_flags = 0, .fp_offset = start, .fp_length = len};
                fcntl(fd, F_PUNCHHOLE, &ph);   /* best effort (APFS); the file keeps its size either way */
                RET(0);
            }
#else
            if (freesp) CHK(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, start, len));
#endif
            RET(0);
        }
        case 6: case 7: case 14: {
            uint32_t a = A(2);
            struct flock fl;
            int t = (short)LDU16(a);
            fl.l_type = t == 1 ? F_RDLCK : t == 2 ? F_WRLCK : F_UNLCK;
            fl.l_whence = (short)LDU16(a + 2);
            fl.l_start = (int32_t)LD32(a + 4);
            fl.l_len = (int32_t)LD32(a + 8);
            int lc = cmd == 6 ? F_SETLK : cmd == 7 ? F_SETLKW : F_GETLK;
            int lr = fcntl(fd, lc, &fl);
            if (rt_trace & TR_FILES) {
                int le = errno;
                rt_log("fcntl(%d, %s, type %d whence %d start %lld len %lld) = %d%s%s", fd,
                       cmd == 6 ? "F_SETLK" : cmd == 7 ? "F_SETLKW" : "F_GETLK", t, (int)(short)LDU16(a + 2),
                       (long long)(int32_t)LD32(a + 4), (long long)(int32_t)LD32(a + 8), lr,
                       lr < 0 ? " errno " : "", lr < 0 ? strerror(le) : "");
                errno = le;
            }
            if (lr < 0) goto err;
            if (lc == F_GETLK) {
                ST16(a, fl.l_type == F_RDLCK ? 1 : fl.l_type == F_WRLCK ? 2 : 3);
                ST16(a + 2, fl.l_whence); ST32(a + 4, fl.l_start); ST32(a + 8, fl.l_len);
                ST32(a + 12, 0); ST32(a + 16, fl.l_pid);
            }
            RET(0);
        }
        }
        rt_log("unimplemented fcntl cmd %d", cmd);
        errno = EINVAL; goto err;
    }
    case 79: CHK(rmdir(PATH(0)));
    case 80: CHK(mkdir(PATH(0), A(1)));
    case 81: {  /* getdents(fd, buf, n) -> Solaris dirent {ino, off, reclen u16, name} */
        char hb[16384];
        int fd = SA(0);
        uint32_t out = A(1), cap = A(2), used = 0;
        off_t pos = lseek(fd, 0, SEEK_CUR);
        long nr = 0;
        if (dir_snapshot_mode()) {
            nr = dir_snapshot_read(fd, hb, cap < sizeof hb ? cap : sizeof hb, &pos);
            if (nr < 0) goto err;
        } else {
#if HOST_MACOS
            errno = ENOSYS; goto err;
#else
            nr = syscall(SYS_getdents64, fd, hb, cap < sizeof hb ? cap : sizeof hb);
            if (nr < 0) goto err;
#endif
        }
        for (long o = 0; o < nr;) {
            struct { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[]; } *d = (void *)(hb + o);
            size_t nl = strlen(d->name);
            uint32_t rl = (10 + nl + 1 + 3) & ~3u;
            if (used + rl > cap) { lseek(fd, pos, SEEK_SET); break; }
            ST32(out + used, (uint32_t)d->ino);
            ST32(out + used + 4, (uint32_t)d->off);
            ST16(out + used + 8, rl);
            memcpy(G2H(out + used + 10), d->name, nl + 1);
            used += rl;
            pos = d->off;
            o += d->reclen;
        }
        if (dir_snapshot_mode()) lseek(fd, pos, SEEK_SET);
        RET(used);
    }
    case 85: case 86: case 132: case 133:
        /* Cedar uses sockets for X11 and runs with PCR's Unix-exec support disabled;
           there are no STREAMS devices in this port. */
        errno = ENOSTR; goto err;
    case 87: {  /* poll(fds, n, timeout) */
        int nf = SA(1);
        struct pollfd pf[1025];
        if (nf > 1024) { errno = EINVAL; goto err; }
        for (int i = 0; i < nf; i++) {
            pf[i].fd = (int32_t)LD32(A(0) + 8 * i);
            pf[i].events = sol_poll_to_linux((short)LDU16(A(0) + 8 * i + 4));
            pf[i].revents = 0;
        }
        /* a blocking poll also wakes for a signal (see rt_sig_wake_fd): Solaris returns
           EINTR when a handler ran, and so do we, also for one that came just before */
        int wk = -1, tmo = SA(2);
        if (tmo != 0) {
            /* drain first, then check: a signal between them leaves its byte in the pipe
               for the poll below, while one before the drain is caught by the check */
            wk = rt_sig_wake_fd();
            if (rt_sig_unmasked_pending()) { errno = EINTR; goto err; }
            if (wk >= 0) { pf[nf].fd = wk; pf[nf].events = POLLIN; pf[nf].revents = 0; }
        }
        int r = host_poll(pf, nf + (wk >= 0), tmo);
        if (r < 0) goto err;
        if (wk >= 0 && (pf[nf].revents & POLLNVAL) && rt_sig_wake_prime() == 0) {
            /* (macOS) the pipe was not registered with the kernel yet: now it is */
            for (int i = 0; i <= nf; i++) pf[i].revents = 0;
            r = host_poll(pf, nf + 1, tmo);
            if (r < 0) goto err;
        }
        if (wk >= 0 && (pf[nf].revents & ~POLLIN)) {
            /* the host reports the pipe itself as bad: stop using it, poll again without */
            char why[64];
            snprintf(why, sizeof why, "poll reports revents %#x on it", pf[nf].revents);
            rt_sig_wake_disable(why);
            if (r == 1) { r = host_poll(pf, nf, tmo); if (r < 0) goto err; }
            else r--;
        } else if (wk >= 0 && pf[nf].revents) {
            rt_sig_wake_hit();
            r--;
            if (r == 0) { errno = EINTR; goto err; }
        }
        for (int i = 0; i < nf; i++) ST16(A(0) + 8 * i + 6, linux_poll_to_sol(pf[i].revents));
        RET(r);
    }
    case 89: { const char *a = gstr(A(0)), *b = PATH(1); CHK(symlink(a, b)); }
    case 90: CHK(readlink(PATH(0), (char *)G2H(A(1)), A(2)));
    case 91: CHK(setgroups(0, NULL));
    case 92: {
        gid_t gs[64];
        int nn = getgroups(SA(0) > 64 ? 64 : SA(0), gs);
        if (nn < 0) goto err;
        for (int i = 0; i < nn && A(0); i++) ST32(A(1) + 4 * i, gs[i]);
        RET(nn);
    }
    case 93: CHK(fchmod(SA(0), A(1)));
    case 94: CHK(fchown(SA(0), SA(1), SA(2)));
    case 95: {  /* sigprocmask(how, set, oset) */
        uint32_t old[4], m[4];
        for (int i = 0; i < 4; i++) old[i] = rt_sig_mask_get(i);
        if (A(1)) {
            for (int i = 0; i < 4; i++) {
                uint32_t s = LD32(A(1) + 4 * i);
                m[i] = A(0) == 1 ? old[i] | s : A(0) == 2 ? old[i] & ~s : s;
            }
            if (A(0) < 1 || A(0) > 3) { errno = EINVAL; goto err; }
            rt_sig_mask_set(m);
        }
        if (A(2)) for (int i = 0; i < 4; i++) ST32(A(2) + 4 * i, old[i]);
        RET(0);
    }
    case 96: { uint32_t rd = 0; e = sol_sigsuspend(C, A(0), &rd); if (rd) return rd; goto errno_e; }
    case 97: e = sol_sigaltstack(C, A(0), A(1)); if (e) goto errno_e; RET(0);
    case 98: e = sol_sigaction(C, SA(0), A(1), A(2)); if (e) goto errno_e; RET(0);
    case 99: {  /* sigpending(subcode, set): 1 = sigpending, 2 = sigfillset */
        if (A(0) == 1) { sol_sigpending_set(A(1)); RET(0); }
        ST32(A(1), 0xffffffffu); ST32(A(1) + 4, 0x3fffu); ST32(A(1) + 8, 0); ST32(A(1) + 12, 0);
        RET(0);
    }
    case 100: { /* context(flag, ucp): 0 getcontext, 1 setcontext */
        if (A(0) == 0) { rt_getcontext(C, A(1), C->w[7] + 8); RET(0); }
        return rt_setcontext(C, A(1));   /* icc/registers restored from the context */
    }
    case 103: case 104: {
        struct statvfs v;
        int r = n == 104 ? fstatvfs(SA(0), &v) : statvfs(PATH(0), &v);
        if (r < 0) goto err;
        put_statvfs(A(1), &v);
        RET(0);
    }
    case 35: case 38: {     /* statfs (old SVR3 struct, 4 shorts/longs) */
        struct statfs sf;
        int r = n == 38 ? fstatfs(SA(0), &sf) : statfs(PATH(0), &sf);
        if (r < 0) goto err;
        uint32_t b = A(1);
        uint64_t cap = 0x7fffffffull / (sf.f_bsize ? sf.f_bsize : 512);   /* <= 2 GB, see put_statvfs */
        uint64_t blk = (uint64_t)sf.f_blocks > cap ? cap : (uint64_t)sf.f_blocks;
        uint64_t bfr = (uint64_t)sf.f_bfree > blk ? blk : (uint64_t)sf.f_bfree;
        ST16(b, 0); ST32(b + 4, sf.f_bsize); ST32(b + 8, sf.f_bsize); ST32(b + 12, (uint32_t)blk);
        ST32(b + 16, (uint32_t)bfr); ST32(b + 20, sf.f_files); ST32(b + 24, sf.f_ffree);
        RET(0);
    }
    case 107: { /* waitid(idtype, id, siginfo, options) */
        idtype_t it = A(0) == 0 ? P_PID : A(0) == 2 ? P_PGID : P_ALL;
        int opt = 0;
        if (A(3) & 1) opt |= WEXITED;
        if (A(3) & 2) opt |= WSTOPPED;
        if (A(3) & 4) opt |= WSTOPPED;
        if (A(3) & 8) opt |= WCONTINUED;
        if (A(3) & 0x40) opt |= WNOHANG;
        if (A(3) & 0x80) opt |= WNOWAIT;
        siginfo_t si;
        memset(&si, 0, sizeof si);
        if (waitid(it, A(1), &si, opt) < 0) goto err;
        uint32_t b = A(2);
        memset(G2H(b), 0, 128);
        if (si.si_pid) {
            ST32(b, 18); ST32(b + 4, si.si_code); ST32(b + 12, si.si_pid);
            ST32(b + 20, si.si_code == CLD_EXITED ? si.si_status : linux2sol_sig(si.si_status));
        }
        RET(0);
    }
    case 114: { /* mincore */
        unsigned char v[4096];
        uint32_t len = A(1), np = (len + rt_gps - 1) / rt_gps;
        for (uint32_t i = 0; i < np; i++) ST8(A(2) + i, 1);
        (void)v;
        RET(0);
    }
    case 115: { /* mmap(addr, len, prot, flags, fd, off) */
        uint32_t addr = A(0), len = A(1), fl = A(3);
        int prot = A(2) & 7, lf = 0;
        if ((fl & 0xf) == 1) lf |= MAP_SHARED; else lf |= MAP_PRIVATE;
        if (fl & 0x40) lf |= MAP_NORESERVE;
        int fd = SA(4);
        if (fl & 0x100) { lf |= MAP_ANONYMOUS; fd = -1; }
        uint32_t alen = (len + 0xfff) & ~0xfffu;
        if (!(fl & 0x10)) {
            alen = (len + rt_hps - 1) & ~(rt_hps - 1);
            /* Solaris treats a non-MAP_FIXED address only as a hint */
            int free_hint = addr && !(addr & (rt_hps - 1)) && (uint64_t)addr + alen <= 0xef000000u;
            for (uint32_t q = 0; free_hint && q < alen; q += 4096) if (rt_is_mapped(addr + q, 1)) free_hint = 0;
            if (!free_hint) addr = rt_find_free(alen, 0xef000000u, rt_gps);
            if (!addr) { errno = ENOMEM; goto err; }
        }
        void *h = rt_map_fixed(addr, alen, prot, lf, fd, (off_t)A(5));
        if (h == MAP_FAILED) {
            if (rt_trace & TR_MMAP) rt_log("mmap(%08x, %#x, prot %d, flags %#x, fd %d, off %#x) at %08x failed: %s", A(0), len, prot, fl, fd, A(5), addr, strerror(errno));
            goto err;
        }
        if (rt_trace & TR_MMAP) rt_log("mmap(%08x, %#x, prot %d, flags %#x, fd %d, off %#x) = %08x", A(0), len, prot, fl, fd, A(5), addr);
        RET((fl & 0x80000000u) ? addr : 0);
    }
    case 116: {
        if (rt_trace & TR_MMAP) rt_log("mprotect(%08x, %#x, %d)", A(0), A(1), A(2));
        CHK(rt_protect(A(0), A(1), A(2) & 7));
    }
    case 117: {
        if (rt_trace & TR_MMAP) rt_log("munmap(%08x, %#x)", A(0), A(1));
        CHK(rt_unmap(A(0), A(1)));
    }
    case 121: case 122: {
        int cnt = SA(2);
        struct iovec iv[64];
        if (cnt > 64 || cnt < 0) { errno = EINVAL; goto err; }
        for (int i = 0; i < cnt; i++) { iv[i].iov_base = G2H(LD32(A(1) + 8 * i)); iv[i].iov_len = LD32(A(1) + 8 * i + 4); }
        CHK(n == 121 ? readv(SA(0), iv, cnt) : writev(SA(0), iv, cnt));
    }
    case 128: case 129: {
        static const int res[] = {RLIMIT_CPU, RLIMIT_FSIZE, RLIMIT_DATA, RLIMIT_STACK, RLIMIT_CORE, RLIMIT_NOFILE, RLIMIT_AS};
        if (A(0) > 6) { errno = EINVAL; goto err; }
        struct rlimit rl;
        if (n == 129 && A(0) == 5) { ST32(A(1), rt_nofile_cur); ST32(A(1) + 4, SOL_NOFILE_MAX); RET(0); }
        if (n == 128 && A(0) == 5) {
            /* RLIMIT_NOFILE is virtual: descriptors >= RT_RESERVED_FD belong to the runtime */
            uint32_t cur = LD32(A(1)), max = LD32(A(1) + 4);
            if (cur > max || max > SOL_NOFILE_MAX) { errno = cur > max ? EINVAL : EPERM; goto err; }
            if (rt_nofile_cur != cur) rt_log("setrlimit(NOFILE): soft limit %u -> %u", rt_nofile_cur, cur);
            rt_nofile_cur = cur;
            rt_apply_nofile();
            RET(0);
        }
        if (n == 129) {
            if (getrlimit(res[A(0)], &rl) < 0) goto err;
            ST32(A(1), rl.rlim_cur > 0x7fffffff ? 0x7fffffffu : (uint32_t)rl.rlim_cur);
            ST32(A(1) + 4, rl.rlim_max > 0x7fffffff ? 0x7fffffffu : (uint32_t)rl.rlim_max);
            RET(0);
        }
        rl.rlim_cur = LD32(A(1)) == 0x7fffffffu ? RLIM_INFINITY : LD32(A(1));
        rl.rlim_max = LD32(A(1) + 4) == 0x7fffffffu ? RLIM_INFINITY : LD32(A(1) + 4);
        if (res[A(0)] == RLIMIT_STACK || res[A(0)] == RLIMIT_AS || res[A(0)] == RLIMIT_DATA) RET(0);
        CHK(setrlimit(res[A(0)], &rl));
    }
    case 131: RET(0);   /* memcntl */
    case 134: { const char *a = PATH(0), *b = PATH(1); CHK(rename(a, b)); }
    case 137: { /* sysconfig */
        switch (A(0)) {
        case 2: RET(16);
        case 3: RET(sysconf(_SC_CHILD_MAX));
        case 4: RET(sysconf(_SC_OPEN_MAX) > 1024 ? 1024 : sysconf(_SC_OPEN_MAX));
        case 5: RET(199506);
        case 6: RET(rt_gps);
        case 7: RET(100);
        case 8: RET(4);
        case 10: RET(100);
        case 11: case 12: RET(1);   /* we run one virtual processor per process */
        case 26: RET(sysconf(_SC_PHYS_PAGES) / 2);
#ifdef _SC_AVPHYS_PAGES
        case 27: RET(sysconf(_SC_AVPHYS_PAGES) / 2);
#else
        case 27: RET(sysconf(_SC_PHYS_PAGES) / 4);
#endif
        }
        RET(0);
    }
    case 139: { /* systeminfo(cmd, buf, count) */
        char tmp[257];
        struct utsname u;
        uname(&u);
        const char *s = NULL;
        switch (A(0)) {
        case 1: s = "SunOS"; break;
        case 2: s = u.nodename; break;
        case 3: s = "5.6"; break;
        case 4: s = "Generic_105181-05"; break;
        case 5: s = "sun4u"; break;
        case 6: s = "sparc"; break;
        case 7: { snprintf(tmp, sizeof tmp, "%u", (unsigned)(gethostid() & 0x7fffffff)); s = tmp; break; }
        case 8: s = "Sun_Microsystems"; break;
        case 9: {
#if HOST_MACOS
            char dn[256] = "";
            getdomainname(dn, sizeof dn);
            snprintf(tmp, sizeof tmp, "%s", dn); s = tmp;
#else
            s = u.domainname[0] && strcmp(u.domainname, "(none)") ? u.domainname : "";
#endif
            break;
        }
        case 513: s = "SUNW,Ultra-1"; break;
        case 514: s = "sparcv8plus sparcv8 sparcv8-fsmuld sparcv7 sparc"; break;
        default: errno = EINVAL; goto err;
        }
        size_t l = strlen(s) + 1;
        if (A(2)) { size_t c = l < A(2) ? l : A(2); memcpy(G2H(A(1)), s, c); ST8(A(1) + c - 1, 0); }
        RET(l);
    }
    case 57: {  /* utssys(buf, ., 0=uname) */
        if (A(2) == 0) {
            struct utsname u;
            uname(&u);
            uint32_t b = A(0);
            memset(G2H(b), 0, 257 * 5);
            strcpy((char *)G2H(b), "SunOS");
            snprintf((char *)G2H(b + 257), 257, "%s", u.nodename);
            strcpy((char *)G2H(b + 514), "5.6");
            strcpy((char *)G2H(b + 771), "Generic_105181-05");
            strcpy((char *)G2H(b + 1028), "sun4u");
            RET(1);
        }
        errno = EINVAL; goto err;
    }
    case 144: { /* sigtimedwait */
        errno = ENOSYS; goto err;
    }
    case 156: { /* gettimeofday */
        struct timeval tv;
        gettimeofday(&tv, NULL);
        ST32(A(0), tv.tv_sec); ST32(A(0) + 4, tv.tv_usec);
        RET(0);
    }
    case 157: case 158: {   /* getitimer / setitimer */
        static const int w[] = {ITIMER_REAL, ITIMER_VIRTUAL, ITIMER_PROF};
        if (A(0) > 2) { errno = EINVAL; goto err; }
        struct itimerval nv, ov;
        if (n == 157) {
            if (getitimer(w[A(0)], &ov) < 0) goto err;
            ST32(A(1), ov.it_interval.tv_sec); ST32(A(1) + 4, ov.it_interval.tv_usec);
            ST32(A(1) + 8, ov.it_value.tv_sec); ST32(A(1) + 12, ov.it_value.tv_usec);
            RET(0);
        }
        nv.it_interval.tv_sec = LD32(A(1)); nv.it_interval.tv_usec = LD32(A(1) + 4);
        nv.it_value.tv_sec = LD32(A(1) + 8); nv.it_value.tv_usec = LD32(A(1) + 12);
        if (setitimer(w[A(0)], &nv, &ov) < 0) goto err;
        if (A(2)) {
            ST32(A(2), ov.it_interval.tv_sec); ST32(A(2) + 4, ov.it_interval.tv_usec);
            ST32(A(2) + 8, ov.it_value.tv_sec); ST32(A(2) + 12, ov.it_value.tv_usec);
        }
        RET(0);
    }
    case 173:
        rt_shared_before_read(SA(0));
        CHK(pread(SA(0), G2H(A(1)), A(2), (int32_t)A(3)));
    case 174: {
        ssize_t v = pwrite(SA(0), G2H(A(1)), A(2), (int32_t)A(3));
        if (v < 0) goto err;
        if (v > 0) rt_shared_after_write(SA(0), (int32_t)A(3), G2H(A(1)), (size_t)v);
        RET(v);
    }
    case 191: {
        struct timespec ts;
        clockid_t c = A(0) == 3 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
        if (clock_gettime(c, &ts) < 0) goto err;
        put_ts(A(1), ts);
        RET(0);
    }
    case 193: { struct timespec ts = {0, 10000000}; put_ts(A(1), ts); RET(0); }
    case 199: { /* nanosleep */
        struct timespec rq = {LD32(A(0)), LD32(A(0) + 4)}, rm;
        int r = nanosleep(&rq, &rm);
        if (r < 0) { if (A(1)) put_ts(A(1), rm); goto err; }
        RET(0);
    }
    case 190: rt_pre_signal_fence(); CHK(kill(SA(0), sol2linux_sig(SA(1))));
    case 245: case 246: {   /* so_getsockopt(fd, lvl, opt, val, lenp) / so_setsockopt(fd, lvl, opt, val, len) */
        int fd = SA(0), lvl = SA(1), opt = SA(2);
        struct stat st;
        if (fstat(fd, &st) < 0) goto err;
        if (!S_ISSOCK(st.st_mode) || (fd < MAXFD && fd_is_pipe[fd])) { errno = ENOTSOCK; goto err; }
        if (lvl == 0xffff && opt == 0x2000) {   /* private socket-state flags (0x100 = async) */
            if (fd >= MAXFD) { errno = EBADF; goto err; }
            if (n == 245) { ST32(A(3), fd_sockflags[fd]); ST32(A(4), 4); RET(0); }
            uint32_t v = LD32(A(3));
            fd_sockflags[fd] = v;
            int fl = fcntl(fd, F_GETFL);
            if (v & 0x100) { fcntl(fd, F_SETOWN, getpid()); fcntl(fd, F_SETFL, fl | O_ASYNC); }
            else fcntl(fd, F_SETFL, fl & ~O_ASYNC);
            RET(0);
        }
        errno = ENOPROTOOPT; goto err;
    }
    }
    rt_log("unimplemented Solaris syscall %u (%s) args %#x %#x %#x %#x at pc %08x", n, scname(n), A(0), A(1), A(2), A(3), pc);
    errno = ENOSYS;
err:
    e = errno;
errno_e:
    /* host pages larger than the guest's: a buffer the guest may write, on a host page a
       read-only neighbour keeps read-only (see rt_resolve_split); retry once */
    if (e == EFAULT && rt_hps > 4096 && !split_retry) {
        int k = 0;
        for (int i = 0; i < 5; i++) {
            uint32_t p = A(i), l = A(i + 1);
            if (p < 0x10000 || !rt_is_mapped(p, 1)) continue;
            k += rt_resolve_split(C, p, (l && l < (16u << 20)) ? l : 1, pc);
        }
        if (k) {
            split_retry = 1;
            /* A read or write whose copyin/copyout fails partway through may already
             * have advanced a seekable descriptor even though it returns EFAULT. */
            if (rw_pos >= 0) lseek((int)SA(0), rw_pos, SEEK_SET);
            errno = 0;
            goto restart;
        }
    }
    if (e == EFAULT) rt_log("syscall %u (%s) -> EFAULT (args %#x %#x %#x) at pc %08x", n, scname(n), A(0), A(1), A(2), pc);
    C->w[0] = linux2sol_errno(e);
    icc_set(C, 1);   /* carry = error */
    if (rt_trace & TR_SYSCALLS) rt_log("  -> error %d (sol %d)", e, C->w[0]);
    else if ((rt_trace & TR_FILES) && e != EAGAIN && e != EINTR && e != ENOENT)
        rt_log("syscall %u (%s) failed: %s (sol errno %d) (args %#x %#x %#x) at pc %08x",
               n, scname(n), strerror(e), C->w[0], A(0), A(1), A(2), pc);
    /* An interrupted call: the kernel runs the handler before the call returns, so libc's
       error stub stores EINTR after it.  Run it here, not at the next poll point, where it
       would follow that store and a handler that changes errno (a SIGCHLD handler's wait
       loop leaves ECHILD) would replace the EINTR the caller tests for. */
    if (e == EINTR && C->sigpending) return rt_deliver_signals(C, pc + 4);
    return pc + 4;
ok:
    C->w[0] = r0;
    icc_set(C, 0);
    if (rt_trace & TR_SYSCALLS) rt_log("  -> %#x", r0);
    return pc + 4;
ok2:
    C->w[0] = r0;
    C->w[1] = r1;
    icc_set(C, 0);
    if (rt_trace & TR_SYSCALLS) rt_log("  -> %#x, %#x", r0, r1);
    return pc + 4;
}

void rt_host_init(int argc, char **argv)
{
    rt_guest_execname = getenv("CEDAR_EXECNAME");
    (void)argc; (void)argv;
}

static const char *scname(int n)
{
    static const char *t[256] = {
        [0] = "syscall", "exit", "fork", "read", "write", "open", "close", "wait", "creat", "link", "unlink",
        [12] = "chdir", "time", "mknod", "chmod", "chown", "brk", "stat", "lseek", "getpid", [23] = "setuid",
        "getuid", [27] = "alarm", "fstat", "pause", "utime", [33] = "access", [35] = "statfs", "sync", "kill",
        "fstatfs", "pgrpsys", [41] = "dup", "pipe", "times", "profil", [46] = "setgid", "getgid", [52] = "shmsys",
        "semsys", "ioctl", [57] = "utssys", "fdsync", "execve", "umask", "chroot", "fcntl", [79] = "rmdir", "mkdir",
        "getdents", [85] = "getmsg", "putmsg", "poll", "lstat", "symlink", "readlink", "setgroups", "getgroups",
        "fchmod", "fchown", "sigprocmask", "sigsuspend", "sigaltstack", "sigaction", "sigpending", "context",
        [103] = "statvfs", "fstatvfs", [107] = "waitid", [114] = "mincore", "mmap", "mprotect", "munmap",
        [119] = "vfork", [121] = "readv", "writev", [128] = "setrlimit", "getrlimit", [131] = "memcntl",
        [134] = "rename", [137] = "sysconfig", [139] = "systeminfo", [143] = "fork1", "sigtimedwait",
        [156] = "gettimeofday", "getitimer", "setitimer", [173] = "pread", "pwrite", "llseek", [190] = "sigqueue",
        "clock_gettime", "clock_settime", "clock_getres", [199] = "nanosleep", [215] = "stat64", "lstat64",
        "fstat64", [224] = "creat64", "open64", [245] = "so_getsockopt", "so_setsockopt"};
    return (n >= 0 && n < 256 && t[n]) ? t[n] : "?";
}
