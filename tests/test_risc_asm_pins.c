#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#  include <unistd.h>
#endif

#include "air/air.h"
#include "air/emitters/risc64.h"
#include "air/ir.h"

static void build_pin_asm_fn(int rv, AirFunction *f, AirValue *v, AirBlock *b,
                             AirRawAsm *ra, uint8_t *asm_bytes, uint8_t *abi) {
  /* AArch64: add x22, x22, #7 (0x91001ed6)
   * RV64:    addi s2, s2, 7   (0x00790913) */
  uint32_t insn = rv ? 0x00790913u : 0x91001ed6u;
  unsigned reg = rv ? 18u : 22u;
  asm_bytes[0] = (uint8_t)(insn & 0xffu);
  asm_bytes[1] = (uint8_t)((insn >> 8) & 0xffu);
  asm_bytes[2] = (uint8_t)((insn >> 16) & 0xffu);
  asm_bytes[3] = (uint8_t)((insn >> 24) & 0xffu);
  *ra = (AirRawAsm){.bytes = asm_bytes, .len = 4};

  v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[1] = (AirValue){.op = AIR_PIN_SET, .type = AIR_I64, .a = 0, .aux = (int)reg};
  v[2] = (AirValue){.op = AIR_RAW_ASM, .type = AIR_I64, .aux = 0};
  v[3] = (AirValue){.op = AIR_PIN_GET, .type = AIR_I64, .aux = (int)reg};
  v[4] = (AirValue){.op = AIR_PIN_ADDR, .type = AIR_I64, .aux = 0};
  v[5] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = 4, .aux = 8};
  v[6] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 3, .b = 5};
  *b = (AirBlock){.start = 0, .end = 7, .exit = AIR_RET, .result = 6};
  *abi = 0;
  *f = (AirFunction){
    .v = v, .nv = 7, .block = b, .nb = 1,
    .asms = ra, .nasms = 1,
    .argc = 1, .param_f64 = abi,
    .npins = 1, .pin_regs = {(int)reg},
  };
}

static void build_pin_call_fn(int rv, AirFunction *f, AirValue *v, AirBlock *b,
                              AirCall *call, AirCallArg *carg, uint8_t *abi) {
  unsigned cs_reg = rv ? 18u : 22u;  /* callee-saved: s2 / x22 */
  unsigned cl_reg = rv ? 15u : 9u;   /* caller-saved: a5 / x9 */
  v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[1] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
  v[2] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 10};
  v[3] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 2};
  v[4] = (AirValue){.op = AIR_PIN_SET, .type = AIR_I64, .a = 3, .aux = (int)cl_reg};
  v[5] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 20};
  v[6] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 5};
  v[7] = (AirValue){.op = AIR_PIN_SET, .type = AIR_I64, .a = 6, .aux = (int)cs_reg};
  v[8] = (AirValue){.op = AIR_CALL, .type = AIR_I64, .a = 1, .aux = 0};
  v[9] = (AirValue){.op = AIR_PIN_GET, .type = AIR_I64, .aux = (int)cl_reg};
  v[10] = (AirValue){.op = AIR_PIN_GET, .type = AIR_I64, .aux = (int)cs_reg};
  v[11] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 9};
  v[12] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 11, .b = 10};
  *b = (AirBlock){.start = 0, .end = 13, .exit = AIR_RET, .result = 12};
  *call = (AirCall){.nargs = 1};
  *carg = (AirCallArg){.val = 0};
  abi[0] = 0; abi[1] = 0;
  *f = (AirFunction){
    .v = v, .nv = 13, .block = b, .nb = 1,
    .calls = call, .ncalls = 1, .call_args = carg, .ncall_args = 1,
    .argc = 2, .param_f64 = abi,
    .npins = 2, .pin_regs = {(int)cs_reg, (int)cl_reg},
  };
}

static void build_rv64_tls_fn(AirFunction *f, AirValue *v, AirBlock *b) {
  v[0] = (AirValue){.op = AIR_SEG_LOAD, .type = AIR_U64, .imm = (uint64_t)-16};
  v[1] = (AirValue){.op = AIR_SEG_LOAD, .type = AIR_U64, .imm = 4096};
  v[2] = (AirValue){.op = AIR_SEG_LOAD, .type = AIR_U64, .imm = (uint64_t)-4096};
  v[3] = (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = 0, .b = 1};
  v[4] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 3, .b = 2};
  *b = (AirBlock){.start = 0, .end = 5, .exit = AIR_RET, .result = 4};
  *f = (AirFunction){.v = v, .nv = 5, .block = b, .nb = 1};
}

static void test_can_schedule_and_validation(void) {
  AirFunction f = {0};
  assert(air_can_schedule(&f) == 1);
  f.nasms = 1;
  assert(air_can_schedule(&f) == 0);
  f.nasms = 0;
  f.npins = 1;
  assert(air_can_schedule(&f) == 0);
  assert(air_can_schedule(NULL) == 0);

  for (int rv = 0; rv <= 1; rv++) {
    AirTarget target = rv ? AIR_TARGET_RV64 : AIR_TARGET_AARCH64;
    AirValue v[8];
    AirBlock b;
    AirRawAsm ra;
    uint8_t asm_bytes[4];
    uint8_t abi[1];
    AirFunction fn;
    build_pin_asm_fn(rv, &fn, v, &b, &ra, asm_bytes, abi);

    AirMachineCode code = {0};
    AirRelocs relocs = {0};
    AirCompileError err = {0};
    assert(air_compile_detailed(target, &fn, &code, &relocs, &err));
    assert(code.bytes && code.size > 0);
    assert(ra.emit_off < code.size);
    assert(memcmp(code.bytes + ra.emit_off, asm_bytes, 4) == 0);
    air_machine_code_dispose(&code);
    air_relocs_dispose(&relocs);

    /* Reject unaligned inline assembly. */
    ra.len = rv ? 1 : 3;
    assert(!air_compile_detailed(target, &fn, &code, &relocs, &err));
    air_machine_code_dispose(&code);
    air_relocs_dispose(&relocs);
    ra.len = 4;

    /* Reject conflicting pins (FP/LR/SP/scratch). */
    int bad_pins[4] = {rv ? 1 : 29, rv ? 2 : 30, rv ? 8 : 31, rv ? 7 : 8};
    unsigned nbad = rv ? 4 : 3; /* on AArch64 x8 is allocatable scratch only if too many pinned */
    for (unsigned bi = 0; bi < nbad; bi++) {
      fn.pin_regs[0] = bad_pins[bi];
      v[1].aux = bad_pins[bi];
      v[3].aux = bad_pins[bi];
      assert(!air_compile_detailed(target, &fn, &code, &relocs, &err));
      air_machine_code_dispose(&code);
      air_relocs_dispose(&relocs);
    }
  }

  /* Verify AArch64 is_short == 2 emits BL + AIR_RELOC_AARCH64_REL. */
  {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_CALL, .type = AIR_I64, .aux = 0},
    };
    AirBlock b = {.start = 0, .end = 2, .exit = AIR_RET, .result = 1};
    AirCall call = {.nargs = 1, .is_short = 2, .short_data_idx = 0};
    AirCallArg carg = {.val = 0};
    uint8_t abi = 0;
    AirFunction fn = {
      .v = v, .nv = 2, .block = &b, .nb = 1,
      .calls = &call, .ncalls = 1, .call_args = &carg, .ncall_args = 1,
      .argc = 1, .param_f64 = &abi,
    };
    AirMachineCode code = {0};
    AirRelocs relocs = {0};
    assert(air_compile_relocatable(AIR_TARGET_AARCH64, &fn, &code, &relocs));
    assert(relocs.count == 1 && relocs.items[0].kind == AIR_RELOC_AARCH64_REL);
    uint32_t insn = risc_read_word(code.bytes + relocs.items[0].site);
    assert(insn == 0x94000000u);
    air_machine_code_dispose(&code);
    air_relocs_dispose(&relocs);
  }
}

#if defined(__linux__)
static int tool_exists(const char *cmd) {
  char buf[256];
  snprintf(buf, sizeof buf, "command -v %s >/dev/null 2>&1", cmd);
  return system(buf) == 0;
}

static void write_asm_blob(FILE *fp, const char *name, const uint8_t *bytes, size_t len) {
  fprintf(fp, ".p2align 2\n.globl %s\n.type %s, %%function\n%s:\n", name, name, name);
  for (size_t i = 0; i < len; i++) {
    if (i % 16 == 0) fprintf(fp, "  .byte ");
    fprintf(fp, "%s0x%02x", (i % 16) ? "," : "", bytes[i]);
    if (i % 16 == 15 || i + 1 == len) fputc('\n', fp);
  }
}

static void run_qemu_suite(int rv) {
  const char *cc = rv ? "riscv64-linux-gnu-gcc" : "aarch64-linux-gnu-gcc";
  const char *qemu = rv ? "qemu-riscv64" : "qemu-aarch64";
  if (!tool_exists(cc) || !tool_exists(qemu)) return;

  char tmpdir[] = "/tmp/air_risc_pins_XXXXXX";
  assert(mkdtemp(tmpdir) != NULL);

  char spath[256], cpath[256], binpath[256];
  snprintf(spath, sizeof spath, "%s/funcs.S", tmpdir);
  snprintf(cpath, sizeof cpath, "%s/main.c", tmpdir);
  snprintf(binpath, sizeof binpath, "%s/test.elf", tmpdir);

  AirTarget target = rv ? AIR_TARGET_RV64 : AIR_TARGET_AARCH64;
  FILE *sf = fopen(spath, "w");
  assert(sf);
  fprintf(sf, ".text\n");

  /* 1. pin_asm(x) -> 2 * (x + 7) */
  {
    AirValue v[8]; AirBlock b; AirRawAsm ra; uint8_t ab[4]; uint8_t abi[1]; AirFunction fn;
    build_pin_asm_fn(rv, &fn, v, &b, &ra, ab, abi);
    AirMachineCode code = {0}; AirRelocs rel = {0};
    assert(air_compile_relocatable(target, &fn, &code, &rel));
    write_asm_blob(sf, "air_pin_asm", code.bytes, code.size);
    air_machine_code_dispose(&code); air_relocs_dispose(&rel);
  }

  /* 2. pin_call(x, cb) -> cb(x) + (x + 10) + (x + 20) */
  {
    AirValue v[16]; AirBlock b; AirCall call; AirCallArg carg; uint8_t abi[2]; AirFunction fn;
    build_pin_call_fn(rv, &fn, v, &b, &call, &carg, abi);
    AirMachineCode code = {0}; AirRelocs rel = {0};
    assert(air_compile_relocatable(target, &fn, &code, &rel));
    write_asm_blob(sf, "air_pin_call", code.bytes, code.size);
    air_machine_code_dispose(&code); air_relocs_dispose(&rel);
  }

  /* 3. Target-specific extra: RV64 large TLS offsets, or AArch64 patched BL */
  if (rv) {
    AirValue v[8]; AirBlock b; AirFunction fn;
    build_rv64_tls_fn(&fn, v, &b);
    AirMachineCode code = {0}; AirRelocs rel = {0};
    assert(air_compile_relocatable(target, &fn, &code, &rel));
    write_asm_blob(sf, "air_rv_tls", code.bytes, code.size);
    air_machine_code_dispose(&code); air_relocs_dispose(&rel);
  } else {
    /* Emit caller (bl -> local callee immediately appended) and patch BL reloc. */
    AirValue v[2] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_CALL, .type = AIR_I64, .aux = 0},
    };
    AirBlock b = {.start = 0, .end = 2, .exit = AIR_RET, .result = 1};
    AirCall call = {.nargs = 1, .is_short = 2, .short_data_idx = 0};
    AirCallArg carg = {.val = 0};
    uint8_t abi = 0;
    AirFunction caller = {
      .v = v, .nv = 2, .block = &b, .nb = 1,
      .calls = &call, .ncalls = 1, .call_args = &carg, .ncall_args = 1,
      .argc = 1, .param_f64 = &abi,
    };
    AirValue cv[3] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 100},
      {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
    };
    AirBlock cb = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
    AirFunction callee = {.v = cv, .nv = 3, .block = &cb, .nb = 1, .argc = 1, .param_f64 = &abi};
    AirMachineCode m_caller = {0}, m_callee = {0};
    AirRelocs rel = {0};
    assert(air_compile_relocatable(AIR_TARGET_AARCH64, &caller, &m_caller, &rel));
    assert(air_compile(AIR_TARGET_AARCH64, &callee, &m_callee));
    assert(rel.count == 1 && rel.items[0].kind == AIR_RELOC_AARCH64_REL);
    size_t callee_off = (m_caller.size + 3u) & ~3u;
    uint8_t *combined = calloc(1, callee_off + m_callee.size);
    assert(combined);
    memcpy(combined, m_caller.bytes, m_caller.size);
    memcpy(combined + callee_off, m_callee.bytes, m_callee.size);
    assert(risc_patch_relative(combined + rel.items[0].site, 0,
                               (int64_t)callee_off - (int64_t)rel.items[0].site));
    write_asm_blob(sf, "air_a64_bl", combined, callee_off + m_callee.size);
    free(combined);
    air_machine_code_dispose(&m_caller);
    air_machine_code_dispose(&m_callee);
    air_relocs_dispose(&rel);
  }
  fclose(sf);

  FILE *cf = fopen(cpath, "w");
  assert(cf);
  fprintf(cf,
    "#include <stdint.h>\n"
    "extern int64_t air_pin_asm(int64_t x);\n"
    "extern int64_t air_pin_call(int64_t x, int64_t (*cb)(int64_t));\n"
    "static __attribute__((noinline)) int64_t helper(int64_t x) { return x * 3 + 1; }\n");
  if (rv) {
    fprintf(cf,
      "extern uint64_t air_rv_tls(void);\n"
      "int main(void) {\n"
      "  if (air_pin_asm(10) != 34) return 1;\n"
      "  if (air_pin_call(5, helper) != (16 + 15 + 25)) return 2;\n"
      "  uint64_t buf[1200] = {0};\n"
      "  buf[600 - 2] = 0x1111222233334444ULL;\n"
      "  buf[600 + 512] = 0x0102030405060708ULL;\n"
      "  buf[600 - 512] = 0x0010203040506070ULL;\n"
      "  register uint64_t old_tp __asm__(\"tp\");\n"
      "  uint64_t saved_tp = old_tp;\n"
      "  __asm__ volatile (\"mv tp, %0\" :: \"r\"(&buf[600]) : \"memory\");\n"
      "  uint64_t got = air_rv_tls();\n"
      "  __asm__ volatile (\"mv tp, %0\" :: \"r\"(saved_tp) : \"memory\");\n"
      "  uint64_t want = (0x1111222233334444ULL ^ 0x0102030405060708ULL) + 0x0010203040506070ULL;\n"
      "  if (got != want) return 3;\n"
      "  return 0;\n"
      "}\n");
  } else {
    fprintf(cf,
      "extern int64_t air_a64_bl(int64_t x);\n"
      "int main(void) {\n"
      "  if (air_pin_asm(10) != 34) return 1;\n"
      "  if (air_pin_call(5, helper) != (16 + 15 + 25)) return 2;\n"
      "  if (air_a64_bl(42) != 142) return 3;\n"
      "  return 0;\n"
      "}\n");
  }
  fclose(cf);

  char cmd[1024];
  snprintf(cmd, sizeof cmd, "%s -O2 -static %s %s -o %s", cc, cpath, spath, binpath);
  assert(system(cmd) == 0);
  snprintf(cmd, sizeof cmd, "%s %s", qemu, binpath);
  assert(system(cmd) == 0);

  remove(spath); remove(cpath); remove(binpath); rmdir(tmpdir);
}
#endif

int main(void) {
  test_can_schedule_and_validation();
#if defined(__linux__)
  run_qemu_suite(0);
  run_qemu_suite(1);
#endif
  return 0;
}
