/*
 * sparc2c.c - static translator from SPARC V8 (Solaris) ELF code to portable C
 * (see sparc2c.h).  Three parts: a big-endian ELF32 reader, the SPARC V8 decoder (the
 * user-mode subset and the FPU), and the translator proper: control-flow analysis to a
 * fixed point (entries, labels, reachable instructions), then C emission per region.
 */
#include "sparc2c.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define M32 0xffffffffu

/* ------------------------------------------------------------------ small helpers */
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) { perror("sparc2c"); exit(3); } return p; }
static void *xrealloc(void *p, size_t n) { p = realloc(p, n ? n : 1); if (!p) { perror("sparc2c"); exit(3); } return p; }
static char *xstrdup(const char *s) { size_t n = strlen(s) + 1; char *p = xmalloc(n); memcpy(p, s, n); return p; }

typedef struct { char *p; size_t n, cap; } sbuf;

static void sb_grow(sbuf *b, size_t add)
{
    if (b->n + add + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        while (c < b->n + add + 1) c *= 2;
        b->p = xrealloc(b->p, c);
        b->cap = c;
    }
}
static void sb_put(sbuf *b, const char *s, size_t n) { sb_grow(b, n); memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0; }
static void sb_puts(sbuf *b, const char *s) { sb_put(b, s, strlen(s)); }
static void sb_printf(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char tmp[512];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < (int)sizeof tmp) { sb_put(b, tmp, (size_t)n); return; }
    sb_grow(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)n;
}
static void sb_free(sbuf *b) { free(b->p); b->p = NULL; b->n = b->cap = 0; }

/* a name as Python's json.dumps writes it (ASCII only, \uXXXX for the rest); the names
   are the ELF's bytes read as Latin-1 */
static void sb_json(sbuf *b, const char *s)
{
    sb_put(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned c = *p;
        switch (c) {
        case '"': sb_puts(b, "\\\""); break;
        case '\\': sb_puts(b, "\\\\"); break;
        case '\n': sb_puts(b, "\\n"); break;
        case '\r': sb_puts(b, "\\r"); break;
        case '\t': sb_puts(b, "\\t"); break;
        case '\b': sb_puts(b, "\\b"); break;
        case '\f': sb_puts(b, "\\f"); break;
        default:
            if (c < 0x20 || c > 0x7e) sb_printf(b, "\\u%04x", c);
            else sb_put(b, (const char *)p, 1);
        }
    }
    sb_put(b, "\"", 1);
}

/* a name written raw (in a comment): Latin-1 to UTF-8, as the generated files are UTF-8 */
static void sb_raw(sbuf *b, const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x80) { sb_put(b, (const char *)p, 1); continue; }
        char u[2] = {(char)(0xc0 | (*p >> 6)), (char)(0x80 | (*p & 0x3f))};
        sb_put(b, u, 2);
    }
}

/* ------------------------------------------------------------------ hash map (u64 -> u32) */
#define HEMPTY UINT64_MAX
typedef struct { uint64_t *k; uint32_t *v; size_t cap, n; } hmap;

static uint64_t hmix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
static void hm_init(hmap *h, size_t cap)
{
    size_t c = 64;
    while (c < cap * 2) c *= 2;
    h->k = xmalloc(c * sizeof *h->k);
    h->v = xmalloc(c * sizeof *h->v);
    for (size_t i = 0; i < c; i++) h->k[i] = HEMPTY;
    h->cap = c;
    h->n = 0;
}
static void hm_free(hmap *h) { free(h->k); free(h->v); memset(h, 0, sizeof *h); }
static uint32_t *hm_find(const hmap *h, uint64_t key)
{
    if (!h->cap) return NULL;
    size_t m = h->cap - 1, i = hmix(key) & m;
    for (;;) {
        if (h->k[i] == key) return &h->v[i];
        if (h->k[i] == HEMPTY) return NULL;
        i = (i + 1) & m;
    }
}
static int hm_has(const hmap *h, uint64_t key) { return hm_find(h, key) != NULL; }
/* insert or find: returns the slot, *isnew set when it was inserted (value 0) */
static uint32_t *hm_put(hmap *h, uint64_t key, int *isnew)
{
    if (!h->cap) hm_init(h, 64);
    if ((h->n + 1) * 2 > h->cap) {
        hmap g;
        hm_init(&g, h->cap);
        for (size_t i = 0; i < h->cap; i++)
            if (h->k[i] != HEMPTY) { int dummy; *hm_put(&g, h->k[i], &dummy) = h->v[i]; }
        hm_free(h);
        *h = g;
    }
    size_t m = h->cap - 1, i = hmix(key) & m;
    for (;;) {
        if (h->k[i] == key) { if (isnew) *isnew = 0; return &h->v[i]; }
        if (h->k[i] == HEMPTY) {
            h->k[i] = key;
            h->v[i] = 0;
            h->n++;
            if (isnew) *isnew = 1;
            return &h->v[i];
        }
        i = (i + 1) & m;
    }
}
/* set semantics: 1 when the key was not there */
static int hs_add(hmap *h, uint64_t key) { int isnew; hm_put(h, key, &isnew); return isnew; }

typedef struct { uint32_t *a; size_t n, cap; } u32vec;
static void uv_push(u32vec *v, uint32_t x)
{
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 8; v->a = xrealloc(v->a, v->cap * sizeof *v->a); }
    v->a[v->n++] = x;
}
static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* ------------------------------------------------------------------ ELF32 big-endian */
enum { SHT_SYMTAB = 2, SHT_RELA = 4, SHT_NOBITS = 8, SHT_DYNSYM = 11 };
enum { STT_NOTYPE = 0, STT_OBJECT = 1, STT_FUNC = 2 };
enum { SHF_ALLOC = 2, SHF_EXEC = 4 };

typedef struct {
    char *name;
    uint32_t type, flags, addr, offset, size, link, info;
    const uint8_t *data;
    size_t dlen;                /* bytes of data (the section, clipped to the file) */
} sec_t;

typedef struct { char *name; uint32_t value, size; uint8_t bind, type; uint16_t shndx; } sym_t;

typedef struct {
    const uint8_t *d;
    size_t n;
    uint32_t e_entry;
    int nsec;
    sec_t *sec;
} elf_t;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* the NUL-terminated string at off (Python's tab[off:tab.find(b'\0', off)]) */
static char *elf_str(const uint8_t *tab, size_t len, uint32_t off)
{
    if (off >= len) return xstrdup("");
    const uint8_t *e = memchr(tab + off, 0, len - off);
    size_t l = e ? (size_t)(e - (tab + off)) : (len - 1 > off ? len - 1 - off : 0);
    char *s = xmalloc(l + 1);
    memcpy(s, tab + off, l);
    s[l] = 0;
    return s;
}

static int elf_open(elf_t *e, const uint8_t *d, size_t n, char *err, size_t errlen)
{
    memset(e, 0, sizeof *e);
    e->d = d;
    e->n = n;
    if (n < 52 || memcmp(d, "\177ELF", 4) || d[4] != 1 || d[5] != 2) {
        snprintf(err, errlen, "not ELF32 big-endian");
        return -1;
    }
    e->e_entry = be32(d + 24);
    uint32_t shoff = be32(d + 32);
    uint16_t shentsize = be16(d + 46), shnum = be16(d + 48), shstrndx = be16(d + 50);
    e->nsec = shnum;
    e->sec = xmalloc((size_t)shnum * sizeof *e->sec);
    uint32_t *nameoff = xmalloc((size_t)shnum * sizeof *nameoff);
    for (int i = 0; i < shnum; i++) {
        size_t o = (size_t)shoff + (size_t)i * shentsize;
        if (o + 40 > n) { snprintf(err, errlen, "section header %d beyond the file", i); free(nameoff); return -1; }
        sec_t *s = &e->sec[i];
        const uint8_t *h = d + o;
        nameoff[i] = be32(h);
        s->type = be32(h + 4); s->flags = be32(h + 8); s->addr = be32(h + 12); s->offset = be32(h + 16);
        s->size = be32(h + 20); s->link = be32(h + 24); s->info = be32(h + 28);
        if (s->type == SHT_NOBITS || s->offset >= n) { s->data = d + (s->offset < n ? s->offset : n); s->dlen = 0; }
        else { s->data = d + s->offset; s->dlen = n - s->offset < s->size ? n - s->offset : s->size; }
        if (s->type == SHT_NOBITS) s->dlen = 0;
    }
    for (int i = 0; i < shnum; i++) {
        if (shstrndx < shnum) e->sec[i].name = elf_str(e->sec[shstrndx].data, e->sec[shstrndx].dlen, nameoff[i]);
        else e->sec[i].name = xstrdup("");
    }
    free(nameoff);
    return 0;
}

/* by_name: the last section of that name */
static sec_t *elf_by_name(elf_t *e, const char *name)
{
    sec_t *r = NULL;
    for (int i = 0; i < e->nsec; i++) if (!strcmp(e->sec[i].name, name)) r = &e->sec[i];
    return r;
}

static sym_t *elf_symbols(elf_t *e, uint32_t kind, size_t *count)
{
    size_t n = 0, cap = 0;
    sym_t *out = NULL;
    for (int i = 0; i < e->nsec; i++) {
        sec_t *s = &e->sec[i];
        if (s->type != kind) continue;
        const uint8_t *st = NULL;
        size_t stl = 0;
        if (s->link < (uint32_t)e->nsec) { st = e->sec[s->link].data; stl = e->sec[s->link].dlen; }
        for (size_t k = 0; k < s->size / 16 && (k + 1) * 16 <= s->dlen; k++) {
            const uint8_t *p = s->data + k * 16;
            if (n == cap) { cap = cap ? cap * 2 : 256; out = xrealloc(out, cap * sizeof *out); }
            sym_t *y = &out[n++];
            y->name = st ? elf_str(st, stl, be32(p)) : xstrdup("");
            y->value = be32(p + 4);
            y->size = be32(p + 8);
            y->bind = p[12] >> 4;
            y->type = p[12] & 15;
            y->shndx = be16(p + 14);
        }
    }
    *count = n;
    return out;
}

typedef struct { uint32_t off, type, sym; int32_t add; } rela_t;
static size_t elf_relocs(const sec_t *s, size_t k, rela_t *r)
{
    if (k >= s->size / 12 || (k + 1) * 12 > s->dlen) return 0;
    const uint8_t *p = s->data + k * 12;
    r->off = be32(p);
    uint32_t info = be32(p + 4);
    r->type = info & 0xff;
    r->sym = info >> 8;
    r->add = (int32_t)be32(p + 8);
    return 1;
}

/* ------------------------------------------------------------------ SPARC V8 decoder */
enum { K_CALL, K_SETHI, K_BICC, K_FBFCC, K_NOP, K_UNIMP, K_ILLEGAL, K_ALU, K_JMPL, K_TICC, K_FPOP, K_MEM };

static const char *const BICC[16] = {"n", "e", "le", "l", "leu", "cs", "neg", "vs", "a", "ne", "g", "ge", "gu", "cc", "pos", "vc"};
static const char *const FBCC[16] = {"n", "ne", "lg", "ul", "l", "ug", "g", "u", "a", "e", "ue", "ge", "uge", "le", "ule", "o"};
static const char *ALU[64], *MEM[64], *FPOP1[512], *FPOP2[512];
static const char *BNAME[2][16];

static void decoder_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    static const struct { int op; const char *n; } alu[] = {
        {0x00, "add"}, {0x01, "and"}, {0x02, "or"}, {0x03, "xor"}, {0x04, "sub"}, {0x05, "andn"}, {0x06, "orn"},
        {0x07, "xnor"}, {0x08, "addx"}, {0x0a, "umul"}, {0x0b, "smul"}, {0x0c, "subx"}, {0x0e, "udiv"},
        {0x0f, "sdiv"}, {0x10, "addcc"}, {0x11, "andcc"}, {0x12, "orcc"}, {0x13, "xorcc"}, {0x14, "subcc"},
        {0x15, "andncc"}, {0x16, "orncc"}, {0x17, "xnorcc"}, {0x18, "addxcc"}, {0x1a, "umulcc"},
        {0x1b, "smulcc"}, {0x1c, "subxcc"}, {0x1e, "udivcc"}, {0x1f, "sdivcc"}, {0x20, "taddcc"},
        {0x21, "tsubcc"}, {0x22, "taddcctv"}, {0x23, "tsubcctv"}, {0x24, "mulscc"}, {0x25, "sll"},
        {0x26, "srl"}, {0x27, "sra"}, {0x28, "rdasr"}, {0x29, "rdpsr"}, {0x2a, "rdwim"}, {0x2b, "rdtbr"},
        {0x30, "wrasr"}, {0x31, "wrpsr"}, {0x32, "wrwim"}, {0x33, "wrtbr"}, {0x34, "fpop1"}, {0x35, "fpop2"},
        {0x38, "jmpl"}, {0x39, "rett"}, {0x3a, "ticc"}, {0x3b, "flush"}, {0x3c, "save"}, {0x3d, "restore"}};
    static const struct { int op; const char *n; } mem[] = {
        {0x00, "ld"}, {0x01, "ldub"}, {0x02, "lduh"}, {0x03, "ldd"}, {0x04, "st"}, {0x05, "stb"}, {0x06, "sth"},
        {0x07, "std"}, {0x09, "ldsb"}, {0x0a, "ldsh"}, {0x0d, "ldstub"}, {0x0f, "swap"}, {0x20, "ldf"},
        {0x21, "ldfsr"}, {0x23, "lddf"}, {0x24, "stf"}, {0x25, "stfsr"}, {0x27, "stdf"}};
    static const struct { int op; const char *n; } f1[] = {
        {0x01, "fmovs"}, {0x02, "fmovd"}, {0x05, "fnegs"}, {0x06, "fnegd"}, {0x09, "fabss"}, {0x0a, "fabsd"},
        {0x29, "fsqrts"}, {0x2a, "fsqrtd"}, {0x2b, "fsqrtq"}, {0x41, "fadds"}, {0x42, "faddd"}, {0x43, "faddq"},
        {0x45, "fsubs"}, {0x46, "fsubd"}, {0x47, "fsubq"}, {0x49, "fmuls"}, {0x4a, "fmuld"}, {0x4b, "fmulq"},
        {0x4d, "fdivs"}, {0x4e, "fdivd"}, {0x4f, "fdivq"}, {0x69, "fsmuld"}, {0x6e, "fdmulq"}, {0xc4, "fitos"},
        {0xc6, "fdtos"}, {0xc7, "fqtos"}, {0xc8, "fitod"}, {0xc9, "fstod"}, {0xcb, "fqtod"}, {0xcc, "fitoq"},
        {0xcd, "fstoq"}, {0xce, "fdtoq"}, {0xd1, "fstoi"}, {0xd2, "fdtoi"}, {0xd3, "fqtoi"}};
    static const struct { int op; const char *n; } f2[] = {
        {0x51, "fcmps"}, {0x52, "fcmpd"}, {0x53, "fcmpq"}, {0x55, "fcmpes"}, {0x56, "fcmped"}, {0x57, "fcmpeq"}};
    for (size_t i = 0; i < sizeof alu / sizeof *alu; i++) ALU[alu[i].op] = alu[i].n;
    for (size_t i = 0; i < sizeof mem / sizeof *mem; i++) MEM[mem[i].op] = mem[i].n;
    for (size_t i = 0; i < sizeof f1 / sizeof *f1; i++) FPOP1[f1[i].op] = f1[i].n;
    for (size_t i = 0; i < sizeof f2 / sizeof *f2; i++) FPOP2[f2[i].op] = f2[i].n;
    static char names[2][16][8];
    for (int k = 0; k < 2; k++)
        for (int c = 0; c < 16; c++) {
            snprintf(names[k][c], sizeof names[k][c], "%s%s", k ? "fb" : "b", k ? FBCC[c] : BICC[c]);
            BNAME[k][c] = names[k][c];
        }
}

typedef struct {
    uint32_t pc, word;
    int kind;
    const char *name;
    int op;                     /* op3 (ALU, memory) or opf (FPU) */
    int rd, rs1, rs2, i;
    int64_t imm;
    int cond, annul;
    uint32_t target;
    int cti, valid;
} insn_t;

static int64_t sext(uint32_t v, int bits)
{
    int64_t m = (int64_t)1 << (bits - 1);
    return ((int64_t)v & (m - 1)) - ((int64_t)v & m);
}

static void decode(insn_t *x, uint32_t pc, uint32_t w)
{
    memset(x, 0, sizeof *x);
    x->pc = pc;
    x->word = w;
    x->valid = 1;
    x->cond = -1;
    x->rd = (w >> 25) & 31;
    x->rs1 = (w >> 14) & 31;
    x->rs2 = w & 31;
    x->i = (w >> 13) & 1;
    x->imm = sext(w & 0x1fff, 13);
    int opf = (w >> 5) & 0x1ff;
    uint32_t op = w >> 30;
    if (op == 1) {
        x->kind = K_CALL;
        x->name = "call";
        x->target = (uint32_t)(pc + (uint32_t)(sext(w & 0x3fffffff, 30) << 2));
        x->cti = 1;
    } else if (op == 0) {
        int op2 = (w >> 22) & 7;
        if (op2 == 4) {
            x->kind = K_SETHI;
            x->name = (x->rd == 0 && (w & 0x3fffff) == 0) ? "nop" : "sethi";
            x->imm = (int64_t)(w & 0x3fffff) << 10;
        } else if (op2 == 2 || op2 == 6) {
            x->kind = op2 == 2 ? K_BICC : K_FBFCC;
            x->cond = (w >> 25) & 15;
            x->annul = (w >> 29) & 1;
            x->target = (uint32_t)(pc + (uint32_t)(sext(w & 0x3fffff, 22) << 2));
            x->name = BNAME[op2 == 6][x->cond];
            x->cti = 1;
            if (x->cond == 0 && !x->annul) {
                /* bn / fbn without annul: the delay slot executes and flow continues at
                   pc+8, i.e. exactly a no-op (also how data words in .text decode) */
                x->kind = K_NOP;
                x->cti = 0;
            }
        } else if (op2 == 0) {
            x->kind = K_UNIMP;
            x->name = "unimp";
            x->imm = w & 0x3fffff;
        } else {
            x->kind = K_ILLEGAL;
            x->name = "illegal";
            x->valid = 0;
        }
    } else if (op == 2) {
        int op3 = (w >> 19) & 0x3f;
        const char *n = ALU[op3];
        x->kind = K_ALU;
        x->op = op3;
        x->name = n ? n : "illegal";
        if (!n || op3 == 0x29 || op3 == 0x2a || op3 == 0x2b || op3 == 0x31 || op3 == 0x32 || op3 == 0x33 || op3 == 0x39) {
            x->valid = 0;
            x->kind = K_ILLEGAL;
        } else if (op3 == 0x28 && x->rs1 != 0 && x->rs1 != 15) {
            x->valid = 0;       /* only %y (and the stbar encoding rs1=15, rd=0) */
            x->kind = K_ILLEGAL;
        } else if (op3 == 0x30 && x->rd != 0) {
            x->valid = 0;
            x->kind = K_ILLEGAL;
        } else if (op3 == 0x38) {
            x->kind = K_JMPL;
            x->cti = 1;
        } else if (op3 == 0x3a) {
            x->kind = K_TICC;
            x->cond = (w >> 25) & 15;
            x->imm = x->i ? (w & 0x7f) : 0;
        } else if (op3 == 0x34 || op3 == 0x35) {
            const char *f = op3 == 0x34 ? FPOP1[opf] : FPOP2[opf];
            x->kind = K_FPOP;
            x->op = opf;
            x->name = f ? f : "illegal";
            if (!f) { x->valid = 0; x->kind = K_ILLEGAL; }
        }
    } else {
        int op3 = (w >> 19) & 0x3f;
        const char *n = MEM[op3];
        x->kind = K_MEM;
        x->op = op3;
        x->name = n ? n : "illegal";
        if (!n) { x->valid = 0; x->kind = K_ILLEGAL; }
    }
}

static int is_ret(const insn_t *x)
{
    return x->kind == K_JMPL && x->rd == 0 && x->i && (x->imm == 8 || x->imm == 12) && (x->rs1 == 31 || x->rs1 == 15);
}
static int alu_is(const insn_t *x, int op3) { return x->kind == K_ALU && x->op == op3; }
#define OP_ADD 0x00
#define OP_AND 0x01
#define OP_OR 0x02
#define OP_SUBCC 0x14
#define OP_SLL 0x25
static int is_or_add(const insn_t *x) { return alu_is(x, OP_OR) || alu_is(x, OP_ADD); }
static int is_ld(const insn_t *x) { return x->kind == K_MEM && x->op == 0x00; }
/* kind in ('alu', 'mem', 'sethi') */
static int writes_kind(const insn_t *x) { return x->kind == K_ALU || x->kind == K_MEM || x->kind == K_SETHI; }

/* ------------------------------------------------------------------ the image */
typedef struct { uint32_t s, e; const uint8_t *d; size_t dlen; } text_t;
typedef struct { uint32_t type; int has_t; uint32_t t; const char *name; int32_t add; } reloc_t;
typedef struct { const char *n[3]; int cnt; } names_t;
typedef struct { uint32_t addr; const char *name; } imp_t;

typedef struct {
    elf_t elf;
    const char *path;
    int module;
    text_t *text;
    int ntext;
    int has_plt;
    uint32_t plt_s, plt_e;
    imp_t *imps;                /* PLT entry -> imported name, in .rela.plt order */
    size_t nimps;
    sym_t *raw;                 /* the symbol table */
    size_t nraw;
    sym_t *syms;                /* the symbols the analysis uses (synthetic addresses in a module) */
    size_t nsyms;
    hmap names;                 /* address -> index in namev */
    names_t *namev;
    size_t nnamev;
    hmap relocs;                /* synthetic address -> index in relv (module) */
    reloc_t *relv;
    size_t nrelv;
    sec_t *secs[256];           /* the allocated sections of a module (index < 255) */
} img_t;

static int cmp_text(const void *a, const void *b)
{
    const text_t *x = a, *y = b;
    if (x->s != y->s) return x->s < y->s ? -1 : 1;
    if (x->e != y->e) return x->e < y->e ? -1 : 1;
    size_t n = x->dlen < y->dlen ? x->dlen : y->dlen;
    int c = memcmp(x->d, y->d, n);
    if (c) return c;
    return x->dlen < y->dlen ? -1 : x->dlen > y->dlen;
}

static void add_name(img_t *g, uint32_t v, const char *n)
{
    int isnew;
    uint32_t *slot = hm_put(&g->names, v, &isnew);
    if (isnew) {
        g->namev = xrealloc(g->namev, (g->nnamev + 1) * sizeof *g->namev);
        memset(&g->namev[g->nnamev], 0, sizeof *g->namev);
        *slot = (uint32_t)g->nnamev++;
    }
    names_t *nm = &g->namev[*slot];
    if (nm->cnt < 3) nm->n[nm->cnt] = n;
    nm->cnt++;
}
static const names_t *names_of(const img_t *g, uint32_t v)
{
    uint32_t *i = hm_find(&g->names, v);
    return i ? &g->namev[*i] : NULL;
}

static int img_in_text(const img_t *g, uint64_t a)
{
    for (int i = 0; i < g->ntext; i++) if (g->text[i].s <= a && a < g->text[i].e) return 1;
    return 0;
}
static int img_word(const img_t *g, uint64_t a, uint32_t *w)
{
    for (int i = 0; i < g->ntext; i++) {
        const text_t *t = &g->text[i];
        if (t->s <= a && a + 4 <= t->e) {
            size_t o = (size_t)(a - t->s);
            if (o + 4 > t->dlen) return 0;
            *w = be32(t->d + o);
            return 1;
        }
    }
    return 0;
}
static uint32_t img_section_end(const img_t *g, uint32_t a)
{
    for (int i = 0; i < g->ntext; i++) if (g->text[i].s <= a && a < g->text[i].e) return g->text[i].e;
    return a;
}
/* 4 bytes at a guest (or synthetic) address from the loaded sections */
static int img_read4(const img_t *g, uint64_t a, uint32_t *w)
{
    if (g->module) {
        uint64_t si = a >> 24, o = a & 0xffffff;
        if (si > 255 || !g->secs[si]) return 0;
        const sec_t *s = g->secs[si];
        if (s->type == SHT_NOBITS || o + 4 > s->size || o + 4 > s->dlen) return 0;
        *w = be32(s->data + o);
        return 1;
    }
    for (int i = 0; i < g->elf.nsec; i++) {
        const sec_t *s = &g->elf.sec[i];
        if (s->addr && s->type != SHT_NOBITS && s->addr <= a && a + 4 <= (uint64_t)s->addr + s->size) {
            size_t o = (size_t)(a - s->addr);
            if (o + 4 > s->dlen) return 0;
            *w = be32(s->data + o);
            return 1;
        }
    }
    return 0;
}
static const reloc_t *img_reloc(const img_t *g, uint32_t a)
{
    if (!g->module) return NULL;
    uint32_t *i = hm_find(&g->relocs, a);
    return i ? &g->relv[*i] : NULL;
}

static void img_imports(img_t *g)
{
    sec_t *rp = elf_by_name(&g->elf, ".rela.plt");
    if (!rp) return;
    size_t nd;
    sym_t *dsyms = elf_symbols(&g->elf, SHT_DYNSYM, &nd);
    hmap seen = {0};
    rela_t r;
    for (size_t k = 0; elf_relocs(rp, k, &r); k++) {
        const char *nm = r.sym < nd ? dsyms[r.sym].name : "";
        int isnew;
        uint32_t *slot = hm_put(&seen, r.off, &isnew);
        if (isnew) {
            g->imps = xrealloc(g->imps, (g->nimps + 1) * sizeof *g->imps);
            g->imps[g->nimps].addr = r.off;
            *slot = (uint32_t)g->nimps++;
        }
        g->imps[*slot].name = nm;
    }
    hm_free(&seen);
}

static int img_open(img_t *g, const char *path, const uint8_t *d, size_t n, int module, char *err, size_t errlen)
{
    memset(g, 0, sizeof *g);
    if (elf_open(&g->elf, d, n, err, errlen)) return -1;
    g->path = path;
    g->module = module;
    elf_t *e = &g->elf;
    g->text = xmalloc((size_t)(e->nsec + 1) * sizeof *g->text);
    if (!module) {
        for (int i = 0; i < e->nsec; i++) {
            sec_t *s = &e->sec[i];
            if (s->addr && (s->flags & SHF_ALLOC) && (s->flags & SHF_EXEC) && s->type != SHT_NOBITS) {
                if (!strcmp(s->name, ".plt")) { g->has_plt = 1; g->plt_s = s->addr; g->plt_e = s->addr + s->size; continue; }
                g->text[g->ntext++] = (text_t){s->addr, s->addr + s->size, s->data, s->dlen};
            }
        }
        qsort(g->text, (size_t)g->ntext, sizeof *g->text, cmp_text);
        img_imports(g);
        g->raw = elf_symbols(e, SHT_SYMTAB, &g->nraw);
        if (!g->nraw) { free(g->raw); g->raw = elf_symbols(e, SHT_DYNSYM, &g->nraw); }
        g->syms = g->raw;
        g->nsyms = g->nraw;
        for (size_t i = 0; i < g->nsyms; i++) {
            sym_t *y = &g->syms[i];
            if (y->name[0] && (y->type == STT_FUNC || y->type == STT_NOTYPE || y->type == STT_OBJECT) &&
                y->shndx != 0 && y->shndx != 0xfff1 && y->shndx != 0xfff2)
                add_name(g, y->value, y->name);
        }
        return 0;
    }
    for (int i = 0; i < e->nsec && i < 255; i++) {
        sec_t *s = &e->sec[i];
        if (!(s->flags & SHF_ALLOC)) continue;
        g->secs[i] = s;
        if ((s->flags & SHF_EXEC) && s->type != SHT_NOBITS && s->size)
            g->text[g->ntext++] = (text_t){(uint32_t)i << 24, ((uint32_t)i << 24) + s->size, s->data, s->dlen};
    }
    qsort(g->text, (size_t)g->ntext, sizeof *g->text, cmp_text);
    g->raw = elf_symbols(e, SHT_SYMTAB, &g->nraw);
    g->syms = xmalloc((g->nraw + 1) * sizeof *g->syms);
    for (size_t i = 0; i < g->nraw; i++) {
        sym_t *y = &g->raw[i];
        if (y->shndx < 255 && g->secs[y->shndx] && (y->type == STT_FUNC || y->type == STT_NOTYPE || y->type == STT_OBJECT)) {
            sym_t z = *y;
            z.value = ((uint32_t)y->shndx << 24) + y->value;
            g->syms[g->nsyms++] = z;
            if (y->name[0]) add_name(g, z.value, y->name);
        }
    }
    /* relocations: synthetic address -> (type, synthetic target or none, symbol name, addend) */
    for (int i = 0; i < e->nsec; i++) {
        sec_t *rs = &e->sec[i];
        if (rs->type != SHT_RELA) continue;
        uint32_t tgt = rs->info;
        if (tgt >= 255 || !g->secs[tgt]) continue;
        rela_t r;
        for (size_t k = 0; elf_relocs(rs, k, &r); k++) {
            sym_t *y = r.sym < g->nraw ? &g->raw[r.sym] : NULL;
            reloc_t v = {r.type, 0, 0, y ? y->name : "", r.add};
            if (y && y->shndx < 255 && g->secs[y->shndx]) {
                v.has_t = 1;
                v.t = (uint32_t)(((uint64_t)y->shndx << 24) + y->value + (int64_t)r.add);
            }
            uint64_t key = ((uint64_t)tgt << 24) + r.off;
            int isnew;
            uint32_t *slot = hm_put(&g->relocs, key, &isnew);
            if (isnew) {
                g->relv = xrealloc(g->relv, (g->nrelv + 1) * sizeof *g->relv);
                *slot = (uint32_t)g->nrelv++;
            }
            g->relv[*slot] = v;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ the translator */
typedef struct {
    u32vec entries;             /* entries of the region (insertion order) */
    u32vec sreach;              /* addresses reached as instructions ('s') */
} region_t;

typedef struct {
    img_t *img;
    FILE *log;
    uint32_t *starts;
    size_t nstarts;
    region_t *reg;              /* per start */
    hmap entries;               /* address -> region index (every entry of every region) */
    hmap func_syms, safepoints, call_targets, data_ptrs;
    hmap reach;                 /* (region index << 32 | address) -> 's' or 'd' */
    hmap labels;                /* (region index << 32 | address), only addresses in the region */
    hmap dirty;                 /* region starts to analyse again */
    hmap hooks;                 /* address -> index in hookv */
    const char **hookv;
    size_t nhookv;
    hmap overrides;             /* region start -> index in ovv */
    const char **ovv;
    size_t novv;
    unsigned long w_dcti, w_reloc_branch, w_pcrel, w_block, w_rel;
} T;

static int insn_at(T *t, uint64_t a, insn_t *x)
{
    uint32_t w;
    if (a > M32 || !img_word(t->img, a, &w)) return 0;
    decode(x, (uint32_t)a, w);
    return 1;
}
static int is_import(T *t, uint32_t a) { return t->img->has_plt && t->img->plt_s <= a && a < t->img->plt_e; }

/* index of the region containing a (the last start <= a), -1 for none */
static long region_idx(T *t, uint32_t a)
{
    size_t lo = 0, hi = t->nstarts;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (t->starts[m] <= a) lo = m + 1; else hi = m; }
    return (long)lo - 1;
}
static uint32_t region_end(T *t, long ri)
{
    uint32_t r = t->starts[ri];
    uint32_t end = img_section_end(t->img, r);
    if ((size_t)ri + 1 < t->nstarts && t->starts[ri + 1] < end) return t->starts[ri + 1];
    return end;
}
#define RK(ri, a) (((uint64_t)(uint32_t)(ri) << 32) | (uint32_t)(a))
static int role(T *t, long ri, uint32_t a) { uint32_t *v = hm_find(&t->reach, RK(ri, a)); return v ? (int)*v : 0; }
static void set_role(T *t, long ri, uint32_t a, int r)
{
    int isnew;
    uint32_t *v = hm_put(&t->reach, RK(ri, a), &isnew);
    if (r == 's' && *v != 's') uv_push(&t->reg[ri].sreach, a);
    *v = (uint32_t)r;
}
static void label_add(T *t, long ri, uint32_t r, uint32_t end, uint64_t a)
{
    if (r <= a && a < end) hs_add(&t->labels, RK(ri, a));
}
static int is_label(T *t, long ri, uint32_t a) { return hm_has(&t->labels, RK(ri, a)); }
static int is_entry(T *t, uint32_t a) { return hm_has(&t->entries, a); }
/* entries[r].add(a) for an a in region ri; 1 when new */
static int entry_put(T *t, long ri, uint32_t a)
{
    int isnew;
    uint32_t *v = hm_put(&t->entries, a, &isnew);
    if (!isnew) return 0;
    *v = (uint32_t)ri;
    uv_push(&t->reg[ri].entries, a);
    return 1;
}

static int add_entry(T *t, uint64_t a)
{
    if ((a & 3) || !img_in_text(t->img, a)) return 0;
    long ri = region_idx(t, (uint32_t)a);
    if (ri < 0) return 0;
    if (entry_put(t, ri, (uint32_t)a)) { hs_add(&t->dirty, t->starts[ri]); return 1; }
    return 0;
}

/* ---- analysis */
static void scan_data_pointers(T *t)
{
    img_t *g = t->img;
    unsigned long n = 0;
    if (g->module) {
        for (size_t i = 0; i < g->nrelv; i++) {
            reloc_t *r = &g->relv[i];
            if (r->has_t && !(r->t & 3) && img_in_text(g, r->t)) { hs_add(&t->data_ptrs, r->t); n++; }
        }
        if (t->log) fprintf(t->log, "  relocations pointing into text: %lu (%zu distinct)\n", n, t->data_ptrs.n);
        return;
    }
    for (int i = 0; i < g->elf.nsec; i++) {
        sec_t *s = &g->elf.sec[i];
        /* .text is included: Sun cc / Mesa-generated switch tables live inline after the jmp
           (their words decode as unimp/bn because code addresses have a zero top byte) */
        if (!s->addr || !(s->flags & SHF_ALLOC) || s->type == SHT_NOBITS) continue;
        if (!strcmp(s->name, ".plt")) continue;
        size_t off = (size_t)((0u - s->addr) & 3);
        if (s->dlen < off) continue;
        size_t cnt = (s->dlen - off) / 4;
        for (size_t k = 0; k < cnt; k++) {
            uint32_t v = be32(s->data + off + 4 * k);
            if (!(v & 3) && img_in_text(g, v)) { hs_add(&t->data_ptrs, v); n++; }
        }
    }
    if (t->log) fprintf(t->log, "  data words pointing into text: %lu (%zu distinct)\n", n, t->data_ptrs.n);
}

/* value of `reg` computed by sethi + or/add shortly before address a; 0 for none */
static int const_of(T *t, uint32_t a, int reg, uint32_t *out)
{
    int have_lo = 0, lo_add = 0;
    int64_t lo_imm = 0;
    for (int k = 1; k < 24; k++) {
        insn_t y;
        if (!insn_at(t, (uint32_t)(a - 4u * k), &y) || !y.valid) return 0;
        if (y.kind == K_ALU && is_or_add(&y) && y.rd == reg && y.i) {
            if (y.rs1 == reg || !have_lo) {
                have_lo = 1;
                lo_add = alu_is(&y, OP_ADD);
                lo_imm = y.imm;
                if (y.rs1 != reg) reg = y.rs1;
                continue;
            }
        }
        if (y.kind == K_SETHI && y.rd == reg && img_reloc(t->img, y.pc)) {
            const reloc_t *r = img_reloc(t->img, y.pc);
            if (!r->has_t) return 0;
            *out = r->t;
            return 1;
        }
        if (y.kind == K_SETHI && y.rd == reg) {
            int64_t v = y.imm;
            if (have_lo) v = lo_add ? ((v + lo_imm) & M32) : (v | (lo_imm & 0x3ff));
            *out = (uint32_t)v;
            return 1;
        }
        if (y.rd == reg && writes_kind(&y) && y.kind != K_NOP) return 0;
    }
    return 0;
}

/* SPARC PIC jump tables whose entries are offsets from a `call .+8` anchor:
     cmp rI,n ; bgu default ; sll rI,2,rI ; call L ; sethi %hi(0),rT
   L: or rT,disp,rT ; add rI,rT,rI ; ld [o7+rI],rI ; jmp o7+rI
   table: .word case0-L, case1-L, ...
   The same anchor form is used for perfect-hash tables of (key, jump offset) pairs, where
   the jump load is `[slot + 4]`. */
static void pcrel_table_targets(T *t, uint32_t a, const insn_t *x, u32vec *out)
{
    if (x->rs1 != 15 && x->rs2 != 15) return;
    int jr = x->rs1 == 15 ? x->rs2 : x->rs1;
    insn_t ld, y;
    int have_ld = 0;
    for (int k = 1; k < 10; k++) {
        if (!insn_at(t, (uint32_t)(a - 4u * k), &y)) break;
        if (is_ld(&y) && y.rd == jr) { ld = y; have_ld = 1; break; }
    }
    if (!have_ld) return;
    int have_anchor = 0;
    uint32_t anchor = 0;
    for (int k = 1; k < 45; k++) {
        if (!insn_at(t, (uint32_t)(a - 4u * k), &y)) break;
        if (y.kind == K_CALL) {
            if (y.target == (uint32_t)(y.pc + 8)) { anchor = y.pc; have_anchor = 1; }
            break;
        }
    }
    if (!have_anchor) return;
    /* The displacement after the anchor names the table.  In practice these tables are
       immediately after the jump's delay slot; use the computed displacement when it agrees
       with the text, with the inline position as fallback. */
    uint64_t table = (uint64_t)a + 8;
    insn_t d;
    if (insn_at(t, (uint64_t)anchor + 4, &d) && d.kind == K_SETHI) {
        for (int k = 2; k < 7; k++) {
            if (!insn_at(t, (uint64_t)anchor + 4u * k, &y)) break;
            if (y.kind == K_ALU && is_or_add(&y) && y.i && y.rd == d.rd && y.rs1 == d.rd) {
                int64_t disp = alu_is(&y, OP_ADD) ? ((d.imm + y.imm) & M32) : (d.imm | (y.imm & 0x3ff));
                uint32_t cand = (uint32_t)((anchor + disp) & M32);
                if (img_in_text(t->img, cand)) table = cand;
                break;
            }
        }
    }
    uint64_t pos0, step;
    long count;
    if (ld.i && ld.imm == 4) {
        /* Perfect-hash table: fixed-size slots of (key, offset).  Collision-table versions
           mask byte offsets by 0x78/0xf8/...; single-probe versions mask slot numbers by
           0xf/0x1f/... before shifting them by three. */
        int have_mask = 0;
        int64_t mask = 0;
        for (int k = 1; k < 45; k++) {
            if (!insn_at(t, (uint32_t)(ld.pc - 4u * k), &y)) break;
            if (alu_is(&y, OP_AND) && y.i && 0 < y.imm && y.imm < 4096) { mask = y.imm; have_mask = 1; break; }
        }
        count = 16;
        if (have_mask) {
            int64_t m1 = mask + 1, m8 = mask + 8;
            if (m1 > 0 && !(m1 & (m1 - 1))) count = (long)m1;
            else if (m8 > 0 && !(m8 & (m8 - 1))) count = (long)(m8 / 8);
        }
        pos0 = table + 4;
        step = 8;
    } else if (!ld.i && (ld.rs1 == 15 || ld.rs2 == 15)) {
        /* Dense switch table: the range check immediately before the PIC anchor gives the
           number of entries (`cmp index,n` accepts 0..n). */
        count = -1;
        for (int64_t b = (int64_t)anchor - 4; b > (int64_t)anchor - 140; b -= 4) {
            if (b < 0 || !insn_at(t, (uint64_t)b, &y)) continue;
            if (alu_is(&y, OP_SUBCC) && y.rd == 0 && y.i && 0 < y.imm && y.imm < 4096) {
                insn_t z;
                if (insn_at(t, (uint64_t)b + 4, &z) && z.kind == K_BICC && (z.cond == 4 || z.cond == 12)) {
                    count = (long)y.imm + 1;
                    break;
                }
            }
        }
        if (count < 0) return;
        pos0 = table;
        step = 4;
    } else
        return;
    hmap seen = {0};
    size_t before = out->n;
    for (long n = 0; n < count; n++) {
        uint32_t w;
        if (!img_word(t->img, pos0 + step * (uint64_t)n, &w)) continue;
        int64_t off = w < 0x80000000u ? (int64_t)w : (int64_t)w - 0x100000000ll;
        uint32_t tg = (uint32_t)(((int64_t)anchor + off) & M32);
        if (hm_has(&seen, tg) || (tg & 3) || !img_in_text(t->img, tg)) continue;
        insn_t xx;
        if (insn_at(t, tg, &xx) && xx.valid && xx.kind != K_UNIMP) { hs_add(&seen, tg); uv_push(out, tg); }
    }
    hm_free(&seen);
    if (out->n > before) t->w_pcrel++;
}

/* computed jump into equally sized code blocks (Sun cc, libm):
     sethi/or B,rB ; and rN,mask,rI ; sll rI,s,rI ; jmp rB + rI */
static void block_table_targets(T *t, uint32_t a, const insn_t *x, u32vec *out)
{
    int pairs[2][2] = {{x->rs1, x->rs2}, {x->rs2, x->rs1}};
    for (int p = 0; p < 2; p++) {
        int base = pairs[p][0], idx = pairs[p][1];
        uint32_t B;
        if (!const_of(t, a, base, &B) || !img_in_text(t->img, B)) continue;
        int have_shift = 0, have_mask = 0, shift = 0;
        int64_t mask = 0;
        int reg = idx;
        insn_t y;
        for (int k = 1; k < 12; k++) {
            if (!insn_at(t, (uint32_t)(a - 4u * k), &y)) break;
            if (y.kind == K_ALU && y.rd == reg && y.i) {
                if (y.op == OP_SLL && !have_shift) { shift = (int)(y.imm & 31); have_shift = 1; reg = y.rs1; continue; }
                if (y.op == OP_AND && have_shift) { mask = y.imm; have_mask = 1; break; }
            }
            if (y.rd == reg && writes_kind(&y)) break;
        }
        if (!have_shift || shift < 2) continue;
        long n = (have_mask && 0 <= mask && mask < 256) ? (long)mask + 1 : 16;
        size_t before = out->n;
        for (long i = 0; i < n; i++) {
            uint64_t tg = (uint64_t)B + ((uint64_t)i << shift);
            if (!img_in_text(t->img, tg)) break;
            insn_t xx;
            if (!insn_at(t, tg, &xx) || !xx.valid) break;
            uv_push(out, (uint32_t)tg);
        }
        if (out->n > before) { t->w_block++; return; }
    }
}

/* switch dispatch through a table of offsets relative to its base:
     sethi %hi(T),rB ; add rB,%lo(T),rB ; cmp rI,N ; bgu dflt ; sll rI,2,rI
     ld [rI + rB], rO ; jmp rO + rB */
static void reltable_targets(T *t, uint32_t a, const insn_t *x, u32vec *out)
{
    int pairs[2][2] = {{x->rs1, x->rs2}, {x->rs2, x->rs1}};
    for (int p = 0; p < 2; p++) {
        int base = pairs[p][0], off = pairs[p][1];
        int have_ld = 0;
        uint32_t ld_at = 0;
        insn_t y;
        for (int k = 1; k < 12; k++) {
            if (!insn_at(t, (uint32_t)(a - 4u * k), &y)) break;
            if (is_ld(&y) && y.rd == off && !y.i && (y.rs1 == base || y.rs2 == base)) { ld_at = a - 4u * k; have_ld = 1; break; }
            if (y.rd == off && writes_kind(&y)) break;
        }
        if (!have_ld) continue;
        uint32_t Tb;
        if (!const_of(t, ld_at, base, &Tb)) continue;
        int have_n = 0;
        int64_t n = 0;
        for (int k = 1; k < 16; k++) {
            if (!insn_at(t, (uint32_t)(ld_at - 4u * k), &y)) break;
            if (alu_is(&y, OP_SUBCC) && y.rd == 0 && y.i) {
                insn_t nb;
                if (insn_at(t, (uint32_t)(ld_at - 4u * k + 4), &nb) && nb.kind == K_BICC && (nb.cond == 4 || nb.cond == 12)) {
                    n = y.imm + 1;
                    have_n = 1;
                }
                break;
            }
        }
        long cnt = (have_n && n && 0 < n && n <= 4096) ? (long)n : 512;
        size_t before = out->n;
        for (long i = 0; i < cnt; i++) {
            uint32_t b;
            if (!img_read4(t->img, (uint64_t)Tb + 4 * (uint64_t)i, &b)) break;
            uint32_t tg = (uint32_t)(((int64_t)Tb + (int32_t)b) & M32);
            if ((tg & 3) || !img_in_text(t->img, tg)) {
                if (!have_n) break;
                continue;
            }
            uv_push(out, tg);
        }
        if (out->n > before) { t->w_rel++; return; }
    }
}

static void mark_cont(T *t, long ri, uint32_t r, uint32_t end, uint64_t c, u32vec *work)
{
    if (r <= c && c < end) {
        label_add(t, ri, r, end, c);
        entry_put(t, ri, (uint32_t)c);
        if (work) uv_push(work, (uint32_t)c);
    } else
        add_entry(t, c);
}

static void track_const_from(T *t, uint32_t a, const insn_t *x)
{
    int64_t hi = x->imm;
    for (int k = 1; k < 6; k++) {
        insn_t y;
        if (!insn_at(t, (uint32_t)(a + 4u * k), &y)) return;
        if (y.kind == K_ALU && is_or_add(&y) && y.i && y.rs1 == x->rd) {
            int64_t v = alu_is(&y, OP_ADD) ? ((hi + (y.imm & M32)) & M32) : (hi | (y.imm & 0x3ff));
            if (!(v & 3) && img_in_text(t->img, (uint64_t)v)) {
                insn_t xx;
                if (insn_at(t, (uint64_t)v, &xx) && xx.valid) add_entry(t, (uint64_t)v);
            }
            return;
        }
        if (y.kind == K_JMPL && y.rs1 == x->rd && y.i) {
            uint32_t v = (uint32_t)((hi + y.imm) & M32);
            if (!(v & 3) && img_in_text(t->img, v) && !is_import(t, v)) add_entry(t, v);
            return;
        }
        if (y.rd == x->rd && writes_kind(&y)) return;
    }
}

/* sethi %hi(X),rd ; ... or/add rd,%lo(X),rd2  => X may be a code address.  The sethi may
   sit in a branch's delay slot (often annulled: "be,a L ; sethi %hi(F),%o2" with
   "or %o2,%lo(F),%o2" at L): the target path is scanned too. */
static void track_const(T *t, uint32_t a, const insn_t *x)
{
    if (img_reloc(t->img, a)) return;
    insn_t p;
    if (insn_at(t, (uint32_t)(a - 4), &p) && (p.kind == K_BICC || p.kind == K_FBFCC))
        track_const_from(t, p.target - 4, x);
    track_const_from(t, a, x);
}

static void table_targets_into(T *t, long ri, uint32_t r, uint32_t end, u32vec *tg, u32vec *work)
{
    for (size_t i = 0; i < tg->n; i++) {
        uint32_t x = tg->a[i];
        if (r <= x && x < end) {
            label_add(t, ri, r, end, x);
            entry_put(t, ri, x);
            if (role(t, ri, x) != 's') uv_push(work, x);
        } else
            add_entry(t, x);
    }
    tg->n = 0;
}

static void analyze_region(T *t, long ri)
{
    uint32_t r = t->starts[ri], end = region_end(t, ri);
    u32vec work = {0}, tg = {0};
    region_t *R = &t->reg[ri];
    for (size_t i = 0; i < R->entries.n; i++)
        if (role(t, ri, R->entries.a[i]) != 's') uv_push(&work, R->entries.a[i]);
    for (size_t i = 0; i < work.n; i++) label_add(t, ri, r, end, work.a[i]);
    while (work.n) {
        uint64_t a = work.a[--work.n];
        for (;;) {
            if (a < r || a >= end) {
                /* flowed out of the region: an entry of the following one */
                add_entry(t, a);
                break;
            }
            if (role(t, ri, (uint32_t)a) == 's') break;
            set_role(t, ri, (uint32_t)a, 's');
            insn_t x;
            if (!insn_at(t, a, &x) || !x.valid || x.kind == K_UNIMP) break;
            if (x.kind == K_SETHI && x.rd) track_const(t, (uint32_t)a, &x);
            if (!x.cti) {
                if (x.kind == K_TICC)   /* resume point after traps (signal delivery / setcontext) */
                    mark_cont(t, ri, r, end, a + 4, NULL);
                a += 4;
                continue;
            }
            /* CTI with delay slot */
            insn_t d;
            int have_d = insn_at(t, a + 4, &d);
            if (have_d && !role(t, ri, (uint32_t)(a + 4))) {
                set_role(t, ri, (uint32_t)(a + 4), 'd');
                if (d.valid && d.kind == K_SETHI && d.rd) track_const(t, (uint32_t)(a + 4), &d);   /* a function address built in a delay slot */
            }
            if (have_d && d.cti) t->w_dcti++;
            if (x.kind == K_CALL) {
                uint32_t tgt = x.target;
                int have = 1;
                const reloc_t *rl = img_reloc(t->img, (uint32_t)a);
                if (rl) { have = rl->has_t; tgt = rl->t; }
                if (have && !is_import(t, tgt)) {
                    add_entry(t, tgt);
                    hs_add(&t->call_targets, tgt);
                }
                insn_t nx;
                int have_nx = insn_at(t, a + 8, &nx);
                mark_cont(t, ri, r, end, a + 8, &work);
                if (have_nx && nx.kind == K_UNIMP) mark_cont(t, ri, r, end, a + 12, &work);
                break;
            }
            if (x.kind == K_JMPL) {
                if (x.rd == 0 && !x.i && !is_ret(&x)) {
                    pcrel_table_targets(t, (uint32_t)a, &x, &tg);
                    table_targets_into(t, ri, r, end, &tg, &work);
                    block_table_targets(t, (uint32_t)a, &x, &tg);
                    table_targets_into(t, ri, r, end, &tg, &work);
                    reltable_targets(t, (uint32_t)a, &x, &tg);
                    table_targets_into(t, ri, r, end, &tg, &work);
                }
                if (x.rd != 0) {
                    mark_cont(t, ri, r, end, a + 8, &work);
                    insn_t nx;
                    if (insn_at(t, a + 8, &nx) && nx.kind == K_UNIMP) mark_cont(t, ri, r, end, a + 12, &work);
                }
                break;
            }
            /* bicc / fbfcc */
            uint32_t tgt = x.target;
            const reloc_t *rl = img_reloc(t->img, (uint32_t)a);
            if (rl) {
                t->w_reloc_branch++;
                if (rl->has_t) add_entry(t, rl->t);
                if (x.cond == 8) break;
                label_add(t, ri, r, end, a + 8);
                a += 8;
                continue;
            }
            int always = x.cond == 8, never = x.cond == 0;
            if (!never) {
                if (r <= tgt && tgt < end) {
                    label_add(t, ri, r, end, tgt);
                    if (tgt <= a) {
                        hs_add(&t->safepoints, tgt);
                        entry_put(t, ri, tgt);
                    }
                    if (role(t, ri, tgt) != 's') uv_push(&work, tgt);
                } else
                    add_entry(t, tgt);
            }
            if (always) break;
            label_add(t, ri, r, end, a + 8);
            a += 8;
        }
    }
    free(work.a);
    free(tg.a);
}

static void analyze(T *t)
{
    for (size_t i = 0; i < t->func_syms.cap; i++)
        if (t->func_syms.k[i] != HEMPTY) add_entry(t, t->func_syms.k[i]);
    scan_data_pointers(t);
    for (size_t i = 0; i < t->data_ptrs.cap; i++) {
        if (t->data_ptrs.k[i] == HEMPTY) continue;
        uint32_t a = (uint32_t)t->data_ptrs.k[i];
        insn_t x;
        /* only accept if it starts with a decodable instruction */
        if (insn_at(t, a, &x) && x.valid && x.kind != K_UNIMP) add_entry(t, a);
    }
    int rounds = 0;
    while (t->dirty.n) {
        rounds++;
        u32vec todo = {0};
        for (size_t i = 0; i < t->dirty.cap; i++) if (t->dirty.k[i] != HEMPTY) uv_push(&todo, (uint32_t)t->dirty.k[i]);
        qsort(todo.a, todo.n, sizeof *todo.a, cmp_u32);
        hm_free(&t->dirty);
        for (size_t i = 0; i < todo.n; i++) analyze_region(t, region_idx(t, todo.a[i]));
        free(todo.a);
    }
    size_t nreg = 0;
    for (size_t i = 0; i < t->nstarts; i++) nreg += t->reg[i].entries.n != 0;
    if (t->log) fprintf(t->log, "  analysis converged after %d rounds; %zu regions with entries, %zu entries\n", rounds, nreg, t->entries.n);
}

/* ---- code generation */
static const char *RN[32];
static void regnames_init(void)
{
    static char b[32][12];
    for (int n = 0; n < 32; n++) {
        if (n == 0) snprintf(b[n], sizeof b[n], "0u");
        else if (n < 8) snprintf(b[n], sizeof b[n], "C->g[%d]", n);
        else snprintf(b[n], sizeof b[n], "w[%d]", n - 8);
        RN[n] = b[n];
    }
}
#define HX(v) ((unsigned)((uint64_t)(v) & M32))

/* set_r(n, e) */
static void set_r(sbuf *o, int n, const char *e)
{
    if (n == 0) sb_printf(o, "(void)(%s);", e);
    else sb_printf(o, "%s = %s;", RN[n], e);
}

typedef struct { int op; } ccst;    /* statically known cc setter: 0 none, 'A' ADD, 'S' SUB, 'L' LOGIC */

/* simm13 field, read from the patched instruction when the loader relocates it */
static int rimm(T *t, const insn_t *x, char *buf, size_t n)
{
    const reloc_t *r = img_reloc(t->img, x->pc);
    if (r && (r->type == 11 || r->type == 12)) { snprintf(buf, n, "RIMM13(P(0x%xu))", x->pc); return 1; }
    return 0;
}
static void op2(T *t, const insn_t *x, char *buf, size_t n)
{
    if (x->i) { if (!rimm(t, x, buf, n)) snprintf(buf, n, "0x%xu", HX(x->imm)); }
    else snprintf(buf, n, "%s", RN[x->rs2]);
}
static void ea(T *t, const insn_t *x, char *buf, size_t n)
{
    char ri[64];
    if (x->i && rimm(t, x, ri, sizeof ri)) {
        if (x->rs1 == 0) snprintf(buf, n, "%s", ri);
        else snprintf(buf, n, "(%s + %s)", RN[x->rs1], ri);
        return;
    }
    if (x->i) {
        if (x->rs1 == 0) snprintf(buf, n, "0x%xu", HX(x->imm));
        else if (x->imm) snprintf(buf, n, "(%s + 0x%xu)", RN[x->rs1], HX(x->imm));
        else snprintf(buf, n, "%s", RN[x->rs1]);
        return;
    }
    if (x->rs2 == 0) snprintf(buf, n, "%s", RN[x->rs1]);
    else snprintf(buf, n, "(%s + %s)", RN[x->rs1], RN[x->rs2]);
}

static void gen_fp(sbuf *o, const insn_t *x)
{
    const char *n = x->name;
    int rd = x->rd, a = x->rs1, b = x->rs2, E = rd & ~1, Eq = rd & ~3;
#define S_(r) "FGS(C,%d)"
    if (!strcmp(n, "fmovs")) { sb_printf(o, "C->f[%d] = C->f[%d];", rd, b); return; }
    if (!strcmp(n, "fnegs")) { sb_printf(o, "C->f[%d] = C->f[%d] ^ 0x80000000u;", rd, b); return; }
    if (!strcmp(n, "fabss")) { sb_printf(o, "C->f[%d] = C->f[%d] & 0x7fffffffu;", rd, b); return; }
    if (!strcmp(n, "fmovd")) { sb_printf(o, "C->f[%d] = C->f[%d]; C->f[%d] = C->f[%d];", E, b & ~1, E + 1, (b & ~1) + 1); return; }
    if (!strcmp(n, "fnegd")) { sb_printf(o, "C->f[%d] = C->f[%d] ^ 0x80000000u; C->f[%d] = C->f[%d];", E, b & ~1, E + 1, (b & ~1) + 1); return; }
    if (!strcmp(n, "fabsd")) { sb_printf(o, "C->f[%d] = C->f[%d] & 0x7fffffffu; C->f[%d] = C->f[%d];", E, b & ~1, E + 1, (b & ~1) + 1); return; }
    static const struct { const char *k, *sym; } ops[] = {{"add", "+"}, {"sub", "-"}, {"mul", "*"}, {"div", "/"}};
    for (int i = 0; i < 4; i++) {
        size_t kl = strlen(ops[i].k);
        if (n[0] == 'f' && !strncmp(n + 1, ops[i].k, kl) && n[1 + kl] && !n[2 + kl]) {
            char s = n[1 + kl];
            if (s == 's') { sb_printf(o, "FSS(C,%d, FGS(C,%d) %s FGS(C,%d));", rd, a, ops[i].sym, b); return; }
            if (s == 'd') { sb_printf(o, "FSD(C,%d, FGD(C,%d) %s FGD(C,%d));", E, a & ~1, ops[i].sym, b & ~1); return; }
            if (s == 'q') {
                static const char *qop[] = {"QADD", "QSUB", "QMUL", "QDIV"};
                sb_printf(o, "FSQ(C,%d, %s(FGQ(C,%d), FGQ(C,%d)));", Eq, qop[i], a & ~3, b & ~3);
                return;
            }
        }
    }
    int Sa = a, Da = a & ~1, Qa = a & ~3, Sb = b, Db = b & ~1, Qb = b & ~3;
    if (!strcmp(n, "fsqrts")) sb_printf(o, "FSS(C,%d, sqrtf(FGS(C,%d)));", rd, Sb);
    else if (!strcmp(n, "fsqrtd")) sb_printf(o, "FSD(C,%d, sqrt(FGD(C,%d)));", E, Db);
    else if (!strcmp(n, "fsqrtq")) sb_printf(o, "FSQ(C,%d, sqrtq_(FGQ(C,%d)));", Eq, Qb);
    else if (!strcmp(n, "fsmuld")) sb_printf(o, "FSD(C,%d, (double)FGS(C,%d) * (double)FGS(C,%d));", E, Sa, Sb);
    else if (!strcmp(n, "fdmulq")) sb_printf(o, "FSQ(C,%d, QMUL(QFROMD(FGD(C,%d)), QFROMD(FGD(C,%d))));", Eq, Da, Db);
    else if (!strcmp(n, "fitos")) sb_printf(o, "FSS(C,%d, (float)(int32_t)C->f[%d]);", rd, b);
    else if (!strcmp(n, "fitod")) sb_printf(o, "FSD(C,%d, (double)(int32_t)C->f[%d]);", E, b);
    else if (!strcmp(n, "fitoq")) sb_printf(o, "FSQ(C,%d, QFROMI((int32_t)C->f[%d]));", Eq, b);
    else if (!strcmp(n, "fdtos")) sb_printf(o, "FSS(C,%d, (float)FGD(C,%d));", rd, Db);
    else if (!strcmp(n, "fstod")) sb_printf(o, "FSD(C,%d, (double)FGS(C,%d));", E, Sb);
    else if (!strcmp(n, "fqtos")) sb_printf(o, "FSS(C,%d, QTOS(FGQ(C,%d)));", rd, Qb);
    else if (!strcmp(n, "fqtod")) sb_printf(o, "FSD(C,%d, QTOD(FGQ(C,%d)));", E, Qb);
    else if (!strcmp(n, "fstoq")) sb_printf(o, "FSQ(C,%d, QFROMS(FGS(C,%d)));", Eq, Sb);
    else if (!strcmp(n, "fdtoq")) sb_printf(o, "FSQ(C,%d, QFROMD(FGD(C,%d)));", Eq, Db);
    else if (!strcmp(n, "fstoi")) sb_printf(o, "C->f[%d] = f2i_((double)FGS(C,%d));", rd, Sb);
    else if (!strcmp(n, "fdtoi")) sb_printf(o, "C->f[%d] = f2i_(FGD(C,%d));", rd, Db);
    else if (!strcmp(n, "fqtoi")) sb_printf(o, "C->f[%d] = QTOI(FGQ(C,%d));", rd, Qb);
    else if (!strcmp(n, "fcmps")) sb_printf(o, "rt_fcmp(C, (double)FGS(C,%d), (double)FGS(C,%d), 0);", Sa, Sb);
    else if (!strcmp(n, "fcmpd")) sb_printf(o, "rt_fcmp(C, FGD(C,%d), FGD(C,%d), 0);", Da, Db);
    else if (!strcmp(n, "fcmpq")) sb_printf(o, "rt_qcmp(C, FGQ(C,%d), FGQ(C,%d), 0);", Qa, Qb);
    else if (!strcmp(n, "fcmpes")) sb_printf(o, "rt_fcmp(C, (double)FGS(C,%d), (double)FGS(C,%d), 1);", Sa, Sb);
    else if (!strcmp(n, "fcmped")) sb_printf(o, "rt_fcmp(C, FGD(C,%d), FGD(C,%d), 1);", Da, Db);
    else if (!strcmp(n, "fcmpeq")) sb_printf(o, "rt_qcmp(C, FGQ(C,%d), FGQ(C,%d), 1);", Qa, Qb);
#undef S_
}

/* emit a non-CTI instruction (gen_simple); cc tracks the statically known cc setter */
static void gen_simple(T *t, const insn_t *x, sbuf *o, ccst *cc)
{
    const char *n = x->name;
    const char *a = RN[x->rs1];
    char b[64], e[160], s[200];
    int rd = x->rd;
    if (x->kind == K_NOP) return;
    if (x->kind == K_SETHI) {
        if (strcmp(n, "nop")) {
            if (img_reloc(t->img, x->pc)) { snprintf(e, sizeof e, "(LD32(P(0x%xu)) << 10)", x->pc); set_r(o, rd, e); }
            else { snprintf(e, sizeof e, "0x%xu", HX(x->imm)); set_r(o, rd, e); }
        }
        return;
    }
    if (x->kind == K_ALU) {
        op2(t, x, b, sizeof b);
        switch (x->op) {
        case 0x00: snprintf(e, sizeof e, "%s + %s", a, b); set_r(o, rd, e); return;
        case 0x01: snprintf(e, sizeof e, "%s & %s", a, b); set_r(o, rd, e); return;
        case 0x02: snprintf(e, sizeof e, "%s | %s", a, b); set_r(o, rd, e); return;
        case 0x03: snprintf(e, sizeof e, "%s ^ %s", a, b); set_r(o, rd, e); return;
        case 0x04: snprintf(e, sizeof e, "%s - %s", a, b); set_r(o, rd, e); return;
        case 0x05: snprintf(e, sizeof e, "%s & ~%s", a, b); set_r(o, rd, e); return;
        case 0x06: snprintf(e, sizeof e, "%s | ~%s", a, b); set_r(o, rd, e); return;
        case 0x07: snprintf(e, sizeof e, "~(%s ^ %s)", a, b); set_r(o, rd, e); return;
        case 0x25: snprintf(e, sizeof e, "%s << (%s & 31)", a, b); set_r(o, rd, e); return;
        case 0x26: snprintf(e, sizeof e, "%s >> (%s & 31)", a, b); set_r(o, rd, e); return;
        case 0x27: snprintf(e, sizeof e, "(uint32_t)((int32_t)%s >> (%s & 31))", a, b); set_r(o, rd, e); return;
        case 0x10: case 0x14: {
            int add = x->op == 0x10;
            sb_printf(o, "{ uint32_t a_ = %s, b_ = %s; cc_a = a_; cc_b = b_; cc_r = a_ %s b_; C->cc_op = CC_%s; C->cc_a = a_; C->cc_b = b_; C->cc_r = cc_r; ",
                      a, b, add ? "+" : "-", add ? "ADD" : "SUB");
            set_r(o, rd, "cc_r");
            sb_puts(o, " }");
            cc->op = add ? 'A' : 'S';
            return;
        }
        case 0x11: case 0x12: case 0x13: case 0x15: case 0x16: case 0x17: {
            switch (x->op) {
            case 0x11: snprintf(e, sizeof e, "%s & %s", a, b); break;
            case 0x12: snprintf(e, sizeof e, "%s | %s", a, b); break;
            case 0x13: snprintf(e, sizeof e, "%s ^ %s", a, b); break;
            case 0x15: snprintf(e, sizeof e, "%s & ~%s", a, b); break;
            case 0x16: snprintf(e, sizeof e, "%s | ~%s", a, b); break;
            default: snprintf(e, sizeof e, "~(%s ^ %s)", a, b); break;
            }
            sb_printf(o, "{ cc_r = %s; C->cc_op = CC_LOGIC; C->cc_r = cc_r; ", e);
            set_r(o, rd, "cc_r");
            sb_puts(o, " }");
            cc->op = 'L';
            return;
        }
        case 0x08: case 0x0c: case 0x18: case 0x1c: case 0x0a: case 0x0b: case 0x1a: case 0x1b: case 0x0e: case 0x0f:
        case 0x1e: case 0x1f: case 0x24: case 0x20: case 0x21: case 0x22: case 0x23: {
            sb_printf(o, "{ uint32_t v_ = rt_%s(C, %s, %s, 0x%xu); ", n, a, b, x->pc);
            set_r(o, rd, "v_");
            sb_puts(o, " }");
            size_t l = strlen(n);
            if ((l >= 2 && !strcmp(n + l - 2, "cc")) || (l >= 2 && !strcmp(n + l - 2, "tv"))) cc->op = 0;
            return;
        }
        case 0x28:
            if (x->rs1 == 0) set_r(o, rd, "C->y");
            else sb_puts(o, "__atomic_thread_fence(__ATOMIC_SEQ_CST); /* stbar */");
            return;
        case 0x30: sb_printf(o, "C->y = %s ^ %s;", a, b); return;
        case 0x3c: case 0x3d:
            sb_printf(o, "{ uint32_t v_ = %s + %s; w = %s(C, w); ", a, b, x->op == 0x3c ? "rt_save" : "rt_restore");
            set_r(o, rd, "v_");
            sb_puts(o, " }");
            return;
        case 0x3b: sb_puts(o, "/* flush */"); return;
        }
    }
    if (x->kind == K_MEM) {
        ea(t, x, e, sizeof e);
        int E = rd & ~1;
        switch (x->op) {
        case 0x00: snprintf(s, sizeof s, "LD32(%s)", e); set_r(o, rd, s); break;
        case 0x01: snprintf(s, sizeof s, "LDU8(%s)", e); set_r(o, rd, s); break;
        case 0x09: snprintf(s, sizeof s, "LDS8(%s)", e); set_r(o, rd, s); break;
        case 0x02: snprintf(s, sizeof s, "LDU16(%s)", e); set_r(o, rd, s); break;
        case 0x0a: snprintf(s, sizeof s, "LDS16(%s)", e); set_r(o, rd, s); break;
        case 0x04: sb_printf(o, "ST32(%s, %s);", e, RN[rd]); break;
        case 0x05: sb_printf(o, "ST8(%s, %s);", e, RN[rd]); break;
        case 0x06: sb_printf(o, "ST16(%s, %s);", e, RN[rd]); break;
        case 0x03:
            sb_printf(o, "{ uint32_t a_ = %s; uint32_t h_ = LD32(a_), l_ = LD32(a_ + 4); ", e);
            set_r(o, E, "h_");
            sb_puts(o, " ");
            set_r(o, E + 1, "l_");
            sb_puts(o, " }");
            break;
        case 0x07: sb_printf(o, "{ uint32_t a_ = %s; ST32(a_, %s); ST32(a_ + 4, %s); }", e, RN[E], RN[E + 1]); break;
        case 0x0d: snprintf(s, sizeof s, "LDSTUB(%s)", e); set_r(o, rd, s); break;
        case 0x0f:
            sb_printf(o, "{ uint32_t a_ = %s; ", e);
            snprintf(s, sizeof s, "SWAP32(a_, %s)", RN[rd]);
            set_r(o, rd, s);
            sb_puts(o, " }");
            break;
        case 0x20: sb_printf(o, "C->f[%d] = LD32(%s);", rd, e); break;
        case 0x23: sb_printf(o, "{ uint32_t a_ = %s; C->f[%d] = LD32(a_); C->f[%d] = LD32(a_ + 4); }", e, E, E + 1); break;
        case 0x24: sb_printf(o, "ST32(%s, C->f[%d]);", e, rd); break;
        case 0x27: sb_printf(o, "{ uint32_t a_ = %s; ST32(a_, C->f[%d]); ST32(a_ + 4, C->f[%d]); }", e, E, E + 1); break;
        case 0x21: sb_printf(o, "rt_set_fsr(C, LD32(%s));", e); break;
        case 0x25: sb_printf(o, "ST32(%s, C->fsr);", e); break;
        }
        return;
    }
    if (x->kind == K_FPOP) gen_fp(o, x);
}

static void gen_insn_text(T *t, const insn_t *x, sbuf *o, ccst *cc)
{
    gen_simple(t, x, o, cc);
    sb_printf(o, "  /* %x %s */", x->pc, x->name);
}

static void cond_expr(const insn_t *x, const ccst *cc, char *buf, size_t n)
{
    if (x->kind == K_FBFCC) { snprintf(buf, n, "FCOND_%d(C)", x->cond); return; }
    const char *c = BICC[x->cond], *f = NULL;
#define IS(s) (!strcmp(c, s))
    if (cc->op == 'S') {
        if (IS("e")) f = "cc_r == 0"; else if (IS("ne")) f = "cc_r != 0";
        else if (IS("l")) f = "(int32_t)cc_a < (int32_t)cc_b"; else if (IS("le")) f = "(int32_t)cc_a <= (int32_t)cc_b";
        else if (IS("g")) f = "(int32_t)cc_a > (int32_t)cc_b"; else if (IS("ge")) f = "(int32_t)cc_a >= (int32_t)cc_b";
        else if (IS("cs")) f = "cc_a < cc_b"; else if (IS("cc")) f = "cc_a >= cc_b";
        else if (IS("leu")) f = "cc_a <= cc_b"; else if (IS("gu")) f = "cc_a > cc_b";
        else if (IS("neg")) f = "(int32_t)cc_r < 0"; else if (IS("pos")) f = "(int32_t)cc_r >= 0";
    } else if (cc->op == 'L') {
        if (IS("e")) f = "cc_r == 0"; else if (IS("ne")) f = "cc_r != 0";
        else if (IS("l")) f = "(int32_t)cc_r < 0"; else if (IS("ge")) f = "(int32_t)cc_r >= 0";
        else if (IS("le")) f = "(int32_t)cc_r <= 0"; else if (IS("g")) f = "(int32_t)cc_r > 0";
        else if (IS("neg")) f = "(int32_t)cc_r < 0"; else if (IS("pos")) f = "(int32_t)cc_r >= 0";
        else if (IS("cs")) f = "0"; else if (IS("cc")) f = "1"; else if (IS("vs")) f = "0"; else if (IS("vc")) f = "1";
        else if (IS("leu")) f = "cc_r == 0"; else if (IS("gu")) f = "cc_r != 0";
    } else if (cc->op == 'A') {
        if (IS("e")) f = "cc_r == 0"; else if (IS("ne")) f = "cc_r != 0";
        else if (IS("neg")) f = "(int32_t)cc_r < 0"; else if (IS("pos")) f = "(int32_t)cc_r >= 0";
        else if (IS("cs")) f = "cc_r < cc_a"; else if (IS("cc")) f = "cc_r >= cc_a";
    }
#undef IS
    if (f) snprintf(buf, n, "%s", f);
    else snprintf(buf, n, "icc_test(C, %d)", x->cond);
}

/* transfer control to guest address a */
static void gotos(T *t, long ri, uint32_t r, uint32_t end, uint64_t a, sbuf *o)
{
    if (r <= a && a < end && is_label(t, ri, (uint32_t)a)) sb_printf(o, "goto L_%x;", (unsigned)a);
    else sb_printf(o, "{ C->w = w; return TAIL(P(0x%xu)); }", HX(a));
}

static void delay_text(T *t, const insn_t *x, sbuf *o)
{
    insn_t d;
    uint32_t p4 = x->pc + 4;
    if (!insn_at(t, p4, &d)) { sb_printf(o, "C->w = w; return rt_illegal(C, P(0x%xu), 0);", p4); return; }
    if (!d.valid || d.kind == K_UNIMP) { sb_printf(o, "C->w = w; return rt_illegal(C, P(0x%xu), 0x%xu);", p4, d.word); return; }
    if (d.cti) { sb_printf(o, "C->w = w; return rt_dcti(C, P(0x%xu));", x->pc); return; }
    if (d.kind == K_TICC) {
        char tb[96];
        if (d.i) snprintf(tb, sizeof tb, "((%s + 0x%xu) & 0x7f)", RN[d.rs1], HX(d.imm));
        else snprintf(tb, sizeof tb, "((%s + %s) & 0x7f)", RN[d.rs1], RN[d.rs2]);
        sb_printf(o, "{ C->w = w; r_ = rt_trap(C, %s, P(0x%xu)); w = C->w; (void)r_; }", tb, d.pc);
        return;
    }
    ccst dummy = {0};
    gen_insn_text(t, &d, o, &dummy);
}

/* code after the call's delay slot: invoke the callee, check the continuation */
static void call_tail(T *t, long ri, uint32_t r, uint32_t end, const insn_t *x, const char *target_expr, const char *direct, sbuf *o)
{
    uint32_t pc = x->pc, c8 = pc + 8;
    if (direct) sb_printf(o, "C->w = w; r_ = %s; w = C->w;", direct);
    else sb_printf(o, "C->w = w; r_ = rt_call(C, %s); w = C->w;", target_expr);
    sb_printf(o, " if (r_ == P(0x%xu)) ", c8);
    gotos(t, ri, r, end, c8, o);
    insn_t nx;
    if (insn_at(t, c8, &nx) && nx.kind == K_UNIMP) {
        sb_printf(o, " if (r_ == P(0x%xu)) ", pc + 12);
        gotos(t, ri, r, end, (uint64_t)pc + 12, o);
    }
    sb_puts(o, " return r_;");
}

static void gen_cti(T *t, long ri, uint32_t r, uint32_t end, const insn_t *x, ccst *cc, sbuf *o)
{
    uint32_t pc = x->pc;
    sbuf D = {0}, k = {0};
    char c[64], te[160], dir[400];
    delay_text(t, x, &D);
    img_t *g = t->img;
    const reloc_t *rl = img_reloc(g, pc);
    if (x->kind == K_CALL && rl) {
        snprintf(te, sizeof te, "(P(0x%xu) + (LD32(P(0x%xu)) << 2))", pc, pc);
        call_tail(t, ri, r, end, x, te, NULL, &k);
        sb_printf(o, "{ w[7] = P(0x%xu); %s %s }  /* %x call ", pc, D.p, k.p, pc);
        sb_raw(o, rl->name);
        sb_puts(o, " */");
        goto done;
    }
    if (x->kind == K_CALL) {
        uint32_t tg = x->target;
        if (is_import(t, tg)) {
            const char *name = NULL;
            char pltname[32];
            for (size_t i = 0; i < g->nimps; i++) if (g->imps[i].addr == tg) { name = g->imps[i].name; break; }
            if (!name) { snprintf(pltname, sizeof pltname, "plt_%x", tg); name = pltname; }
            sbuf js = {0};
            sb_json(&js, name);
            snprintf(dir, sizeof dir, "CALL_IMPORT(C, %s)", js.p);
            sb_free(&js);
            call_tail(t, ri, r, end, x, NULL, dir, &k);
            sb_printf(o, "{ w[7] = P(0x%xu); %s %s }  /* call ", pc, D.p, k.p);
            sb_raw(o, name);
            sb_puts(o, " */");
            goto done;
        }
        const char *direct = NULL;
        if (img_in_text(g, tg) && region_idx(t, tg) >= 0 && is_entry(t, tg)) {
            snprintf(dir, sizeof dir, "CALL_DIRECT(C, F_%x, P(0x%xu))", t->starts[region_idx(t, tg)], tg);
            direct = dir;
        }
        snprintf(te, sizeof te, "P(0x%xu)", tg);
        call_tail(t, ri, r, end, x, te, direct, &k);
        sb_printf(o, "{ w[7] = P(0x%xu); %s %s }  /* %x call ", pc, D.p, k.p, pc);
        const names_t *nm = names_of(g, tg);
        if (nm && nm->cnt && nm->n[0][0]) sb_raw(o, nm->n[0]);
        else sb_printf(o, "0x%x", tg);
        sb_puts(o, " */");
        goto done;
    }
    if (x->kind == K_JMPL) {
        char b[64];
        op2(t, x, b, sizeof b);
        sbuf pre = {0};
        sb_printf(&pre, "uint32_t t_ = (%s + %s); ", RN[x->rs1], b);
        if (x->rd != 0) {
            snprintf(c, sizeof c, "P(0x%xu)", pc);
            set_r(&pre, x->rd, c);
            sb_puts(&pre, " ");
        }
        if (x->rd == 15) {
            call_tail(t, ri, r, end, x, "t_", NULL, &k);
            sb_printf(o, "{ %s%s %s }  /* %x call indirect */", pre.p, D.p, k.p, pc);
        } else if (x->rd == 0 && is_ret(x))
            sb_printf(o, "{ %s%s C->w = w; return t_; }  /* %x %s */", pre.p, D.p, pc, x->rs1 == 31 ? "ret" : "retl");
        else if (x->rd == 0)
            sb_printf(o, "{ %s%s ep = t_; goto dispatch; }  /* %x jmp */", pre.p, D.p, pc);
        else
            sb_printf(o, "{ %s%s C->w = w; return t_; }  /* %x jmpl link r%d */", pre.p, D.p, pc, x->rd);
        sb_free(&pre);
        goto done;
    }
    /* branches */
    if (rl) {
        snprintf(te, sizeof te, "(P(0x%xu) + ((uint32_t)((int32_t)(LD32(P(0x%xu)) << 10) >> 10) << 2))", pc, pc);
        const char *jmp = "{ C->w = w; return TAIL(t_); }";
        if (x->cond == 8) {
            sb_printf(o, "{ uint32_t t_ = %s; %s %s }  /* %x reloc ba */", te, x->annul ? "" : D.p, jmp, pc);
            goto done;
        }
        cond_expr(x, cc, c, sizeof c);
        if (x->annul) sb_printf(o, "if (%s) { uint32_t t_ = %s; %s %s }  /* %x reloc branch */", c, te, D.p, jmp, pc);
        else sb_printf(o, "{ int c_ = %s; uint32_t t_ = %s; %s if (c_) %s }  /* %x reloc branch */", c, te, D.p, jmp, pc);
        goto done;
    }
    uint32_t Tg = x->target;
    if (x->cond == 8) {     /* ba */
        if (x->annul) { gotos(t, ri, r, end, Tg, o); sb_printf(o, "  /* %x ba,a */", pc); }
        else { sb_printf(o, "{ %s ", D.p); gotos(t, ri, r, end, Tg, o); sb_printf(o, " }  /* %x ba */", pc); }
        goto done;
    }
    if (x->cond == 0) {     /* bn */
        if (x->annul) sb_printf(o, "/* %x bn,a */", pc);
        else sb_printf(o, "{ %s }  /* %x bn */", D.p, pc);
        goto done;
    }
    cond_expr(x, cc, c, sizeof c);
    if (x->annul) { sb_printf(o, "if (%s) { %s ", c, D.p); gotos(t, ri, r, end, Tg, o); sb_printf(o, " }  /* %x %s,a */", pc, x->name); }
    else { sb_printf(o, "{ int c_ = %s; %s if (c_) ", c, D.p); gotos(t, ri, r, end, Tg, o); sb_printf(o, " }  /* %x %s */", pc, x->name); }
done:
    sb_free(&D);
    sb_free(&k);
}

/* one region: its lines, each followed by "\n" (the last line is an empty one) */
static long emit_region(T *t, long ri, sbuf *o, u32vec *decl)
{
    region_t *R = &t->reg[ri];
    uint32_t r = t->starts[ri], end = region_end(t, ri);
    if (!R->entries.n) return 0;
    uv_push(decl, r);
    img_t *g = t->img;
    const names_t *nm = names_of(g, r);
    uint32_t *ov = hm_find(&t->overrides, r);
    sbuf nj = {0};
    if (nm) for (int i = 0; i < nm->cnt && i < 3; i++) { if (i) sb_puts(&nj, " "); sb_raw(&nj, nm->n[i]); }
    if (ov) {
        /* replaced by a native implementation in the runtime (a fixed library routine) */
        sb_printf(o, "/* region 0x%x %s: replaced by native %s */\n", r, nj.p ? nj.p : "", t->ovv[*ov]);
        sbuf js = {0};
        sb_json(&js, t->ovv[*ov]);
        sb_printf(o, "uint32_t F_%x(CPU *C, uint32_t ep) { (void)ep; return CALL_IMPORT(C, %s); }\n\n", r, js.p);
        sb_free(&js);
        sb_free(&nj);
        return 1;
    }
    u32vec ents = {0};
    for (size_t i = 0; i < R->entries.n; i++) uv_push(&ents, R->entries.a[i]);
    qsort(ents.a, ents.n, sizeof *ents.a, cmp_u32);
    sb_printf(o, "/* region 0x%x..0x%x %s */\n", r, end, nj.p ? nj.p : "");
    sb_free(&nj);
    sb_printf(o, "uint32_t F_%x(CPU *C, uint32_t ep) {\n", r);
    sb_puts(o, "  uint32_t *w = C->w; uint32_t cc_a = 0, cc_b = 0, cc_r = 0; uint32_t r_; (void)cc_a; (void)cc_b; (void)cc_r; (void)r_;\n");
    sb_puts(o, " dispatch:\n");
    if (g->module) {
        sb_printf(o, "  switch (ep - P(0x%xu)) {\n", r);
        for (size_t i = 0; i < ents.n; i++) sb_printf(o, "  case 0x%xu: goto L_%x;\n", ents.a[i] - r, ents.a[i]);
    } else {
        sb_puts(o, "  switch (ep - P(0u)) {\n");
        for (size_t i = 0; i < ents.n; i++) sb_printf(o, "  case 0x%xu: goto L_%x;\n", ents.a[i], ents.a[i]);
    }
    sb_printf(o, "  default: C->w = w; return rt_tail_miss(C, ep, P(0x%xu));\n", r);
    sb_puts(o, "  }\n");
    free(ents.a);
    qsort(R->sreach.a, R->sreach.n, sizeof *R->sreach.a, cmp_u32);
    int have_prev = 0;
    uint64_t prev = 0;
    ccst cc = {0};
    long n = 0;
    for (size_t idx = 0; idx < R->sreach.n; idx++) {
        uint32_t a = R->sreach.a[idx];
        if (have_prev && prev != a) {
            sb_puts(o, "  ");
            gotos(t, ri, r, end, prev, o);
            sb_puts(o, "\n");
            have_prev = 0;
        }
        if (is_label(t, ri, a) || is_entry(t, a)) {
            sb_printf(o, " L_%x:\n", a);
            sb_printf(o, "  C->pc = P(0x%xu);\n", a);
            cc.op = 0;
            if (hm_has(&t->safepoints, a) || hm_has(&t->func_syms, a) || hm_has(&t->call_targets, a))
                sb_printf(o, "  POLL(P(0x%xu));\n", a);
            uint32_t *h = hm_find(&t->hooks, a);
            if (h) {
                const char *hn = t->hookv[*h];
                sb_printf(o, "  { extern void %s(CPU *, uint32_t); C->w = w; %s(C, P(0x%xu)); w = C->w; }\n", hn, hn, a);
            }
        }
        insn_t x;
        int have = insn_at(t, a, &x);
        n++;
        if (!have || !x.valid || x.kind == K_UNIMP) {
            sb_printf(o, "  C->w = w; return rt_illegal(C, P(0x%xu), 0x%xu);\n", a, have ? x.word : 0);
            have_prev = 0;
            continue;
        }
        if (!x.cti) {
            if (x.kind == K_TICC) {
                char tb[96], c[64];
                if (x.i) snprintf(tb, sizeof tb, "((%s + 0x%xu) & 0x7f)", RN[x.rs1], HX(x.imm));
                else snprintf(tb, sizeof tb, "((%s + %s) & 0x7f)", RN[x.rs1], RN[x.rs2]);
                if (x.cond == 8) snprintf(c, sizeof c, "1");
                else cond_expr(&x, &cc, c, sizeof c);
                sb_printf(o, "  if (%s) { C->w = w; r_ = rt_trap(C, %s, P(0x%xu)); w = C->w; if (r_ != P(0x%xu)) return r_; }\n",
                          c, tb, a, a + 4);
                cc.op = 0;
                have_prev = 1;
                prev = (uint64_t)a + 4;
                if ((uint64_t)a + 4 >= end) { sb_puts(o, "  "); gotos(t, ri, r, end, (uint64_t)a + 4, o); sb_puts(o, "\n"); have_prev = 0; }
                continue;
            }
            sb_puts(o, "  ");
            gen_insn_text(t, &x, o, &cc);
            sb_puts(o, "\n");
            have_prev = 1;
            prev = (uint64_t)a + 4;
            if ((uint64_t)a + 4 >= end) { sb_puts(o, "  "); gotos(t, ri, r, end, (uint64_t)a + 4, o); sb_puts(o, "\n"); have_prev = 0; }
            continue;
        }
        sb_puts(o, "  ");
        gen_cti(t, ri, r, end, &x, &cc, o);
        sb_puts(o, "\n");
        cc.op = 0;
        have_prev = 0;
        if ((x.kind == K_BICC || x.kind == K_FBFCC) && x.cond != 8) {
            have_prev = 1;
            prev = (uint64_t)a + 8;
            if ((uint64_t)a + 8 >= end || !role(t, ri, a + 8)) { sb_puts(o, "  "); gotos(t, ri, r, end, (uint64_t)a + 8, o); sb_puts(o, "\n"); have_prev = 0; }
        }
    }
    if (have_prev) { sb_puts(o, "  "); gotos(t, ri, r, end, prev, o); sb_puts(o, "\n"); }
    sb_puts(o, "}\n\n");
    return n;
}

/* write path unless it already has exactly this content */
static int write_if_changed(const char *path, const char *s, size_t n, char *err, size_t errlen)
{
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        if (!fstat(fd, &st) && (size_t)st.st_size == n) {
            char *old = xmalloc(n);
            size_t got = 0;
            ssize_t k;
            while (got < n && (k = read(fd, old + got, n - got)) > 0) got += (size_t)k;
            int same = got == n && !memcmp(old, s, n);
            free(old);
            if (same) { close(fd); return 0; }
        }
        close(fd);
    }
    FILE *f = fopen(path, "w");
    if (!f || fwrite(s, 1, n, f) != n || fclose(f)) {
        snprintf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

static const char MODHDR[] =
    "/* generated: per-module address mapping for a relocatable translated by sparc2c */\n"
    "#undef P\n"
    "extern uint32_t MODSEC[256];\n"
    "#define P(x) (MODSEC[(uint32_t)(x) >> 24] + ((uint32_t)(x) & 0xffffffu))\n"
    "#define RIMM13(p) ((uint32_t)((int32_t)(LD32(p) << 19) >> 19))\n"
    "#define RT_MODINFO_MAGIC 0x47565831u\n"
    "struct rt_modinfo { uint32_t magic, version, ntab; const struct rt_entry *tab; uint32_t nsym;\n"
    "                    const struct rt_sym *syms; uint32_t *secbase; const char *name; };\n"
    "extern const struct rt_modinfo gvx_module;\n";

typedef struct { uint32_t v; const char *n; } vn_t;
static int cmp_vn(const void *a, const void *b)
{
    const vn_t *x = a, *y = b;
    if (x->v != y->v) return x->v < y->v ? -1 : 1;
    return strcmp(x->n, y->n);
}
static int cmp_imp(const void *a, const void *b)
{
    const imp_t *x = a, *y = b;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    return strcmp(x->name, y->name);
}

static int join_path(char *out, size_t n, const char *dir, const char *f)
{
    return snprintf(out, n, "%s/%s", dir, f) < (int)n ? 0 : -1;
}

static int emit(T *t, const char *outdir, int max_per_file, char *err, size_t errlen)
{
    img_t *g = t->img;
    if (mkdir(outdir, 0777) && errno != EEXIST) { snprintf(err, errlen, "%s: %s", outdir, strerror(errno)); return -1; }
    sbuf buf = {0};
    u32vec decls = {0};
    long cnt = 0, total = 0;
    int fno = 0, nfiles = 0;
    char p[PATH_MAX];
    const char *hdr = g->module ? "#include \"cpu.h\"\n#include \"decls.h\"\n#include \"modhdr.h\"\n\n" : "#include \"cpu.h\"\n#include \"decls.h\"\n\n";
    size_t nregions = 0;
    for (size_t ri = 0; ri <= t->nstarts; ri++) {
        int last = ri == t->nstarts;
        if (!last) {
            if (!t->reg[ri].entries.n) continue;
            nregions++;
            long n = emit_region(t, (long)ri, &buf, &decls);
            total += n;
            cnt += n;
        }
        if ((last || cnt >= max_per_file) && buf.n) {
            /* the lines of the file joined by "\n": no newline after the final empty line */
            sbuf f = {0};
            sb_puts(&f, hdr);
            sb_put(&f, buf.p, buf.n - 1);
            snprintf(p, sizeof p, "%s/f%04d.c", outdir, fno);
            int rc = write_if_changed(p, f.p, f.n, err, errlen);
            sb_free(&f);
            if (rc) { sb_free(&buf); return -1; }
            buf.n = 0;
            cnt = 0;
            fno++;
            nfiles++;
        }
    }
    sb_free(&buf);
    sbuf s = {0};
    for (size_t i = 0; i < decls.n; i++) sb_printf(&s, "uint32_t F_%x(CPU *C, uint32_t ep);\n", decls.a[i]);
    join_path(p, sizeof p, outdir, "decls.h");
    if (write_if_changed(p, s.p ? s.p : "", s.n, err, errlen)) return -1;
    sb_free(&s);
    free(decls.a);

    /* the entry table (sorted by address) for run-time dispatch */
    u32vec ents = {0};
    for (size_t i = 0; i < t->entries.cap; i++) if (t->entries.k[i] != HEMPTY) uv_push(&ents, (uint32_t)t->entries.k[i]);
    qsort(ents.a, ents.n, sizeof *ents.a, cmp_u32);
    vn_t *syms = xmalloc((3 * g->nnamev + 1) * sizeof *syms);
    size_t nsym = 0;
    for (size_t i = 0; i < g->names.cap; i++)
        if (g->names.k[i] != HEMPTY) {
            const names_t *nm = &g->namev[g->names.v[i]];
            for (int j = 0; j < nm->cnt && j < 3; j++) {
                int dup = 0;
                for (int k = 0; k < j; k++) if (!strcmp(nm->n[k], nm->n[j])) dup = 1;
                if (dup) continue;
                syms[nsym].v = (uint32_t)g->names.k[i];
                syms[nsym].n = nm->n[j];
                nsym++;
            }
        }
    qsort(syms, nsym, sizeof *syms, cmp_vn);
    sbuf f = {0};
    if (g->module) {
        join_path(p, sizeof p, outdir, "modhdr.h");
        if (write_if_changed(p, MODHDR, sizeof MODHDR - 1, err, errlen)) return -1;
        sb_puts(&f, "#include \"cpu.h\"\n#include \"decls.h\"\n#include \"modhdr.h\"\n");
        sb_puts(&f, "uint32_t MODSEC[256];\n");
        sb_puts(&f, "static const struct rt_entry mod_tab[] = {\n");
        for (size_t i = 0; i < ents.n; i++) sb_printf(&f, "  {0x%xu, F_%x},\n", ents.a[i], t->starts[*hm_find(&t->entries, ents.a[i])]);
        sb_puts(&f, "};\n");
        sb_puts(&f, "static const struct rt_sym mod_syms[] = {\n");
        for (size_t i = 0; i < nsym; i++) { sb_printf(&f, "  {0x%xu, ", syms[i].v); sb_json(&f, syms[i].n); sb_puts(&f, "},\n"); }
        sb_puts(&f, "  {0, 0}};\n");
        const char *base = strrchr(g->path, '/');
        base = base ? base + 1 : g->path;
        sb_printf(&f, "__attribute__((visibility(\"default\"))) const struct rt_modinfo gvx_module = {\n"
                      "  RT_MODINFO_MAGIC, 1, %zu, mod_tab, %zu, mod_syms, MODSEC, ", ents.n, nsym);
        sb_json(&f, base);
        sb_puts(&f, "};\n");
    } else {
        sb_puts(&f, "#include \"cpu.h\"\n#include \"decls.h\"\n");
        sb_printf(&f, "const uint32_t rt_ntab = %zu;\n", ents.n);
        sb_puts(&f, "const struct rt_entry rt_tab[] = {\n");
        for (size_t i = 0; i < ents.n; i++) sb_printf(&f, "  {0x%xu, F_%x},\n", ents.a[i], t->starts[*hm_find(&t->entries, ents.a[i])]);
        sb_puts(&f, "};\n");
        /* dynamic imports (PLT entry -> name) and copy-relocated data */
        imp_t *imps = xmalloc((g->nimps + 1) * sizeof *imps);
        memcpy(imps, g->imps, g->nimps * sizeof *imps);
        qsort(imps, g->nimps, sizeof *imps, cmp_imp);
        sb_printf(&f, "const uint32_t rt_nimp = %zu;\n", g->nimps);
        sb_puts(&f, "const struct { uint32_t pc; const char *name; } rt_imps[] = {\n");
        for (size_t i = 0; i < g->nimps; i++) { sb_printf(&f, "  {0x%xu, ", imps[i].addr); sb_json(&f, imps[i].name); sb_puts(&f, "},\n"); }
        sb_puts(&f, "  {0, 0}};\n");
        free(imps);
        size_t nd = 0, ncopy = 0;
        sym_t *dsyms = elf_by_name(&g->elf, ".dynsym") ? elf_symbols(&g->elf, SHT_DYNSYM, &nd) : NULL;
        struct { uint32_t a, sz; const char *n; } *copies = xmalloc(sizeof *copies * 16);
        size_t ccap = 16;
        sec_t *rb = elf_by_name(&g->elf, ".rela.bss");
        rela_t rr;
        if (rb)
            for (size_t k = 0; elf_relocs(rb, k, &rr); k++)
                if (rr.type == 19 && rr.sym < nd) {
                    if (ncopy == ccap) { ccap *= 2; copies = xrealloc(copies, sizeof *copies * ccap); }
                    copies[ncopy].a = rr.off; copies[ncopy].sz = dsyms[rr.sym].size; copies[ncopy].n = dsyms[rr.sym].name; ncopy++;
                }
        for (size_t i = 0; i < nd; i++) {
            sym_t *y = &dsyms[i];
            if (strcmp(y->name, "errno") || y->shndx == 0) continue;
            int have = 0;
            for (size_t c = 0; c < ncopy; c++) if (!strcmp(copies[c].n, "errno")) have = 1;
            if (have) continue;
            if (ncopy == ccap) { ccap *= 2; copies = xrealloc(copies, sizeof *copies * ccap); }
            copies[ncopy].a = y->value; copies[ncopy].sz = y->size; copies[ncopy].n = y->name; ncopy++;
        }
        sb_printf(&f, "const uint32_t rt_ncopy = %zu;\n", ncopy);
        sb_puts(&f, "const struct { uint32_t addr, size; const char *name; } rt_copies[] = {\n");
        for (size_t i = 0; i < ncopy; i++) { sb_printf(&f, "  {0x%xu, %uu, ", copies[i].a, copies[i].sz); sb_json(&f, copies[i].n); sb_puts(&f, "},\n"); }
        sb_puts(&f, "  {0, 0, 0}};\n");
        free(copies);
        /* symbol names for diagnostics */
        sb_printf(&f, "const uint32_t rt_nsym = %zu;\n", nsym);
        sb_puts(&f, "const struct rt_sym rt_syms[] = {\n");
        for (size_t i = 0; i < nsym; i++) { sb_printf(&f, "  {0x%xu, ", syms[i].v); sb_json(&f, syms[i].n); sb_puts(&f, "},\n"); }
        sb_puts(&f, "};\n");
    }
    join_path(p, sizeof p, outdir, "table.c");
    int rc = write_if_changed(p, f.p, f.n, err, errlen);
    sb_free(&f);
    free(syms);
    free(ents.a);
    if (rc) return -1;
    if (t->log) {
        fprintf(t->log, "  emitted %ld instructions in %zu regions across %d C files\n", total, nregions, nfiles);
        if (t->w_dcti || t->w_reloc_branch || t->w_pcrel || t->w_block || t->w_rel)
            fprintf(t->log, "  warnings: dcti-couple %lu, reloc-branch %lu, pcrel-table %lu, blocktable %lu, reltable %lu\n",
                    t->w_dcti, t->w_reloc_branch, t->w_pcrel, t->w_block, t->w_rel);
    }
    return 0;
}

/* ------------------------------------------------------------------ hooks, overrides, meta */

/* Guest library routines replaced by native implementations (bug fixes), applied when the
   symbol is present: symbol, thunk name, a string the image must contain */
static const struct { const char *sym, *thunk, *needle; } OVERRIDES[] = {
    /* PCR shutdown retries retryable errors behind output-readiness.  A command-channel
       peer that stops draining can therefore suspend logout forever; shutdown is only a
       best-effort flush before close and must not become a rendezvous. */
    {"XR_Shutdown", "pcr_XR_Shutdown", "Portable Common Runtime"},
};

static void set_hook(T *t, uint32_t a, const char *fn)
{
    int isnew;
    uint32_t *v = hm_put(&t->hooks, a, &isnew);
    if (isnew) {
        t->hookv = xrealloc(t->hookv, (t->nhookv + 1) * sizeof *t->hookv);
        *v = (uint32_t)t->nhookv++;
    }
    t->hookv[*v] = fn;
}

static const sym_t *last_sym(img_t *g, const char *name)
{
    const sym_t *r = NULL;
    for (size_t i = 0; i < g->nsyms; i++) if (!strcmp(g->syms[i].name, name)) r = &g->syms[i];
    return r;
}

/* run-time hooks: register translated ELF/a.out modules once their loader relocation succeeded */
static void auto_hooks(T *t)
{
    img_t *g = t->img;
    if (g->module) return;
    const sym_t *f = last_sym(g, "PCR_ILRdrADotOutImpl_Load"), *r = last_sym(g, "PCR_ILRdrADotOutImpl_ProcessRelocs");
    if (f && r) {
        for (uint64_t a = f->value; a < (uint64_t)f->value + f->size; a += 4) {
            insn_t x;
            if (insn_at(t, a, &x) && x.kind == K_CALL && x.target == r->value) {
                set_hook(t, (uint32_t)(a + 8), "rt_hook_aout_loaded");
                if (t->log) fprintf(t->log, "  hook rt_hook_aout_loaded at 0x%x\n", (unsigned)(a + 8));
            }
        }
        set_hook(t, f->value, "rt_hook_aout_load_entry");
        if (t->log) fprintf(t->log, "  hook rt_hook_aout_load_entry at 0x%x\n", f->value);
    }
    f = last_sym(g, "XR_IncrementalLoadELF");
    r = last_sym(g, "XR_ILElfRelocate");
    if (!f || !r) return;
    for (uint64_t a = f->value; a < (uint64_t)f->value + f->size; a += 4) {
        insn_t x;
        if (insn_at(t, a, &x) && x.kind == K_CALL && x.target == r->value) {
            set_hook(t, (uint32_t)(a + 8), "rt_hook_il_loaded");
            if (t->log) fprintf(t->log, "  hook rt_hook_il_loaded at 0x%x (after XR_ILElfRelocate)\n", (unsigned)(a + 8));
        }
    }
}

static void auto_overrides(T *t)
{
    img_t *g = t->img;
    if (g->module) return;
    for (size_t i = 0; i < g->nsyms; i++) {
        const sym_t *y = &g->syms[i];
        for (size_t k = 0; k < sizeof OVERRIDES / sizeof *OVERRIDES; k++) {
            if (strcmp(y->name, OVERRIDES[k].sym) || y->type != STT_FUNC) continue;
            if (!memmem(g->elf.d, g->elf.n, OVERRIDES[k].needle, strlen(OVERRIDES[k].needle))) continue;
            uint32_t *ri = hm_find(&t->entries, y->value);
            if (!ri || t->starts[*ri] != y->value) continue;
            int isnew;
            uint32_t *v = hm_put(&t->overrides, y->value, &isnew);
            if (isnew) {
                t->ovv = xrealloc(t->ovv, (t->novv + 1) * sizeof *t->ovv);
                *v = (uint32_t)t->novv++;
            }
            t->ovv[*v] = OVERRIDES[k].thunk;
            if (t->log) fprintf(t->log, "  override %s at 0x%x -> native %s\n", y->name, y->value, OVERRIDES[k].thunk);
        }
    }
}

/* os.path.abspath: absolute, normalized (no symbolic links resolved) */
static void abspath(const char *p, char *out, size_t n)
{
    char tmp[PATH_MAX * 2];
    if (p[0] == '/') snprintf(tmp, sizeof tmp, "%s", p);
    else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        snprintf(tmp, sizeof tmp, "%s/%s", cwd, p);
    }
    /* normpath: two leading slashes are kept, more become one */
    int lead = 1;
    if (tmp[0] == '/' && tmp[1] == '/' && tmp[2] != '/') lead = 2;
    char *comp[PATH_MAX / 2];
    int nc = 0;
    for (char *s = strtok(tmp, "/"); s; s = strtok(NULL, "/")) {
        if (!strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) { if (nc) nc--; continue; }
        comp[nc++] = s;
    }
    size_t o = 0;
    o += (size_t)snprintf(out + o, n - o, "%s", lead == 2 ? "//" : "/");
    for (int i = 0; i < nc && o < n; i++) o += (size_t)snprintf(out + o, n - o, "%s%s", i ? "/" : "", comp[i]);
}

static int write_meta(T *t, const char *elfpath, const char *outdir, char *err, size_t errlen)
{
    img_t *g = t->img;
    char ap[PATH_MAX], p[PATH_MAX];
    abspath(elfpath, ap, sizeof ap);
    sbuf s = {0};
    sb_puts(&s, "{\n \"elf\": ");
    sb_json(&s, ap);
    sb_printf(&s, ",\n \"entry\": %u,\n \"imports\": ", g->elf.e_entry);
    if (!g->nimps) sb_puts(&s, "{}");
    else {
        sb_puts(&s, "{\n");
        for (size_t i = 0; i < g->nimps; i++) {
            sb_printf(&s, "  \"%u\": ", g->imps[i].addr);
            sb_json(&s, g->imps[i].name);
            sb_puts(&s, i + 1 < g->nimps ? ",\n" : "\n");
        }
        sb_puts(&s, " }");
    }
    sb_puts(&s, ",\n \"needed\": ");
    /* DT_NEEDED entries of .dynamic (up to DT_NULL), names from .dynstr */
    sec_t *dyn = elf_by_name(&g->elf, ".dynamic");
    size_t nn = 0;
    sbuf l = {0};
    if (dyn) {
        sec_t *ds = elf_by_name(&g->elf, ".dynstr");
        for (size_t i = 0; i < dyn->size / 8 && (i + 1) * 8 <= dyn->dlen; i++) {
            int32_t tag = (int32_t)be32(dyn->data + i * 8);
            uint32_t v = be32(dyn->data + i * 8 + 4);
            if (tag == 0) break;
            if (tag != 1 || !ds) continue;
            char *nm = elf_str(ds->data, ds->dlen, v);
            sb_puts(&l, nn ? ",\n  " : "\n  ");
            sb_json(&l, nm);
            free(nm);
            nn++;
        }
    }
    if (!nn) sb_puts(&s, "[]");
    else { sb_puts(&s, "["); sb_put(&s, l.p, l.n); sb_puts(&s, "\n ]"); }
    sb_free(&l);
    sb_puts(&s, "\n}");
    join_path(p, sizeof p, outdir, "meta.json");
    FILE *f = fopen(p, "w");
    if (!f || fwrite(s.p, 1, s.n, f) != s.n || fclose(f)) {
        snprintf(err, errlen, "%s: %s", p, strerror(errno));
        sb_free(&s);
        return -1;
    }
    sb_free(&s);
    return 0;
}

/* ------------------------------------------------------------------ entry point */
static void t_free(T *t)
{
    for (size_t i = 0; i < t->nstarts; i++) { free(t->reg[i].entries.a); free(t->reg[i].sreach.a); }
    free(t->reg);
    free(t->starts);
    hm_free(&t->entries); hm_free(&t->func_syms); hm_free(&t->safepoints); hm_free(&t->call_targets);
    hm_free(&t->data_ptrs); hm_free(&t->reach); hm_free(&t->labels); hm_free(&t->dirty);
    hm_free(&t->hooks); hm_free(&t->overrides);
    free(t->hookv);
    free(t->ovv);
}

static void img_free(img_t *g)
{
    for (int i = 0; i < g->elf.nsec; i++) free(g->elf.sec[i].name);
    free(g->elf.sec);
    free(g->text);
    free(g->imps);
    for (size_t i = 0; i < g->nraw; i++) free(g->raw[i].name);
    if (g->syms != g->raw) free(g->syms);
    free(g->raw);
    hm_free(&g->names);
    free(g->namev);
    hm_free(&g->relocs);
    free(g->relv);
}

int sparc2c(const char *elf, const uint8_t *data, size_t size, const char *outdir,
            const struct s2c_opts *o, char *err, size_t errlen)
{
    decoder_init();
    regnames_init();
    uint8_t *own = NULL;
    if (!data) {
        FILE *f = fopen(elf, "rb");
        if (!f) { snprintf(err, errlen, "%s: %s", elf, strerror(errno)); return -1; }
        struct stat st;
        if (fstat(fileno(f), &st)) { fclose(f); snprintf(err, errlen, "%s: %s", elf, strerror(errno)); return -1; }
        own = xmalloc((size_t)st.st_size);
        size = fread(own, 1, (size_t)st.st_size, f);
        fclose(f);
        data = own;
    }
    img_t g;
    if (img_open(&g, elf, data, size, o->object, err, errlen)) { free(own); return -1; }
    T t;
    memset(&t, 0, sizeof t);
    t.img = &g;
    t.log = o->log;
    /* region starts: symbols in the text, the text sections, the entry point */
    u32vec st = {0};
    for (size_t i = 0; i < g.nsyms; i++) {
        sym_t *y = &g.syms[i];
        if (y->shndx == 0 || y->shndx == 0xfff1 || y->shndx == 0xfff2 || (y->value & 3) || !img_in_text(&g, y->value)) continue;
        if (y->type == STT_FUNC || y->type == STT_NOTYPE || y->type == STT_OBJECT) uv_push(&st, y->value);
        if (y->type == STT_FUNC) hs_add(&t.func_syms, y->value);
    }
    for (int i = 0; i < g.ntext; i++) uv_push(&st, g.text[i].s);
    if (img_in_text(&g, g.elf.e_entry)) { uv_push(&st, g.elf.e_entry); hs_add(&t.func_syms, g.elf.e_entry); }
    qsort(st.a, st.n, sizeof *st.a, cmp_u32);
    size_t u = 0;
    for (size_t i = 0; i < st.n; i++) if (!u || st.a[u - 1] != st.a[i]) st.a[u++] = st.a[i];
    t.starts = st.a;
    t.nstarts = u;
    t.reg = calloc(u + 1, sizeof *t.reg);
    if (!t.reg) { perror("sparc2c"); exit(3); }
    for (int i = 0; i < o->nhooks; i++) set_hook(&t, o->hooks[i].addr, o->hooks[i].fn);
    auto_hooks(&t);
    if (o->log) fprintf(o->log, "translating %s: %zu region starts, %zu imports\n", elf, t.nstarts, g.nimps);
    analyze(&t);
    auto_overrides(&t);
    int rc = emit(&t, outdir, o->max_per_file > 0 ? o->max_per_file : 40000, err, errlen);
    if (!rc && !o->object) rc = write_meta(&t, elf, outdir, err, errlen);
    t_free(&t);
    img_free(&g);
    free(own);
    return rc;
}
