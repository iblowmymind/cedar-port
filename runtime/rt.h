/* rt.h - internal runtime interfaces (not used by translated code) */
#ifndef GVX_RT_H
#define GVX_RT_H
#include "cpu.h"
#include <stdio.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/time.h>

enum { TR_CALLS = 1, TR_SYSCALLS = 2, TR_SIGNALS = 4, TR_MMAP = 8, TR_THUNKS = 16, TR_FILES = 32, TR_WINDOWS = 64 };
extern unsigned rt_trace;
extern CPU rt_cpu;
extern uint32_t rt_brk_start, rt_brk_cur, rt_brk_mapped, rt_entry_pc;
extern const char *rt_guest_execname;
extern const char *rt_progname;

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_fatal(CPU *C, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));
void rt_backtrace(CPU *C, const char *why);
const char *rt_symname(uint32_t pc, uint32_t *off);

/* address space */
void rt_mark(uint32_t a, uint32_t len, int v);
int rt_is_mapped(uint32_t a, uint32_t len);
uint32_t rt_find_free(uint32_t len, uint32_t below, uint32_t align);
void *rt_map_fixed(uint32_t a, uint32_t len, int prot, int flags, int fd, off_t off);
int rt_protect(uint32_t a, uint32_t len, int prot);
int rt_unmap(uint32_t a, uint32_t len);
int rt_split_fault(uint32_t ga, uint32_t *nb, int max);
void rt_split_done(uint32_t ga);
void rt_force_writable(uint32_t ga);
void rt_sync_shared(uint32_t a, uint32_t len, int unmap);
void rt_shared_before_read(int fd);
void rt_shared_after_write(int fd, off_t pos, const void *buf, size_t len);
int rt_resolve_split(CPU *C, uint32_t a, uint32_t len, uint32_t resume_pc);
extern uint32_t rt_hps, rt_gps;   /* host page size; page size the guest is told */

/* control */
gfn rt_lookup(uint32_t pc);
gfn rt_dyn_lookup(uint32_t pc);
void rt_precall(CPU *C);
/* native host programs (e.g. xnskernel) define this to run instead of a guest image */
/* a native program linked with the runtime (xnskernel) defines rt_native_main and sets
   rt_has_native_main; the runtime's weak defaults stand in elsewhere (weak definitions,
   which ELF and Mach-O linkers both resolve) */
extern void rt_native_main(CPU *C, int argc, char **argv);
extern int rt_has_native_main;
void rt_add_import(uint32_t pc, rt_thunk_fn fn);
/* rt_xnsdev.c: XNS STREAMS devices served by xnskernel */
const char *rt_xns_devname(const char *path);
int rt_xns_open(const char *dev, int oflag);
int rt_xns_is(int fd);
void rt_xns_forget(int fd);
int rt_xns_pending(int fd);
int rt_xns_getmsg(int fd, uint32_t ctlp, uint32_t datap, uint32_t flagsp, uint32_t bandp);
int rt_xns_putmsg(int fd, uint32_t ctlp, uint32_t datap, uint32_t flags, uint32_t band);
ssize_t rt_xns_read(int fd, uint8_t *buf, size_t n);
ssize_t rt_xns_write(int fd, const uint8_t *buf, size_t n);
int rt_xns_ioctl(int fd, uint32_t cmd, uint32_t arg, int32_t *res);
uint32_t rt_gmalloc(uint32_t n);
void rt_gfree(uint32_t p);
int rt_module_register_image(const uint8_t *img, size_t n, const uint32_t *bases, const uint32_t *sizes,
                             const uint8_t *isexec, int nsec, const char *name);
const char *rt_mod_symname(uint32_t pc, uint32_t *off, const char **mod);
void rt_hook_il_loaded(CPU *C, uint32_t pc);
void rt_hook_lm_checkout(CPU *C, uint32_t pc);
void rt_hook_aout_load_entry(CPU *C, uint32_t pc);
void rt_hook_aout_loaded(CPU *C, uint32_t pc);
void rt_run_until(CPU *C, uint32_t pc, uint32_t stop);
uint32_t rt_call_guest(CPU *C, uint32_t fn, int nargs, ...);
void rt_init_cpu(CPU *C);

/* syscalls / signals */
uint32_t sol_syscall(CPU *C, uint32_t pc);
uint32_t rt_raise_sync(CPU *C, int gsig, int code, uint32_t addr, uint32_t pc);
void rt_signals_init(CPU *C);
uint32_t rt_setcontext(CPU *C, uint32_t uc);
void rt_getcontext(CPU *C, uint32_t uc, uint32_t resume_pc);
int sol2linux_sig(int s);
int linux2sol_sig(int s);
int linux2sol_errno(int e);
uint32_t rt_sig_mask_get(int word);
void rt_sig_mask_set(const uint32_t m[4]);
void rt_sig_after_fork(void);
int rt_sig_wake_fd(void);
void rt_sig_wake_disable(const char *why);
int rt_sig_wake_prime(void);
int rt_sig_select(int n, fd_set *r, fd_set *w, fd_set *x, struct timeval *tv);
void rt_sig_wake_hit(void);
int rt_sig_unmasked_pending(void);
extern int rt_sig_restart;
void rt_sig_pause(void);

/* imports (dynamic binaries) */
void rt_imports_init(CPU *C);
rt_thunk_fn rt_import_at(uint32_t pc);
void rt_host_init(int argc, char **argv);

#include <setjmp.h>
#define SYNC_DONE 0xffffee00u
#define SIG_RET_SENTINEL 0xffffef00u
extern uint32_t rt_sync_target;
int rt_push_jb(sigjmp_buf *jb);
void rt_set_jb_level(int l);
uint32_t rt_jb_target(void);
uint32_t rt_sigreturn_sentinel(CPU *C);

/* descriptors >= RT_RESERVED_FD belong to the runtime (logs); guests see a Solaris
 * RLIMIT_NOFILE well below it */
#define RT_RESERVED_FD 4000
#define SOL_NOFILE_CUR 256    /* initial soft limit; the guest may raise it to SOL_NOFILE_MAX */
extern uint32_t rt_nofile_cur;
void rt_apply_nofile(void);
#define SOL_NOFILE_MAX 1024

/* file system path mapping */
const char *rt_path(uint32_t guest_ptr, char *buf, size_t n);
const char *rt_hpath(const char *sol_path, char *buf, size_t n);
const char *rt_accounts(int group);
const char *rt_original_for_read(const char *hp, char *buf, size_t n);   /* synthesized /etc/passwd (0), /etc/group (1) */
int rt_unrelocate_env(const char *in, char *out, size_t n);
int rt_rewrite_cmd(const char *in, char *out, size_t n);
int rt_is_sparc_elf(const char *host_path);
int rt_priv_ok(int r);
int rt_host_exec(const char *path, char **argv, char **envp);
int rt_seteuid(uint32_t u);
int rt_setegid(uint32_t g);

/* guest string helpers */
static inline const char *gstr(uint32_t a) { return (const char *)G2H(a); }

#endif
