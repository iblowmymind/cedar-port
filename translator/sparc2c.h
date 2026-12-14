/*
 * sparc2c.h - the static translator from SPARC V8 (Solaris) ELF code to portable C.
 *
 * Each code region (delimited by symbols) becomes a C function
 *
 *     uint32_t F_<addr>(CPU *C, uint32_t ep)
 *
 * which starts executing at guest address `ep` (any registered entry of the region) and
 * returns the guest address control leaves to.  A `call` becomes a native C call followed
 * by a check that the callee returned to the call's continuation (pc+8, or pc+12 for
 * struct-returning calls); otherwise the returned PC is propagated upward to the
 * dispatcher.  This keeps setjmp/longjmp, PCR thread switches and setcontext exact
 * without any run-time code generation.
 *
 * An executable is translated at its link addresses.  A relocatable (a PCR loadable module)
 * gets the synthetic address range (i << 24) .. (i << 24) + size for
 * every allocated section i; the generated code maps a synthetic address to the real one
 * through the per-section base table MODSEC[] that the runtime fills in when the loader has
 * placed the module, and reads relocated instruction fields back from the patched
 * instruction at run time.
 */
#ifndef GVX_SPARC2C_H
#define GVX_SPARC2C_H
#include <stdint.h>
#include <stdio.h>

struct s2c_hook { uint32_t addr; const char *fn; };

struct s2c_opts {
    int object;                 /* a relocatable (module) rather than an executable */
    int max_per_file;           /* instructions per generated C file (default 40000) */
    const struct s2c_hook *hooks;   /* extra hooks: a function called at a labelled address */
    int nhooks;
    FILE *log;                  /* progress lines (NULL: none) */
};

/* Translate the ELF file `elf` (or `size` bytes at `data`, then `elf` only names it) into
   OUTDIR: f0000.c ..., decls.h, table.c (and modhdr.h for a relocatable; meta.json for an
   executable).  Files whose content is unchanged are not rewritten.  0, or -1 with a
   message in `err`. */
int sparc2c(const char *elf, const uint8_t *data, size_t size, const char *outdir,
            const struct s2c_opts *o, char *err, size_t errlen);

#endif
