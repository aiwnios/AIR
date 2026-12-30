#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "bytecode_private.h"
#include "scalar_profile.h"
#include "interpret_private.h"

#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__) && \
    !defined(AIR_BYTECODE_DISABLE_NATIVE)
#include "air/air.h"
#include <string.h>
#include <sys/mman.h>

/* Keep this allowlist independent from interpreter-profile growth. No memory,
 * calls, traps, slot initialization, or architectural side effects. */
enum { NATIVE_BLOCKS = 32, NATIVE_VALUES = 128, NATIVE_ARGS = 6 };

static int native_arity(AirOp op) {
  switch (op) {
  case AIR_NOP: case AIR_ARG: case AIR_IMM: return 0;
  case AIR_COPY: case AIR_ZERO: case AIR_NEG: case AIR_BNOT: return 1;
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_ICMP: return 2;
  default: return -1;
  }
}

/* Called after full scalar validation. Strictly increasing successor IDs
 * imply acyclicity and guarantee every path ends in a return. Compute the
 * longest cost on the original IR (including dead instructions) before
 * allowing the compiler to optimize it. An untaken long path can cause
 * fallback even when this particular invocation would finish within fuel. */
static int native_admit(const AirFunction *f, uint64_t fuel) {
  if (f->argc > NATIVE_ARGS || f->nb > NATIVE_BLOCKS ||
      f->nv > NATIVE_VALUES || f->nvars) return 0;
  for (unsigned i = 0; i < f->nv; ++i)
    if (native_arity(f->v[i].op) < 0) return 0;
  unsigned worst[NATIVE_BLOCKS] = {0};
  for (unsigned k = f->nb; k-- > 0;) {
    const AirBlock *b = &f->block[k];
    unsigned tail = 0;
    switch (b->exit) {
    case AIR_RET: break;
    case AIR_NEXT:
      tail = worst[k + 1];
      break;
    case AIR_JNZ: {
      unsigned ft = air_jnz_false(b, k);
      if (f->v[b->result].type != AIR_BOOL || b->target <= k || ft <= k) return 0;
      tail = worst[ft];
      if (tail < worst[b->target]) tail = worst[b->target];
      break;
    }
    case AIR_JMP:
      if (b->target <= k) return 0;
      tail = worst[b->target];
      break;
    default: return 0;
    }
    worst[k] = b->end - b->start + 1 + tail;
  }
  return worst[0] <= fuel;
}

/* Linux SysV C ABI. AIRBC integers are raw bit patterns; signed ordering
 * is in the program, not in the host argument marshalling. Exact prototypes
 * avoid varargs promotion or stack arguments. */
static uint64_t invoke(void *entry, const uint64_t *a, size_t n) {
  typedef uint64_t W;
  switch (n) {
  case 0: return ((W (*)(void))entry)();
  case 1: return ((W (*)(W))entry)(a[0]);
  case 2: return ((W (*)(W,W))entry)(a[0],a[1]);
  case 3: return ((W (*)(W,W,W))entry)(a[0],a[1],a[2]);
  case 4: return ((W (*)(W,W,W,W))entry)(a[0],a[1],a[2],a[3]);
  case 5: return ((W (*)(W,W,W,W,W))entry)(a[0],a[1],a[2],a[3],a[4]);
  case 6: return ((W (*)(W,W,W,W,W,W))entry)(a[0],a[1],a[2],a[3],a[4],a[5]);
  }
  return 0; /* Admission excludes any other arity. */
}

static int native_run(const AirFunction *f, const uint64_t *args, uint64_t *result) {
  /* Do not forward frontend metadata, side tables, target flags, or callbacks
   * to the compiler. Reconstruct only fields used by the admitted opcodes.
   * The temporary copies also permit the compiler to mutate its owned input. */
  AirValue vals[NATIVE_VALUES];
  AirBlock blocks[NATIVE_BLOCKS];
  uint8_t abi[NATIVE_ARGS] = {0};
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = &f->v[i];
    int arity = native_arity(v->op);
    vals[i] = (AirValue){.type=v->type, .op=v->op,
      .a=arity > 0 ? v->a : 0, .b=arity > 1 ? v->b : 0,
      .aux=v->op == AIR_ICMP ? v->aux : 0,
      .imm=v->op == AIR_IMM || v->op == AIR_ARG ? v->imm : 0};
  }
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    blocks[k] = (AirBlock){.start=b->start, .end=b->end, .exit=b->exit,
      .result=b->exit == AIR_RET || b->exit == AIR_JNZ ? b->result : 0,
      .target=b->exit == AIR_JMP || b->exit == AIR_JNZ ? b->target : 0,
      .target_false=b->exit == AIR_JNZ && (b->flags & AIR_BLOCK_EXPLICIT_FALSE) ? b->target_false : 0,
      .flags=b->exit == AIR_JNZ ? (uint8_t)(b->flags & AIR_BLOCK_EXPLICIT_FALSE) : 0};
  }
  const AirFunction clean = {
    .v=vals, .nv=f->nv, .block=blocks, .nb=f->nb, .argc=f->argc, .param_f64=abi
  };
  AirMachineCode mc = {0};
  if (!air_compile_copy(AIR_TARGET_X64_SYSV, &clean, &mc)) return 0;

  /* Space before the callable address keeps indirect-call type probes from
   * reading before the mapping. ENDBR64 supports CET indirect entries. The
   * backend only emits self-contained code; the prefix does not change any
   * internal relative displacement. */
  enum { ENTRY_PAD = 16, MAX_CODE = 32768 };
  static const uint8_t endbr64[] = {0xf3, 0x0f, 0x1e, 0xfa};
  if (!mc.bytes || !mc.size || mc.size > MAX_CODE) {
    air_machine_code_dispose(&mc);
    return 0;
  }
  size_t size = ENTRY_PAD + sizeof endbr64 + mc.size;
  uint8_t *base = mmap(NULL, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) {
    air_machine_code_dispose(&mc);
    return 0;
  }
  uint8_t *entry = base + ENTRY_PAD;
  memcpy(entry, endbr64, sizeof endbr64);
  memcpy(entry + sizeof endbr64, mc.bytes, mc.size);
  air_machine_code_dispose(&mc);
  int executable = mprotect(base, size, PROT_READ | PROT_EXEC) == 0;
  if (executable) *result = invoke(entry, args, f->argc);
  munmap(base, size);
  return executable;
}
#endif

AirInterpretStatus air_bytecode_run(const AirBytecodeProgram *p,
                                    const uint64_t *args, size_t argc,
                                    uint64_t fuel, AirBytecodeRunMode mode,
                                    uint64_t *result, AirBytecodeRunPath *path) {
  if (path) *path = AIR_BYTECODE_PATH_NONE;
  const AirFunction *f = p ? &p->function : NULL;
  if (!f || !result || argc != f->argc || (argc && !args) ||
      (mode != AIR_BYTECODE_INTERPRET_ONLY && mode != AIR_BYTECODE_ALLOW_HOST_JIT))
    return AIR_INTERPRET_INVALID;

#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__) && \
    !defined(AIR_BYTECODE_DISABLE_NATIVE)
  if (!p->guest_bytes && mode == AIR_BYTECODE_ALLOW_HOST_JIT && fuel) {
    AirInterpretStatus s = air_scalar_validate(f);
    if (s != AIR_INTERPRET_OK) return s;
    if (native_admit(f, fuel) && native_run(f, args, result)) {
      if (path) *path = AIR_BYTECODE_PATH_NATIVE;
      return AIR_INTERPRET_OK;
    }
  }
#endif

  if (path) *path = AIR_BYTECODE_PATH_INTERPRETER;
  return air_interpret_memory(f, args, argc, fuel, p->guest_bytes, result);
}

AirInterpretStatus air_bytecode_run_validated(const AirBytecodeProgram *p,
                                              const uint64_t *args, size_t argc,
                                              uint64_t fuel, AirBytecodeRunMode mode,
                                              uint64_t *result, AirBytecodeRunPath *path) {
  if (path) *path = AIR_BYTECODE_PATH_NONE;
  const AirFunction *f = p ? &p->function : NULL;
  if (!f || !result || argc != f->argc || (argc && !args) || !p->validated ||
      (mode != AIR_BYTECODE_INTERPRET_ONLY && mode != AIR_BYTECODE_ALLOW_HOST_JIT))
    return AIR_INTERPRET_INVALID;

#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__) && \
    !defined(AIR_BYTECODE_DISABLE_NATIVE)
  if (!p->guest_bytes && mode == AIR_BYTECODE_ALLOW_HOST_JIT && fuel) {
    if (native_admit(f, fuel) && native_run(f, args, result)) {
      if (path) *path = AIR_BYTECODE_PATH_NATIVE;
      return AIR_INTERPRET_OK;
    }
  }
#endif

  if (path) *path = AIR_BYTECODE_PATH_INTERPRETER;
  return air_interpret_memory_prevalidated(f, args, argc, fuel, p->guest_bytes, result);
}
