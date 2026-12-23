#ifndef AIR_X64_ABI_PROFILE_H
#define AIR_X64_ABI_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

/* Policy described here is intentionally narrower than a complete ABI:
 * aggregate argument classification, varargs metadata and OS state remain
 * separate. Preserve the order of the saved registers for native codegen. */
enum {
  AIR_X64_MAX_GPR_ARGS=6, AIR_X64_MAX_XMM_ARGS=8,
  AIR_X64_MAX_SAVED_GPRS=8, AIR_X64_MAX_SAVED_XMMS=10,
  /* Capacities of X64AbiView's callee-saved lists (x64_layout.h). A client
   * AirAbiProfile may name more callee-saved registers than the native
   * descriptor; both the view and its consumers are sized by these. */
  AIR_X64_MAX_ABI_GPRS=10, AIR_X64_MAX_ABI_XMMS=10,
  AIR_X64_SYSV_GPR_ARGS=6, AIR_X64_WIN64_GPR_ARGS=4,
  AIR_X64_MAX_RESULT_REGS=2, AIR_X64_WORD_BYTES=8
};
#define AIR_X64_FRAME_GPRS ((uint16_t)((1u<<4)|(1u<<5))) /* RSP and RBP. */

typedef enum {
  AIR_X64_STACK_CALLER,
  AIR_X64_STACK_CALLEE_FIXED,
} AirX64StackCleanup;

typedef struct {
  unsigned slot_bytes;      /* One stack word in the current x64 frame model. */
  unsigned call_alignment;  /* RSP alignment immediately before CALL. */
  unsigned entry_residue;   /* Callee entry RSP modulo call_alignment. */
  unsigned home_bytes;      /* Caller-owned area BEFORE first stack argument. */
  unsigned max_callee_pop;  /* Maximum fixed argument bytes encoded by RET imm16. */
  AirX64StackCleanup cleanup;
} AirX64StackPolicy;

typedef struct {
  uint32_t caller_bytes;
  uint16_t callee_bytes;    /* Zero uses plain RET. */
} AirX64StackPop;

/* The current word-slot lowering can describe 8- and 16-byte boundaries.
 * Greater alignments need an explicit dynamic alignment/frame contract.
 * Fixed callee-pop never consumes a home area or runtime-sized arguments. */
static inline bool air_x64_stack_policy_valid(const AirX64StackPolicy *p) {
  if(!p||p->slot_bytes!=AIR_X64_WORD_BYTES||
     (p->call_alignment!=AIR_X64_WORD_BYTES&&p->call_alignment!=2*AIR_X64_WORD_BYTES)||
     p->entry_residue!=p->call_alignment-AIR_X64_WORD_BYTES||
     p->home_bytes%AIR_X64_WORD_BYTES||
     p->home_bytes>(unsigned)INT32_MAX-2*AIR_X64_WORD_BYTES-(p->call_alignment-1))
    return false;
  switch(p->cleanup){
  case AIR_X64_STACK_CALLER:
    return p->max_callee_pop==0;
  case AIR_X64_STACK_CALLEE_FIXED:
    return p->home_bytes==0&&p->max_callee_pop>0&&p->max_callee_pop<=UINT16_MAX&&
           p->max_callee_pop%AIR_X64_WORD_BYTES==0;
  default:
    return false;
  }
}

/* Check one stack payload before computing either adjustment. Padding
 * above the argument area and temporary storage are separately reclaimed
 * by the caller. A fixed callee policy never silently falls back to caller
 * cleanup: call and definition must agree before the edge can be lowered.
 * No generated code is selected here. On failure, *out is unchanged. */
static inline bool air_x64_stack_pop(const AirX64StackPolicy *p,
                                    uint64_t arg_bytes, bool variadic,
                                    AirX64StackPop *out) {
  if(!out||!air_x64_stack_policy_valid(p)||arg_bytes%AIR_X64_WORD_BYTES||
     arg_bytes>(uint64_t)INT32_MAX-2*AIR_X64_WORD_BYTES-(p->call_alignment-1)-p->home_bytes)
    return false;
  AirX64StackPop plan={0,0};
  if(p->cleanup==AIR_X64_STACK_CALLEE_FIXED){
    if(variadic||arg_bytes>p->max_callee_pop)return false;
    plan.callee_bytes=(uint16_t)arg_bytes;
  }else{
    plan.caller_bytes=(uint32_t)(arg_bytes+p->home_bytes);
  }
  *out=plan;
  return true;
}

typedef struct {
  uint8_t n_arg_gprs, n_arg_xmms; /* Argument XMMs are consecutive from XMM0. */
  uint8_t n_saved_gprs, n_saved_xmms;
  uint8_t arg_gprs[AIR_X64_MAX_GPR_ARGS];
  uint8_t saved_gprs[AIR_X64_MAX_SAVED_GPRS]; /* Excludes frame-managed RBP. */
  uint8_t saved_xmms[AIR_X64_MAX_SAVED_XMMS];
  uint8_t scratch_xmms[2];
  uint8_t n_result_gprs, n_result_xmms;
  uint8_t result_gprs[AIR_X64_MAX_RESULT_REGS];
  uint8_t result_xmms[AIR_X64_MAX_RESULT_REGS];
  /* Lane 0 is scalar. XMM results with the existing native F64 GPR
   * mirror use both first lanes; no XMM results describes GPR-bit F64.
   * Additional lanes describe split results; x87 is a separate ABI path. */
  uint16_t reserved_gprs; /* Not available to user register pins. */
  AirX64StackPolicy stack;
} AirX64AbiProfile;

static const AirX64AbiProfile air_x64_sysv_profile = {
  .n_arg_gprs=AIR_X64_SYSV_GPR_ARGS,.n_arg_xmms=8,
  .n_saved_gprs=5,.n_saved_xmms=0,
  .arg_gprs={7,6,2,1,8,9}, /* RDI, RSI, RDX, RCX, R8, R9. */
  .saved_gprs={3,12,13,14,15},
  .scratch_xmms={14,15},.n_result_gprs=2,.n_result_xmms=2,
  .result_gprs={0,2},.result_xmms={0,1},
  .reserved_gprs=AIR_X64_FRAME_GPRS,
  .stack={.slot_bytes=8,.call_alignment=16,.entry_residue=8,.cleanup=AIR_X64_STACK_CALLER}
};
static const AirX64AbiProfile air_x64_win64_profile = {
  .n_arg_gprs=AIR_X64_WIN64_GPR_ARGS,.n_arg_xmms=4,
  .n_saved_gprs=7,.n_saved_xmms=10,
  .arg_gprs={1,2,8,9}, /* RCX, RDX, R8, R9. */
  .saved_gprs={3,6,7,12,13,14,15},
  .saved_xmms={6,7,8,9,10,11,12,13,14,15},
  .scratch_xmms={4,5},.n_result_gprs=1,.n_result_xmms=1,
  .result_gprs={0},.result_xmms={0},
  .reserved_gprs=AIR_X64_FRAME_GPRS,
  .stack={.slot_bytes=8,.call_alignment=16,.entry_residue=8,.home_bytes=32,
          .cleanup=AIR_X64_STACK_CALLER}
};

static inline bool air_x64_abi_saved_gpr(const AirX64AbiProfile *p, unsigned reg) {
  for (unsigned i=0;i<p->n_saved_gprs;i++) if (p->saved_gprs[i]==reg) return true;
  return false;
}
static inline bool air_x64_abi_reserved_gpr(const AirX64AbiProfile *p, unsigned reg) {
  return reg<16&&(p->reserved_gprs&(1u<<reg));
}
static inline bool air_x64_abi_take_reg(unsigned *seen, unsigned reg) {
  if(reg>=16||(*seen&(1u<<reg)))return false;
  *seen|=1u<<reg;
  return true;
}
/* Validating a descriptor is NOT permission to pass it to the native
 * emitter. Only the two built-in, compile-time-selected profiles run there. */
static inline bool air_x64_abi_profile_valid(const AirX64AbiProfile *p) {
  if(!p||p->n_arg_gprs>AIR_X64_MAX_GPR_ARGS||p->n_arg_xmms>AIR_X64_MAX_XMM_ARGS||
     p->n_saved_gprs>AIR_X64_MAX_SAVED_GPRS||p->n_saved_xmms>AIR_X64_MAX_SAVED_XMMS||
     !p->n_result_gprs||p->n_result_gprs>AIR_X64_MAX_RESULT_REGS||
     p->n_result_xmms>AIR_X64_MAX_RESULT_REGS||
     (p->reserved_gprs&AIR_X64_FRAME_GPRS)!=AIR_X64_FRAME_GPRS||
     !air_x64_stack_policy_valid(&p->stack))return false;
  /* A nonzero register-home area in this profile model backs every
   * positional register slot. It need not exist for independent banks. */
  if(p->stack.home_bytes &&
     (p->stack.home_bytes<p->n_arg_gprs*AIR_X64_WORD_BYTES ||
      p->stack.home_bytes<p->n_arg_xmms*AIR_X64_WORD_BYTES))return false;
  unsigned gp=p->reserved_gprs, xm=(1u<<p->n_arg_xmms)-1;
  for(unsigned i=0;i<p->n_arg_gprs;i++)
    if(!air_x64_abi_take_reg(&gp,p->arg_gprs[i]))return false;
  for(unsigned i=0;i<p->n_saved_gprs;i++)
    if(!air_x64_abi_take_reg(&gp,p->saved_gprs[i]))return false;
  for(unsigned i=0;i<p->n_saved_xmms;i++)
    if(!air_x64_abi_take_reg(&xm,p->saved_xmms[i]))return false;
  if(!air_x64_abi_take_reg(&xm,p->scratch_xmms[0])||
     !air_x64_abi_take_reg(&xm,p->scratch_xmms[1]))return false;

  /* Arguments and results are in different live phases (e.g. SysV RDX
   * and XMM0 serve both). A saved result is different: epilogue restore
   * would overwrite it. Never permit a result in a frame-reserved GPR. */
  gp=p->reserved_gprs;
  xm=0;
  for(unsigned i=0;i<p->n_saved_gprs;i++)gp|=1u<<p->saved_gprs[i];
  for(unsigned i=0;i<p->n_saved_xmms;i++)xm|=1u<<p->saved_xmms[i];
  for(unsigned i=0;i<p->n_result_gprs;i++)
    if(!air_x64_abi_take_reg(&gp,p->result_gprs[i]))return false;
  for(unsigned i=0;i<p->n_result_xmms;i++)
    if(!air_x64_abi_take_reg(&xm,p->result_xmms[i]))return false;
  return true;
}
#endif
