/*
 * rt_modules.c - natively translated PCR loadable modules.
 *
 * PCR's incremental loader reads SPARC ELF relocatables (Cedar packages and other
 * loadable modules) into guest memory, relocates them and later calls into them.  Their code was translated
 * ahead of time by sparc2c --object into a shared object (cache key: FNV-1a 64 of the
 * ELF bytes plus its size).  A hook placed just after XR_ILElfRelocate succeeds tells us
 * where each section went; the module's synthetic section bases are filled in and its
 * entry points are added to a dynamic dispatch table.
 *
 * PCR runs Cedar threads in several forked processes (virtual processors) that share
 * guest memory but not host memory, so every registration is also appended to a small
 * registry file; a process that misses an address replays registrations it has not seen.
 */
#include "host.h"
#include "rt.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define RT_MODINFO_MAGIC 0x47565831u
extern FILE *rt_logf;
struct rt_modinfo { uint32_t magic, version, ntab; const struct rt_entry *tab; uint32_t nsym;
                    const struct rt_sym *syms; uint32_t *secbase; const char *name; };

/* ------------------------------------------------------------------ dynamic dispatch table */
static struct rt_entry *dtab;
static uint32_t ndtab, adtab;
struct dsym { uint32_t pc; const char *name; const char *mod; };
static struct dsym *dsyms;
static uint32_t ndsym, adsym;

static int cmp_ent(const void *a, const void *b)
{
    uint32_t x = ((const struct rt_entry *)a)->pc, y = ((const struct rt_entry *)b)->pc;
    return x < y ? -1 : x > y;
}
static int cmp_sym(const void *a, const void *b)
{
    uint32_t x = ((const struct dsym *)a)->pc, y = ((const struct dsym *)b)->pc;
    return x < y ? -1 : x > y;
}

static gfn dyn_find(uint32_t pc)
{
    long lo = 0, hi = (long)ndtab - 1;
    while (lo <= hi) {
        long m = (lo + hi) / 2;
        if (dtab[m].pc == pc) return dtab[m].fn;
        if (dtab[m].pc < pc) lo = m + 1; else hi = m - 1;
    }
    return 0;
}

const char *rt_mod_symname(uint32_t pc, uint32_t *off, const char **mod)
{
    long lo = 0, hi = (long)ndsym - 1, best = -1;
    while (lo <= hi) {
        long m = (lo + hi) / 2;
        if (dsyms[m].pc <= pc) { best = m; lo = m + 1; } else hi = m - 1;
    }
    if (best < 0) return NULL;
    *off = pc - dsyms[best].pc;
    if (mod) *mod = dsyms[best].mod;
    return dsyms[best].name;
}

/* drop entries/symbols of an older module that occupied [lo, hi) */
static void drop_range(uint32_t lo, uint32_t hi)
{
    uint32_t j = 0;
    for (uint32_t i = 0; i < ndtab; i++) if (dtab[i].pc < lo || dtab[i].pc >= hi) dtab[j++] = dtab[i];
    ndtab = j;
    j = 0;
    for (uint32_t i = 0; i < ndsym; i++) if (dsyms[i].pc < lo || dsyms[i].pc >= hi) dsyms[j++] = dsyms[i];
    ndsym = j;
}

/* ------------------------------------------------------------------ module identity */
static uint64_t fnv64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }

/* extent of an ELF image: the furthest of its section header table and section contents */
static size_t elf_extent(const uint8_t *d, size_t avail)
{
    if (avail < 52 || memcmp(d, "\177ELF", 4)) return 0;
    uint32_t shoff = be32(d + 32), shentsize = be16(d + 46), shnum = be16(d + 48);
    size_t end = (size_t)shoff + (size_t)shentsize * shnum;
    if (end > avail) return 0;
    for (uint32_t i = 0; i < shnum; i++) {
        const uint8_t *s = d + shoff + i * shentsize;
        if (be32(s + 4) == 8) continue;   /* NOBITS */
        size_t e = (size_t)be32(s + 16) + be32(s + 20);
        if (e > end && e <= avail) end = e;
    }
    return end;
}

static const char *cache_dir(void)
{
    const char *d = getenv("CEDAR_MODCACHE");
    static char b[4096];
    if (d && *d) return d;
    snprintf(b, sizeof b, "/tmp/.cedar-modcache.%u", (unsigned)getuid());
    return b;
}

/* Find KEY in the writable cache or the bundled read-only cache.  On a miss OUT is
   the writable-cache path, which is where translate_module puts the new module. */
static int module_cache_path(char *out, size_t n, const char *key)
{
    snprintf(out, n, "%s/%s.so", cache_dir(), key);
    if (!access(out, R_OK)) return 1;
    const char *b = getenv("CEDAR_MODCACHE_BUNDLED");
    if (b && *b) {
        snprintf(out, n, "%s/%s.so", b, key);
        if (!access(out, R_OK)) return 1;
    }
    snprintf(out, n, "%s/%s.so", cache_dir(), key);
    return 0;
}

/* ------------------------------------------------------------------ registry (shared by VPs) */
static char reg_path[256];
static off_t reg_seen;
static void reg_init(void)
{
    if (!reg_path[0]) snprintf(reg_path, sizeof reg_path, "/tmp/.gvxmods.%d", (int)getpgrp());
}

struct loaded { char key[40]; void *h; const struct rt_modinfo *mi; uint32_t bases[256]; int inuse; };
static struct loaded *mods;
static int nmods, amods;

static const struct rt_modinfo *open_module(const char *key, const uint32_t *bases, int nsec, int *made_new)
{
    char so[512];
    module_cache_path(so, sizeof so, key);
    /* the same module loaded again at other addresses needs its own copy of MODSEC */
    for (int i = 0; i < nmods; i++) {
        if (strcmp(mods[i].key, key)) continue;
        if (!memcmp(mods[i].bases, bases, nsec * 4)) { *made_new = 0; return mods[i].mi; }
    }
    int dup = 0;
    for (int i = 0; i < nmods; i++) if (!strcmp(mods[i].key, key)) dup++;
    char path[600];
    if (dup) {
        snprintf(path, sizeof path, "/tmp/.gvxmod-%d-%s-%d.so", (int)getpid(), key, dup);
        /* (copied here, not with system("cp"): PCR's SIGCHLD handler can reap the child
           first, and system() then fails with ECHILD) */
        int in = open(so, O_RDONLY), out = in < 0 ? -1 : open(path, O_WRONLY | O_CREAT | O_TRUNC, 0700);
        char buf[65536];
        ssize_t k = -1;
        while (out >= 0 && (k = read(in, buf, sizeof buf)) > 0)
            if (write(out, buf, k) != k) { k = -1; break; }
        if (in >= 0) close(in);
        if (out >= 0) close(out);
        if (k) { rt_log("module %s: cannot copy %s to %s: %s", key, so, path, strerror(errno)); return NULL; }
    } else snprintf(path, sizeof path, "%s", so);
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { rt_log("module %s: dlopen failed: %s", key, dlerror()); return NULL; }
    if (dup) unlink(path);
    const struct rt_modinfo *mi = dlsym(h, "gvx_module");
    if (!mi || mi->magic != RT_MODINFO_MAGIC) { rt_log("module %s: no gvx_module descriptor", key); return NULL; }
    if (nmods == amods) { amods = amods ? 2 * amods : 64; mods = realloc(mods, amods * sizeof *mods); }
    struct loaded *L = &mods[nmods++];
    memset(L, 0, sizeof *L);
    snprintf(L->key, sizeof L->key, "%s", key);
    L->h = h; L->mi = mi;
    memcpy(L->bases, bases, nsec * 4);
    *made_new = 1;
    return mi;
}

/* register: fill section bases, add entries and symbols (replacing whatever was there) */
static uint32_t last_ntab;
static int register_module(const char *key, const uint32_t *bases, const uint32_t *sizes, const uint8_t *isexec, int nsec,
                           const char *what)
{
    int made_new;
    const struct rt_modinfo *mi = open_module(key, bases, nsec, &made_new);
    if (!mi) return -1;
    for (int i = 0; i < nsec && i < 256; i++) mi->secbase[i] = bases[i];
    for (int i = 0; i < nsec; i++) if (isexec[i] && sizes[i]) drop_range(bases[i], bases[i] + sizes[i]);
    if (ndtab + mi->ntab > adtab) { adtab = (ndtab + mi->ntab) * 2; dtab = realloc(dtab, adtab * sizeof *dtab); }
    for (uint32_t i = 0; i < mi->ntab; i++) {
        uint32_t s = mi->tab[i].pc;
        dtab[ndtab].pc = bases[s >> 24] + (s & 0xffffff);
        dtab[ndtab].fn = mi->tab[i].fn;
        ndtab++;
    }
    qsort(dtab, ndtab, sizeof *dtab, cmp_ent);
    if (ndsym + mi->nsym > adsym) { adsym = (ndsym + mi->nsym) * 2; dsyms = realloc(dsyms, adsym * sizeof *dsyms); }
    for (uint32_t i = 0; i < mi->nsym; i++) {
        uint32_t s = mi->syms[i].pc;
        if (!mi->syms[i].name || (s >> 24) >= (uint32_t)nsec) continue;
        dsyms[ndsym].pc = bases[s >> 24] + (s & 0xffffff);
        dsyms[ndsym].name = mi->syms[i].name;
        dsyms[ndsym].mod = what;
        ndsym++;
    }
    qsort(dsyms, ndsym, sizeof *dsyms, cmp_sym);
    last_ntab = mi->ntab;
    return 0;
}

/* registry line: key nsec what base:size:exec ... */
static void reg_append(const char *key, const char *what, const uint32_t *bases, const uint32_t *sizes,
                       const uint8_t *isexec, int nsec)
{
    reg_init();
    char line[8192];
    int n = snprintf(line, sizeof line, "%s %d %s", key, nsec, what);
    for (int i = 0; i < nsec && n < (int)sizeof line - 40; i++)
        n += snprintf(line + n, sizeof line - n, " %x:%x:%d", bases[i], sizes[i], isexec[i]);
    line[n++] = '\n';
    int fd = open(reg_path, O_WRONLY | O_APPEND | O_CREAT, 0666);
    if (fd >= 0) { if (write(fd, line, n) != n) {} close(fd); }
    struct stat st;
    if (stat(reg_path, &st) == 0) reg_seen = st.st_size;   /* our own line: already registered */
}

static int reg_sync(void)
{
    reg_init();
    int fd = open(reg_path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= reg_seen) { close(fd); return 0; }
    size_t n = st.st_size - reg_seen;
    char *b = malloc(n + 1);
    ssize_t got = pread(fd, b, n, reg_seen);
    close(fd);
    if (got <= 0) { free(b); return 0; }
    b[got] = 0;
    int added = 0;
    char *save, *line = strtok_r(b, "\n", &save);
    off_t consumed = reg_seen;
    while (line) {
        consumed += strlen(line) + 1;
        char key[64], what[256];
        int nsec, pos;
        if (sscanf(line, "%63s %d %255s%n", key, &nsec, what, &pos) == 3 && nsec > 0 && nsec <= 256) {
            uint32_t bases[256] = {0}, sizes[256] = {0};
            uint8_t ex[256] = {0};
            char *p = line + pos;
            for (int i = 0; i < nsec; i++) {
                unsigned bb, ss; int ee, k;
                if (sscanf(p, " %x:%x:%d%n", &bb, &ss, &ee, &k) != 3) break;
                bases[i] = bb; sizes[i] = ss; ex[i] = ee; p += k;
            }
            if (register_module(key, bases, sizes, ex, nsec, strdup(what)) == 0) added++;
        }
        line = strtok_r(NULL, "\n", &save);
    }
    reg_seen = consumed;
    free(b);
    return added;
}

gfn rt_dyn_lookup(uint32_t pc)
{
    gfn f = ndtab ? dyn_find(pc) : 0;
    if (!f && reg_sync()) f = dyn_find(pc);
    return f;
}


/* ------------------------------------------------------------------ PPCR SunOS a.out loader (Cedar) */
extern const uint32_t rt_nsym;
extern const struct rt_sym rt_syms[];
extern const uint32_t rt_nimp;
extern const struct rt_imp { uint32_t pc; const char *name; } rt_imps[];
static char aout_load_path[4096];

static uint32_t sym_addr(const char *name)
{
    for (uint32_t i = 0; i < rt_nsym; i++) if (!strcmp(rt_syms[i].name, name)) return rt_syms[i].pc;
    return 0;
}

/* At PCR_ILRdrADotOutImpl_Load entry, o1 is the data-source object; +4 is its full pathname. */
void rt_hook_aout_load_entry(CPU *C, uint32_t pc)
{
    (void)pc;
    uint32_t ds = C->w[1];
    aout_load_path[0] = 0;
    if (!ds || !rt_is_mapped(ds, 8)) return;
    uint32_t p = LD32(ds + 4);
    if (!p || !rt_is_mapped(p, 1)) return;
    snprintf(aout_load_path, sizeof aout_load_path, "%s", (const char *)G2H(p));
}

/* At the continuation of the ProcessRelocs call in PCR_ILRdrADotOutImpl_Load.
   PCR_ILRdrADotOutImpl_dataPtr still names the reader's current a.out state:
     +0x0c a.out header copy (text size +0x10, data +0x14, bss +0x18)
     +0x34/+0x3c/+0x44 text/data/bss LoadedSegment objects, whose +0x1c is the base
     (exactly the base ProcessReloc itself uses). */
void rt_hook_aout_loaded(CPU *C, uint32_t pc)
{
    (void)C; (void)pc;
    uint32_t dp = sym_addr("PCR_ILRdrADotOutImpl_dataPtr");
    if (!dp || !rt_is_mapped(dp, 4)) return;
    uint32_t aod = LD32(dp);
    if (!aod || !rt_is_mapped(aod, 0x50) || LD32(aod + 0xc) != 0x01030107u) return;
    uint32_t tsz = LD32(aod + 0x10), dsz = LD32(aod + 0x14), bsz = LD32(aod + 0x18);
    uint32_t tseg = LD32(aod + 0x34), dseg = LD32(aod + 0x3c), bseg = LD32(aod + 0x44);
    if (!tseg || !dseg || !rt_is_mapped(tseg, 0x20) || !rt_is_mapped(dseg, 0x20)) return;
    uint32_t bases[256] = {0}, sizes[256] = {0};
    uint8_t ex[256] = {0};
    bases[1] = LD32(tseg + 0x1c); sizes[1] = tsz; ex[1] = 1;
    bases[2] = LD32(dseg + 0x1c); sizes[2] = dsz;
    if (bseg && rt_is_mapped(bseg, 0x20)) bases[3] = LD32(bseg + 0x1c);
    sizes[3] = bsz;
    if (!bases[1] || !bases[2]) return;
    rt_log("aout module relocated: %s text %08x+%x data %08x+%x bss %08x+%x first %08x",
           aout_load_path[0] ? aout_load_path : "?", bases[1], sizes[1], bases[2], sizes[2],
           bases[3], sizes[3], rt_is_mapped(bases[1], 4) ? LD32(bases[1]) : 0);
    if (!aout_load_path[0]) return;
    char hp[PATH_MAX];
    const char *hpath = rt_hpath(aout_load_path, hp, sizeof hp);
    int fd = open(hpath, O_RDONLY);
    if (fd < 0) { rt_log("aout module load: cannot open %s: %s", hpath, strerror(errno)); return; }
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0) { close(fd); return; }
    uint8_t *d = malloc(st.st_size);
    ssize_t got = d ? read(fd, d, st.st_size) : -1;
    close(fd);
    if (got != st.st_size) { free(d); return; }
    const char *bn = strrchr(aout_load_path, '/');
    rt_module_register_image(d, st.st_size, bases, sizes, ex, 4, bn ? bn + 1 : aout_load_path);
    free(d);
}

/* ------------------------------------------------------------------ loader hook */
/* translate a module that is not in the cache yet (ahead-of-time translation, done once) */
static int translate_module(const char *elfpath, long off, size_t size, const char *key)
{
    const char *tool = getenv("CEDAR_MODPORT");
    if (!tool || !*tool || access(tool, X_OK)) { rt_log("module %s: not translated and CEDAR_MODPORT is not a translator", key); return -1; }
    char out[512];
    snprintf(out, sizeof out, "%s/%s.so", cache_dir(), key);
    rt_log("module %s: translating %s (offset %ld, %zu bytes) -> %s", key, elfpath, off, size, out);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t p = fork();
    if (p == 0) {
        char o[32], s[32];
        snprintf(o, sizeof o, "%ld", off); snprintf(s, sizeof s, "%zu", size);
        /* keep the translator's output out of the guest's descriptors and logs */
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); }
        if (rt_logf) dup2(fileno(rt_logf), 2);   /* translator diagnostics go to the runtime log */
        extern char **environ;
        char *const argv[] = {(char *)tool, (char *)"module", (char *)elfpath, o, s, out, NULL};
        execve(tool, argv, environ);
        _exit(127);
    }
    int st = 0;
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) {}
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    if (!WIFEXITED(st) || WEXITSTATUS(st)) { rt_log("module %s: translation failed (status %#x, %.1fs)", key, st, dt); return -1; }
    rt_log("module %s: translated in %.1fs", key, dt);
    return 0;
}

/* Register an ELF relocatable image already placed in guest memory by a loader (PCR's or a
   native host's): bases[i] is where section i lives.  Translates it on first use. */
int rt_module_register_image(const uint8_t *img, size_t n, const uint32_t *bases, const uint32_t *sizes,
                             const uint8_t *isexec, int nsec, const char *name)
{
    char key[40];
    snprintf(key, sizeof key, "%016llx-%zx", (unsigned long long)fnv64(img, n), n);
    char so[512];
    if (!module_cache_path(so, sizeof so, key)) {
        char tmp[] = "/tmp/.gvxmodimg-XXXXXX";
        int fd = mkstemp(tmp);
        if (fd < 0) return -1;
        int ok = write(fd, img, n) == (ssize_t)n;
        close(fd);
        int r = ok ? translate_module(tmp, 0, n, key) : -1;
        unlink(tmp);
        if (r) { rt_log("module %s (%s): no native code", name, key); return -1; }
    }
    reg_sync();
    if (register_module(key, bases, sizes, isexec, nsec, strdup(name))) return -1;
    reg_append(key, name, bases, sizes, isexec, nsec);
    rt_log("module registered: %s [%s], %u entries", name, key, last_ntab);
    return 0;
}

/* Called at the continuation of "call XR_ILElfRelocate" in XR_IncrementalLoadELF:
   %i0 is the ELF reader state: +0x40 ilfe, +0x44 error, +0x90 ehdr copy, +0x94 section
   headers, +0x98 per-section {addr, kind}.  ilfe: +8 fName, +0xc fOffset, +0x14 fSize. */
void rt_hook_il_loaded(CPU *C, uint32_t pc)
{
    (void)pc;
    uint32_t rs = C->w[16];
    if (!rs || LD32(rs + 0x44)) return;          /* relocation failed: nothing to register */
    uint32_t ilfe = LD32(rs + 0x40), ehdr = LD32(rs + 0x90), shdr = LD32(rs + 0x94), secs = LD32(rs + 0x98);
    uint32_t fname = LD32(ilfe + 8), foff = LD32(ilfe + 0xc), fsize = LD32(ilfe + 0x14);
    int nsec = LDU16(ehdr + 0x30);
    if (nsec > 256) nsec = 256;
    char pb[4096];
    const char *gpath = fname ? (const char *)G2H(fname) : "?";
    const char *hpath = rt_path(fname, pb, sizeof pb);
    uint32_t bases[256] = {0}, sizes[256] = {0};
    uint8_t ex[256] = {0};
    for (int i = 0; i < nsec; i++) {
        uint32_t sh = shdr + 0x28 * i;
        uint32_t flags = LD32(sh + 8);
        sizes[i] = LD32(sh + 0x14);
        ex[i] = (flags & 4) && LD32(sh + 4) != 8;
        bases[i] = (flags & 2) ? LD32(secs + 8 * i) : 0;
    }
    /* identify the module by its bytes */
    int fd = open(hpath, O_RDONLY);
    if (fd < 0) { rt_log("module load: cannot open %s: %s", hpath, strerror(errno)); return; }
    struct stat st;
    fstat(fd, &st);
    size_t avail = st.st_size > foff ? st.st_size - foff : 0;
    if (fsize && fsize < avail && fsize >= 52) avail = fsize;
    uint8_t *d = malloc(avail ? avail : 1);
    ssize_t got = pread(fd, d, avail, foff);
    close(fd);
    size_t n = got > 0 ? elf_extent(d, got) : 0;
    if (!n) { rt_log("module load: %s+%u is not a readable ELF image", hpath, foff); free(d); return; }
    char key[40];
    snprintf(key, sizeof key, "%016llx-%zx", (unsigned long long)fnv64(d, n), n);
    free(d);
    char so[512];
    if (!module_cache_path(so, sizeof so, key) && translate_module(hpath, foff, n, key)) {
        rt_log("module load: NO NATIVE CODE for %s (%s); calls into it will fail", gpath, key);
        return;
    }
    char what[256];
    const char *bn = strrchr(gpath, '/');
    snprintf(what, sizeof what, "%s", bn ? bn + 1 : gpath);
    reg_sync();   /* keep registration order identical in every process */
    if (register_module(key, bases, sizes, ex, nsec, strdup(what))) {
        rt_log("module load: registering %s (%s) failed", gpath, key);
        return;
    }
    reg_append(key, what, bases, sizes, ex, nsec);
    uint32_t tb = 0, tsz = 0;
    for (int i = 0; i < nsec; i++) if (ex[i] && sizes[i]) { tb = bases[i]; tsz = sizes[i]; break; }
    rt_log("module loaded: %s [%s] text %08x+%x, %u entries", gpath, key, tb, tsz, last_ntab);
}
