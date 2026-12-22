/* Optional native test, NOT an ABI change. From the AIR root, use a
 * matching e2k build with AIR_ENABLE_E2K_BACKEND=ON, default linkage
 * and profiling off:
 *   lcc -O2 -ffix-lcc-bug123567 -Iinclude tools/e2k_retbench/leaf.c \
 *     src/e2k_bridge.c src/e2k_gateway.S build/libair.a -lm -o leaf
 *   ./leaf
 *
 * The fixture owns the immutable images, pins each throughout its calls,
 * and knows its exact nonvariadic integer signature. Never decode a raw
 * AIR operand or resolve a mutable slot by looking at its current value.
 * The private entry never becomes the public function pointer.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "air/air.h"
#include "../../src/e2k_bridge.h"
#include "../../src/e2k_encode.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#if AIR_E2K_LINK_BYPASS || AIR_E2K_PROFILE
#error "Build this standalone experiment against the baseline ABI."
#endif
#define IMM air_e2k_imm
#define REG air_e2k_reg

typedef struct {
  uint64_t target;
  uint32_t writes;
} Bypass;

static uint32_t loadle(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static int exact_packet(const uint8_t *p, size_t n, AirE2kBundle *b) {
  uint8_t code[AIR_E2K_BUNDLE_MAX];
  return air_e2k_pack(b, code, sizeof(code)) == n && !memcmp(code, p, n);
}
static int ordinary_reg(unsigned x, uint32_t ready) {
  return x >= 0x80 && x < 0x98 && (ready & (1u << (x - 0x80)));
}
static int operand(const uint8_t *p, unsigned words, unsigned x, uint32_t ready,
                   AirE2kOperand *out) {
  if (ordinary_reg(x, ready)) {
    *out = REG(x);
    return 1;
  }
  if (x >= 0xc0 && x < 0xd0) {
    *out = IMM(x - 0xc0);
    return 1;
  }
  if (x < 0xd0 || x > 0xde || (x & 3) >= words)
    return 0;
  unsigned index = words - (x & 3) - 1;
  uint32_t lo = loadle(p + index * 4);
  if (x < 0xd8)
    *out = IMM((int16_t)(lo >> ((x & 4) ? 16 : 0)));
  else if (x < 0xdc)
    *out = IMM((int32_t)lo);
  else if (index)
    *out = IMM((uint64_t)loadle(p + index * 4 - 4) << 32 | lo);
  else
    return 0;
  return 1;
}
static AirE2kOpcode pure_op(unsigned op) {
  switch (op) {
  case 0x01:
    return AIR_E2K_ANDD;
  case 0x03:
    return AIR_E2K_ANDND;
  case 0x05:
    return AIR_E2K_ORD;
  case 0x07:
    return AIR_E2K_ORND;
  case 0x09:
    return AIR_E2K_XORD;
  case 0x0b:
    return AIR_E2K_XORND;
  case 0x11:
    return AIR_E2K_ADDD;
  case 0x13:
    return AIR_E2K_SUBD;
  case 0x19:
    return AIR_E2K_SHLD;
  case 0x1b:
    return AIR_E2K_SHRD;
  case 0x1d:
    return AIR_E2K_SARD;
  case 0x21:
    return AIR_E2K_MULD;
  case 0x70:
    return AIR_E2K_UMULHD;
  default:
    return AIR_E2K_OPCODE_COUNT;
  }
}
/* Decode a bounded straight-line pure integer leaf from its actual bytes.
 * Repacking every packet excludes speculative forms, AAS, CDS, unrecognized
 * ALES, branches, hidden control fields or operand/LTS aliases. */
static int proof(const uint8_t *p, size_t n, uintptr_t rx, unsigned nargs,
                 unsigned caller_window, Bypass *out) {
  if (!p || n < 24 || n > 512 || (n & 7) || !rx || (rx & 7) || rx > UINTPTR_MAX - n ||
      air_e2k_target_padding(rx) || nargs > 8 || caller_window < 16 || !out)
    return 0;
  unsigned wd = loadle(p + 12) >> 5;
  AirE2kBundle head = {0};
  if (wd < 8 || wd > 32 || !air_e2k_setwd(&head, wd, 1, 1) ||
      !air_e2k_movtd(&head, 3, REG(air_e2k_r(AIR_E2K_LINK))) || !exact_packet(p, 16, &head))
    return 0;
  uint8_t pad[288];
  size_t align = air_e2k_target_padding(rx + 16);
  if (align > sizeof(pad) || 16 + align >= n || !air_e2k_pad(pad, align) ||
      memcmp(p + 16, pad, align))
    return 0;
  uint32_t init = (1u << nargs) - 1, writes = 0;
  size_t start = 16 + align;
  for (size_t off = start; off < n;) {
    uint32_t hs = loadle(p + off);
    unsigned len = 8 * (((hs >> 4) & 7) + 1);
    if (off + len > n)
      return 0;
    unsigned final = off + len == n, pos = 1 + final, nops = (hs >> 7) & 7;
    uint32_t defs = 0;
    AirE2kBundle b = {0};
    for (unsigned ch = 0; ch < 6; ch++) {
      if (!(hs & (1u << (26 + ch))))
        continue;
      if (pos >= len / 4)
        return 0;
      uint32_t word = loadle(p + off + 4 * pos++);
      unsigned a = (word >> 16) & 255, x = (word >> 8) & 255, d = word & 255;
      AirE2kOpcode op = pure_op(word >> 24);
      AirE2kOperand src2;
      if (op == AIR_E2K_OPCODE_COUNT ||
          (!ordinary_reg(a, init) && !(a >= 0xc0 && a <= 0xdf)) ||
          !operand(p + off, len / 4, x, init, &src2) ||
          !(d == 0x80 || (d >= 0x8d && d < 0x98)) || d - 0x80 >= caller_window ||
          d - 0x80 >= 2 * wd || (defs & (1u << (d - 0x80))) ||
          !air_e2k_add(&b, ch, op, d, a, src2))
        return 0;
      defs |= 1u << (d - 0x80);
    }
    if ((!defs && !final) || (nops && !air_e2k_nop(&b, nops)) ||
        (final && !air_e2k_ct(&b, 3, AIR_E2K_ALWAYS)) || !exact_packet(p + off, len, &b))
      return 0;
    off += len;
    init |= defs;
    writes |= defs;
  }
  if (!(init & 1) || air_e2k_target_padding(rx + start))
    return 0;
  *out = (Bypass){.target = rx + start, .writes = writes};
  return 1;
}

static size_t emit(uint8_t *dst, const AirE2kBundle *packet) {
  size_t len = air_e2k_pack(packet, dst, AIR_E2K_BUNDLE_MAX);
  assert(len);
  return len;
}

/* This caller owns r0..23. Its only live value across the transfer is
 * r8 (the gateway's return PC). The checked body preserves r8 and WD.
 * A general caller must account for *all* live registers it intersects. */
static size_t caller(uint8_t *dst, unsigned off, Bypass bp) {
  assert(!(bp.writes & (1u << AIR_E2K_LINK)));
  assert(!air_e2k_target_padding(off));
  AirE2kBundle b = {0};
  assert(air_e2k_setwd(&b, 12, 1, 1) && air_e2k_disp(&b, 3, 0));
  size_t n = emit(dst, &b);
  b = (AirE2kBundle){0};
  assert(air_e2k_movtd(&b, 1, air_e2k_literal64(bp.target)));
  n += emit(dst + n, &b);
  b = (AirE2kBundle){0};
  assert(air_e2k_ct(&b, 1, AIR_E2K_ALWAYS));
  n += emit(dst + n, &b);
  size_t pad = air_e2k_target_padding(off + n);
  assert(air_e2k_pad(dst + n, pad));
  n += pad;
  assert(air_e2k_patch_disp(dst, n, n));
  assert(!air_e2k_target_padding(off + n));
  b = (AirE2kBundle){0};
  assert(air_e2k_movtd(&b, 1, REG(air_e2k_r(AIR_E2K_LINK))));
  /* The extra +1 proves the leaf returned through our DISP, not via r8. */
  assert(air_e2k_add(&b, 1, AIR_E2K_ADDD, air_e2k_r(0), air_e2k_r(0), IMM(1)));
  n += emit(dst + n, &b);
  b = (AirE2kBundle){0};
  assert(air_e2k_ct(&b, 1, AIR_E2K_ALWAYS));
  return n + emit(dst + n, &b);
}

enum { ADD, MUL, COMPOUND, WIDE, DIV, ID, XOR5, KINDS };
static uint64_t reference(unsigned which, uint64_t a, uint64_t b) {
  switch (which) {
  case ADD:
    return a + b;
  case MUL:
    return a * b;
  case COMPOUND:
    return (a + b) * b;
  case WIDE:
    return a + UINT64_C(0x1234567887654321);
  case DIV:
    return a / b;
  case ID:
    return a;
  case XOR5:
    return a ^ 5;
  }
  assert(0);
  return 0;
}

static size_t leaf(uint8_t *dst, unsigned off, unsigned which) {
  AirValue x[] = {{.op = AIR_ARG},
                  {.op = AIR_ARG, .imm = 1},
                  {.op = AIR_ADD, .a = 0, .b = 1},
                  {.op = AIR_MUL, .a = 2, .b = 1}};
  AirBlock b[] = {{.end = 3, .exit = AIR_RET, .result = 2}};
  switch (which) {
  case MUL:
    x[2].op = AIR_MUL;
    break;
  case COMPOUND:
    b[0].end = 4;
    b[0].result = 3;
    break;
  case WIDE:
    x[1] = (AirValue){.op = AIR_IMM, .imm = UINT64_C(0x1234567887654321)};
    break;
  case DIV:
    x[2].op = AIR_UDIV;
    break;
  case ID:
    x[2] = (AirValue){.op = AIR_ARG};
    break;
  case XOR5:
    x[1] = (AirValue){.op = AIR_IMM, .imm = 5};
    x[2].op = AIR_XOR;
    break;
  }
  AirFunction f = {AIR_LITERAL(x, b), .argc = 2, .param_f64 = (uint8_t[2]){0},
                   .e2k_code_page_offset = off};
  f.nv = b[0].end;
  AirMachineCode m = {0};
  assert(air_compile_detailed(AIR_TARGET_E2K, &f, &m, NULL, NULL));
  size_t n = m.size;
  assert(n && n <= 512);
  memcpy(dst, m.bytes, n);
  air_machine_code_dispose(&m);
  return n;
}

static uint64_t run(uint8_t *pc, int64_t a, int64_t b) {
  static _Alignas(16) uint8_t stack[16384];
  AirE2kThread *t = air_e2k_thread();
  AirE2kEntry e;
  int64_t args[] = {a, b};
  assert(air_e2k_entry_begin(&e, t, (uintptr_t)pc, (uintptr_t)(stack + sizeof(stack)), 0,
                             (uintptr_t)air_e2k_guest_leave, 2, args));
  int64_t result = air_e2k_gateway(&e);
  assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_DONE && !t->pending.pc);
  return (uint64_t)result;
}

int main(void) {
  unsigned offsets[] = {0, 0x378, 0xdb0, 0xdb8, 0xed0, 0xed8, 0xe90};
  unsigned direct = 0, ordinary = 0, refused = 0;
  enum { EXTENT = 16384 };
  for (unsigned kind = 0; kind < KINDS; ++kind)
    for (unsigned j = 0; j < AIR_ARRAY_COUNT(offsets); ++j) {
      unsigned offset = offsets[j], calloff = offsets[(j + 2) % AIR_ARRAY_COUNT(offsets)];
      uint8_t *code =
          mmap(NULL, EXTENT, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      assert(code != MAP_FAILED && !((uintptr_t)code & 4095));
      uint8_t *public_entry = code + offset, *test_entry = code + 8192 + calloff;
      size_t n = leaf(public_entry, offset, kind);
      Bypass bp = {0};
      int eligible = proof(public_entry, n, (uintptr_t)public_entry, 2, 24, &bp);
      assert(eligible == (kind != DIV));
      if (eligible) {
        assert(bp.target ==
               (uintptr_t)public_entry + 16 + air_e2k_target_padding(offset + 16));
        assert(caller(test_entry, calloff, bp) <= 512);
      } else
        ++refused;
      __builtin___clear_cache((char *)code, (char *)code + EXTENT);
      assert(!mprotect(code, EXTENT, PROT_READ | PROT_EXEC));
      for (unsigned i = 0; i < 32; ++i) {
        int64_t a = 127 + i * 3, b = 11 + i * 5;
        uint64_t expected = reference(kind, a, b);
        assert(run(public_entry, a, b) == expected);
        ++ordinary;
        if (eligible) {
          assert(run(test_entry, a, b) == expected + 1);
          ++direct;
        }
      }
      assert(!munmap(code, EXTENT));
    }
  printf("e2k leaf: %u public and %u private returns; %u trapping-operation candidates "
         "declined\n",
         ordinary, direct, refused);
  return 0;
}
