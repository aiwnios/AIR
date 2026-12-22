/* Cross-check the shared CIR call-clobber masks against the AIR backend's own
 * ABI register tables instead of restating the mask constants.
 *
 * AirCirRegEffect.gpr_* is a bitmask in x86-64 GPR numbering (bit i == GPR i).
 * The x86 masks are verified against both air/x64_abi_profile.h and the
 * unified air/abi_profile.h presets.  AArch64/RV64 use different register
 * files: their callee-saved sets come from the unified ABI profiles and are
 * cross-checked against risc_callee_saved() (air/risc64_layout.h) so the gap
 * for a future target-aware mask is explicit. */
#include "air/abi_profile.h"
#include "air/cir.h"
#include "air/risc64_layout.h"
#include "air/x64_abi_profile.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

static unsigned risc_callee_run(int rv, unsigned reg) {
  AirRiscCode s = {0};
  s.rv = rv;
  RiscLayout l = {0};
  l.s = &s;
  return (unsigned)risc_callee_saved(&l, reg);
}

/* Caller-saved GPRs implied by one x86-64 ABI description: every GPR that is
 * neither callee-saved nor a reserved frame register (RSP/RBP). */
static uint64_t x64_caller_saved(uint64_t callee_saved) {
  uint64_t reserved = (UINT64_C(1) << 4) | (UINT64_C(1) << 5);
  return ~(callee_saved | reserved) & UINT64_C(0xFFFF);
}

static void check_call_effects(AirCirTarget target, uint16_t flags,
                               uint64_t want_gpr, uint32_t want_fpr) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_SHARED);
  air_cir_set_target(&a, target);
  uint32_t cid = air_cir_call_add(&a, (AirCirCallDesc){
      .callee_sym = "f", .flags = flags}, NULL, NULL);
  assert(cid == 1);
  AirCirNode *n = air_cir_new(&a, AIR_CIR_OP_CALL, air_cir_type_int(64, false));
  n->aux_index = cid;
  AirCirEffects fx = air_cir_compute_effects(&a, n);
  assert(fx.reg.gpr_clobber == want_gpr);
  assert(fx.reg.fpr_clobber == want_fpr);
  air_cir_free(&a);
}

int main(void) {
  AirAbiProfile p;

  /* x86-64 SysV: both backend tables must derive the shared mask exactly. */
  uint64_t sysv_profile = 0;
  for (unsigned r = 0; r < 16; ++r)
    if (!air_x64_abi_saved_gpr(&air_x64_sysv_profile, r) &&
        !air_x64_abi_reserved_gpr(&air_x64_sysv_profile, r))
      sysv_profile |= UINT64_C(1) << r;
  assert(sysv_profile == AIR_CIR_X64_SYSV_CALL_CLOBBER);
  air_abi_profile_init_preset(AIR_ABI_SYSV, &p);
  assert(p.arch == AIR_ARCH_X86_64);
  assert(x64_caller_saved(p.callee_saved_gpr_mask) == AIR_CIR_X64_SYSV_CALL_CLOBBER);

  /* x86-64 Microsoft ABI. */
  uint64_t ms_profile = 0;
  for (unsigned r = 0; r < 16; ++r)
    if (!air_x64_abi_saved_gpr(&air_x64_win64_profile, r) &&
        !air_x64_abi_reserved_gpr(&air_x64_win64_profile, r))
      ms_profile |= UINT64_C(1) << r;
  assert(ms_profile == AIR_CIR_X64_MS_CALL_CLOBBER);
  air_abi_profile_init_preset(AIR_ABI_MS, &p);
  assert(x64_caller_saved(p.callee_saved_gpr_mask) == AIR_CIR_X64_MS_CALL_CLOBBER);

  /* AArch64 AAPCS64: x19..x28 are callee-saved in both backend descriptions. */
  air_abi_profile_init_preset(AIR_ABI_AAPCS64, &p);
  assert(p.arch == AIR_ARCH_AARCH64);
  assert(p.callee_saved_gpr_mask == (UINT64_C(0x3ff) << 19));
  for (unsigned r = 0; r < 32; ++r)
    assert((unsigned)((p.callee_saved_gpr_mask >> r) & 1u) == risc_callee_run(0, r));

  /* RV64 LP64D: s0-s1 (x8-x9) and s2-s11 (x18-x27) are callee-saved.  The
   * layout keeps s0 as its dedicated frame register, so risc_callee_saved()
   * reports every one of them except x8. */
  air_abi_profile_init_preset(AIR_ABI_LP64D, &p);
  assert(p.arch == AIR_ARCH_RV64);
  assert(p.callee_saved_gpr_mask == ((UINT64_C(0x3) << 8) | (UINT64_C(0x3ff) << 18)));
  for (unsigned r = 0; r < 32; ++r) {
    unsigned abi = (unsigned)((p.callee_saved_gpr_mask >> r) & 1u);
    if (r == 8)
      assert(abi == 1u && risc_callee_run(1, r) == 0u); /* s0 handled as fp */
    else
      assert(abi == risc_callee_run(1, r));
  }

  /* The x86-numbered masks are NOT RISC clobber sets: on RV64 bits 8 and 9
   * are s0/s1, both callee-saved, yet the SysV mask marks them clobbered. */
  uint32_t rv64_conflicts = 0;
  for (unsigned r = 0; r < 32; ++r)
    if (((AIR_CIR_X64_SYSV_CALL_CLOBBER >> r) & 1u) &&
        ((p.callee_saved_gpr_mask >> r) & 1u))
      rv64_conflicts |= 1u << r;
  assert(rv64_conflicts == ((1u << 8) | (1u << 9)));

  /* On AArch64 the x86 bits happen to miss the callee-saved bank, but the
   * mask is still incomplete: caller-saved x16/x17 (IP0/IP1) and x30 (LR)
   * have no representation. */
  air_abi_profile_init_preset(AIR_ABI_AAPCS64, &p);
  for (unsigned r = 0; r < 32; ++r)
    if ((p.callee_saved_gpr_mask >> r) & 1u)
      assert(((AIR_CIR_X64_SYSV_CALL_CLOBBER >> r) & 1u) == 0);
  for (unsigned r = 16; r <= 17; ++r)
    assert(((AIR_CIR_X64_SYSV_CALL_CLOBBER >> r) & 1u) == 0);
  assert(((AIR_CIR_X64_SYSV_CALL_CLOBBER >> 30) & 1u) == 0);

  /* The arena target selects the call-clobber masks; x86 keeps its
   * per-call-flags ABI choice, AArch64/RV64 consume the unified profiles. */
  check_call_effects(AIR_CIR_TARGET_X86_64, 0,
                     AIR_CIR_X64_SYSV_CALL_CLOBBER, UINT32_MAX);
  check_call_effects(AIR_CIR_TARGET_X86_64, AIR_CIR_CALL_MS_ABI,
                     AIR_CIR_X64_MS_CALL_CLOBBER, UINT32_MAX);
  check_call_effects(AIR_CIR_TARGET_X86_64, AIR_CIR_CALL_TEMPLEOS_ABI,
                     AIR_CIR_X64_TEMPLE_CALL_CLOBBER, UINT32_MAX);
  air_abi_profile_init_preset(AIR_ABI_AAPCS64, &p);
  check_call_effects(AIR_CIR_TARGET_AARCH64, 0,
                     ~(p.callee_saved_gpr_mask | (UINT64_C(1) << 31)) &
                         UINT64_C(0xFFFFFFFF),
                     ~(uint32_t)p.callee_saved_fp_mask);
  air_abi_profile_init_preset(AIR_ABI_LP64D, &p);
  check_call_effects(AIR_CIR_TARGET_RV64, 0,
                     ~(p.callee_saved_gpr_mask | (UINT64_C(1) << 2)) &
                         UINT64_C(0xFFFFFFFF),
                     ~(uint32_t)p.callee_saved_fp_mask);

  return 0;
}
