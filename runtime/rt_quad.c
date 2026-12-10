/* rt_quad.c - SPARC/IEEE binary128 quad arithmetic.
 *
 * Linux has a native 128-bit floating type on both supported architectures.  macOS does
 * not (long double is binary64 there), so QUAD is the raw binary128 register image and
 * MPFR evaluates the operation at exactly 113 bits of precision before the result is
 * encoded back into binary128.  The no-MPFR fallback is the old binary64 approximation:
 * it keeps ordinary GVX programs buildable, but is not exact enough for Cedar.
 */
#include "host.h"
#include "cpu.h"
#include <fenv.h>
#include <math.h>
#include <stdint.h>

#if !QUAD_NATIVE && defined(GVX_MPFR)
#include <mpfr.h>

#define QBIAS 16383
#define QFRAC_BITS 112
#define QFRAC_HI_MASK 0xffffffffffffull   /* 48 bits */

static mpfr_rnd_t qrnd(void)
{
    switch (fegetround()) {
    case FE_TOWARDZERO: return MPFR_RNDZ;
    case FE_UPWARD: return MPFR_RNDU;
    case FE_DOWNWARD: return MPFR_RNDD;
    default: return MPFR_RNDN;
    }
}

static void qm_set(mpfr_t m, QUAD q)
{
    uint64_t sign = q.hi >> 63, e = (q.hi >> 48) & 0x7fff;
    uint64_t fh = q.hi & QFRAC_HI_MASK, fl = q.lo;
    if (e == 0x7fff) {
        if (fh | fl) mpfr_set_nan(m);
        else mpfr_set_inf(m, sign ? -1 : 1);
        return;
    }
    if (!e && !(fh | fl)) {
        mpfr_set_zero(m, sign ? -1 : 1);
        return;
    }
    mpz_t z;
    mpz_init(z);
    uint64_t shi = fh | (e ? 1ull << 48 : 0);   /* hidden bit is significand bit 112 */
    mpz_set_ui(z, shi);
    mpz_mul_2exp(z, z, 64);
    mpz_add_ui(z, z, fl);
    mpfr_set_z(m, z, MPFR_RNDN);   /* exact: at most 113 significand bits */
    long scale = e ? (long)e - QBIAS - QFRAC_BITS : -16382 - QFRAC_BITS;
    mpfr_mul_2si(m, m, scale, MPFR_RNDN);
    if (sign) mpfr_neg(m, m, MPFR_RNDN);
    mpz_clear(z);
}

static void qm_in(mpfr_t m, QUAD q)
{
    mpfr_init2(m, 113);
    qm_set(m, q);
}

static void qbits_from_z(QUAD *out, mpz_t z, uint64_t sign, int normal, mpfr_exp_t exp10)
{
    uint64_t lo = mpz_get_ui(z);
    mpz_tdiv_q_2exp(z, z, 64);
    uint64_t shi = mpz_get_ui(z);
    uint64_t ef;
    if (normal) ef = (uint64_t)(exp10 - 1 + QBIAS);
    else ef = (shi & (1ull << 48)) ? 1 : 0;   /* rounded up to the smallest normal */
    out->hi = sign << 63 | ef << 48 | (shi & QFRAC_HI_MASK);
    out->lo = lo;
}

static QUAD qm_get(mpfr_t m)
{
    QUAD out = {0, 0};
    uint64_t sign = mpfr_signbit(m) ? 1 : 0;
    if (mpfr_nan_p(m)) {
        out.hi = sign << 63 | 0x7fffull << 48 | 1ull << 47;
        return out;
    }
    if (mpfr_inf_p(m)) {
        out.hi = sign << 63 | 0x7fffull << 48;
        return out;
    }
    if (mpfr_zero_p(m)) {
        out.hi = sign << 63;
        return out;
    }

    mpfr_exp_t e = mpfr_get_exp(m);   /* m = f * 2^e, 1/2 <= |f| < 1 */
    int64_t unbiased = (int64_t)e - 1;
    if (unbiased > 16383) {
        out.hi = sign << 63 | 0x7fffull << 48;
        return out;
    }

    mpfr_t scaled;
    mpz_t z;
    mpfr_init2(scaled, 128);
    mpz_init(z);
    mpfr_abs(scaled, m, MPFR_RNDN);
    if (unbiased >= -16382) {
        mpfr_mul_2si(scaled, scaled, 113 - e, MPFR_RNDN);   /* exact power-of-two scaling */
        mpfr_get_z(z, scaled, MPFR_RNDN);                    /* exact integer at this precision */
        qbits_from_z(&out, z, sign, 1, e);
    } else {
        /* A subnormal is an integer multiple of 2^(emin - 112). */
        mpfr_mul_2si(scaled, scaled, 16494, MPFR_RNDN);
        mpfr_get_z(z, scaled, qrnd());
        qbits_from_z(&out, z, sign, 0, 0);
    }
    mpz_clear(z);
    mpfr_clear(scaled);
    return out;
}

typedef int (*qmpfr_op)(mpfr_t, const mpfr_t, const mpfr_t, mpfr_rnd_t);

static QUAD qbinop(QUAD qa, QUAD qb, qmpfr_op op)
{
    mpfr_t a, b, r;
    qm_in(a, qa);
    qm_in(b, qb);
    mpfr_init2(r, 113);
    op(r, a, b, qrnd());
    QUAD q = qm_get(r);
    mpfr_clears(a, b, r, (mpfr_ptr)0);
    return q;
}

QUAD rt_qadd(QUAD a, QUAD b) { return qbinop(a, b, mpfr_add); }
QUAD rt_qsub(QUAD a, QUAD b) { return qbinop(a, b, mpfr_sub); }
QUAD rt_qmul(QUAD a, QUAD b) { return qbinop(a, b, mpfr_mul); }
QUAD rt_qdiv(QUAD a, QUAD b) { return qbinop(a, b, mpfr_div); }

static QUAD qconstant(int (*set)(mpfr_t, long, mpfr_rnd_t), long v)
{
    mpfr_t m;
    mpfr_init2(m, 113);
    set(m, v, MPFR_RNDN);
    QUAD q = qm_get(m);
    mpfr_clear(m);
    return q;
}

QUAD rt_qfromi(int32_t v) { return qconstant(mpfr_set_si, v); }

QUAD rt_qfroms(float v)
{
    mpfr_t m;
    mpfr_init2(m, 113);
    mpfr_set_d(m, v, MPFR_RNDN);
    QUAD q = qm_get(m);
    mpfr_clear(m);
    return q;
}

QUAD rt_qfromd(double v)
{
    mpfr_t m;
    mpfr_init2(m, 113);
    mpfr_set_d(m, v, MPFR_RNDN);
    QUAD q = qm_get(m);
    mpfr_clear(m);
    return q;
}

float rt_qtos(QUAD q)
{
    mpfr_t m;
    qm_in(m, q);
    float r = mpfr_get_flt(m, qrnd());
    mpfr_clear(m);
    return r;
}

double rt_qtod(QUAD q)
{
    mpfr_t m;
    qm_in(m, q);
    double r = mpfr_get_d(m, qrnd());
    mpfr_clear(m);
    return r;
}

uint32_t rt_qtoi(QUAD q)
{
    mpfr_t m;
    qm_in(m, q);
    uint32_t r;
    if (mpfr_nan_p(m)) r = 0x7fffffffu;
    else {
        mpfr_t lim;
        mpfr_init2(lim, 113);
        mpfr_set_si(lim, 2147483647L, MPFR_RNDN);
        if (mpfr_cmp(m, lim) >= 0) r = 0x7fffffffu;
        else {
            mpfr_set_si(lim, -2147483647L - 1, MPFR_RNDN);
            if (mpfr_cmp(m, lim) <= 0) r = 0x80000000u;
            else r = (uint32_t)mpfr_get_si(m, MPFR_RNDZ);
        }
        mpfr_clear(lim);
    }
    mpfr_clear(m);
    return r;
}

QUAD sqrtq_(QUAD q)
{
    mpfr_t a, r;
    qm_in(a, q);
    mpfr_init2(r, 113);
    mpfr_sqrt(r, a, qrnd());
    QUAD out = qm_get(r);
    mpfr_clears(a, r, (mpfr_ptr)0);
    return out;
}

void rt_qcmp(CPU *C, QUAD qa, QUAD qb, int sig)
{
    (void)sig;
    mpfr_t a, b;
    qm_in(a, qa);
    qm_in(b, qb);
    uint32_t fcc;
    if (mpfr_nan_p(a) || mpfr_nan_p(b)) fcc = 3;
    else {
        int c = mpfr_cmp(a, b);
        fcc = c < 0 ? 1 : c > 0 ? 2 : 0;
    }
    C->fsr = (C->fsr & ~(3u << 10)) | (fcc << 10);
    mpfr_clears(a, b, (mpfr_ptr)0);
}

#elif !QUAD_NATIVE
/* Binary64 approximation fallback for hosts without MPFR (not exact enough for Cedar). */
static double qapprox(QUAD q)
{
    uint64_t hi = q.hi, lo = q.lo;
    uint64_t sign = hi >> 63, e = (hi >> 48) & 0x7fff, m = ((hi & 0xffffffffffffull) << 4) | (lo >> 60), d;
    if (e == 0x7fff) d = sign << 63 | 0x7ffull << 52 | (m ? (m | 1ull << 51) : 0);
    else if (e == 0) d = sign << 63;
    else {
        int64_t de = (int64_t)e - 16383 + 1023;
        if (de >= 0x7ff) d = sign << 63 | 0x7ffull << 52;
        else if (de <= 0) d = sign << 63 | (de > -53 ? ((1ull << 52 | m) >> (1 - de)) : 0);
        else d = sign << 63 | (uint64_t)de << 52 | m;
    }
    double x;
    memcpy(&x, &d, 8);
    return x;
}

static QUAD qraw(double v)
{
    uint64_t d;
    memcpy(&d, &v, 8);
    uint64_t sign = d >> 63, de = (d >> 52) & 0x7ff, m = d & 0xfffffffffffffull, e, hi, lo;
    if (de == 0x7ff) e = 0x7fff;
    else if (de == 0 && m == 0) e = 0;
    else if (de == 0) {
        int sh = 0;
        while (!(m & (1ull << 52))) { m <<= 1; sh++; }
        m &= 0xfffffffffffffull;
        e = (uint64_t)(16383 - 1022 - sh);
    } else e = de - 1023 + 16383;
    hi = sign << 63 | e << 48 | m >> 4;
    lo = m << 60;
    QUAD q = {hi, lo};
    return q;
}

QUAD rt_qadd(QUAD a, QUAD b) { return qraw(qapprox(a) + qapprox(b)); }
QUAD rt_qsub(QUAD a, QUAD b) { return qraw(qapprox(a) - qapprox(b)); }
QUAD rt_qmul(QUAD a, QUAD b) { return qraw(qapprox(a) * qapprox(b)); }
QUAD rt_qdiv(QUAD a, QUAD b) { return qraw(qapprox(a) / qapprox(b)); }
QUAD rt_qfromi(int32_t v) { return qraw(v); }
QUAD rt_qfroms(float v) { return qraw(v); }
QUAD rt_qfromd(double v) { return qraw(v); }
float rt_qtos(QUAD q) { return (float)qapprox(q); }
double rt_qtod(QUAD q) { return qapprox(q); }
uint32_t rt_qtoi(QUAD q) { return f2i_(qapprox(q)); }
QUAD sqrtq_(QUAD q) { return qraw(sqrt(qapprox(q))); }

void rt_qcmp(CPU *C, QUAD qa, QUAD qb, int sig)
{
    rt_fcmp(C, qapprox(qa), qapprox(qb), sig);
}

#else
QUAD sqrtq_(QUAD q) { return (QUAD)sqrtl((long double)q); }

void rt_qcmp(CPU *C, QUAD a, QUAD b, int sig)
{
    (void)sig;
    uint32_t fcc = (a != a || b != b) ? 3 : a < b ? 1 : a > b ? 2 : 0;
    C->fsr = (C->fsr & ~(3u << 10)) | (fcc << 10);
}
#endif
