#undef NDEBUG
#define _GNU_SOURCE
#include "air/air.h"
#include "air/tier.h"
#include "air/block_cross_ssa.h"
#include "air/risc64_layout.h"
#include <assert.h>
#include <stdio.h>

#define V(OP, A, B, I) ((AirValue){.op = AIR_##OP, .type = AIR_U64, .a = A, .b = B, .imm = I})

static AirValue q(AirOp op, unsigned a, unsigned b, unsigned slot) {
  return (AirValue){.op = op, .type = AIR_SVEC, .vec_bytes = 16, .a = a, .b = b, .imm = slot};
}

/* The caller owns all inputs. Reject a planning failure after the normal
 * code has already been generated, including its relocations. */
static size_t fail_count;
void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size) {
  if (fail_count && count == fail_count && size == sizeof(unsigned)) {
    fail_count = 0;
    return NULL;
  }
  return __real_calloc(count, size);
}

static AirMachineCode compile(AirFunction *input, int enabled) {
  AirFunction f = {0};
  AirMachineCode code = {0};
  assert(!setenv("AIR_CROSS_SSA_ALLOC", enabled ? "1" : "0", 1));
  assert(air_function_clone(input, &f));
  assert(air_compile_detailed(AIR_TARGET_AARCH64, &f, &code, NULL, NULL));
  air_function_free(&f);
  return code;
}

static void emit(FILE *out, const char *name, const AirMachineCode *code) {
  if (!out) return;
  fprintf(out, ".text\n.balign 4\n.global %s\n%s:\n", name, name);
  for (size_t i = 0; i < code->size; ++i)
    fprintf(out, ".byte %u\n", code->bytes[i]);
}

/* Exercise edge lowering even for cases that the final size guard rejects. */
static void lowered(FILE *out, const char *name, const AirFunction *f, int branch, int call) {
  AirCross x = {0};
  AirCrossRequest r = {.allocate = 1};
  AirCrossLower l = {0};
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {0};
  const char *reason = NULL;
  assert(air_cross_build_slots(&x, f, &r, 1, 1));
  assert(air_cross_lower(&x, &l) && air_reserve_values(&l.out, &a));
  assert(r.phis >= f->nvars - 2 && (!branch || r.splits >= 3));
  for (unsigned b = 0; b < l.out.nb; ++b)
    air_liveness_block(&l.out, &a, l.out.block+b);
  assert(risc_generate_trial(&l.out, &a, &off, &code, &reason, 1, 0, 1));
  unsigned spilled = 0, resident = 0;
  for (unsigned p = 1; p <= x.np; ++p) {
    AirCrossValue *d = x.value + x.phi[p].id;
    assert(d->home);
    int reg = a.var_reg[d->home-1];
    if (d->type == AIR_F64 && call) assert(reg < 0 || (reg >= 8 && reg <= 15));
    if (d->type != AIR_SVEC) continue;
    assert(d->bytes == 16 && l.out.vars[d->home-1].vec_bytes == 16);
    if (reg < 0) {
      assert(a.var_slot[d->home-1] >= 0 && !(a.var_slot[d->home-1] & 1));
      ++spilled;
    } else {
      assert((reg >= 1 && reg <= 7) || (reg >= 24 && reg <= 27) || reg == 31);
      ++resident;
    }
  }
  if (call) assert(spilled && !resident);
  else if (f->nvars > 16) assert(spilled && resident);
  else assert(resident && !spilled);
  char symbol[64];
  snprintf(symbol, sizeof symbol, "trial_%s", name);
  emit(out, symbol, &(AirMachineCode){code.bytes, code.len});
  free(code.bytes);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  free(off.value); free(off.end); free(off.block); free(off.labels); free(off.blob_refs);
  air_cross_dispose(&l);
  air_cross_free(&x);
}

/* The default and case 2 both return to the loop header. Case 0 jumps
 * directly to the exit. Every edge carries a simultaneous set of swaps.
 * The double shares the FP register bank with the Q values. */
static void swaps(FILE *out, const char *name, unsigned count, int branch, int call) {
  AirValue v[256];
  AirBlock blocks[4];
  AirVar vars[24] = {{AIR_U64, 4}, {AIR_U64, 2}, {AIR_F64, 4}, {AIR_U64, 2}};
  AirSwitch sw = {0, 2, 1};
  AirSwitchCase cases[] = {{.key = 0, .block = 2}, {.key = 2, .block = 1}};
  AirCall callee = {0};
  unsigned n = 0, reads[20];
  for (unsigned j = 0; j < 4; ++j) {
    v[n++] = (AirValue){.op = AIR_ARG, .type = vars[j].type, .imm = j};
    v[n] = (AirValue){.op = AIR_VSET, .type = vars[j].type, .a = n-1, .imm = j};
    ++n;
  }
  for (unsigned j = 0; j < count; ++j) {
    vars[4+j] = (AirVar){AIR_SVEC, 4, 16};
    unsigned k = n;
    v[n++] = V(IMM, 0, 0, j*16);
    v[n++] = V(ADD, 2, k, 0);
    v[n++] = q(AIR_V128_LOAD, k+1, 0, 0);
    v[n++] = q(AIR_VSET, k+2, 0, 4+j);
  }
  blocks[0] = (AirBlock){.end = n, .exit = AIR_NEXT};
  unsigned start = n;
  v[n++] = V(VGET, 0, 0, 0);
  blocks[1] = (AirBlock){.start = start, .end = n, .exit = AIR_JNZ, .result = start, .target = 3};
  start = n;
  if (call) {
    v[n++] = V(VGET, 0, 0, 3);
    v[n++] = V(CALL, start, 0, 0);
  }
  unsigned ptr = n;
  v[n++] = V(VGET, 0, 0, 1);
  for (unsigned j = 0; j < count; ++j) {
    unsigned k = n;
    v[n++] = V(IMM, 0, 0, j*16);
    v[n++] = V(ADD, ptr, k, 0);
    v[n++] = q(AIR_VGET, 0, 0, 4+j);
    v[n++] = q(AIR_V128_STORE, k+1, k+2, 0);
  }
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = 2};
  blocks[2] = (AirBlock){.start = start, .end = n, .exit = AIR_RET, .result = n-1};
  start = n;
  for (unsigned j = 0; j < count; ++j) {
    reads[j] = n;
    v[n++] = q(AIR_VGET, 0, 0, 4+j);
  }
  for (unsigned j = 0; j < count; ++j) v[n++] = q(AIR_VSET, reads[j^1], 0, 4+j);
  unsigned k = n;
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_F64, .imm = 2};
  v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_F64, .imm = UINT64_C(0x3ff0000000000000)};
  v[n++] = (AirValue){.op = AIR_FADD, .type = AIR_F64, .a = k, .b = k+1};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_F64, .a = k+2, .imm = 2};
  v[n++] = V(VGET, 0, 0, 0);
  v[n++] = V(IMM, 0, 0, 1);
  v[n++] = V(SUB, k+4, k+5, 0);
  v[n++] = V(VSET, k+6, 0, 0);
  blocks[3] = (AirBlock){.start = start, .end = n, .exit = branch ? AIR_SWITCH : AIR_JMP,
                         .result = k+6, .target = branch ? 0 : 1};
  AirFunction input = {.v = v, .nv = n, .block = blocks, .nb = 4, .vars = vars, .nvars = 4+count,
      .is_aot = 1, .argc = 4, .param_f64 = (uint8_t[]){0,0,1,0}, .ret_f64 = 1,
      .switches = &sw, .nswitches = branch, .switch_cases = cases, .nswitch_cases = 2*branch,
      .calls = &callee, .ncalls = call};
  assert(air_valid(&input));
  AirMachineCode stock = compile(&input, 0), best = compile(&input, 1);
  assert(best.size <= stock.size);
  emit(out, name, &best);
  lowered(out, name, &input, branch, call);
  if (!branch && count == 2 && !call) {
    assert(best.size < stock.size);
    /* AirCross head, edge and eligibility arrays share one allocation. */
    fail_count = input.nb + 4 + input.nvars;
    AirMachineCode retry = compile(&input, 1);
    assert(!fail_count && retry.size == stock.size && !memcmp(retry.bytes, stock.bytes, stock.size));
    air_machine_code_dispose(&retry);
    assert(!setenv("AIR_CROSS_SSA_SIMD", "0", 1));
    retry = compile(&input, 1);
    assert(retry.size == stock.size && !memcmp(retry.bytes, stock.bytes, stock.size));
    air_machine_code_dispose(&retry);
    assert(!setenv("AIR_CROSS_SSA_SIMD", "1", 1));
    /* Reject a legacy scalar view, a wider slot and a missing width. */
    for (unsigned width = 0; width <= 64; width += 32) {
      AirCross x = {0};
      AirCrossRequest r = {0};
      vars[4].vec_bytes = width;
      assert(!air_cross_build_slots(&x, &input, &r, 1, 1));
      air_cross_free(&x);
    }
    vars[4].vec_bytes = 16;
    AirCross x = {0};
    AirCrossRequest r = {0};
    v[11].type = AIR_U64;
    assert(!air_cross_build_slots(&x, &input, &r, 1, 1));
    air_cross_free(&x);
  }
  air_machine_code_dispose(&best);
  air_machine_code_dispose(&stock);
}

int main(int argc, char **argv) {
  assert(!setenv("AIR_CROSS_SSA", "1", 1));
  assert(!setenv("AIR_CROSS_SSA_SIMD", "1", 1));
  FILE *out = argc == 2 ? fopen(argv[1], "w") : NULL;
  assert(argc == 1 || out);
  swaps(out, "plain", 2, 0, 0);
  swaps(out, "critical", 2, 1, 0);
  swaps(out, "pressure", 16, 0, 0);
  swaps(out, "clobbered", 2, 0, 1);
  if (out) assert(!fclose(out));
  return 0;
}
