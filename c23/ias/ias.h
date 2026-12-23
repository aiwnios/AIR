#ifndef AIR_C23_IAS_H
#define AIR_C23_IAS_H
#include <stdio.h>
enum {
  AIR_IAS_KEEP_LOCALS = 1u,
  /* Only the inline verifier's disposable measurement object, never final
     assembly. */
  AIR_IAS_MEASURE_SIDE_DATA = 2u,
  /* Output ISA.  The text is AIR's own assembly in every case; this selects
     the ELF machine, header flags and relocation vocabulary. */
  AIR_IAS_TARGET_MASK = 0x300u,
  AIR_IAS_TARGET_X64 = 0,
  AIR_IAS_TARGET_AARCH64 = 1u << 8,
  AIR_IAS_TARGET_RV64 = 2u << 8
};
/* No output is written before parsing and local resolution succeed. 0: OK,
 * 1: a construct is not implemented, -1: malformed input or I/O error. */
int air_ias_assemble(FILE *in, FILE *out, const char *input_name,
                     unsigned flags, char *error, size_t error_cap);
#endif
