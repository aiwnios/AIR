#ifndef AIR_X64_OBSERVE_H
#define AIR_X64_OBSERVE_H
#include "air.h"
#include "block_ir.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Synchronous final-emission callback; all pointers borrowed only during the
 * call. These are offsets into the machine bytes actually returned by this
 * compile. The final IR may differ from the input. var_base_disp is the
 * rbp-relative displacement of AirVar slot zero (distinct from the SSA spill
 * base). For ordinary non-PGO x64 layout a JNZ is the final rel32 Jcc in its
 * block. All other consumers must not infer the branch opcode from
 * terminator_pc. */
typedef void (*AirX64LayoutObserver)(void *ctx, const AirFunction *final_ir,
                                     const AirAllocation *allocation,
                                     int32_t var_base_disp,
                                     const unsigned *block_pc,
                                     const unsigned *terminator_pc,
                                     const uint8_t *code, size_t code_size);
int air_compile_x64_observed(AirTarget target, AirFunction *function,
                             AirMachineCode *code, AirRelocs *relocs,
                             AirCompileError *error,
                             AirX64LayoutObserver observer, void *ctx);
#ifdef __cplusplus
}
#endif
#endif
