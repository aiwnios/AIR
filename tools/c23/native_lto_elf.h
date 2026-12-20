#ifndef AIR_C23_NATIVE_LTO_ELF_H
#define AIR_C23_NATIVE_LTO_ELF_H

#define AIR_FULL_ELF_SECTION ".air.full.cir"
#define AIR_FULL_ELF_MAX (8u*1024u*1024u+24u)
#define AIR_FULL_ELF_STAMP_SECTION ".air.full.stamp"
#define AIR_FULL_ELF_STAMP_SIZE 32u

/* Diagnostics have static storage. The placeholder and input to seal are
 * private scratch files. Extraction copies CIR out of a verified snapshot.
 * This checksum detects stale/modified wrappers; it is not authentication. */
const char *air_lto_elf_placeholder(const char *dst);
const char *air_lto_elf_seal(const char *obj);
const char *air_full_elf_extract(const char *src, const char *dst);

#endif
