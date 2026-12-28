#ifndef AIR_ASSEMBLAIR_X64_ENCODE_H
#define AIR_ASSEMBLAIR_X64_ENCODE_H
#include <stdbool.h>
#include <stdint.h>
#include "../../include/air/x64_addr16.h"
#include "../../include/air/x64_mem_fields.h"
struct AssemblairInsn;
struct AssemblairSymbol;

/* Target fixups, not host or object-format constants. The ELF sink translates
 * them to its relocation numbers; raw/JIT tools do not require ELF headers. */
typedef enum { AIR_X64_NO_FIXUP, AIR_X64_PC32, AIR_X64_PLT32,
               AIR_X64_ABS32S, AIR_X64_ABS32, AIR_X64_ABS64, AIR_X64_TPOFF32, AIR_X64_GOTPCREL } AirX64FixupKind;
typedef struct {
  unsigned char bytes[15];
  unsigned size;
  AirX64FixupKind fixup_kind;
  unsigned reloc_offset;
  long long addend;
  char symbol[256];
} AirIasX64Insn;

/* Parsed single-instruction operand handed from text frontends to the shared
 * x86-64 encoding kernels. */
typedef struct {
  enum { AIR_X64_OP_OTHER, AIR_X64_OP_REG, AIR_X64_OP_MEM, AIR_X64_OP_IMM,
         AIR_X64_OP_SYMBOL, AIR_X64_OP_ST, AIR_X64_OP_HIGH8, AIR_X64_OP_MASK, AIR_X64_OP_MMX } kind;
  int n, width, base, index, shift, rip, plt, indirect;
  uint64_t val;
  unsigned char segment, addr32, tpoff;
  unsigned char vector_index_width, gotpcrel;
  unsigned disp_bytes; /* 0 is the legacy/automatic ModR/M selection. */
  char sym[256];
} AirX64Operand;

/* The eight resolved USE16 address forms supported by the HolyC assembler.
 * Returns length 1..3, including the ModR/M; -1 leaves both outputs intact.
 * dst and disp_size may independently be NULL (sizing-only). No opcode,
 * prefix or relocation is emitted; the instruction caller owns those. */
int air_ias_x86_addr16(const AirX86Addr16 *addr, unsigned char *dst, int64_t *disp_size);
unsigned air_ias_x86_encode_address(const AirX86ResolvedAddr *addr, unsigned char dst[6]);

/* Look up only verified vector encodings. Width 0 probes for a known mnemonic;
 * use its exact XMM/YMM/ZMM width before building a typed instruction. The token
 * register probe is dialect-neutral: callers strip any required '%' sigil. */
/* Find the opcode's first non-legacy-prefix byte. */
unsigned air_x64_legacy_prefix_count(const AirIasX64Insn *insn);
unsigned air_x64_header_form(const char *name, bool fold);
unsigned air_x64_select_header_form(const char *name, bool fold, const struct AssemblairInsn *insn);
unsigned air_x64_round_mode(const char *token);
unsigned air_x64_mask_form(const char *mnemonic, bool fold);
unsigned air_ias_x64_vector_form(const char *mnemonic, unsigned width, bool fold);
/* After parsing, select by exact register/memory roles, not just mnemonic and width. */
unsigned air_ias_x64_select_vector_form(const char *mnemonic, bool fold, const struct AssemblairInsn *insn);
/* Native HolyC admission for VEX-only multi-operand forms. Bit N denotes
 * a generated VEX arity N with a possible memory or immediate operand. */
unsigned air_ias_x64_vex_operand_arities(const char *mnemonic);
unsigned air_ias_x64_select_vex_form(const char *mnemonic, const struct AssemblairInsn *insn);
bool air_ias_x64_vector_register(const char *token, bool fold, unsigned *num, unsigned *width);
/* Strip only a valid EVEX operand decoration; its index is checked against the
 * generated vector descriptor after all operands have been parsed. */
bool air_ias_x64_vector_decorate(char *token, bool att, unsigned arg, struct AssemblairInsn *insn);

/* Typed subset, sharing the same encoding kernels and relocation finalizer.
 * No text parser is used. Validation checks shape/name, not immediate fit.
 * The typed encoder leaves *out unchanged unless it returns 1. */
bool air_ias_x64_typed_shape(const struct AssemblairInsn *insn);
int air_ias_x64_encode_typed(const struct AssemblairInsn *insn, AirIasX64Insn *out);
/* The native HolyC adapter accepts only verified, three-register VEX forms.
 * A width of zero with NULL output queries membership by mnemonic instead.
 * Otherwise registers is the packed three-nibble Intel-order operand list. */
int air_ias_x64_encode_vex_rrr(const char *mnemonic, unsigned width,
                               unsigned registers, AirIasX64Insn *out);
/* Cross-check the selected guest row against an admitted native form, then
 * use the common emitter. GPR numbers 4..7 may carry bit 4 for AH..BH.
 * Return 1 on success, 0 to retain legacy selection, -1 for high8/REX.
 * Non-high8 byte rows optionally retain the guest's redundant REX.W. */
int air_ias_x64_encode_plain_rr(const char *mnemonic, unsigned opcode,
                                bool reg_is_dst, unsigned width,
                                unsigned dst, unsigned src, bool guest_byte_rex_w,
                                AirIasX64Insn *out);
/* Emit a selected plain legacy group RI row through its checked generated
 * fields. This accepts the signed fixed-operand contract, not symbols,
 * accumulator aliases, memory, or low-byte/immediate-size guessing. */
int air_ias_x64_encode_group_ri(const char *mnemonic, unsigned opcode,
                                unsigned group, unsigned width, unsigned dst,
                                int64_t value, AirIasX64Insn *out);
/* Forced-near symbolic branch: condition codes 0..15, or JMP/CALL.
 * The optional REX.W is a compatibility constraint. The shared encoder
 * reports its effect on size/fixup offset; default clients stay canonical. */
enum { AIR_X64_BRANCH_JMP = 16, AIR_X64_BRANCH_CALL = 17 };
bool air_x64_direct_branch_has_near(const char *mnemonic);
int air_ias_x64_encode_symbol_branch(const struct AssemblairSymbol *target,
                                     unsigned branch, bool rex_w, AirIasX64Insn *out);

/* Shared text-frontend kernels used by the AT&T parser in ias_x64.c.
 * air_x64_encode_prefix_string returns -1 if prefix_name is not a prefix
 * mnemonic, 0 if body_name is not an admitted string op, or 1 on success. */
int air_x64_encode_prefix_string(const char *prefix_name, const char *body_name,
                                 AirIasX64Insn *out);
int air_x64_encode_text_ops(const char *mnemonic, const AirX64Operand *args,
                            int count, AirIasX64Insn *out);
#endif
