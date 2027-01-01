#define _GNU_SOURCE
#undef NDEBUG
#include "air/block_ir.h"
#include "air/slp.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

enum { FRAME = 96 };
typedef struct {
  AirFunction f;
  AirValue v[256];
  AirBlock b;
  unsigned st[16], ld[16], bin[16], pad[16];
  uint8_t abi[2];
} Fixture;
static unsigned emit(Fixture *x, AirOp op, unsigned a, unsigned b, int aux,
                     uint64_t imm) {
  unsigned i = x->f.nv++;
  assert(i < 256);
  x->v[i] = (AirValue){
      .op = op, .type = AIR_U64, .a = a, .b = b, .aux = aux, .imm = imm};
  return i;
}
static void fixture(Fixture *x, unsigned w, AirOp op, int d, int a, int b,
                    unsigned n) {
  *x = (Fixture){0};
  x->f = (AirFunction){.v = x->v,
                       .block = &x->b,
                       .nb = 1,
                       .argc = 2,
                       .param_f64 = x->abi,
                       .frame_size = FRAME,
                       .is_aot = 1};
  unsigned in = emit(x, AIR_ARG, 0, 0, 0, 0),
           out = emit(x, AIR_ARG, 0, 0, 0, 1);
  unsigned frame = emit(x, AIR_FRAME_ADDR, 0, 0, 0, (uint64_t)(int64_t)-FRAME);
  emit(x, AIR_MEMORY, frame, in, air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0), FRAME);
  for (unsigned j = 0; j < n; j++) {
    int off = (int)(j * w);
    unsigned ap =
        emit(x, AIR_FRAME_ADDR, 0, 0, 0, (uint64_t)(int64_t)(a + off));
    unsigned bp =
        emit(x, AIR_FRAME_ADDR, 0, 0, 0, (uint64_t)(int64_t)(b + off));
    unsigned dp =
        emit(x, AIR_FRAME_ADDR, 0, 0, 0, (uint64_t)(int64_t)(d + off));
    unsigned l = x->ld[j] = emit(x, AIR_LOAD, ap, 0, w, 0),
             r = emit(x, AIR_LOAD, bp, 0, w | 16, 0);
    x->pad[j] = emit(x, AIR_NOP, 0, 0, 0, 0);
    int swap = (j & 1) && op != AIR_SUB;
    x->bin[j] = emit(x, op, swap ? r : l, swap ? l : r, 0, 0);
    x->st[j] = emit(x, AIR_STORE, dp, x->bin[j], w, 0);
  }
  emit(x, AIR_MEMORY, out, frame, air_memory_aux(AIR_MEM_COPY_SNAPSHOT,0), FRAME);
  unsigned z = emit(x, AIR_IMM, 0, 0, 0, 73);
  x->b = (AirBlock){.start = 0, .end = x->f.nv, .result = z, .exit = AIR_RET};
  assert(air_valid(&x->f));
}
static void decline(Fixture *x, AirTarget target, unsigned cert) {
  AirValue before[256];
  memcpy(before, x->v, sizeof before);
  assert(!air_slp_pack_frame(target, &x->f, cert));
  assert(!memcmp(before, x->v, sizeof before));
}
static int simd(const AirMachineCode *c, AirTarget t, AirOp op,
                unsigned width) {
  if (t == AIR_TARGET_AARCH64) {
    unsigned sz = width == 1 ? 0u : width == 2 ? 1u : width == 4 ? 2u : 3u;
    uint32_t v = (op == AIR_AND   ? 0x4e201c00u
                  : op == AIR_OR  ? 0x4ea01c00u
                  : op == AIR_XOR ? 0x6e201c00u
                  : op == AIR_ADD ? (0x4e208400u | (sz << 22))
                                  : (0x6e208400u | (sz << 22))) |
                 (29u << 16) | (28u << 5) | 28u;
    for (size_t i = 0; i + 4 <= c->size; i += 4)
      if (c->bytes[i] == (v & 255) && c->bytes[i + 1] == ((v >> 8) & 255) &&
          c->bytes[i + 2] == ((v >> 16) & 255) && c->bytes[i + 3] == (v >> 24))
        return 1;
  } else {
    uint8_t v = op == AIR_AND ? 0xdb : op == AIR_OR ? 0xeb : 0xef;
    static const uint8_t add[] = {0xfc, 0xfd, 0xfe, 0xd4},
                         sub[] = {0xf8, 0xf9, 0xfa, 0xfb};
    unsigned lane = width == 1 ? 0 : width == 2 ? 1 : width == 4 ? 2 : 3;
    if (op == AIR_ADD)
      v = add[lane];
    if (op == AIR_SUB)
      v = sub[lane];
    for (size_t i = 0; i + 4 < c->size; i++)
      if (c->bytes[i] == 0x66) {
        size_t j = i + 1;
        if ((c->bytes[j] & 0xf0) == 0x40)
          j++;
        if (j + 2 < c->size && c->bytes[j] == 0x0f && c->bytes[j + 1] == v &&
            (c->bytes[j + 2] & 0xc0) == 0xc0)
          return 1;
      }
  }
  return 0;
}
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
static void *exec_code(const AirMachineCode *c) {
  void *p = mmap(NULL, c->size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, c->bytes, c->size);
  __builtin___clear_cache(p, (char *)p + c->size);
  assert(!mprotect(p, c->size, PROT_READ | PROT_EXEC));
  return p;
}
typedef uint64_t (*Call)(void *, void *);
#if defined(__x86_64__)
typedef uint64_t(__attribute__((ms_abi)) * CallWin)(void *, void *);
#endif
static void run(void *p, AirTarget t, void *in, void *out) {
#if defined(__x86_64__)
  if (t == AIR_TARGET_X64_WIN64) {
    assert(((CallWin)p)(in, out) == 73);
    return;
  }
#else
  (void)t;
#endif
  assert(((Call)p)(in, out) == 73);
}
static unsigned differential(const AirMachineCode *sc, const AirMachineCode *vc,
                             AirTarget t, AirOp op, unsigned width, int d,
                             int a, int b) {
#if defined(__x86_64__)
  if (t == AIR_TARGET_AARCH64)
    return 0;
#else
  if (t != AIR_TARGET_AARCH64)
    return 0;
#endif
  void *s = exec_code(sc), *v = exec_code(vc);
  uint32_t rng = 111;
  for (unsigned k = 0; k < 128; k++) {
    unsigned char input[FRAME + 2], x[FRAME + 2] = {42}, y[FRAME + 2] = {42},
                                              ref[FRAME + 2] = {42};
    for (unsigned i = 1; i <= FRAME; i++) {
      rng = rng * 1664525u + 1013904223u;
      input[i] = rng >> 24;
    }
    if (k < 2 && (op == AIR_ADD || op == AIR_SUB)) {
      /* Explicit carry/wrap and borrow across, but never between, lanes. */
      memset(input + 1 + FRAME + a, k ? 0 : 255, 16);
      memset(input + 1 + FRAME + b, 0, 16);
      for (unsigned j = 0; j < 16; j += width)
        input[1 + FRAME + b + (int)j] = 1;
    }
    memcpy(ref + 1, input + 1, FRAME);
    for (unsigned j = 0; j < 16; j += width) {
      uint64_t l = 0, r = 0;
      memcpy(&l, input + 1 + FRAME + a + j, width);
      memcpy(&r, input + 1 + FRAME + b + j, width);
      uint64_t z = op == AIR_AND   ? l & r
                   : op == AIR_OR  ? l | r
                   : op == AIR_XOR ? l ^ r
                   : op == AIR_ADD ? l + r
                                   : l - r;
      memcpy(ref + 1 + FRAME + d + j, &z, width);
    }
    run(s, t, input + 1, x + 1);
    run(v, t, input + 1, y + 1);
    assert(!memcmp(x, ref, sizeof ref) && !memcmp(y, ref, sizeof ref));
  }
  assert(!munmap(s, sc->size) && !munmap(v, vc->size));
  return 128;
}
#endif
int main(int argc, char **argv) {
  const AirTarget targets[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64,
                               AIR_TARGET_AARCH64};
  const AirOp ops[] = {AIR_AND, AIR_OR, AIR_XOR, AIR_ADD, AIR_SUB};
  const unsigned cert = AIR_SLP_PLAIN_FRAME | AIR_SLP_LANE_ARITH;
  unsigned forms = 0, comparisons = 0;
  Fixture x;
  /* Optional export of emitted AArch64 kernels for external QEMU/hardware
   * execution. */
  FILE *arm = argc >= 2 ? fopen(argv[1], "wb") : NULL;
  FILE *fall = argc == 3 ? fopen(argv[2], "wb") : NULL;
  if (argc == 3)
    assert(fall);
  if (argc >= 2)
    assert(arm);
  for (unsigned t = 0; t < 3; t++)
    for (unsigned w = 1; w <= 8; w *= 2)
      for (unsigned o = 0; o < 5; o++)
        for (unsigned k = 0; k < 3; k++) {
          int d = -94, a = k == 1 ? d : -69, b = k == 2 ? -64 : -31;
          fixture(&x, w, ops[o], d, a, b, 16 / w);
          if (o >= 3)
            decline(&x, targets[t], AIR_SLP_PLAIN_FRAME);
          AirMachineCode sc = {0}, vc = {0};
          decline(&x, targets[t], 0);
          assert(air_compile_copy(targets[t], &x.f, &sc));
          assert(air_slp_pack_frame(targets[t], &x.f, cert) == 1);
          assert(air_valid(&x.f) && air_compile_copy(targets[t], &x.f, &vc));
          assert(simd(&vc, targets[t], ops[o], w) &&
                 !simd(&sc, targets[t], ops[o], w));
          if (arm && t == 2) {
            unsigned hdr[] = {o, (unsigned)(FRAME + d), (unsigned)(FRAME + a),
                              (unsigned)(FRAME + b), (unsigned)vc.size};
            assert(fwrite(hdr, sizeof hdr, 1, arm) == 1 &&
                   fwrite(vc.bytes, vc.size, 1, arm) == 1);
          }
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
          comparisons += differential(&sc, &vc, targets[t], ops[o], w, d, a, b);
#endif
          forms++;
          air_machine_code_dispose(&sc);
          air_machine_code_dispose(&vc);
        }
  if (arm)
    assert(!fclose(arm));
  if (fall)
    assert(!fclose(fall));
  unsigned rejects = 0;
#define F() fixture(&x, 4, AIR_XOR, -96, -64, -32, 4)
#define NO()                                                                   \
  do {                                                                         \
    decline(&x, AIR_TARGET_X64_SYSV, AIR_SLP_PLAIN_FRAME);                     \
    rejects++;                                                                 \
  } while (0)
  F();
  decline(&x, AIR_TARGET_RV64, AIR_SLP_PLAIN_FRAME);
  rejects++;
  F();
  decline(&x, AIR_TARGET_X64_SYSV, 17);
  rejects++;
  F();
  x.f.x64_no_sse = 1;
  NO();
  fixture(&x, 4, AIR_XOR, -93, -94, -32, 4);
  NO();
  fixture(&x, 4, AIR_XOR, -94, -93, -32, 4);
  NO();
  fixture(&x, 4, AIR_XOR, -96, -64, -12, 4);
  NO();
  fixture(&x, 4, AIR_XOR, -96, -64, -32, 3);
  NO();
  F();
  x.v[x.bin[2]].op = AIR_OR;
  NO();
  F();
  x.v[x.st[2]].aux = 2;
  NO();
  F();
  x.v[x.v[x.st[1]].a].imm++;
  NO();
  F();
  x.b.result = x.bin[2];
  NO();
  F();
  x.b.result = x.ld[1];
  NO();
  /* Frontend low-bit folding may leave a dead normalization chain on a
   * packed load. Its dead edges don't count as sharing; a returned chain
   * does. Leave all values unchanged when any live wrapper vetoes packing. */
  for (unsigned live = 0; live <= 1; ++live) {
    F();
    unsigned first = x.pad[0], second = x.pad[1];
    x.v[first] = (AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = x.ld[0], .aux = 4};
    x.v[second] = (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = first, .aux = 4};
    if (live)
      x.b.result = second;
    assert(air_valid(&x.f));
    if (live) {
      NO();
    } else {
      assert(air_slp_pack_frame(AIR_TARGET_X64_SYSV, &x.f, cert) == 1);
      assert(air_valid(&x.f));
      assert(x.v[x.ld[0]].op == AIR_NOP && x.v[first].op == AIR_NOP &&
             x.v[second].op == AIR_NOP);
    }
  }
  F();
  x.b.result = x.st[1];
  NO();
  F();
  x.b.result = x.v[x.st[1]].a;
  NO();
  F();
  x.v[x.pad[2]] = (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 1};
  NO();
  F();
  x.v[x.pad[2]] =
      (AirValue){.op = AIR_UDIV, .type = AIR_U64, .a = x.ld[2], .b = 1};
  NO();
  F();
  x.v[x.ld[1]].a = 0;
  NO();
  F();
  x.v[x.pad[2]] = (AirValue){
      .op = AIR_STORE, .type = AIR_U64, .a = 0, .b = x.v[x.st[1]].a, .aux = 8};
  NO();
  /* A single 8-byte lane, or overlapping 8-byte lanes, must stay scalar. */
  fixture(&x, 8, AIR_XOR, -96, -64, -32, 1);
  NO();
  fixture(&x, 8, AIR_OR, -96, -89, -32, 2);
  NO();
  /* Subtraction is directional: one swapped lane does not have the same shape.
   */
  fixture(&x, 4, AIR_SUB, -94, -69, -31, 4);
  {
    AirValue *v = &x.v[x.bin[2]];
    unsigned a = v->a;
    v->a = v->b;
    v->b = a;
  }
  decline(&x, AIR_TARGET_X64_SYSV, cert);
  rejects++;
  fixture(&x, 4, AIR_ADD, -94, -69, -31, 4);
  for (unsigned j = 0; j < 4; j++)
    x.v[x.bin[j]].type = AIR_I64;
  decline(&x, AIR_TARGET_X64_SYSV, cert);
  rejects++;
  fixture(&x, 8, AIR_SUB, -93, -94, -31, 2);
  decline(&x, AIR_TARGET_X64_WIN64, cert);
  rejects++;
  fixture(&x, 4, AIR_ADD, -94, -69, -31, 4);
  assert(air_slp_pack_frame(AIR_TARGET_X64_SYSV, &x.f, cert) == 1);
  {
    AirMachineCode valid = {0}, invalid = {0};
    assert(air_compile_copy(AIR_TARGET_AARCH64, &x.f, &valid) && valid.bytes);
    air_machine_code_dispose(&valid);
    assert(!air_compile_copy(AIR_TARGET_RV64, &x.f, &invalid) &&
           !invalid.bytes);
    x.f.x64_no_sse = 1;
    assert(!air_compile_copy(AIR_TARGET_X64_SYSV, &x.f, &invalid) &&
           !invalid.bytes);
  }
  rejects += 2;
  F();
  x.f.frame_size = 8;
  NO();
  printf("SLP %u native encodings, %u differential input/ABI cases, %u decline "
         "controls\n",
         forms, comparisons, rejects);
  return 0;
}
