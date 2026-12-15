/* aout2elf.h - SunOS/SPARC a.out relocatables as ELF32 for translation */
#ifndef CEDAR_AOUT2ELF_H
#define CEDAR_AOUT2ELF_H
#include <stddef.h>
#include <stdint.h>

int aout_is(const uint8_t *d, size_t n);
int aout_exec_is(const uint8_t *d, size_t n);
uint8_t *aout2elf(const uint8_t *d, size_t n, size_t *outn);
uint8_t *aoutexec2elf(const uint8_t *d, size_t n, size_t *outn);

#endif
