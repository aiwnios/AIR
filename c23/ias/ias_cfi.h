#ifndef AIR_C23_IAS_CFI_H
#define AIR_C23_IAS_CFI_H
#include <stddef.h>
#include <stdint.h>

struct IasCfi;
/* One relocation in the generated .eh_frame. offset is within .eh_frame and
   addend is the code-relative value the linker combines with the code
   section symbol. type is an ELF relocation number for the target. */
struct IasCfiReloc {
    uint32_t code_section;
    uint64_t offset;
    int32_t addend;
    uint32_t type;
};

struct IasCfi *ias_cfi_new(void);
/* Select the output target before the first .cfi_startproc. The default is
   x86-64. It controls the CIE register/alignment fields and FDE relocations. */
void ias_cfi_set_target(struct IasCfi *cfi, int machine);
void ias_cfi_free(struct IasCfi *cfi);
/* Pass the complete directive spelling, operands without trailing comments,
   the zero-based section, and the current code offset. Returns 0 (accepted),
   1 (unsupported), or -1 (invalid/resource failure). Do not continue after a
   nonzero return. Optional error points to a static diagnostic. */
int ias_cfi_apply(struct IasCfi *cfi, const char *directive, const char *args,
                  uint32_t section_index, uint64_t code_offset,
                  const char **error);
/* Borrowed views retained until free. A NULL state emits nothing. Caller
   appends nonempty output as .eh_frame, SHT_PROGBITS | SHF_ALLOC, align 8. */
int ias_cfi_finish(struct IasCfi *cfi, const unsigned char **bytes, size_t *size,
                   const struct IasCfiReloc **relocs, size_t *num_relocs,
                   const char **error);
#endif
