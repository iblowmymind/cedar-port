/*
 * kobj.c - load SPARC ELF relocatable kernel modules (the Mentat XNS STREAMS drivers)
 * into guest memory, the way Solaris krtld does: allocate the allocatable sections,
 * resolve symbols (own module, other loaded modules, then the emulated kernel) and apply
 * the RELA relocations.  The code itself runs as its sparc2c translation, registered
 * with the runtime by section address.
 */
#include "xnsk.h"

#define SHT_SYMTAB 2
#define SHT_RELA 4
#define SHT_NOBITS 8
#define SHF_ALLOC 2
#define SHF_EXECINSTR 4
#define SHN_UNDEF 0
#define SHN_ABS 0xfff1
#define SHN_COMMON 0xfff2

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* ------------------------------------------------------------------ global kernel symbol table */
struct gsym { char *name; uint32_t addr; };
static struct gsym *gs;
static int ngs, ags;

uint32_t kobj_lookup(const char *name)
{
    for (int i = 0; i < ngs; i++) if (!strcmp(gs[i].name, name)) return gs[i].addr;
    return 0;
}

void kobj_define(const char *name, uint32_t addr)
{
    if (kobj_lookup(name)) return;   /* first definition wins (krtld: the dependency) */
    if (ngs == ags) { ags = ags ? 2 * ags : 512; gs = realloc(gs, ags * sizeof *gs); }
    gs[ngs].name = strdup(name); gs[ngs].addr = addr; ngs++;
}

/* ------------------------------------------------------------------ module memory */
static uint32_t arena, arena_end;

uint32_t kobj_alloc(uint32_t size, uint32_t align)
{
    if (align < 8) align = 8;
    uint32_t a = (arena + align - 1) & ~(align - 1);
    if (!arena || a + size > arena_end) {
        uint32_t chunk = (size + 0xfffff) & ~0xfffffu;
        if (chunk < (4u << 20)) chunk = 4u << 20;
        uint32_t base = rt_find_free(chunk, 0x40000000u, 0x10000);
        if (!base || rt_map_fixed(base, chunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
            rt_fatal(NULL, "kobj: out of guest memory");
        arena = base; arena_end = base + chunk;
        a = (arena + align - 1) & ~(align - 1);
    }
    arena = a + size;
    memset(G2H(a), 0, size);
    return a;
}

/* ------------------------------------------------------------------ loader */
struct kmod *kmods[32];
int nkmods;

static uint32_t resolve(struct kmod *m, const uint8_t *sym, const char *strtab, const char **why)
{
    uint32_t name = be32(sym), value = be32(sym + 4), size = be32(sym + 8);
    uint16_t shndx = be16(sym + 14);
    const char *nm = strtab + name;
    if (shndx == SHN_ABS) return value;
    if (shndx == SHN_COMMON) {
        /* a common symbol defined by an earlier module is shared (e.g. xr_g_xr_head) */
        uint32_t a = kobj_lookup(nm);
        if (!a) { a = kobj_alloc(size ? size : 4, value ? value : 4); kobj_define(nm, a); }
        return a;
    }
    if (shndx != SHN_UNDEF && shndx < m->nsec) return m->bases[shndx] + value;
    uint32_t a = kobj_lookup(nm);
    if (!a) a = kern_symbol(nm);
    if (!a) { *why = nm; return 0; }
    return a;
}

struct kmod *kobj_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { rt_log("kobj: cannot open %s", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(n);
    if (fread(d, 1, n, f) != (size_t)n) { fclose(f); free(d); return NULL; }
    fclose(f);
    if (memcmp(d, "\177ELF\001\002", 6) || be16(d + 16) != 1 || be16(d + 18) != 2) {
        rt_log("kobj: %s is not a SPARC relocatable", path);
        free(d);
        return NULL;
    }
    struct kmod *m = calloc(1, sizeof *m);
    const char *bn = strrchr(path, '/');
    snprintf(m->name, sizeof m->name, "%s", bn ? bn + 1 : path);
    m->img = d; m->n = n;
    uint32_t shoff = be32(d + 32);
    uint16_t shentsize = be16(d + 46), shnum = be16(d + 48);
    m->nsec = shnum > 64 ? 64 : shnum;
    const uint8_t *symsec = NULL;
    /* sections */
    for (int i = 0; i < m->nsec; i++) {
        const uint8_t *sh = d + shoff + i * shentsize;
        uint32_t type = be32(sh + 4), flags = be32(sh + 8), off = be32(sh + 16), size = be32(sh + 20),
                 align = be32(sh + 32);
        if (type == SHT_SYMTAB) symsec = sh;
        if (!(flags & SHF_ALLOC) || !size) continue;
        uint32_t a = kobj_alloc(size, align);
        if (type != SHT_NOBITS) memcpy(G2H(a), d + off, size);
        m->bases[i] = a; m->sizes[i] = size;
        m->isexec[i] = (flags & SHF_EXECINSTR) && type != SHT_NOBITS;
    }
    if (!symsec) { rt_log("kobj: %s has no symbol table", m->name); return NULL; }
    const uint8_t *syms = d + be32(symsec + 16);
    uint32_t nsyms = be32(symsec + 20) / 16;
    const uint8_t *strsh = d + shoff + be32(symsec + 24) * shentsize;
    const char *strtab = (const char *)d + be32(strsh + 16);
    m->syms = syms; m->nsyms = nsyms; m->strtab = strtab;
    /* export this module's globals (and its commons) to later modules */
    for (uint32_t i = 1; i < nsyms; i++) {
        const uint8_t *s = syms + 16 * i;
        uint8_t bind = s[12] >> 4;
        uint16_t shndx = be16(s + 14);
        if (bind != 1 || shndx == SHN_UNDEF) continue;   /* STB_GLOBAL, defined */
        const char *why = NULL;
        uint32_t a = resolve(m, s, strtab, &why);
        if (a) kobj_define(strtab + be32(s), a);
    }
    /* relocations */
    int unresolved = 0;
    for (int i = 0; i < m->nsec; i++) {
        const uint8_t *sh = d + shoff + i * shentsize;
        if (be32(sh + 4) != SHT_RELA) continue;
        uint32_t tgt = be32(sh + 28);
        if (tgt >= (uint32_t)m->nsec || !m->bases[tgt]) continue;
        const uint8_t *r = d + be32(sh + 16);
        uint32_t cnt = be32(sh + 20) / 12;
        for (uint32_t k = 0; k < cnt; k++, r += 12) {
            uint32_t off = be32(r), info = be32(r + 4);
            int32_t add = (int32_t)be32(r + 8);
            uint32_t P = m->bases[tgt] + off;
            uint32_t si = info >> 8, type = info & 0xff;
            const char *why = NULL;
            uint32_t S = si ? resolve(m, syms + 16 * si, strtab, &why) : 0;
            if (si && !S && why) {
                if (unresolved++ < 20) rt_log("kobj: %s: unresolved symbol %s", m->name, why);
                continue;
            }
            uint32_t V = S + add, insn;
            switch (type) {
            case 3:  ST32(P, V); break;                                                          /* R_SPARC_32 */
            case 7:  insn = LD32(P); ST32(P, (insn & 0xc0000000u) | (((V - P) >> 2) & 0x3fffffffu)); break;   /* WDISP30 */
            case 8:  insn = LD32(P); ST32(P, (insn & 0xffc00000u) | (((V - P) >> 2) & 0x3fffffu)); break;    /* WDISP22 */
            case 9:  insn = LD32(P); ST32(P, (insn & 0xffc00000u) | (V >> 10)); break;            /* HI22 */
            case 11: insn = LD32(P); ST32(P, (insn & ~0x1fffu) | (V & 0x1fff)); break;            /* R_SPARC_13 */
            case 12: insn = LD32(P); ST32(P, (insn & ~0x3ffu) | (V & 0x3ff)); break;              /* LO10 */
            default: rt_log("kobj: %s: relocation type %u not supported", m->name, type);
            }
        }
    }
    if (unresolved) { rt_log("kobj: %s: %d unresolved references", m->name, unresolved); return NULL; }
    if (rt_module_register_image(d, n, m->bases, m->sizes, m->isexec, m->nsec, m->name)) {
        rt_log("kobj: %s: no native translation", m->name);
        return NULL;
    }
    kmods[nkmods++] = m;
    return m;
}

uint32_t kobj_modsym(struct kmod *m, const char *name)
{
    for (uint32_t i = 1; i < m->nsyms; i++) {
        const uint8_t *s = m->syms + 16 * i;
        if (strcmp(m->strtab + be32(s), name)) continue;
        uint16_t shndx = be16(s + 14);
        if (shndx && shndx < m->nsec) return m->bases[shndx] + be32(s + 4);
    }
    return 0;
}

/* name of the symbol at or before a guest address in the loaded modules (diagnostics) */
const char *kobj_symname(uint32_t a, uint32_t *off)
{
    const char *best = NULL;
    uint32_t bv = 0;
    for (int k = 0; k < nkmods; k++) {
        struct kmod *m = kmods[k];
        for (uint32_t i = 1; i < m->nsyms; i++) {
            const uint8_t *s = m->syms + 16 * i;
            uint16_t shndx = be16(s + 14);
            if (!shndx || shndx >= m->nsec || !m->bases[shndx]) continue;
            uint32_t v = m->bases[shndx] + be32(s + 4);
            if (v <= a && v >= bv && m->strtab[be32(s)]) { bv = v; best = m->strtab + be32(s); }
        }
    }
    *off = a - bv;
    return best;
}
