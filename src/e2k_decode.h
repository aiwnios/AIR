#ifndef AIR_E2K_DECODE_H
#define AIR_E2K_DECODE_H
#include <stddef.h>
#include <stdint.h>

/* Internal read-only disassembly bridge. The flat word layout is shared with
 * Aiwnios compiler/holyc/asm/UAsmE2K.HC, not the C compiler's bitfield/struct ABI. No address
 * obtained from the instruction is dereferenced, including literal pointers. */
enum {
  AIR_E2K_DEC_HS, AIR_E2K_DEC_SS, AIR_E2K_DEC_CS0, AIR_E2K_DEC_CS1,
  AIR_E2K_DEC_WD, AIR_E2K_DEC_NOPS, AIR_E2K_DEC_IPD, AIR_E2K_DEC_CHANNELS,
  AIR_E2K_DEC_FLAGS, AIR_E2K_DEC_PREP, AIR_E2K_DEC_CT, AIR_E2K_DEC_COND,
  AIR_E2K_DEC_DELTA, AIR_E2K_DEC_BN, AIR_E2K_DEC_WBS, AIR_E2K_DEC_ALES,
  AIR_E2K_DEC_HEADER = 16, AIR_E2K_DEC_STRIDE = 8, AIR_E2K_DEC_WORDS = 64
};
enum {
  AIR_E2K_D_WD = 1, AIR_E2K_D_BN = 2, AIR_E2K_D_DISP = 4,
  AIR_E2K_D_SDISP = 8, AIR_E2K_D_RETURN = 16, AIR_E2K_D_MOVTD = 32,
  AIR_E2K_D_CT = 64, AIR_E2K_D_CALL = 128, AIR_E2K_D_IBRANCH = 256,
  AIR_E2K_D_MAS = 512, AIR_E2K_D_SS = 1024, AIR_E2K_D_UNKNOWN = 2048,
  AIR_E2K_D_PREF = 4096, AIR_E2K_D_LDISP = 8192, AIR_E2K_D_WAIT = 16384,
  AIR_E2K_D_PLS = 32768, AIR_E2K_D_APB = 65536, AIR_E2K_D_BAP = 131072,
  AIR_E2K_D_MOVA = 262144
};
enum {
  AIR_E2K_DEC_NAME, AIR_E2K_DEC_ATTR, AIR_E2K_DEC_DST, AIR_E2K_DEC_SRC1,
  AIR_E2K_DEC_SRC2, AIR_E2K_DEC_VALUE, AIR_E2K_DEC_PRED, AIR_E2K_DEC_ALS
};
enum {
  AIR_E2K_D_LOAD = 1, AIR_E2K_D_STORE = 2, AIR_E2K_D_NARROW = 4,
  AIR_E2K_D_UNARY = 8, AIR_E2K_D_EXT = 16, AIR_E2K_D_CMP = 32,
  AIR_E2K_D_MERGE = 64, AIR_E2K_D_SM = 128, AIR_E2K_D_CTPR = 256,
  AIR_E2K_D_IP = 512, AIR_E2K_D_MAS_SHIFT = 10,
  /* Width belongs to the operand, not to the register code. For stores
   * DST is the stored datum (src3); the two address operands are D. */
  AIR_E2K_D_DST_QP = 1 << 17, AIR_E2K_D_SRC1_D = 1 << 18,
  AIR_E2K_D_SRC2_D = 1 << 19, AIR_E2K_D_DST_D = 1 << 20,
  AIR_E2K_D_SRC2_QP = 1 << 21, AIR_E2K_D_SRC1_QP = 1 << 22, AIR_E2K_D_ALES_SHIFT = 32
};

/* Return byte length or zero for truncated/inconsistent input. A complete
 * but unrecognized syllable has its raw bits and a NULL mnemonic. The HC
 * caller owns at least AIR_E2K_DEC_WORDS writable words; names are static. */
size_t air_e2k_decode(const uint8_t *pc, size_t available, uint64_t *out);
#endif
