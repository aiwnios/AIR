#pragma once
#include <stddef.h>
#include <stdint.h>

#include "live_registers.h"

/* DWARF call-frame-information unwinder for airdb.
 *
 * Parses the .eh_frame section of the traced ELF image (CIE/FDE records and
 * the CFA/register-rule program) so x64 frames can be walked without relying
 * on %rbp.  .debug_frame is not needed: every GCC/Clang x64 object emits
 * .eh_frame, and the same rules drive DW_OP_call_frame_cfa local locations.
 * The implementation is bounded: it supports register+offset CFAs and
 * offset/same-value/val_offset/register rules, and reports failure instead of
 * guessing for DWARF expressions or unsupported pointer encodings. */

typedef struct AirdbCfi AirdbCfi;

/* Read len bytes of inferior memory. Returns 1 on success. */
typedef int (*AirdbCfiRead)(void *ctx, uint64_t addr, void *buf, size_t len);

/* eh_frame_addr is the section's static virtual address; load_bias is added
 * to decoded PC-relative pointers so FDE lookup can use runtime PCs. */
AirdbCfi *airdb_cfi_open(const uint8_t *eh_frame, size_t size,
                         uint64_t eh_frame_addr, uint64_t load_bias);
void airdb_cfi_close(AirdbCfi *cfi);

/* Evaluate the rules for the frame at pc.
 * On success: *cfa_out is the canonical frame address and *caller receives
 * the caller's registers (rip = return address, rsp = CFA, rbp recovered
 * when the CFI defines it). Returns 1 when the step is trustworthy. */
int airdb_cfi_unwind(AirdbCfi *cfi, uint64_t pc, const AirdbRegisters *regs,
                     AirdbCfiRead read, void *read_ctx,
                     uint64_t *cfa_out, AirdbRegisters *caller);

/* CFA for the current frame only (used by DW_OP_call_frame_cfa locals). */
int airdb_cfi_cfa(AirdbCfi *cfi, uint64_t pc, const AirdbRegisters *regs,
                  uint64_t *cfa_out);

/* Reason the last airdb_cfi_unwind/airdb_cfi_cfa call failed, or NULL. */
const char *airdb_cfi_error(const AirdbCfi *cfi);
