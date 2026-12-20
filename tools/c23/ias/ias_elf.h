#ifndef AIR_C23_IAS_ELF_H
#define AIR_C23_IAS_ELF_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Borrowed inputs; all section and symbol indices are zero-based. Use ELF
   constants from <elf.h>. Pass NULL data for NOBITS. Sizes are bytes. */
struct IasElfSection {
    const char *name;
    uint32_t type;
    uint64_t flags, align, entsize;
    const unsigned char *data;
    uint64_t size;
};
enum { IAS_ELF_UNDEF = -1, IAS_ELF_ABS = -2, IAS_ELF_COMMON = -3 };
struct IasElfSymbol {
    const char *name;
    int32_t section;
    uint8_t bind, type, visibility;
    uint64_t value, size;
};
struct IasElfReloc {
    uint32_t section, symbol, type;
    uint64_t offset;
    int64_t addend;
};
/* Write one AMD64 ELF64 ET_REL to a fresh binary stream; no seeking. 0 on
   success, -1 + diagnostic on failure. Caller must check fclose as usual.
   Emit .note.GNU-stack and any STT_SECTION relocation targets explicitly.
   STT_SECTION may use a NULL or empty name. Generated tables belong to the
   writer, including relas, local-before-global symbols, and both strtabs. */
int ias_elf_write(FILE *out, const struct IasElfSection *secs, size_t ns,
                  const struct IasElfSymbol *syms, size_t ny,
                  const struct IasElfReloc *rels, size_t nr,
                  char *error, size_t cap);
#endif
