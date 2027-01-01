#ifndef AIR_C23_ASM_AIR_H
#define AIR_C23_ASM_AIR_H
#include "fe.h"
#include "air/ir.h"
/* The typed CIR provides values/addresses. This is native x86-64 lowering:
 * no AST, LLVM representation, third-party frontend or host C codegen. */
enum { AIR_ASM_MAX_OPS=30 };
typedef struct {
  const char *name,*constraint,*fixed_register;
  const char *symbol,*frame_symbol; int64_t addend;
  unsigned bits,object; /* CIR address identity for shared register operands */
  bool output,addressable,integer_const,is_unsigned,stack_pointer,integer_type,vector_xmm;
  uint64_t imm;
} AirCAsmOperand;
typedef enum { ASM_IMMEDIATE,ASM_REGISTER,ASM_MEMORY,ASM_FRAME_MEMORY,ASM_ADDRESS,ASM_SYMBOL,ASM_FLAG,ASM_XMM_VECTOR } AirCAsmLocation;
typedef struct {
  AirCAsmLocation loc;
  int pin; /* physical AIR register; load address for memory or value for register */
  unsigned xmm; /* reserved native scratch XMM for a 128-bit vector operand */
  bool load_input,read_output;
  const char *setcc; /* generated mnemonic, not an authored text operand */
} AirCAsmBinding;
typedef struct {
  unsigned nops, pin_mask;
  unsigned code_alignment; /* power of two if the code needs a placement phase */
  bool has_side_section,has_symbol_directive;
  bool memory_clobber,flags_clobber; /* authored "memory"/"cc" clobbers */
  int successor_pin; /* -1 for ordinary inline assembly; otherwise dispatch ordinal */
  AirCAsmBinding operands[AIR_ASM_MAX_OPS];
  const char *text; /* assembler spelling, for -S at the raw relocation site */
  const char *cfi_text; /* only if generated frame-safe SETcc suffix omitted */
  const unsigned char *bytes; size_t length;
  void *measurement; /* private pending GAS input for phase-sensitive code */
} AirCAsmPlan;
bool fe_asm_cfi_opaque_data(const char *text);
bool fe_asm_valid_gpr(const char *name);
const char *fe_asm_att_template(SrcLoc loc,const char *pattern);
bool fe_asm_flag_constraint(const char *constraint);
void fe_asm_check_flag_output(SrcLoc loc,const char *constraint,Type *type);
/* Write GAS-compatible fixed near-branch spellings for native IAS-measured
 * spans; keep literals, labels, comments and indirect branches unchanged. */
void fe_asm_write_native_text(FILE *out,const char *text);
AirCAsmPlan fe_asm_plan(SrcLoc loc,const char *pattern,bool extended,
  const AirCAsmOperand *ops,unsigned nops,const Strs *clobbers,const Strs *labels,unsigned site_id,const char *active_section,
  bool fixed_address,bool spelling_only);
/* Publish only complete, byte-verified physical integer-only contracts.
 * The raw descriptor already carries authored memory/flags metadata and
 * encoded bytes. Failure leaves it untouched for the opaque path. */
bool fe_asm_publish_contract(const AirCAsmPlan *,const AirCAsmOperand *,const Strs *,AirRawAsm *);
void fe_asm_measure_at(const AirCAsmPlan *,size_t function_offset,
  const unsigned char **bytes,unsigned *length);
#endif
