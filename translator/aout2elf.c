/* aout2elf.c - convert a SunOS/SPARC a.out relocatable (ld -r, as used by Cedar)
 * into an equivalent big-endian ELF32 relocatable for analysis/translation.
 *
 * This is not a link-correct object conversion: ELF RELA addends are arranged so that
 * sparc2c's relocation analysis sees the same target addresses.  Generated code still
 * reads the final relocated instructions from guest memory at run time.
 */
#include "aout2elf.h"
#include <stdlib.h>
#include <string.h>

#define AOUT_MAGIC 0x01030107u
enum { N_UNDF = 0, N_ABS = 2, N_TEXT = 4, N_DATA = 6, N_BSS = 8, N_EXT = 1 };
enum { R32 = 3, WDISP30 = 7, HI22 = 9, LO10 = 12 };

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

int aout_is(const uint8_t *d, size_t n)
{
    return n >= 32 && be32(d) == AOUT_MAGIC;
}

int aout_exec_is(const uint8_t *d, size_t n)
{
    return n >= 32 && be32(d) == 0x0103010bu;   /* SunOS/SPARC ZMAGIC */
}

typedef struct { uint8_t *p; size_t n, cap; } buf;
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) abort(); return p; }
static void *xrealloc(void *p, size_t n) { void *q = realloc(p, n ? n : 1); if (!q) abort(); return q; }
static void bput(buf *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = b->cap ? b->cap * 2 : 256;
        while (b->cap < b->n + n) b->cap *= 2;
        b->p = xrealloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}
static void bpad(buf *b, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = b->cap ? b->cap * 2 : 256;
        while (b->cap < b->n + n) b->cap *= 2;
        b->p = xrealloc(b->p, b->cap);
    }
    memset(b->p + b->n, 0, n);
    b->n += n;
}
static void bu16(buf *b, uint32_t v)
{
    uint8_t x[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    bput(b, x, 2);
}
static void bu32(buf *b, uint32_t v)
{
    uint8_t x[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    bput(b, x, 4);
}
static void bu8(buf *b, uint8_t v) { bput(b, &v, 1); }

typedef struct {
    uint32_t name, value, size;
    uint8_t info, other;
    uint32_t shndx;
} esym;
typedef struct { esym *p; size_t n, cap; } syms;
static size_t addsym(syms *s, uint32_t name, uint32_t value, uint32_t size, uint8_t info, uint32_t shndx)
{
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; s->p = xrealloc(s->p, s->cap * sizeof *s->p); }
    s->p[s->n] = (esym){name, value, size, info, 0, shndx};
    return s->n++;
}

typedef struct { const uint8_t *name; size_t len; int typ; uint32_t val; } asym;

static const uint8_t *strz(const uint8_t *tab, size_t n, uint32_t off, size_t *len)
{
    if (off >= n) { *len = 0; return (const uint8_t *)""; }
    const uint8_t *s = tab + off;
    const uint8_t *z = memchr(s, 0, n - off);
    *len = z ? (size_t)(z - s) : n - off;
    return s;
}

static uint32_t sindex(buf *strings, const uint8_t *name, size_t len)
{
    uint32_t out = (uint32_t)strings->n;
    bput(strings, name, len);
    bu8(strings, 0);
    return out;
}

/* one a.out relocation table; locsec is unused, kept implicit in the input layout */
static void convert_relocs(buf *out, const uint8_t *p, size_t bytes, uint32_t ts, uint32_t ds,
                           const uint32_t *amap, size_t nsyms, const uint32_t secsym[4])
{
    static const uint8_t maptype[12] = {[2] = R32, [6] = WDISP30, [8] = HI22, [11] = LO10};
    for (size_t i = 0; i + 12 <= bytes; i += 12) {
        uint32_t a = be32(p + i), w = be32(p + i + 4), addu = be32(p + i + 8);
        uint32_t idx = w >> 8;
        int ext = (w >> 7) & 1;
        uint32_t typ = w & 31;
        int32_t add = (int32_t)addu;
        if (typ >= sizeof maptype || !maptype[typ]) continue;
        uint32_t etyp = maptype[typ], si;
        int32_t eadd;
        if (ext) {
            si = idx < nsyms ? amap[idx] : 0xffffffffu;
            if (si == 0xffffffffu) continue;
            eadd = add;   /* exactness is irrelevant for an external; preserve it for diagnostics */
        } else {
            uint32_t target = typ == 6 ? a + (uint32_t)add : (uint32_t)add;
            uint32_t sec, off;
            if (idx == N_TEXT) { sec = 1; off = target; }
            else if (idx == N_DATA) { sec = 2; off = target - ts; }
            else if (idx == N_BSS) { sec = 3; off = target - ts - ds; }
            else continue;
            si = secsym[sec];
            eadd = (int32_t)off;
        }
        bu32(out, a);
        bu32(out, (si << 8) | etyp);
        bu32(out, (uint32_t)eadd);
    }
}

uint8_t *aout2elf(const uint8_t *d, size_t n, size_t *outn)
{
    if (!aout_is(d, n)) return NULL;
    uint32_t ts = be32(d + 4), ds = be32(d + 8), bs = be32(d + 12), ss = be32(d + 16);
    uint32_t trs = be32(d + 24), drs = be32(d + 28);
    size_t textoff = 32, dataoff = textoff + ts, troff = dataoff + ds, droff = troff + trs;
    size_t symoff = droff + drs, stroff = symoff + ss;
    if (stroff + 4 > n || dataoff > n || troff > n || droff > n || symoff > n) return NULL;
    const uint8_t *text = d + textoff, *data = d + dataoff, *strtab = d + stroff;
    size_t strn = n - stroff, nsyms = ss / 12;

    asym *raw = xmalloc((nsyms + 1) * sizeof *raw);
    for (size_t i = 0; i < nsyms; i++) {
        const uint8_t *p = d + symoff + i * 12;
        uint32_t no = be32(p);
        size_t nl;
        raw[i].name = strz(strtab, strn, no, &nl);
        raw[i].len = nl;
        raw[i].typ = p[4];
        raw[i].val = be32(p + 8);
    }

    enum { S_TEXT = 1, S_DATA = 2, S_BSS = 3, S_RELTEXT = 4, S_RELDATA = 5, S_SYMTAB = 6, S_STRTAB = 7, S_SHSTRTAB = 8 };
    buf strings = {0};
    bu8(&strings, 0);
    syms es = {0};
    addsym(&es, 0, 0, 0, 0, 0);   /* null */
    uint32_t secsym[4] = {0};
    for (int sec = S_TEXT; sec <= S_BSS; sec++) secsym[sec] = (uint32_t)addsym(&es, 0, 0, 0, 3, (uint32_t)sec);   /* local SECTION */

    typedef struct { size_t ai; esym e; } pend;
    pend *locals = xmalloc((nsyms + 1) * sizeof *locals), *globals = xmalloc((nsyms + 1) * sizeof *globals);
    size_t nloc = 0, nglob = 0;
    for (size_t ai = 0; ai < nsyms; ai++) {
        int typ = raw[ai].typ, base = typ & ~N_EXT;
        if (base != N_UNDF && base != N_TEXT && base != N_DATA && base != N_BSS) continue;
        if (base == N_UNDF && !(typ & N_EXT)) continue;
        uint32_t sec = 0, off = 0;
        if (base == N_TEXT) { sec = S_TEXT; off = raw[ai].val; }
        else if (base == N_DATA) { sec = S_DATA; off = raw[ai].val - ts; }
        else if (base == N_BSS) { sec = S_BSS; off = raw[ai].val - ts - ds; }
        int stype = base == N_TEXT ? 2 : (base == N_DATA || base == N_BSS ? 1 : 0);
        int bind = (typ & N_EXT) || base == N_UNDF;
        const uint8_t *name = raw[ai].name;
        size_t len = raw[ai].len;
        if (len && name[0] == '_') { name++; len--; }   /* PPCR's loader strips this underscore */
        pend r = {ai, {sindex(&strings, name, len), off, 0, (uint8_t)((bind << 4) | stype), 0, sec}};
        if (bind) globals[nglob++] = r; else locals[nloc++] = r;
    }

    uint32_t *amap = xmalloc((nsyms + 1) * sizeof *amap);
    for (size_t i = 0; i < nsyms; i++) amap[i] = 0xffffffffu;
    uint32_t first_global = (uint32_t)es.n + (uint32_t)nloc;
    for (size_t i = 0; i < nloc; i++) {
        amap[locals[i].ai] = (uint32_t)es.n;
        addsym(&es, locals[i].e.name, locals[i].e.value, locals[i].e.size, locals[i].e.info, locals[i].e.shndx);
    }
    for (size_t i = 0; i < nglob; i++) {
        amap[globals[i].ai] = (uint32_t)es.n;
        addsym(&es, globals[i].e.name, globals[i].e.value, globals[i].e.size, globals[i].e.info, globals[i].e.shndx);
    }

    buf symtab = {0};
    for (size_t i = 0; i < es.n; i++) {
        bu32(&symtab, es.p[i].name);
        bu32(&symtab, es.p[i].value);
        bu32(&symtab, es.p[i].size);
        bu8(&symtab, es.p[i].info);
        bu8(&symtab, es.p[i].other);
        bu16(&symtab, es.p[i].shndx);
    }

    buf reltext = {0}, reldata = {0};
    convert_relocs(&reltext, d + troff, trs, ts, ds, amap, nsyms, secsym);
    convert_relocs(&reldata, d + droff, drs, ts, ds, amap, nsyms, secsym);

    static const uint8_t shstr[] = "\0.text\0.data\0.bss\0.rela.text\0.rela.data\0.symtab\0.strtab\0.shstrtab\0";
    enum { N_TEXT_SH = 1, N_DATA_SH = 7, N_BSS_SH = 13, N_RELTEXT_SH = 18, N_RELDATA_SH = 29, N_SYMTAB_SH = 40, N_STRTAB_SH = 48, N_SHSTRTAB_SH = 56 };

    typedef struct { uint32_t name, type, flags, addr, off, size, link, info, align, entsize; } shrec;
    shrec sh[9] = {0};
    sh[S_TEXT] = (shrec){N_TEXT_SH, 1, 6, 0, 0, ts, 0, 0, 4, 0};
    sh[S_DATA] = (shrec){N_DATA_SH, 1, 3, 0, 0, ds, 0, 0, 4, 0};
    sh[S_BSS] = (shrec){N_BSS_SH, 8, 3, 0, 0, bs, 0, 0, 4, 0};
    sh[S_RELTEXT] = (shrec){N_RELTEXT_SH, 4, 0, 0, 0, (uint32_t)reltext.n, S_SYMTAB, S_TEXT, 4, 12};
    sh[S_RELDATA] = (shrec){N_RELDATA_SH, 4, 0, 0, 0, (uint32_t)reldata.n, S_SYMTAB, S_DATA, 4, 12};
    sh[S_SYMTAB] = (shrec){N_SYMTAB_SH, 2, 0, 0, 0, (uint32_t)symtab.n, S_STRTAB, first_global, 4, 16};
    sh[S_STRTAB] = (shrec){N_STRTAB_SH, 3, 0, 0, 0, (uint32_t)strings.n, 0, 0, 1, 0};
    sh[S_SHSTRTAB] = (shrec){N_SHSTRTAB_SH, 3, 0, 0, 0, (uint32_t)sizeof shstr - 1, 0, 0, 1, 0};

    const uint8_t *content[9] = {NULL, text, data, NULL, reltext.p, reldata.p, symtab.p, strings.p, shstr};
    buf body = {0};
    size_t off = 52;
    for (int i = 0; i < 9; i++) {
        if (sh[i].type == 8) sh[i].off = (uint32_t)off;
        else {
            size_t align = sh[i].align ? sh[i].align : 1;
            size_t pad = (0 - off) % align;
            bpad(&body, pad);
            off += pad;
            sh[i].off = (uint32_t)off;
            if (sh[i].size) bput(&body, content[i], sh[i].size);
            off += sh[i].size;
        }
    }
    uint32_t shoff = (uint32_t)off;
    for (int i = 0; i < 9; i++) {
        bu32(&body, sh[i].name); bu32(&body, sh[i].type); bu32(&body, sh[i].flags); bu32(&body, sh[i].addr);
        bu32(&body, sh[i].off); bu32(&body, sh[i].size); bu32(&body, sh[i].link); bu32(&body, sh[i].info);
        bu32(&body, sh[i].align); bu32(&body, sh[i].entsize);
    }

    buf out = {0};
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 1, 2, 1};
    bput(&out, ident, 16);
    bu16(&out, 1);       /* relocatable */
    bu16(&out, 2);       /* SPARC */
    bu32(&out, 1);       /* version */
    bu32(&out, 0);       /* entry */
    bu32(&out, 0);       /* phoff */
    bu32(&out, shoff);
    bu32(&out, 0);       /* flags */
    bu16(&out, 52);      /* ehsize */
    bu16(&out, 0);       /* phentsize */
    bu16(&out, 0);       /* phnum */
    bu16(&out, 40);      /* shentsize */
    bu16(&out, 9);       /* shnum */
    bu16(&out, S_SHSTRTAB);
    bput(&out, body.p, body.n);

    free(raw); free(strings.p); free(es.p); free(symtab.p); free(reltext.p); free(reldata.p);
    free(locals); free(globals); free(amap); free(body.p);
    *outn = out.n;
    return out.p;
}

/* Convert a statically linked SunOS/SPARC ZMAGIC executable into an ELF32
   executable with the same memory image.  Cedar's tool binaries were not
   stripped, so carrying their nlist symbols into an ELF symtab also preserves
   the function boundaries sparc2c needs for indirect control flow. */
uint8_t *aoutexec2elf(const uint8_t *d, size_t n, size_t *outn)
{
    if (!aout_exec_is(d, n)) return NULL;
    uint32_t ts = be32(d + 4), ds = be32(d + 8), bs = be32(d + 12), ss = be32(d + 16), entry = be32(d + 20);
    size_t asymoff = (size_t)ts + ds;
    size_t astroff = asymoff + ss;
    if ((size_t)ts + ds > n || astroff > n) return NULL;
    const uint8_t *strtab = d + astroff;
    size_t strn = n - astroff;
    if (strn >= 4) {
        uint32_t sl = be32(strtab);
        if (sl >= 4 && sl < strn) strn = sl;
    }
    size_t nsyms = ss / 12;

    enum { S_TEXT = 1, S_DATA = 2, S_BSS = 3, S_SYMTAB = 4, S_STRTAB = 5, S_SHSTRTAB = 6 };
    buf strings = {0};
    bu8(&strings, 0);
    syms es = {0};
    addsym(&es, 0, 0, 0, 0, 0);

    typedef struct { esym e; int global; } xsym;
    xsym *xs = xmalloc((nsyms + 1) * sizeof *xs);
    size_t nx = 0;
    for (size_t ai = 0; ai < nsyms; ai++) {
        const uint8_t *p = d + asymoff + ai * 12;
        uint32_t no = be32(p);
        int typ = p[4], base = typ & ~N_EXT;
        if (base != N_UNDF && base != N_ABS && base != N_TEXT && base != N_DATA && base != N_BSS) continue;
        if (base == N_UNDF && !(typ & N_EXT)) continue;
        size_t nl;
        const uint8_t *name = strz(strtab, strn, no, &nl);
        uint32_t sec = 0;
        if (base == N_TEXT) sec = S_TEXT;
        else if (base == N_DATA) sec = S_DATA;
        else if (base == N_BSS) sec = S_BSS;
        else if (base == N_ABS) sec = 0xfff1;
        int global = (typ & N_EXT) || base == N_UNDF;
        int styp = base == N_DATA || base == N_BSS ? 1 : 0;   /* object or notype */
        xs[nx++] = (xsym){{sindex(&strings, name, nl), be32(p + 8), 0, (uint8_t)((global << 4) | styp), 0, sec}, global};
    }

    syms ordered = {0};
    addsym(&ordered, 0, 0, 0, 0, 0);
    for (size_t i = 0; i < nx; i++) if (!xs[i].global) {
        esym z = xs[i].e;
        addsym(&ordered, z.name, z.value, z.size, z.info, z.shndx);
    }
    uint32_t first_global = (uint32_t)ordered.n;
    for (size_t i = 0; i < nx; i++) if (xs[i].global) {
        esym z = xs[i].e;
        addsym(&ordered, z.name, z.value, z.size, z.info, z.shndx);
    }

    buf symtab = {0};
    for (size_t i = 0; i < ordered.n; i++) {
        bu32(&symtab, ordered.p[i].name);
        bu32(&symtab, ordered.p[i].value);
        bu32(&symtab, ordered.p[i].size);
        bu8(&symtab, ordered.p[i].info);
        bu8(&symtab, ordered.p[i].other);
        bu16(&symtab, ordered.p[i].shndx);
    }

    static const uint8_t shstr[] = "\0.text\0.data\0.bss\0.symtab\0.strtab\0.shstrtab\0";
    enum { N_TEXT_SH = 1, N_DATA_SH = 7, N_BSS_SH = 13, N_SYMTAB_SH = 18, N_STRTAB_SH = 26, N_SHSTRTAB_SH = 34 };
    size_t shstrn = sizeof shstr - 1;
    uint32_t textbase = 0x2000;
    uint32_t textoff = 0x1000;
    uint32_t dataoff = (textoff + ts + 3) & ~3u;
    uint32_t esymoff = (dataoff + ds + 3) & ~3u;
    uint32_t estroff = esymoff + (uint32_t)symtab.n;
    uint32_t shstroff = estroff + (uint32_t)strings.n;
    uint32_t shoff = (shstroff + (uint32_t)shstrn + 3) & ~3u;

    buf out = {0};
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 1, 2, 1};
    bput(&out, ident, 16);
    bu16(&out, 2);       /* executable */
    bu16(&out, 2);       /* SPARC */
    bu32(&out, 1);       /* version */
    bu32(&out, entry);
    bu32(&out, 52);      /* phoff */
    bu32(&out, shoff);
    bu32(&out, 0);       /* flags */
    bu16(&out, 52);      /* ehsize */
    bu16(&out, 32);      /* phentsize */
    bu16(&out, 2);       /* phnum */
    bu16(&out, 40);      /* shentsize */
    bu16(&out, 7);       /* shnum */
    bu16(&out, S_SHSTRTAB);

    /* program headers: text (including the a.out header at textbase) then data+bss */
    bu32(&out, 1); bu32(&out, textoff); bu32(&out, textbase); bu32(&out, textbase);
    bu32(&out, ts); bu32(&out, ts); bu32(&out, 5); bu32(&out, 0x2000);
    bu32(&out, 1); bu32(&out, dataoff); bu32(&out, textbase + ts); bu32(&out, textbase + ts);
    bu32(&out, ds); bu32(&out, ds + bs); bu32(&out, 6); bu32(&out, 0x2000);

    while (out.n < textoff) bu8(&out, 0);
    bput(&out, d, ts);
    while (out.n < dataoff) bu8(&out, 0);
    bput(&out, d + ts, ds);
    while (out.n < esymoff) bu8(&out, 0);
    bput(&out, symtab.p, symtab.n);
    bput(&out, strings.p, strings.n);
    bput(&out, shstr, shstrn);
    while (out.n < shoff) bu8(&out, 0);

    typedef struct { uint32_t name, type, flags, addr, off, size, link, info, align, entsize; } shrec;
    shrec sh[7] = {0};
    sh[S_TEXT] = (shrec){N_TEXT_SH, 1, 6, textbase, textoff, ts, 0, 0, 4, 0};
    sh[S_DATA] = (shrec){N_DATA_SH, 1, 3, textbase + ts, dataoff, ds, 0, 0, 4, 0};
    sh[S_BSS] = (shrec){N_BSS_SH, 8, 3, textbase + ts + ds, 0, bs, 0, 0, 4, 0};
    sh[S_SYMTAB] = (shrec){N_SYMTAB_SH, 2, 0, 0, esymoff, (uint32_t)symtab.n, S_STRTAB, first_global, 4, 16};
    sh[S_STRTAB] = (shrec){N_STRTAB_SH, 3, 0, 0, estroff, (uint32_t)strings.n, 0, 0, 1, 0};
    sh[S_SHSTRTAB] = (shrec){N_SHSTRTAB_SH, 3, 0, 0, shstroff, (uint32_t)shstrn, 0, 0, 1, 0};
    for (int i = 0; i < 7; i++) {
        bu32(&out, sh[i].name); bu32(&out, sh[i].type); bu32(&out, sh[i].flags); bu32(&out, sh[i].addr);
        bu32(&out, sh[i].off); bu32(&out, sh[i].size); bu32(&out, sh[i].link); bu32(&out, sh[i].info);
        bu32(&out, sh[i].align); bu32(&out, sh[i].entsize);
    }

    free(xs); free(strings.p); free(es.p); free(ordered.p); free(symtab.p);
    *outn = out.n;
    return out.p;
}
