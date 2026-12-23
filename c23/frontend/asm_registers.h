#ifndef AIR_C23_ASM_REGISTERS_H
#define AIR_C23_ASM_REGISTERS_H
#include <stdbool.h>

/* Bits use architectural GPR order. Flags consumers are currently rejected,
   not treated as an implicit live-in from either C or a prior fragment. */
typedef struct {
  unsigned inputs, writes;
  bool writes_flags;
} AsmRegisterEffects;

/* Recognize a closed subset of authored AT&T templates. This does not
   validate encodings or compiler-selected operand homes; the caller must
   still assemble the accepted template and verify relocations/layout. */
bool fe_asm_register_effects(const char *text, bool extended, AsmRegisterEffects *out);
#endif
