/* xnskernel: user-space Solaris 2.6 STREAMS host for the Mentat XNS drivers */
#ifndef XNSK_H
#define XNSK_H
#include "host.h"
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

/* ------------------------------------------------------------------ Solaris 2.6 layouts (ILP32) */
/* queue_t */
#define Q_QINFO 0x00
#define Q_FIRST 0x04
#define Q_LAST 0x08
#define Q_NEXT 0x0c
#define Q_LINK 0x10
#define Q_PTR 0x14
#define Q_COUNT 0x18
#define Q_FLAG 0x1c
#define Q_MINPSZ 0x20
#define Q_MAXPSZ 0x24
#define Q_HIWAT 0x28
#define Q_LOWAT 0x2c
#define Q_SIZE 0x60        /* allocation size per queue (fields above are all the drivers use) */
#define QENAB 0x001
#define QWANTR 0x002
#define QWANTW 0x004
#define QFULL 0x008
#define QREADR 0x010
#define QUSE 0x020
#define QNOENB 0x040
/* qinit */
#define QI_PUTP 0x00
#define QI_SRVP 0x04
#define QI_QOPEN 0x08
#define QI_QCLOSE 0x0c
#define QI_MINFO 0x14
/* module_info */
#define MI_IDNUM 0x00
#define MI_IDNAME 0x04
#define MI_MINPSZ 0x08
#define MI_MAXPSZ 0x0c
#define MI_HIWAT 0x10
#define MI_LOWAT 0x14
/* streamtab */
#define ST_RDINIT 0x00
#define ST_WRINIT 0x04
#define ST_MUXRINIT 0x08
#define ST_MUXWINIT 0x0c
/* mblk_t / dblk_t */
#define B_NEXT 0x00
#define B_PREV 0x04
#define B_CONT 0x08
#define B_RPTR 0x0c
#define B_WPTR 0x10
#define B_DATAP 0x14
#define B_BAND 0x18
#define B_FLAG 0x1a
#define MBLK_SIZE 0x20
#define DB_FRTNP 0x00
#define DB_BASE 0x04
#define DB_LIM 0x08
#define DB_REF 0x0c
#define DB_TYPE 0x0d
#define DB_SIZE 0x10
#define DBLK_SIZE 0x20
/* message types */
#define M_DATA 0x00
#define M_PROTO 0x01
#define M_BREAK 0x08
#define M_CTL 0x0d
#define M_IOCTL 0x0e
#define M_SETOPTS 0x10
#define M_IOCACK 0x81
#define M_IOCNAK 0x82
#define M_PCPROTO 0x83
#define M_PCSIG 0x84
#define M_READ 0x85
#define M_FLUSH 0x86
#define M_STOP 0x87
#define M_START 0x88
#define M_HANGUP 0x89
#define M_ERROR 0x8a
#define M_COPYIN 0x8b
#define M_COPYOUT 0x8c
#define M_IOCDATA 0x8d
#define QPCTL 0x80
#define FLUSHR 1
#define FLUSHW 2
#define FLUSHBAND 4
/* iocblk */
#define IOC_CMD 0
#define IOC_CR 4
#define IOC_ID 8
#define IOC_COUNT 12
#define IOC_ERROR 16
#define IOC_RVAL 20
#define IOCBLK_SIZE 40
#define TRANSPARENT 0xffffffffu
/* linkblk */
#define L_QTOP 0
#define L_QBOT 4
#define L_INDEX 8
#define LINKBLK_SIZE 32
/* STREAMS ioctls */
#define I_NREAD 0x5301
#define I_PUSH 0x5302
#define I_POP 0x5303
#define I_LOOK 0x5304
#define I_FLUSH 0x5305
#define I_SRDOPT 0x5306
#define I_GRDOPT 0x5307
#define I_STR 0x5308
#define I_SETSIG 0x5309
#define I_GETSIG 0x530a
#define I_FIND 0x530b
#define I_LINK 0x530c
#define I_UNLINK 0x530d
#define I_PLINK 0x5316
#define I_PUNLINK 0x5317
#define I_CANPUT 0x5322
#define I_FDINSERT 0x5310
/* open */
#define MODOPEN 1
#define CLONEOPEN 2
#define NMINORBITS 18
#define MAXMIN 0x3ffff

/* ------------------------------------------------------------------ kobj.c */
struct kmod {
    char name[32];
    uint8_t *img;
    size_t n;
    int nsec;
    uint32_t bases[64], sizes[64];
    uint8_t isexec[64];
    const uint8_t *syms;
    uint32_t nsyms;
    const char *strtab;
};
extern struct kmod *kmods[32];
extern int nkmods;
struct kmod *kobj_load(const char *path);
uint32_t kobj_lookup(const char *name);
void kobj_define(const char *name, uint32_t addr);
uint32_t kobj_alloc(uint32_t size, uint32_t align);
uint32_t kobj_modsym(struct kmod *m, const char *name);
const char *kobj_symname(uint32_t a, uint32_t *off);

/* ------------------------------------------------------------------ streams.c */
extern CPU *KC;                       /* the CPU the kernel runs guest code on */
uint32_t kern_symbol(const char *name);
void kern_init(void);
uint32_t kern_ticks(void);
void kern_tick_update(void);
int kern_run_timers(void);            /* returns ms until the next timer (or -1) */
void kern_run_queues(void);
void kern_set_curproc(uint32_t uid, uint32_t gid, uint32_t pid);
void kern_set_next(uint32_t q, uint32_t next);
void kern_forget_queue(uint32_t q);
uint32_t k_allocb(uint32_t size, uint32_t type);
void k_freemsg(uint32_t mp);
uint32_t k_msgdsize(uint32_t mp);
void k_putnext(uint32_t q, uint32_t mp);
void k_put(uint32_t q, uint32_t mp);
void k_qreply(uint32_t q, uint32_t mp);
uint32_t k_allocq_pair(uint32_t rinit, uint32_t winit);
void k_setq(uint32_t rq, uint32_t rinit, uint32_t winit);
uint32_t k_cred(uint32_t uid, uint32_t gid);
uint32_t k_gstr(const char *s);
uint32_t k_native_qinit(rt_thunk_fn put, rt_thunk_fn srv, const char *name);
static inline uint32_t RDQ(uint32_t q) { return (LD32(q + Q_FLAG) & QREADR) ? q : q - Q_SIZE; }
static inline uint32_t WRQ(uint32_t q) { return (LD32(q + Q_FLAG) & QREADR) ? q + Q_SIZE : q; }
static inline uint32_t OTHQ(uint32_t q) { return (LD32(q + Q_FLAG) & QREADR) ? q + Q_SIZE : q - Q_SIZE; }

/* drivers and modules registered through mod_install / attach */
struct kdriver {
    char name[32];
    uint32_t streamtab, dip, devops;
    int major;
    struct kmod *mod;
};
struct kfmod { char name[16]; uint32_t streamtab; };
extern struct kdriver kdrivers[64];
extern int nkdrivers;
extern struct kfmod kfmods[64];
extern int nkfmods;
struct kdriver *kern_driver(const char *name);
struct kdriver *kern_driver_major(int major);
struct kfmod *kern_fmod(const char *name);
int kern_install_module(struct kmod *m);
int kern_add_native_driver(const char *name, uint32_t streamtab);

/* printf engine of the runtime (guest varargs) */
typedef uint32_t (*argsrc)(CPU *, uintptr_t, int);
size_t gformat(CPU *C, char *out, size_t cap, const char *f, argsrc src, uintptr_t ctx);

#define A(i) (C->w[i])
#define RETURN(v) do { C->w[0] = (uint32_t)(v); return C->w[7] + 8; } while (0)
#endif
