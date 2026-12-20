#ifndef AIR_C23_IAS_X64_H
#define AIR_C23_IAS_X64_H
/* Encodes one AT&T instruction. The caller handles labels, comments, sections,
 * and numeric-local reference scoping. Offsets are relative to bytes[0].
 * Return: 1 success, 0 outside implemented subset, -1 malformed input.
 * Do not consume any output unless the return value is 1. */
typedef struct {
  unsigned char bytes[15];
  unsigned size, reloc_type, reloc_offset;
  long long addend;
  char symbol[256];
} AirIasX64Insn;
int air_ias_x64_encode(const char *insn, AirIasX64Insn *out);
#endif
