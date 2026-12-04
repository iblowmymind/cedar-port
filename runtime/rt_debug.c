/*
 * rt_debug.c - developer aids that run guest code under controlled conditions.
 *
 * GVX_PRECALL="fn(arg,...);fn2(...)"   call guest functions before the program's entry
 *     point and log their results; with GVX_PRECALL_EXIT=1 the process exits afterwards.
 *     Arguments: decimal or 0x-hex integers, "strings" (copied to the guest heap),
 *     @symbol (address of a guest symbol), d<number> (a double, occupying two argument
 *     words as in the SPARC calling convention).  Arguments past the sixth are passed on
 *     the stack at %sp+92 as the ABI requires.
 * Used for example to exercise FLEXlm's lm_init/lm_checkout inside gvx.initiator.
 */
#include "host.h"
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <unistd.h>

extern const uint32_t rt_nsym;
extern const struct rt_sym rt_syms[];
uint32_t rt_gmalloc(uint32_t n);

static uint32_t sym_addr(const char *n)
{
    for (uint32_t i = 0; i < rt_nsym; i++) if (!strcmp(rt_syms[i].name, n)) return rt_syms[i].pc;
    return 0;
}

static int parse_args(char *s, uint32_t *w, int max)
{
    int n = 0;
    while (*s && n < max) {
        while (isspace((unsigned char)*s) || *s == ',') s++;
        if (!*s) break;
        if (*s == '"') {
            char *e = strchr(s + 1, '"');
            if (!e) break;
            *e = 0;
            uint32_t g = rt_gmalloc(strlen(s + 1) + 1);
            strcpy((char *)G2H(g), s + 1);
            w[n++] = g;
            s = e + 1;
            continue;
        }
        char *e = s;
        while (*e && *e != ',') e++;
        char c = *e; *e = 0;
        if (*s == '@') w[n++] = sym_addr(s + 1);
        else if (*s == 'd') {
            union { double d; uint64_t u; } v = {.d = strtod(s + 1, NULL)};
            w[n++] = (uint32_t)(v.u >> 32);
            if (n < max) w[n++] = (uint32_t)v.u;
        } else w[n++] = (uint32_t)strtoul(s, NULL, 0);
        *e = c;
        s = e;
    }
    return n;
}

void rt_precall(CPU *C)
{
    const char *spec = getenv("GVX_PRECALL");
    if (!spec || !*spec) return;
    char *buf = strdup(spec), *save;
    for (char *call = strtok_r(buf, ";", &save); call; call = strtok_r(NULL, ";", &save)) {
        while (isspace((unsigned char)*call)) call++;
        char *lp = strchr(call, '('), *rp = strrchr(call, ')');
        if (!lp || !rp) { rt_log("precall: bad syntax '%s'", call); continue; }
        *lp = 0; *rp = 0;
        uint32_t fn = sym_addr(call);
        if (!fn) { rt_log("precall: unknown function %s", call); continue; }
        uint32_t a[16] = {0};
        int n = parse_args(lp + 1, a, 16);
        uint32_t sp0 = C->w[6];
        uint32_t sp = (sp0 - 256) & ~7u;
        C->w[6] = sp;
        for (int i = 6; i < n; i++) ST32(sp + 92 + 4 * (i - 6), a[i]);
        uint32_t r = rt_call_guest(C, fn, n < 6 ? n : 6, a[0], a[1], a[2], a[3], a[4], a[5]);
        C->w[6] = sp0;
        rt_log("precall %s(%s) = %#x (%d)", call, lp + 1, r, (int32_t)r);
        fprintf(stderr, "precall %s = %#x (%d)\n", call, r, (int32_t)r);
    }
    free(buf);
    if (getenv("GVX_PRECALL_EXIT")) { fflush(NULL); _exit(0); }
}
