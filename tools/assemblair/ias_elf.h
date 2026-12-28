#ifndef AIR_C23_IAS_ELF_H
#define AIR_C23_IAS_ELF_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Borrowed inputs; all section and symbol indices are zero-based. Use the
   AMD64 ELF constants. Pass NULL data for NOBITS. Sizes are bytes. */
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
    /* Field width recorded by the producer; 0 when the relocation has no
       in-section field (R_RISCV_ALIGN) or the producer did not say. */
    uint8_t width;
};
struct IasElfTarget {
    uint16_t machine;     /* EM_X86_64, EM_AARCH64, or EM_RISCV */
    uint8_t osabi;        /* ELFOSABI_NONE (0) */
    uint8_t abi_version;  /* 0 */
    uint32_t flags;       /* 0 for x86-64/AArch64; EF_RISCV_* ABI flags for RV64 */
};
/* Each member's signature references one defined symbol. Relocation
   sections of grouped members join the same COMDAT in the writer. */
struct IasElfGroupMember { uint32_t section, signature; };
int ias_elf_write_groups(FILE *out,const struct IasElfTarget *target,
                     const struct IasElfSection *secs,size_t ns,
                     const struct IasElfSymbol *syms,size_t ny,
                     const struct IasElfReloc *rels,size_t nr,
                     const struct IasElfGroupMember *members,size_t nmembers,
                     char *error,size_t cap);
/* Write one little-endian ELF64 ET_REL for the requested target to a fresh
   binary stream; no seeking. 0 on success, -1 + diagnostic on failure. Caller
   must check fclose as usual. Supported relocation types per target:
     - EM_X86_64: static AMD64 relocation set (unchanged)
     - EM_AARCH64: R_AARCH64_JUMP26, R_AARCH64_CALL26
     - EM_RISCV: R_RISCV_JAL
   All other relocation types and targets are rejected. */
int ias_elf_write_ex(FILE *out, const struct IasElfTarget *target,
                     const struct IasElfSection *secs, size_t ns,
                     const struct IasElfSymbol *syms, size_t ny,
                     const struct IasElfReloc *rels, size_t nr,
                     char *error, size_t cap);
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
