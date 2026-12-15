/* elf2aout.c - convert a clang-produced ELF32/SPARC relocatable into the
 * SunOS/SPARC a.out relocatable format used by PCR's incremental loader.
 * This is the inverse of the conversion in aout2elf.c for the relocation
 * types generated for plain non-PIC C compilation. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#define AOUT_MAGIC 0x01030107u
enum { N_UNDF = 0, N_TEXT = 4, N_DATA = 6, N_BSS = 8, N_EXT = 1 };
enum { AO_R32 = 2, AO_WDISP30 = 6, AO_HI22 = 8, AO_LO10 = 11 };

static uint16_t be16p(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32p(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void die(const char *s) { fprintf(stderr, "elf2aout: %s\n", s); exit(1); }
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("out of memory"); return p; }
static void *xcalloc(size_t n, size_t z) { void *p = calloc(n ? n : 1, z ? z : 1); if (!p) die("out of memory"); return p; }

typedef struct {
    uint32_t name, type, flags, addr, off, size, link, info, align, entsize;
    int part;          /* 0 none, 1 text, 2 data, 3 bss */
    uint32_t outoff;
} Shdr;
typedef struct {
    uint32_t name, value, size, shndx;
    uint8_t info;
    int out;             /* output symbol index or -1 */
    uint32_t aval;       /* combined a.out value */
} Sym;

static uint32_t align_to(uint32_t v, uint32_t a)
{
    if (a < 4) a = 4;
    return (v + a - 1) & ~(a - 1);
}
static uint32_t combined(int part, uint32_t off, uint32_t ts, uint32_t ds)
{
    if (part == 1) return off;
    if (part == 2) return ts + off;
    return ts + ds + off;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: elf2aout input.o output.o\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END); long ln = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = xmalloc(ln);
    if (fread(d, 1, ln, f) != (size_t)ln) die("short read");
    fclose(f);
    if (ln < 52 || memcmp(d, "\177ELF", 4) || d[4] != 1 || d[5] != 2) die("not an ELF32 big-endian object");
    uint16_t machine = be16p(d + 18);
    /* Newer LLVM versions may mark even v8-targeted 32-bit objects as
       EM_SPARC32PLUS (18); older LLVM used EM_SPARC (2).  The relocations
       handled here are the same for both. */
    if (be16p(d + 16) != 1 || (machine != 2 && machine != 18)) die("not a SPARC relocatable");
    uint32_t shoff = be32p(d + 32), shentsize = be16p(d + 46), shnum = be16p(d + 48), shstrndx = be16p(d + 50);
    if (!shoff || shentsize < 40 || (uint64_t)shoff + (uint64_t)shentsize * shnum > (uint64_t)ln) die("bad section table");
    Shdr *sh = xcalloc(shnum, sizeof *sh);
    for (uint32_t i = 0; i < shnum; i++) {
        const uint8_t *p = d + shoff + i * shentsize;
        sh[i] = (Shdr){be32p(p), be32p(p + 4), be32p(p + 8), be32p(p + 12), be32p(p + 16), be32p(p + 20),
                       be32p(p + 24), be32p(p + 28), be32p(p + 32), be32p(p + 36), 0, 0};
    }
    if (shstrndx >= shnum) die("bad section string table");

    /* Assign allocatable input sections to a.out text/data/bss.  Read-only non-code
       data goes in text, as it did with the Sun compiler; writable data in data. */
    uint32_t ts = 0, ds = 0, bs = 0;
    for (int pass = 0; pass < 3; pass++) {
        for (uint32_t i = 1; i < shnum; i++) {
            if (!(sh[i].flags & 2) || !sh[i].size) continue;   /* SHF_ALLOC */
            int part = 0;
            if (sh[i].type == 8) { if (pass == 2) part = 3; }                 /* NOBITS -> bss */
            else if (pass == 0 && (sh[i].flags & 4)) part = 1;                /* executable */
            else if (pass == 0 && !(sh[i].flags & 1)) part = 1;               /* read-only data */
            else if (pass == 1 && (sh[i].flags & 1) && sh[i].type != 8) part = 2; /* writable data */
            if (!part) continue;
            uint32_t *szp = part == 1 ? &ts : part == 2 ? &ds : &bs;
            *szp = align_to(*szp, sh[i].align);
            sh[i].part = part;
            sh[i].outoff = *szp;
            *szp += sh[i].size;
        }
    }
    if (!ts && !ds && !bs) die("no allocatable sections");

    /* Symbol table. */
    uint32_t si = 0;
    for (si = 1; si < shnum; si++) if (sh[si].type == 2) break;
    if (si == shnum) die("no symbol table");
    if (!sh[si].entsize || sh[si].link >= shnum) die("bad symbol table");
    uint32_t nsym = sh[si].size / sh[si].entsize;
    const uint8_t *symtab = d + sh[si].off;
    const uint8_t *strtab = d + sh[sh[si].link].off;
    Sym *sy = xcalloc(nsym, sizeof *sy);
    for (uint32_t i = 0; i < nsym; i++) {
        const uint8_t *p = symtab + i * sh[si].entsize;
        sy[i].name = be32p(p); sy[i].value = be32p(p + 4); sy[i].size = be32p(p + 8);
        sy[i].info = p[12]; sy[i].shndx = be16p(p + 14); sy[i].out = -1;
    }

    /* Output symbols: locals first, then globals/weak/undefined. */
    uint8_t *osyms = xmalloc(nsym * 12);
    uint8_t *ostr = xmalloc(4 + sh[sh[si].link].size + nsym + 1);
    uint32_t ostrn = 4;
    put32(ostr, 0);
    uint32_t nos = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 1; i < nsym; i++) {
            int bind = sy[i].info >> 4, typ = sy[i].info & 15;
            int ext = bind != 0;   /* not local */
            if ((pass == 0 && ext) || (pass == 1 && !ext)) continue;
            if (typ == 3) continue;   /* section symbols are implicit in a.out relocs */
            if (!ext && typ == 4) continue;  /* local FILE entries are not useful to PCR */
            int base;
            uint32_t val = 0;
            if (sy[i].shndx == 0) {
                if (!ext) continue;
                base = N_UNDF;
            } else {
                if (sy[i].shndx >= shnum || !sh[sy[i].shndx].part) continue;
                int part = sh[sy[i].shndx].part;
                base = part == 1 ? N_TEXT : part == 2 ? N_DATA : N_BSS;
                val = combined(part, sh[sy[i].shndx].outoff + sy[i].value, ts, ds);
            }
            const char *nm = (const char *)strtab + sy[i].name;
            uint32_t noff = ostrn;
            /* SunOS/SPARC a.out used the traditional leading-underscore C symbol
               namespace.  aout2elf strips it for the translator; restore it here so
               PPCR's incremental loader sees the same names as original Cedar objects. */
            if (nm[0] != '_') ostr[ostrn++] = '_';
            size_t nl = strlen(nm) + 1;
            memcpy(ostr + ostrn, nm, nl); ostrn += (uint32_t)nl;
            uint8_t *q = osyms + nos * 12;
            put32(q, noff);
            q[4] = (uint8_t)(base | (ext ? N_EXT : 0));
            q[5] = q[6] = q[7] = 0;
            put32(q + 8, val);
            sy[i].out = (int)nos++;
            sy[i].aval = val;
        }
    }
    put32(ostr, ostrn);

    /* Relocations. */
    size_t relcap = 1024, nreltext = 0, nreldata = 0;
    uint8_t *reltext = xmalloc(relcap), *reldata = xmalloc(relcap);
    for (uint32_t rsec = 1; rsec < shnum; rsec++) {
        if (sh[rsec].type != 4 || !sh[rsec].entsize) continue;   /* RELA */
        if (sh[rsec].info >= shnum || !sh[sh[rsec].info].part) continue;
        Shdr *target = &sh[sh[rsec].info];
        if (target->part == 3) continue;
        for (uint32_t roff = 0; roff + 12 <= sh[rsec].size; roff += sh[rsec].entsize) {
            const uint8_t *rp = d + sh[rsec].off + roff;
            uint32_t a = be32p(rp), info = be32p(rp + 4);
            int32_t add = (int32_t)be32p(rp + 8);
            uint32_t esi = info >> 8, etype = info & 0xff;
            uint32_t atype;
            if (etype == 3) atype = AO_R32;
            else if (etype == 7) atype = AO_WDISP30;
            else if (etype == 9) atype = AO_HI22;
            else if (etype == 12) atype = AO_LO10;
            else {
                fprintf(stderr, "elf2aout: unsupported SPARC relocation type %u\n", etype);
                return 1;
            }
            uint32_t outa = target->outoff + a;
            uint32_t idx = 0, ext = 0;
            int32_t aadd = add;
            if (esi < nsym && sy[esi].shndx != 0 && sy[esi].shndx < shnum && sh[sy[esi].shndx].part) {
                int part = sh[sy[esi].shndx].part;
                idx = part == 1 ? N_TEXT : part == 2 ? N_DATA : N_BSS;
                uint32_t targetv = combined(part, sh[sy[esi].shndx].outoff + sy[esi].value, ts, ds) + (uint32_t)add;
                aadd = atype == AO_WDISP30 ? (int32_t)(targetv - outa) : (int32_t)targetv;
            } else {
                if (esi >= nsym || sy[esi].out < 0) {
                    fprintf(stderr, "elf2aout: relocation against missing external symbol %u\n", esi);
                    return 1;
                }
                idx = (uint32_t)sy[esi].out;
                ext = 1;
                /* SunOS a.out represents pc-relative external calls as a
                   displacement relative to the relocation address.  ELF RELA
                   uses an absolute-symbol addend instead, so convert back to
                   the a.out representation here. */
                if (atype == AO_WDISP30) aadd -= (int32_t)outa;
            }
            uint8_t rec[12];
            put32(rec, outa);
            put32(rec + 4, (idx << 8) | (ext << 7) | atype);
            put32(rec + 8, (uint32_t)aadd);
            uint8_t **dst = target->part == 1 ? &reltext : &reldata;
            size_t *nrp = target->part == 1 ? &nreltext : &nreldata;
            if ((*nrp + 12) > relcap) {
                relcap *= 2;
                reltext = realloc(reltext, relcap); reldata = realloc(reldata, relcap);
                if (!reltext || !reldata) die("out of memory");
                dst = target->part == 1 ? &reltext : &reldata;
            }
            memcpy(*dst + *nrp, rec, 12);
            *nrp += 12;
        }
    }

    uint32_t textoff = 32, dataoff = textoff + ts, troff = dataoff + ds, droff = troff + (uint32_t)nreltext;
    uint32_t symoff = droff + (uint32_t)nreldata, stroff = symoff + nos * 12;
    uint32_t outn = stroff + ostrn;
    uint8_t *out = xcalloc(1, outn);
    put32(out, AOUT_MAGIC); put32(out + 4, ts); put32(out + 8, ds); put32(out + 12, bs);
    put32(out + 16, nos * 12); put32(out + 20, 0); put32(out + 24, (uint32_t)nreltext); put32(out + 28, (uint32_t)nreldata);
    for (uint32_t i = 1; i < shnum; i++) {
        if (!sh[i].part || sh[i].part == 3 || !sh[i].size) continue;
        uint32_t base = sh[i].part == 1 ? textoff : dataoff;
        if ((uint64_t)sh[i].off + sh[i].size > (uint64_t)ln) die("bad section contents");
        memcpy(out + base + sh[i].outoff, d + sh[i].off, sh[i].size);
    }
    memcpy(out + troff, reltext, nreltext);
    memcpy(out + droff, reldata, nreldata);
    memcpy(out + symoff, osyms, nos * 12);
    memcpy(out + stroff, ostr, ostrn);

    f = fopen(argv[2], "wb");
    if (!f) { perror(argv[2]); return 1; }
    if (fwrite(out, 1, outn, f) != outn) die("short write");
    if (fclose(f)) die("close failed");
    return 0;
}
