#ifndef AIR_ASSEMBLAIR_HOLYC_HOST_H
#define AIR_ASSEMBLAIR_HOLYC_HOST_H
#include <stdint.h>
/* Private native bridge for compiler/holyc/asm/AsmX64.HC. Each resolved argument is six
 * signed 64-bit words: kind, width, register/base, index, scale, value.
 * dst initially contains the selected legacy sizing-pass bytes.
 * Returns zero without changing dst if the legacy encoder must handle it. */
int64_t assemblair_holyc_host(const char *mnemonic, int64_t count, const int64_t *args,
                             int64_t selected_size, unsigned char *dst, int64_t capacity,
                             int64_t *checked_row);
/* A checked row contains one eight-byte mnemonic, arity and two packed operands. */
int64_t assemblair_holyc_verify(const int64_t *masks, const int64_t *rows, int64_t count);
/* Same check with an explicit 16-bit XMM clobber mask, for a frontend that
 * can describe vector writes. The six-word masks array keeps its meaning. */
int64_t assemblair_holyc_verify_fpr(const int64_t *masks, const int64_t *rows,
                                    int64_t count, int64_t fpr_clobbers);
/* Default-contract check for an inline block: infer the masks from the typed
 * instructions and check the block against them. Returns the AssemblairContract
 * status (0 = OK) or -1 if the text cannot be parsed. out receives
 * [gpr_inputs, gpr_outputs, gpr_full_written, flags_inputs, flags_written,
 *  flags_defined, memory, issue_instruction, fpr_written]. */
int64_t assemblair_holyc_inline_check(int dialect, const char *src, int64_t src_len,
                                      int64_t *out);
/* Unified inline-asm bridge for HolyC host code: parses under the requested
 * AssemblairInlineDialect (0=HOLYC, 1=GNU, 2=HOLYC_EXT), unifies HolyC
 * reg/noreg variable hints, emits bytes via AIR's X64Stream emitter, and
 * optionally writes 8 summary words to out_effects_words:
 * [reads_gpr, writes_gpr, clobbers_gpr, reads_fpr, writes_fpr, clobbers_fpr,
 *  flags_bits (bit0=read,1=write,2=rmem,3=wmem,4=vol,5=cf,6=opaque,7=barrier),
 *  spill_required_mask]. Returns emitted byte count, or -1 on error. */
int64_t assemblair_holyc_inline_emit(int dialect, const char *src, int64_t src_len,
                                     const int64_t *var_hints, int64_t hint_count,
                                     unsigned char *dst, int64_t capacity,
                                     int64_t *out_effects_words);
/* Resolved native VEX path. With count == 0 and no buffers, returns an
 * arity mask; otherwise writes one complete, fixup-free instruction. */
int64_t assemblair_holyc_vex_operands(const char *mnemonic, int64_t count,
                                      const int64_t *args, unsigned char *dst,
                                      int64_t capacity);
/* The AsmBuf candidate owns at most 8 pure generated VEX register triples.
 * dst has 48 bytes and names has 1+34*3 words: count, then {offset,len,kind}.
 * Kinds: 0=asm, 1=USE64, 2=mnemonic, 3=unbound YMM, 4+n=XMM register n.
 * A positive result is provisional until the guest checks every live name.
 * A zero result leaves both output arrays untouched. */
int64_t assemblair_holyc_asmbuf(const char *src, unsigned char *dst, int64_t *names);
#endif
