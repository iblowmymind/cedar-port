/*
 * cpu.h - guest SPARC V8 state and primitives used by statically translated code.
 *
 * Guest memory: a 4 GB window reserved at a fixed host address (GUEST_BASE); a guest
 * address a lives at host GUEST_BASE + a.  Memory is big-endian, so all multi-byte
 * accesses byte-swap.
 *
 * Register windows: the window file is a linear array; the current window is the
 * pointer `w` (outs = w[0..7], locals = w[8..15], ins = w[16..23]).  `save` moves w down
 * by 16, `restore` up by 16.  Windows above C->wtop are not resident and are refilled
 * from the guest stack on restore (window underflow); `ta 3` and array exhaustion
 * spill them to the guest stack exactly as the Solaris kernel would.
 */
#ifndef GVX_CPU_H
#define GVX_CPU_H
#include <stdint.h>
#include <string.h>
#include <math.h>

#define GUEST_BASE 0x100000000000ULL
#define G2H(a) ((uint8_t *)(GUEST_BASE + (uint64_t)(uint32_t)(a)))

#ifndef P
#define P(x) ((uint32_t)(x))
#endif

/* SPARC quad floats (IEEE binary128): native where the compiler has the type (__float128
   on x86-64 Linux, long double on arm64 Linux).  macOS's long double is only binary64,
   so there QUAD is the raw binary128 register image and arithmetic is done in software. */
#if defined(__x86_64__) && defined(__linux__)
typedef __float128 QUAD;
#define QUAD_NATIVE 1
#elif defined(__aarch64__) && defined(__linux__)
typedef long double QUAD;
#define QUAD_NATIVE 1
#else
typedef struct { uint64_t hi, lo; } QUAD;
#define QUAD_NATIVE 0
#endif

enum { CC_LOGIC = 0, CC_ADD = 1, CC_SUB = 2, CC_FLAGS = 3 };

typedef struct CPU {
    uint32_t *w;            /* current window */
    uint32_t *wtop;         /* highest resident window base */
    uint32_t *rbase, *rend; /* window file bounds */
    uint32_t g[8];
    uint32_t y;
    uint32_t cc_op, cc_a, cc_b, cc_r;
    uint32_t f[32];
    uint32_t fsr;
    uint32_t pc;            /* guest pc of last trap/fault (diagnostics) */
    int depth;              /* native call depth */
    volatile int sigpending;
    uint32_t stop_pc;       /* rt_run_until sentinel */
} CPU;

typedef uint32_t (*gfn)(CPU *C, uint32_t ep);
struct rt_entry { uint32_t pc; gfn fn; };
struct rt_sym { uint32_t pc; const char *name; };

/* ---------------------------------------------------------------- memory */
typedef uint32_t __attribute__((may_alias, aligned(1))) u32u;
typedef uint16_t __attribute__((may_alias, aligned(1))) u16u;

static inline uint32_t LD32(uint32_t a) { return __builtin_bswap32(*(u32u *)G2H(a)); }
static inline uint32_t LDU16(uint32_t a) { return __builtin_bswap16(*(u16u *)G2H(a)); }
static inline uint32_t LDS16(uint32_t a) { return (uint32_t)(int32_t)(int16_t)__builtin_bswap16(*(u16u *)G2H(a)); }
static inline uint32_t LDU8(uint32_t a) { return *G2H(a); }
static inline uint32_t LDS8(uint32_t a) { return (uint32_t)(int32_t)(int8_t)*G2H(a); }

/* SPARC test-and-set locks are released by a plain zero store.  On weakly ordered
 * aarch64 that store can become visible before the protected writes, so remember
 * cache lines containing an LDSTUB lock and make zero stores to those lines release.
 * The bitmap is process-local; a process marks a lock before acquiring it, and modules
 * resolve the same bitmap from the executable.  It is zero-filled virtual memory:
 * 8 MB per process for a bit per guest 64-byte line. */
#define RT_LOCKMAP_WORDS (1u << 21)
extern uint32_t rt_lockmap[RT_LOCKMAP_WORDS];

#if defined(__aarch64__)
static inline void rt_lock_note(uint32_t a)
{
    uint32_t bit = a >> 6;
    __atomic_fetch_or(&rt_lockmap[bit >> 5], 1u << (bit & 31), __ATOMIC_RELAXED);
}

static inline int rt_lock_known(uint32_t a)
{
    uint32_t bit = a >> 6;
    return (__atomic_load_n(&rt_lockmap[bit >> 5], __ATOMIC_RELAXED) & (1u << (bit & 31))) != 0;
}

static inline void rt_st32_release(uint32_t a, uint32_t v)
{
    uint32_t x = __builtin_bswap32(v);
    __asm__ volatile("stlr %w[x], [%[p]]" :: [x] "r" (x), [p] "r" (G2H(a)) : "memory");
}
static inline void rt_st16_release(uint32_t a, uint32_t v)
{
    uint16_t x = __builtin_bswap16((uint16_t)v);
    __asm__ volatile("stlrh %w[x], [%[p]]" :: [x] "r" (x), [p] "r" (G2H(a)) : "memory");
}
static inline void rt_st8_release(uint32_t a, uint32_t v)
{
    __asm__ volatile("stlrb %w[x], [%[p]]" :: [x] "r" ((uint8_t)v), [p] "r" (G2H(a)) : "memory");
}
#else
static inline void rt_lock_note(uint32_t a) { (void)a; }
static inline int rt_lock_known(uint32_t a) { (void)a; return 0; }
#endif

static inline void ST32(uint32_t a, uint32_t v)
{
#if defined(__aarch64__)
    if (__builtin_expect(v == 0 && rt_lock_known(a), 0)) { rt_st32_release(a, v); return; }
#endif
    *(u32u *)G2H(a) = __builtin_bswap32(v);
}
static inline void ST16(uint32_t a, uint32_t v)
{
#if defined(__aarch64__)
    if (__builtin_expect(v == 0 && rt_lock_known(a), 0)) { rt_st16_release(a, v); return; }
#endif
    *(u16u *)G2H(a) = __builtin_bswap16((uint16_t)v);
}
static inline void ST8(uint32_t a, uint32_t v)
{
#if defined(__aarch64__)
    if (__builtin_expect(v == 0 && rt_lock_known(a), 0)) { rt_st8_release(a, v); return; }
#endif
    *G2H(a) = (uint8_t)v;
}
static inline uint32_t LDSTUB(uint32_t a)
{
    rt_lock_note(a);
    return __atomic_exchange_n(G2H(a), (uint8_t)0xff, __ATOMIC_SEQ_CST);
}
static inline uint32_t SWAP32(uint32_t a, uint32_t v) {
    return __builtin_bswap32(__atomic_exchange_n((uint32_t *)G2H(a), __builtin_bswap32(v), __ATOMIC_SEQ_CST));
}

/* ---------------------------------------------------------------- windows */
uint32_t *rt_save_slow(CPU *C, uint32_t *w);
uint32_t *rt_fill(CPU *C, uint32_t *w);
/* C->w is kept exact at every save/restore so that a synchronous fault taken anywhere in
 * translated code (e.g. a GC write-protection fault) sees the true current window. */
static inline uint32_t *rt_save(CPU *C, uint32_t *w) {
    if (__builtin_expect(w - 16 < C->rbase, 0)) w = rt_save_slow(C, w);
    C->w = w - 16;
    return w - 16;
}
static inline uint32_t *rt_restore(CPU *C, uint32_t *w) {
    w += 16;
    if (__builtin_expect(w > C->wtop, 0)) w = rt_fill(C, w);
    C->w = w;
    return w;
}
void rt_flush_windows(CPU *C);

/* ---------------------------------------------------------------- condition codes */
static inline uint32_t icc_flags(const CPU *C) {   /* N=8 Z=4 V=2 C=1 */
    uint32_t a = C->cc_a, b = C->cc_b, r = C->cc_r, n = r >> 31, z = (r == 0), v = 0, c = 0;
    switch (C->cc_op) {
    case CC_LOGIC: break;
    case CC_ADD: v = ((a & b & ~r) | (~a & ~b & r)) >> 31; c = r < a; break;
    case CC_SUB: v = ((a & ~b & ~r) | (~a & b & r)) >> 31; c = a < b; break;
    default: return C->cc_r & 15;
    }
    return (n << 3) | (z << 2) | (v << 1) | c;
}
static inline void icc_set(CPU *C, uint32_t f) { C->cc_op = CC_FLAGS; C->cc_r = f & 15; }
static inline int icc_test(const CPU *C, int cond) {
    uint32_t f = icc_flags(C);
    int N = (f >> 3) & 1, Z = (f >> 2) & 1, V = (f >> 1) & 1, Cy = f & 1;
    switch (cond) {
    case 0: return 0;            case 8: return 1;
    case 1: return Z;            case 9: return !Z;
    case 2: return Z | (N ^ V);  case 10: return !(Z | (N ^ V));
    case 3: return N ^ V;        case 11: return !(N ^ V);
    case 4: return Cy | Z;       case 12: return !(Cy | Z);
    case 5: return Cy;           case 13: return !Cy;
    case 6: return N;            case 14: return !N;
    case 7: return V;            default: return !V;
    }
}
#define CARRY(C) (icc_flags(C) & 1)

/* fcc: 0 =, 1 <, 2 >, 3 unordered */
#define FCC(C) (((C)->fsr >> 10) & 3)
#define FCOND_0(C) 0
#define FCOND_1(C) (FCC(C) != 0)
#define FCOND_2(C) (FCC(C) == 1 || FCC(C) == 2)
#define FCOND_3(C) (FCC(C) == 1 || FCC(C) == 3)
#define FCOND_4(C) (FCC(C) == 1)
#define FCOND_5(C) (FCC(C) == 2 || FCC(C) == 3)
#define FCOND_6(C) (FCC(C) == 2)
#define FCOND_7(C) (FCC(C) == 3)
#define FCOND_8(C) 1
#define FCOND_9(C) (FCC(C) == 0)
#define FCOND_10(C) (FCC(C) == 0 || FCC(C) == 3)
#define FCOND_11(C) (FCC(C) == 0 || FCC(C) == 2)
#define FCOND_12(C) (FCC(C) != 1)
#define FCOND_13(C) (FCC(C) == 0 || FCC(C) == 1)
#define FCOND_14(C) (FCC(C) != 2)
#define FCOND_15(C) (FCC(C) != 3)

/* ---------------------------------------------------------------- FPU */
static inline float FGS(const CPU *C, int r) { float f; memcpy(&f, &C->f[r], 4); return f; }
static inline void FSS(CPU *C, int r, float v) { memcpy(&C->f[r], &v, 4); }
static inline double FGD(const CPU *C, int r) {
    uint64_t u = ((uint64_t)C->f[r] << 32) | C->f[r + 1]; double d; memcpy(&d, &u, 8); return d;
}
static inline void FSD(CPU *C, int r, double v) {
    uint64_t u; memcpy(&u, &v, 8); C->f[r] = (uint32_t)(u >> 32); C->f[r + 1] = (uint32_t)u;
}
#if QUAD_NATIVE
static inline QUAD FGQ(const CPU *C, int r) {
    unsigned __int128 u = ((unsigned __int128)C->f[r] << 96) | ((unsigned __int128)C->f[r + 1] << 64) |
                          ((unsigned __int128)C->f[r + 2] << 32) | C->f[r + 3];
    QUAD q; memcpy(&q, &u, 16); return q;
}
static inline void FSQ(CPU *C, int r, QUAD v) {
    unsigned __int128 u; memcpy(&u, &v, 16);
    C->f[r] = (uint32_t)(u >> 96); C->f[r + 1] = (uint32_t)(u >> 64); C->f[r + 2] = (uint32_t)(u >> 32); C->f[r + 3] = (uint32_t)u;
}
#else
static inline QUAD FGQ(const CPU *C, int r) {
    QUAD q;
    q.hi = ((uint64_t)C->f[r] << 32) | C->f[r + 1];
    q.lo = ((uint64_t)C->f[r + 2] << 32) | C->f[r + 3];
    return q;
}
static inline void FSQ(CPU *C, int r, QUAD v) {
    C->f[r] = (uint32_t)(v.hi >> 32); C->f[r + 1] = (uint32_t)v.hi;
    C->f[r + 2] = (uint32_t)(v.lo >> 32); C->f[r + 3] = (uint32_t)v.lo;
}
#endif
static inline uint32_t f2i_(double d) {
    if (d != d) return 0x7fffffffu;
    if (d >= 2147483647.0) return 0x7fffffffu;
    if (d <= -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)d;
}

/* Quad operations/conversions used by generated code.  On Linux they are the native
   type's operations; elsewhere the runtime implements exact binary128 arithmetic. */
#if QUAD_NATIVE
static inline QUAD qadd_(QUAD a, QUAD b) { return a + b; }
static inline QUAD qsub_(QUAD a, QUAD b) { return a - b; }
static inline QUAD qmul_(QUAD a, QUAD b) { return a * b; }
static inline QUAD qdiv_(QUAD a, QUAD b) { return a / b; }
static inline QUAD qfromi_(int32_t v) { return (QUAD)v; }
static inline QUAD qfroms_(float v) { return (QUAD)v; }
static inline QUAD qfromd_(double v) { return (QUAD)v; }
static inline float qtos_(QUAD v) { return (float)v; }
static inline double qtod_(QUAD v) { return (double)v; }
static inline uint32_t qtoi_(QUAD v) { return f2i_((double)v); }
#define QADD qadd_
#define QSUB qsub_
#define QMUL qmul_
#define QDIV qdiv_
#define QFROMI qfromi_
#define QFROMS qfroms_
#define QFROMD qfromd_
#define QTOS qtos_
#define QTOD qtod_
#define QTOI qtoi_
#else
QUAD rt_qadd(QUAD a, QUAD b);
QUAD rt_qsub(QUAD a, QUAD b);
QUAD rt_qmul(QUAD a, QUAD b);
QUAD rt_qdiv(QUAD a, QUAD b);
QUAD rt_qfromi(int32_t v);
QUAD rt_qfroms(float v);
QUAD rt_qfromd(double v);
float rt_qtos(QUAD v);
double rt_qtod(QUAD v);
uint32_t rt_qtoi(QUAD v);
#define QADD rt_qadd
#define QSUB rt_qsub
#define QMUL rt_qmul
#define QDIV rt_qdiv
#define QFROMI rt_qfromi
#define QFROMS rt_qfroms
#define QFROMD rt_qfromd
#define QTOS rt_qtos
#define QTOD rt_qtod
#define QTOI rt_qtoi
#endif
QUAD sqrtq_(QUAD q);
void rt_qcmp(CPU *C, QUAD a, QUAD b, int signal_nan);
void rt_fcmp(CPU *C, double a, double b, int signal_nan);
void rt_set_fsr(CPU *C, uint32_t v);

/* ---------------------------------------------------------------- ALU helpers */
uint32_t rt_addx(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_subx(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_addxcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_subxcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_umul(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_smul(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_umulcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_smulcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_udiv(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_sdiv(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_udivcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_sdivcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_mulscc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_taddcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_tsubcc(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_taddcctv(CPU *C, uint32_t a, uint32_t b, uint32_t pc);
uint32_t rt_tsubcctv(CPU *C, uint32_t a, uint32_t b, uint32_t pc);

/* ---------------------------------------------------------------- control */
uint32_t rt_trap(CPU *C, uint32_t tn, uint32_t pc);
uint32_t rt_call(CPU *C, uint32_t target);
uint32_t rt_tail(CPU *C, uint32_t target);
uint32_t rt_tail_miss(CPU *C, uint32_t ep, uint32_t region);
uint32_t rt_illegal(CPU *C, uint32_t pc, uint32_t word);
uint32_t rt_dcti(CPU *C, uint32_t pc);
uint32_t rt_deliver_signals(CPU *C, uint32_t resume_pc);
typedef uint32_t (*rt_thunk_fn)(CPU *C);
rt_thunk_fn rt_find_thunk(const char *name);

#define RT_MAX_DEPTH 6000
/* Native call of a translated region.  Past RT_MAX_DEPTH the call is turned into a
 * transfer through the dispatcher (the callee's return then re-enters our continuation
 * through the entry table), bounding native stack usage. */
#define CALL_DIRECT(C, F, T) ({ uint32_t r__; \
    if (__builtin_expect(++(C)->depth > RT_MAX_DEPTH, 0)) { (C)->depth--; r__ = (T); } \
    else { r__ = F(C, T); (C)->depth--; } r__; })
#define CALL_IMPORT(C, NAME) ({ static rt_thunk_fn f__; if (!f__) f__ = rt_find_thunk(NAME); f__(C); })
#define TAIL(T) rt_tail(C, T)
#define POLL(PCV) do { if (__builtin_expect(C->sigpending, 0)) { C->w = w; \
    uint32_t r__ = rt_deliver_signals(C, PCV); w = C->w; if (r__ != (PCV)) return r__; } } while (0)

/* register access helpers for runtime code: outs/locals/ins of current window */
#define O(C, n) ((C)->w[(n)])
#define LOC(C, n) ((C)->w[8 + (n)])
#define I(C, n) ((C)->w[16 + (n)])

#endif
