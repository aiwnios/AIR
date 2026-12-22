#undef NDEBUG
#include <assert.h>
#include "air/risc64_layout.h"

/* In an RV64 calling loop, force enough live values to fill both banks.
 * x18..x25 and f18..f25 share numbers, not storage: a frame home must
 * exclude exactly its own bank, leaving its namesake available. */
int main(void) {
  enum { N = 32 };
  AirVar vars[N];
  AirValue values[N];
  unsigned last[N];
  for (unsigned n = 0; n < N; n++) {
    AirType type = n % 2 ? AIR_F64 : AIR_U64;
    vars[n] = (AirVar){.type=type};
    values[n] = (AirValue){.op=AIR_VGET,.type=type,.imm=n};
    last[n] = N + 1;
  }
  AirBlock loop = {.start=0,.end=N,.exit=AIR_JMP,.target=0};
  AirFunction f = {.v=values,.nv=N,.vars=vars,.nvars=N,.block=&loop,.nb=1,.ncalls=1};
  AirRiscCode code = {.rv=1};
  AirAllocation a = {.last=last};
  for (unsigned mask = 0; mask < 256; mask++) {
    RiscLayout l = {.s=&code,.f=&f,.a=&a,.nframe_regs=8};
    risc_abi_view_native(&l.abi, 1);
    for (unsigned i = 0; i < 8; i++)
      l.frame_regs[i] = (RiscFrameReg){.offset=-8*(int)(i+1),.reg=18+i,.fp=(mask>>i)&1};
    assert(risc_promote_vars(&l));
    assert(((l.var_gpr_mask >> 18) & 255) == mask);
    assert(((l.var_fpr_mask >> 18) & 255) == (mask ^ 255));
  }
  free(a.var_reg);
  free(a.var_slot);
  return 0;
}
