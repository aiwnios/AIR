/* Host builds inspect the actual relocations, relative branch destinations
 * and wide instruction stream. On e2k Linux link e2k_bridge.c and
 * e2k_gateway.S: the same fixtures also run as W^X guest functions. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "air/memory_ops.h"
#include "air/air.h"
#include "air/e2k.h"
#include "../src/e2k_encode.h"
#include "../src/e2k_decode.h"
#include "../src/e2k_bridge.h"
#include "../src/private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__e2k__) || defined(__e2k)
#define NATIVE 1
#include <sys/mman.h>
#else
#define NATIVE 0
#endif

#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define ARG(n) {.op=AIR_ARG, .imm=(n)}
#define IMM(n) {.op=AIR_IMM, .imm=(uint64_t)(n)}
#define BIN(operation, lhs, rhs) {.op=AIR_##operation, .a=(lhs), .b=(rhs)}
#define RET(first, last, id) {.start=(first), .end=(last), .result=(id), .exit=AIR_RET}
#define FN(v,b,n) {AIR_LITERAL(v,b), .argc=(n), .param_f64=(uint8_t[16]){0}}
#define COUNT(a) ((unsigned)AIR_ARRAY_COUNT(a))

typedef struct {
  uint8_t *base, *entry;
  size_t len;
  AirE2kStats stats;
} Image;

static unsigned builds, executions;
static const char *test_name;

static uint32_t word(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}

static void inspect(const uint8_t *bytes, size_t n, unsigned rx, const AirE2kStats *stats) {
  CHECK(n && n <= AIR_MAX_BYTES && !(n % 8));
  AirE2kStats trace = {0};
  for (size_t i = 0; i < n;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    size_t dec_n = air_e2k_decode(bytes + i, n - i, d);
    CHECK(dec_n && i + dec_n <= n);
    if (d[AIR_E2K_DEC_FLAGS] & AIR_E2K_D_APB) {
      CHECK(dec_n == 16 && i > 0);
      ++trace.packet_count;
      ++trace.occupancy[0];
      i += 16;
      continue;
    }
    uint32_t hs = word(bytes + i);
    unsigned len = (((hs >> 4) & 7) + 1) * 8;
    CHECK(dec_n == len && (hs & 15) * 4 < len);
    CHECK(!(d[AIR_E2K_DEC_FLAGS] & (AIR_E2K_D_UNKNOWN | AIR_E2K_D_SDISP |
                                   AIR_E2K_D_RETURN | AIR_E2K_D_CALL)));
    unsigned slot = 1 + ((hs >> 12) & 1);
    unsigned active = 0;
    for (unsigned ch = 0; ch < 6; ++ch) {
      if (!(hs & (1u << (26+ch)))) continue;
      CHECK(slot*4 < len);
      const uint64_t *decoded = d + AIR_E2K_DEC_HEADER + ch * AIR_E2K_DEC_STRIDE;
      CHECK(decoded[AIR_E2K_DEC_NAME] && decoded[AIR_E2K_DEC_ALS] == word(bytes + i + 4*slot));
      unsigned opcode = bytes[i + slot*4 + 3] & 127;
      unsigned mas = (unsigned)((decoded[AIR_E2K_DEC_ATTR] >> AIR_E2K_D_MAS_SHIFT) & 127u);
      /* Some non-memory operations reuse these opcode numbers, but
       * never on the channels reserved for the corresponding access. */
      if (opcode >= 0x64 && opcode <= 0x67 && (0x2d & (1u<<ch))) ++trace.memory.loads;
      if (opcode >= 0x24 && opcode <= 0x27 && (0x24 & (1u<<ch))) ++trace.memory.stores;
      if ((opcode == 0x1e || opcode == 0x1f) && (0x24 & (1u<<ch)) && mas == AIR_E2K_MAS_AAURW)
        ++trace.memory.stores;
      ++trace.channels[ch];
      ++active;
      ++slot;
    }
    ++trace.packet_count;
    ++trace.occupancy[active];
    trace.alu_slots += active;
    trace.nop_cycles += (hs >> 7) & 7;
    if (i == 0) {
      CHECK(hs & 0x8000);
      unsigned wd = word(bytes + len - 4 - ((hs >> 16) & 3)*4);
      CHECK(stats->window_gprs == 2*(wd >> 5));
    }
    if (hs & 0x4000) {
      CHECK(slot*4 < len);
      uint32_t cs = word(bytes + i + 4*slot++);
      /* Allow DISP/IBRANCH (op=0) and LDISP %ctpr2 (0x90000000); reject native RETURN/SDISP. */
      CHECK(!(cs & 0x30000000u) || (cs & 0xf0000000u) == 0x90000000u);
      int64_t delta = (int64_t)(cs & 0x0fffffffu);
      if (delta & 0x08000000) delta -= 0x10000000;
      CHECK((int64_t)d[AIR_E2K_DEC_DELTA] == 8*delta);
      int64_t target = (int64_t)i + 8*delta;
      CHECK(target >= 0 && (uint64_t)target < n);
      CHECK(!air_e2k_target_padding(rx + (uintptr_t)target));
    }
    if (hs & 0x8000) {
      CHECK(slot*4 < len);
      CHECK(word(bytes + i + 4*slot) >> 28 != 5); /* no hardware call */
    }
    i += len;
  }
  CHECK(stats->code_bytes == n && stats->packet_count == trace.packet_count);
  CHECK(stats->alu_slots == trace.alu_slots && stats->nop_cycles == trace.nop_cycles);
  CHECK(!memcmp(stats->channels, trace.channels, sizeof(trace.channels)));
  CHECK(!memcmp(stats->occupancy, trace.occupancy, sizeof(trace.occupancy)));
  CHECK(stats->memory.loads == trace.memory.loads && stats->memory.stores == trace.memory.stores);
  CHECK(stats->is_leaf == !stats->call_sites && stats->frame_bytes % 16 == 0);
  CHECK(stats->window_gprs == ((stats->gpr_high_water + 1) & ~1u));
  CHECK(stats->caller_saves.loads == stats->caller_saves.stores);
}

static Image build(AirFunction *f, const uintptr_t *data, unsigned ndata) {
  AirMachineCode code = {0};
  AirRelocs rs = {0};
  AirCompileError err = {0};
  Image image = {0};
  AirE2kStats *saved = f->e2k_stats;
  f->e2k_stats = &image.stats;
  if (!air_compile_detailed(AIR_TARGET_E2K, f, &code, &rs, &err)) {
    fprintf(stderr, "%s: %s, line %u\n", test_name, err.message, err.line);
    exit(1);
  }
  CHECK(!err.message && !err.line);
  f->e2k_stats = saved;
  unsigned rx = f->e2k_code_page_offset;
  inspect(code.bytes, code.size, rx, &image.stats);
  CHECK((ndata != 0) == (rs.count != 0));
  for (size_t i = 0; i < rs.count; ++i) {
    const AirReloc *r = rs.items + i;
    CHECK(r->kind == AIR_RELOC_E2K_LITERAL64 && r->count == 8);
    CHECK(r->id < ndata && r->site <= code.size-8);
    uint8_t *site = code.bytes + r->site;
    uint64_t address = data[r->id] + (uint64_t)r->addend;
    air_e2k_write_literal64(site, address);
    CHECK(((uint64_t)word(site)<<32 | word(site+4)) == address);
  }
  air_relocs_dispose(&rs);
  image.len = code.size + rx;
#if NATIVE
  image.base = mmap(NULL, image.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  CHECK(image.base != MAP_FAILED);
#else
  image.base = malloc(image.len);
  CHECK(image.base);
#endif
  image.entry = image.base + rx;
  memcpy(image.entry, code.bytes, code.size);
#if NATIVE
  CHECK(!mprotect(image.base, image.len, PROT_READ|PROT_EXEC));
  __builtin___clear_cache((char *)image.entry, (char *)image.entry + code.size);
#endif
  air_machine_code_dispose(&code);
  ++builds;
  return image;
}

static void expect(Image image, unsigned count, const int64_t *args, uint64_t expected) {
#if NATIVE
  static _Alignas(16) uint8_t stack[1 << 18];
  AirE2kEntry entry;
  AirE2kThread *t = air_e2k_thread();
  t->fs = UINT64_C(0x0011223344556677);
  t->gs = UINT64_C(0x1234567887654321);
  CHECK(air_e2k_entry_begin(&entry, t, (uintptr_t)image.entry,
        (uintptr_t)(stack + sizeof(stack)), 0, (uintptr_t)air_e2k_guest_leave, count, args));
  uint64_t result = (uint64_t)air_e2k_gateway(&entry);
  CHECK(air_e2k_entry_end(&entry) == AIR_E2K_ENTRY_DONE);
  if (result != expected) {
    fprintf(stderr, "%s: got 0x%llx, expected 0x%llx\n", test_name,
            (unsigned long long)result, (unsigned long long)expected);
    exit(1);
  }
  ++executions;
#else
  (void)image; (void)count; (void)args; (void)expected;
#endif
}

static void release(Image image) {
#if NATIVE
  CHECK(!munmap(image.base, image.len));
#else
  free(image.base);
#endif
}

static void leaves(void) {
  test_name = "integer leaf";
  AirValue v[] = {ARG(0), ARG(1), BIN(ADD,0,1)};
  AirBlock b[] = {RET(0,3,2)};
  AirFunction f = FN(v,b,2);
  Image image = build(&f, NULL, 0);
  CHECK(image.stats.is_leaf && !image.stats.frame_bytes && !image.stats.memory.stores &&
        !image.stats.memory.loads && image.stats.return_sites == 1);
  expect(image, 2, (int64_t[]){15,27}, 42);
  release(image);

  test_name = "Fs/Gs globals";
  AirValue tls[] = {{.op=AIR_SEG_LOAD}, {.op=AIR_SEG_LOAD,.aux=1,.imm=8}, BIN(XOR,0,1)};
  f = (AirFunction)FN(tls,b,0);
  image = build(&f, NULL, 0);
  expect(image, 0, NULL, UINT64_C(0x0011223344556677) ^ UINT64_C(0x1234567887654321));
  release(image);

  test_name = "relocated data and pointer slot";
  uint64_t data[] = {9, 0x13245};
  uint64_t *slot = &data[1];
  uintptr_t refs[] = {(uintptr_t)data, (uintptr_t)&slot};
  AirValue addr[] = {{.op=AIR_DATA_ADDR,.imm=8}, {.op=AIR_SHORT_ADDR,.aux=1},
                     {.op=AIR_ICMP,.a=0,.b=1,.aux=AIR_CC_EQ}, {.op=AIR_LOAD,.aux=8},
                     BIN(ADD,2,3)};
  AirBlock ret[] = {RET(0,5,4)};
  f = (AirFunction)FN(addr,ret,0);
  image = build(&f, refs, 2);
  expect(image, 0, NULL, data[1]+1);
  release(image);

  test_name = "logical frame and signed load";
  AirValue frame[] = {ARG(0), {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
                      {.op=AIR_STORE,.a=1,.b=0,.aux=2}, {.op=AIR_LOAD,.a=1,.aux=18}};
  AirBlock last[] = {RET(0,4,3)};
  f = (AirFunction)FN(frame,last,1);
  f.frame_size = 8;
  image = build(&f, NULL, 0);
  CHECK(image.stats.direct_frame.loads == 1 && image.stats.direct_frame.stores == 1);
  expect(image, 1, (int64_t[]){0x1ff80}, (uint64_t)-128);
  release(image);
}

static void control_flow(void) {
  uint32_t offsets[4];
  AirE2kBlockMap map = {offsets, COUNT(offsets)};
  test_name = "loop-carried variable";
  AirValue v[] = {IMM(0), {.op=AIR_VSET,.a=0},
                  {.op=AIR_VGET}, IMM(1), BIN(ADD,2,3), {.op=AIR_VSET,.a=4},
                  ARG(0), {.op=AIR_ICMP,.a=4,.b=6,.aux=AIR_CC_SLT},
                  {.op=AIR_VGET}};
  AirBlock b[] = {{.end=2,.exit=AIR_NEXT},
                  {.start=2,.end=8,.exit=AIR_JNZ,.result=7,.target=1}, RET(8,9,8)};
  AirFunction f = FN(v,b,1);
  f.vars = (AirVar[]){{.type=AIR_I64}};
  f.nvars = 1;
  f.e2k_code_page_offset = 0xdb0;
  f.e2k_blocks = &map;
  Image image = build(&f, NULL, 0);
  CHECK(image.stats.padding_bytes == 64 && image.stats.padding_packets == 1);
  CHECK(offsets[0] < offsets[1] && offsets[1] < offsets[2] && offsets[2] < image.stats.code_bytes);
  for (unsigned k = 0; k < 3; ++k)
    CHECK(!air_e2k_target_padding(f.e2k_code_page_offset + offsets[k]));
  expect(image, 1, (int64_t[]){13}, 13);
  expect(image, 1, (int64_t[]){-1}, 1);
  release(image);

  test_name = "PC-relative label and indirect jump";
  AirValue addr[] = {{.op=AIR_LADDR,.aux=2}, IMM(3), IMM(41)};
  AirBlock targets[] = {{.end=1,.exit=AIR_JMPI,.result=0}, RET(1,2,1), RET(2,3,2)};
  f = (AirFunction)FN(addr,targets,0);
  f.e2k_code_page_offset = 0xe98;
  f.e2k_blocks = &map;
  image = build(&f, NULL, 0);
  CHECK(offsets[0] < offsets[2] && offsets[2] < image.stats.code_bytes);
  CHECK(offsets[1] == UINT32_MAX); /* computed jump, only block 2 is address-taken */
  expect(image, 0, NULL, 41);
  release(image);

  test_name = "signed sparse range switch";
  AirSwitchCase cases[] = {{(uint64_t)-71,1,3}, {(uint64_t)-1,2,0},
                            {0,1,7}, {9,2,0}, {100,1,50}, {INT64_MAX,2,0}};
  AirSwitch sw[] = {{0,COUNT(cases),3}};
  AirValue values[] = {ARG(0), IMM(11), IMM(22), IMM(33)};
  AirBlock blocks[] = {{.end=1,.exit=AIR_SWITCH}, RET(1,2,1), RET(2,3,2), RET(3,4,3)};
  f = (AirFunction)FN(values,blocks,1);
  f.switches = sw; f.nswitches = 1;
  f.switch_cases = cases; f.nswitch_cases = COUNT(cases);
  f.e2k_code_page_offset = 0xd30;
  f.e2k_blocks = &map;
  image = build(&f, NULL, 0);
  for (unsigned k = 0; k < 4; ++k) CHECK(offsets[k] < image.stats.code_bytes);
  int64_t keys[] = {INT64_MIN,-72,-71,-69,-68,-67,-1,0,7,8,9,10,99,100,150,151,INT64_MAX};
  for (unsigned i = 0; i < COUNT(keys); ++i) {
    int64_t x = keys[i];
    uint64_t answer = (x >= -71 && x <= -68) || (x >= 0 && x <= 7) ||
                      (x >= 100 && x <= 150) ? 11 : x == -1 || x == 9 || x == INT64_MAX ? 22 : 33;
    expect(image, 1, keys+i, answer);
  }
  release(image);
}

/* Unlike a repeated DISP inside a loop, its prelude targets a later
 * body packet. The labeled and computed entries both enter the prelude. */
static int has_loop_prelude(Image image) {
  for (size_t i = 0; i < image.stats.code_bytes;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    size_t sz = air_e2k_decode(image.entry + i, image.stats.code_bytes - i, d);
    CHECK(sz);
    if ((d[AIR_E2K_DEC_FLAGS] & AIR_E2K_D_DISP) &&
        d[AIR_E2K_DEC_PREP] == 2 && (int64_t)d[AIR_E2K_DEC_DELTA] > 0) return 1;
    i += sz;
  }
  return 0;
}

static void loop_entries(void) {
  test_name = "prepared self-loop from direct and escaped entry";
  AirValue x[] = {ARG(2), {.op=AIR_LADDR,.aux=3}, ARG(1),
                  {.op=AIR_LOAD,.aux=8,.a=2}, IMM(1), BIN(ADD,3,4),
                  {.op=AIR_STORE,.aux=8,.a=2,.b=5}, ARG(0),
                  {.op=AIR_ICMP,.a=5,.b=7,.aux=AIR_CC_ULT},
                  ARG(1), {.op=AIR_LOAD,.aux=8,.a=9}};
  AirBlock xb[] = {{.end=1,.exit=AIR_JNZ,.result=0,.target=2},
                   {.start=1,.end=1,.exit=AIR_JMP,.target=3},
                   {.start=1,.end=2,.exit=AIR_JMPI,.result=1},
                   {.start=2,.end=9,.exit=AIR_JNZ,.result=8,.target=3},
                   RET(9,11,10)};
  AirFunction f = FN(x,xb,3);
  f.e2k_code_page_offset = 0xeb0;
  uint32_t offsets[COUNT(xb)];
  f.e2k_blocks = &(AirE2kBlockMap){offsets, COUNT(offsets)};
  Image loop = build(&f, NULL, 0);
  CHECK(has_loop_prelude(loop));
  /* A named loop begins at the external entry that prepares CTPR2,
   * not its body-only backedge; jumping to the latter skips the DISP. */
  uint64_t header[AIR_E2K_DEC_WORDS];
  CHECK(offsets[3] < loop.stats.code_bytes);
  CHECK(air_e2k_decode(loop.entry + offsets[3], loop.stats.code_bytes - offsets[3], header));
  CHECK((header[AIR_E2K_DEC_FLAGS] & AIR_E2K_D_DISP) && header[AIR_E2K_DEC_PREP] == 2);
  for (unsigned route = 0; route <= 1; ++route) {
    for (unsigned n = 1; n <= 17; n += 4) {
      uint64_t state = 0;
      expect(loop, 3, (int64_t[]){n,(intptr_t)&state,route}, n);
      if (NATIVE) CHECK(state == n);
    }
  }

  /* Calling the previous loop clobbers CTPR2. The outer loop MUST use
   * its ordinary branch setup instead of trusting a cached back edge. */
  test_name = "a guest call invalidates prepared loop eligibility";
  AirValue y[] = {ARG(0), ARG(1), IMM(2), IMM(0), IMM((uintptr_t)loop.entry),
                  {.op=AIR_CALL,.a=4}, ARG(1), {.op=AIR_LOAD,.aux=8,.a=6},
                  ARG(0), {.op=AIR_ICMP,.a=7,.b=8,.aux=AIR_CC_ULT},
                  ARG(1), {.op=AIR_LOAD,.aux=8,.a=10}};
  AirBlock yb[] = {{.end=10,.exit=AIR_JNZ,.result=9,.target=0}, RET(10,12,11)};
  f = (AirFunction)FN(y,yb,2);
  f.calls = (AirCall[]){{.nargs=3}}; f.ncalls = 1;
  f.call_args = (AirCallArg[]){{.val=2},{.val=1},{.val=3}}; f.ncall_args = 3;
  Image no_hint = build(&f, NULL, 0);
  CHECK(!has_loop_prelude(no_hint));
  uint64_t state = 0;
  expect(no_hint, 2, (int64_t[]){7,(intptr_t)&state}, 7);
  if (NATIVE) CHECK(state == 7);
  release(no_hint);
  release(loop);
}

static void calls(void) {
  test_name = "guest calls, argument overflow and incoming homes";
  AirValue callee[] = {ARG(0), ARG(7), ARG(8), ARG(9), BIN(ADD,0,1), BIN(ADD,2,3), BIN(ADD,4,5)};
  AirBlock sum[] = {RET(0,7,6)};
  AirFunction g = FN(callee,sum,10);
  Image child = build(&g, NULL, 0);
  int64_t args[] = {1,2,3,4,5,6,7,8,9,10};
  expect(child, COUNT(args), args, 28);

  AirValue caller[] = {ARG(0), IMM(5), BIN(ADD,0,1), IMM((uintptr_t)child.entry),
                       IMM(1),IMM(2),IMM(3),IMM(4),IMM(5),IMM(6),IMM(7),IMM(8),IMM(9),IMM(10),
                       {.op=AIR_CALL,.a=3}, BIN(ADD,14,2), ARG(0), BIN(ADD,15,16), BIN(ADD,17,2)};
  AirBlock ret[] = {RET(0,19,18)};
  AirCallArg ca[10];
  for (unsigned i = 0; i < 10; ++i) ca[i] = (AirCallArg){.val=i+4};
  AirCall cs[] = {{.nargs=10}};
  AirFunction f = FN(caller,ret,1);
  f.call_args = ca; f.ncall_args = COUNT(ca); f.calls = cs; f.ncalls = 1;
  f.e2k_code_page_offset = 0xe80;
  Image parent = build(&f, NULL, 0);
  CHECK(parent.stats.call_sites == 1 && parent.stats.return_sites == 1);
  /* Bypass includes the two predicated native-resume reloads, even if a
   * particular guest-only execution leaves the predicate false. */
  unsigned refills = AIR_E2K_LINK_BYPASS ? 1 : 0;
  CHECK(parent.stats.return_pc.stores == 1 && parent.stats.return_pc.loads == 1 + refills);
  CHECK(parent.stats.caller_fp.stores == 1 && parent.stats.caller_fp.loads == 1 + refills);
  CHECK(parent.stats.save_slots == 1 && parent.stats.caller_saves.stores == 1);
  CHECK(parent.stats.argument_homes.loads >= 1 && parent.stats.argument_homes.stores == 1);
  CHECK(parent.stats.outgoing_args.stores == 2);
  /* No ordinary memory references here: the disjoint categories must
   * explain the whole decoded memory trace. */
  CHECK(parent.stats.memory.loads == 3 + 3*refills + parent.stats.argument_homes.loads);
  CHECK(parent.stats.memory.stores == 6);
  expect(parent, 1, (int64_t[]){20}, 98);
  release(parent);
  release(child);

  test_name = "recursive call through late-bound pointer slot";
  uintptr_t self = 0;
  AirValue fact[] = {ARG(0), IMM(1), {.op=AIR_ICMP,.a=0,.b=1,.aux=AIR_CC_ULE},
                     ARG(0), IMM(1), BIN(SUB,3,4), {.op=AIR_CALL}, BIN(MUL,3,6), IMM(1)};
  AirBlock fb[] = {{.end=3,.exit=AIR_JNZ,.target=2,.result=2}, RET(3,8,7), RET(8,9,8)};
  f = (AirFunction)FN(fact,fb,1);
  f.call_args = (AirCallArg[]){{.val=5}}; f.ncall_args = 1;
  f.calls = (AirCall[]){{.nargs=1,.is_short=1}}; f.ncalls = 1;
  Image rec = build(&f, (uintptr_t[]){(uintptr_t)&self}, 1);
  self = (uintptr_t)rec.entry;
  CHECK(rec.stats.return_sites == 2 && rec.stats.return_pc.loads == 2 + refills);
  CHECK(rec.stats.return_pc.stores == 1 && rec.stats.caller_fp.stores == 1);
  expect(rec, 1, (int64_t[]){10}, 3628800);
  expect(rec, 1, (int64_t[]){0}, 1);
  release(rec);
}

/* A low-pressure caller may have an active FP/PC mirror even if its
 * callee used the full window. Give it work after the call to test
 * the resumed continuation before the next return. */
static Image low_pressure_caller(Image callee) {
  AirValue w[] = {ARG(0), IMM((uintptr_t)callee.entry), {.op=AIR_CALL,.a=1},
                  IMM(7), BIN(ADD,2,3)};
  AirBlock b[] = {RET(0,5,4)};
  AirFunction f = FN(w,b,1);
  f.calls = (AirCall[]){{.nargs=1}}; f.ncalls = 1;
  f.call_args = (AirCallArg[]){{.val=0}}; f.ncall_args = 1;
  return build(&f, NULL, 0);
}

static void pressure(void) {
  test_name = "based registers and spill pressure";
  enum { N = 120 };
  AirValue v[N*4+3] = {ARG(0)};
  uint64_t data[N], sum = 0;
  unsigned n = 1;
  for (unsigned i = 0; i < N; ++i) {
    data[i] = UINT64_C(0x13412312001)*i + 17;
    sum += data[i];
    v[n++] = (AirValue)IMM(i*8);
    v[n] = (AirValue)BIN(ADD,0,n-1); ++n;
    v[n] = (AirValue){.op=AIR_LOAD,.a=n-1,.aux=8}; ++n;
  }
  unsigned accumulator = 3;
  for (unsigned i = 1; i < N; ++i) {
    v[n] = (AirValue)BIN(ADD,accumulator,3*i+3);
    accumulator = n++;
  }
  AirBlock b[] = {RET(0,n,accumulator)};
  AirFunction f = FN(v,b,1);
  f.nv = n;
  Image image = build(&f, NULL, 0);
  CHECK(image.len > 8 && image.stats.window_gprs > 64);
  CHECK(image.stats.spill_slots && image.stats.spills.stores && image.stats.spills.loads);
  expect(image, 1, (int64_t[]){(intptr_t)data}, sum);
  test_name = "small caller, full-window leaf";
  Image inner = low_pressure_caller(image);
  expect(inner, 1, (int64_t[]){(intptr_t)data}, sum + 7);

  /* Turn the same pressure kernel into a non-leaf, preserving the
   * original sum over a call to inner. The return sequence is now
   * full-window leaf -> small -> full-window non-leaf -> small. */
  test_name = "alternating small and full-window callers";
  v[n++] = (AirValue)IMM((uintptr_t)inner.entry);
  v[n] = (AirValue){.op=AIR_CALL,.a=n-1}; ++n;
  v[n] = (AirValue)BIN(ADD,accumulator,n-1); ++n;
  f.nv = b[0].end = n;
  b[0].result = n-1;
  f.calls = (AirCall[]){{.nargs=1}}; f.ncalls = 1;
  f.call_args = (AirCallArg[]){{.val=0}}; f.ncall_args = 1;
  Image wide = build(&f, NULL, 0);
  CHECK(wide.stats.window_gprs == 100 && wide.stats.spill_slots);
  CHECK(wide.stats.return_pc.loads == 1 && wide.stats.caller_fp.loads == 1);
  Image outer = low_pressure_caller(wide);
  expect(outer, 1, (int64_t[]){(intptr_t)data}, 2*sum + 14);
  release(outer);
  release(wide);
  release(inner);
  release(image);
}

static void small_memory(void) {
  uint8_t bytes[280], expected[280];
  for (unsigned j = 0; j < sizeof(bytes); ++j) expected[j] = bytes[j] = (uint8_t)(j*31);
  test_name = "overlapping 127-byte copy";
  AirValue copy[] = {ARG(0), ARG(1), {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0),.a=0,.b=1,.imm=127}, IMM(1)};
  AirBlock b[] = {RET(0,4,3)};
  AirFunction f = FN(copy,b,2);
  Image image = build(&f, NULL, 0);
  memmove(expected+3, expected, 127);
  expect(image, 2, (int64_t[]){(intptr_t)(bytes+3),(intptr_t)bytes}, 1);
  if (NATIVE) CHECK(!memcmp(bytes, expected, sizeof(bytes)));
  release(image);

  test_name = "masked tail fill and compare";
  AirValue fill[] = {ARG(0), ARG(1), {.op = AIR_MEMORY,.a=0,.aux = air_memory_aux(AIR_MEM_FILL_BYTE, 202),.imm=23},
                     {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COMPARE_DIFFERENT, 0),.a=0,.b=1,.imm=23}};
  f = (AirFunction)FN(fill,b,2);
  image = build(&f, NULL, 0);
  memset(bytes+200, 202, 23);
  expect(image, 2, (int64_t[]){(intptr_t)bytes,(intptr_t)(bytes+200)}, 0);
  bytes[222] = 4;
  expect(image, 2, (int64_t[]){(intptr_t)bytes,(intptr_t)(bytes+200)}, 1);
  release(image);

  test_name = "overlapping vector sources";
  memcpy(expected, bytes, sizeof(bytes));
  for (unsigned i = 0; i < 16; ++i) expected[5+i] = bytes[i] ^ bytes[11+i];
  AirValue vec[] = {ARG(0), ARG(1), ARG(2),
                    {.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=0,.b=1,.c=2,.aux=AIR_VEC_XOR}};
  f = (AirFunction)FN(vec,b,3);
  image = build(&f, NULL, 0);
  expect(image, 3, (int64_t[]){(intptr_t)(bytes+5),(intptr_t)bytes,(intptr_t)(bytes+11)},
         (uintptr_t)(bytes+5));
  if (NATIVE) CHECK(!memcmp(bytes, expected, sizeof(bytes)));
  release(image);
}

static void atomics(void) {
  for (unsigned width = 1; width <= 8; width *= 2) {
    uint64_t cell = UINT64_C(0x8877665544332211);
    uint64_t mask = UINT64_MAX >> ((8-width)*8);
    test_name = "atomic fetch-add";
    AirValue rmw[] = {ARG(0), ARG(1), {.op=AIR_ATOMIC_RMW,.a=0,.b=1,.aux=(int)width}};
    AirBlock rb[] = {RET(0,3,2)};
    AirFunction f = FN(rmw,rb,2);
    Image image = build(&f, NULL, 0);
    uint64_t before = cell;
    expect(image, 2, (int64_t[]){(intptr_t)&cell,9}, before & mask);
    if (NATIVE) CHECK(cell == before + 9);
    release(image);

    test_name = "strong CAS match and mismatch";
    AirValue cas[] = {ARG(0), ARG(1), ARG(2), {.op=AIR_ATOMIC_CAS,.type=AIR_U64,
                      .a=0,.b=1,.c=2,.aux=(int)width}};
    AirBlock cb[] = {RET(0,4,3)};
    f = (AirFunction)FN(cas,cb,3);
    image = build(&f, NULL, 0);
    before = cell;
    expect(image, 3, (int64_t[]){(intptr_t)&cell,99,77}, before & mask);
    if (NATIVE) CHECK(cell == before);
    expect(image, 3, (int64_t[]){(intptr_t)&cell,(int64_t)before,44}, before & mask);
    if (NATIVE) CHECK(cell == ((before & ~mask) | 44));
    release(image);
  }
  for (unsigned lock = 0; lock < 2; ++lock) {
    test_name = "negative bit offset";
    uint8_t bytes[] = {0x87,0x55};
    AirValue bit[] = {ARG(0), ARG(1), {.op=AIR_BITOP,.a=0,.b=1,.aux=(int)(4|lock)}};
    AirBlock b[] = {RET(0,3,2)};
    AirFunction f = FN(bit,b,2);
    Image image = build(&f, NULL, 0);
    expect(image, 2, (int64_t[]){(intptr_t)(bytes+1),-1}, 1);
    expect(image, 2, (int64_t[]){(intptr_t)(bytes+1),-1}, 0);
    if (NATIVE) CHECK(bytes[0] == 7 && bytes[1] == 0x55);
    release(image);
  }
}

static void bounds(void) {
  /* A returning guest reporter deliberately clobbers the low GPRs. The
   * checked function needs an SSA value and two incoming arguments after
   * either branch, including the overflow pointer for argument 9. */
  test_name = "bounds reporter";
  uint64_t report[3] = {0};
  uintptr_t data[] = {(uintptr_t)report};
  AirValue handler[] = {
    ARG(0), ARG(1), {.op=AIR_DATA_ADDR}, {.op=AIR_DATA_ADDR,.imm=8},
    {.op=AIR_DATA_ADDR,.imm=16}, {.op=AIR_LOAD,.a=4,.aux=8}, IMM(1), BIN(ADD,5,6),
    {.op=AIR_STORE,.a=2,.b=0,.aux=8}, {.op=AIR_STORE,.a=3,.b=1,.aux=8},
    {.op=AIR_STORE,.a=4,.b=7,.aux=8}, IMM(0xdead)
  };
  AirBlock hb[] = {RET(0,12,11)};
  AirFunction hf = FN(handler,hb,2);
  Image reporter = build(&hf, data, 1);

  test_name = "signed shadow and returning bounds checks";
  const uint64_t base = UINT64_C(0x123450000000);
  int8_t shadow[] = {8,5,-3,0};
  static const int offsets[] = {-1,0,1,4,5,6,7,8,9,10,12,13,16,24,31,32};
  for (int width = 1; width <= 8; width *= 2) {
    AirValue v[] = {ARG(0), ARG(1), BIN(XOR,0,1), {.op=AIR_BOUNDS_CHECK,.a=0,.aux=width},
                    ARG(5), ARG(9), BIN(ADD,2,4), BIN(XOR,6,5)};
    AirBlock b[] = {RET(0,8,7)};
    AirFunction f = FN(v,b,10);
    f.bc_base = base;
    f.bc_span = sizeof(shadow)*8;
    f.bc_shadow = (uintptr_t)shadow;
    f.bc_fail_fn = NATIVE ? (uintptr_t)reporter.entry : 0x10000;
    f.e2k_code_page_offset = 0xda0;
    Image image = build(&f, NULL, 0);
    CHECK(image.stats.call_sites == 1 && image.stats.caller_saves.stores > 0);
    for (unsigned i = 0; i < COUNT(offsets); ++i) {
      int off = offsets[i];
      int slow = (unsigned)off < f.bc_span && (off & 7) + width > shadow[off >> 3];
      uint64_t address = base + off;
      int64_t args[10] = {(int64_t)address,0x7654321,0,0,0,371,0,0,0,149};
      memset(report, 0, sizeof(report));
      expect(image, 10, args, ((address ^ 0x7654321) + 371) ^ 149);
      if (NATIVE) {
        CHECK(report[2] == (unsigned)slow);
        CHECK(!slow || (report[0] == address && report[1] == (unsigned)width));
      }
    }
    release(image);
  }
  release(reporter);
}

static void profile_copy(void) {
  /* Narrow integer legalization creates a separate AirFunction. The sink
   * must follow it without changing a single byte of the emitted image. */
  AirValue v[] = {{.op=AIR_ARG,.type=AIR_U8}, {.op=AIR_ARG,.imm=1,.type=AIR_U8},
                  {.op=AIR_ADD,.a=0,.b=1,.type=AIR_U8}};
  AirBlock b[] = {RET(0,3,2)};
  AirFunction f = FN(v,b,2);
  AirMachineCode plain = {0}, profiled = {0};
  AirE2kStats stats = {0};
  CHECK(air_compile_copy(AIR_TARGET_E2K, &f, &plain));
  f.e2k_stats = &stats;
  uint32_t offsets[] = {UINT32_MAX, 0x11223344};
  f.e2k_blocks = &(AirE2kBlockMap){offsets, COUNT(offsets)};
  CHECK(air_compile_copy(AIR_TARGET_E2K, &f, &profiled));
  CHECK(offsets[0] > 0 && offsets[0] < profiled.size && offsets[1] == 0x11223344);
  CHECK(plain.size == profiled.size && !memcmp(plain.bytes, profiled.bytes, plain.size));
  inspect(profiled.bytes, profiled.size, 0, &stats);
  air_machine_code_dispose(&plain);
  air_machine_code_dispose(&profiled);
}

static void block_map(void) {
  /* Branch folded: the materialized but unreachable return must not
   * acquire a source label. An empty NEXT has no distinct packet either. */
  AirValue v[] = {IMM(0), IMM(13), IMM(27)};
  AirBlock b[] = {{.end=1,.exit=AIR_JNZ,.result=0,.target=3},
                  {.start=1,.end=1,.exit=AIR_NEXT}, RET(1,2,1), RET(2,3,2)};
  AirFunction f = FN(v,b,0);
  uint32_t offsets[] = {1,2,3,4};
  AirE2kBlockMap map = {offsets, 3};
  f.e2k_blocks = &map;
  AirCompileError error = {0};
  AirMachineCode code = {0};
  CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &code, NULL, &error));
  CHECK(!code.bytes && !code.size && error.message);
  CHECK(!memcmp(offsets, (uint32_t[]){1,2,3,4}, sizeof(offsets)));
  map.capacity = COUNT(offsets);
  CHECK(air_compile_copy(AIR_TARGET_E2K, &f, &code));
  CHECK(offsets[0] == UINT32_MAX && offsets[1] == UINT32_MAX && offsets[3] == UINT32_MAX);
  CHECK(offsets[2] > 0 && offsets[2] < code.size && !(offsets[2] & 7));
  air_machine_code_dispose(&code);
  /* More than 64 blocks: no small-CFG cutoff and no stack recursion. */
  AirBlock chain[129] = {{0}};
  for (unsigned k = 0; k < COUNT(chain); ++k) chain[k].exit = AIR_NEXT;
  chain[COUNT(chain)-1] = (AirBlock)RET(0,1,0);
  AirValue leaf[] = {IMM(7)};
  uint32_t path[COUNT(chain)];
  f = (AirFunction)FN(leaf,chain,0);
  f.e2k_blocks = &(AirE2kBlockMap){path, COUNT(path)};
  CHECK(air_compile_copy(AIR_TARGET_E2K, &f, &code));
  for (unsigned k = 0; k + 1 < COUNT(chain); ++k) CHECK(path[k] == UINT32_MAX);
  CHECK(path[COUNT(chain)-1] < code.size);
  air_machine_code_dispose(&code);
}

static void failures(void) {
  AirValue v[] = {{.op=AIR_DATA_ADDR,.line=42}};
  AirBlock b[] = {RET(0,1,0)};
  AirFunction f = FN(v,b,0);
  AirCompileError error = {0};
  AirE2kStats stats = {.code_bytes=123}, original = stats;
  uint32_t offset = 1234;
  f.e2k_blocks = &(AirE2kBlockMap){&offset, 1};
  f.e2k_stats = &stats;
  AirMachineCode code = {0};
  AirRelocs rs = {0};
  CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &code, NULL, &error));
  CHECK(!code.bytes && !code.size && error.message && error.line == 42 && offset == 1234);
  v[0] = (AirValue)IMM(7);
  unsigned bad[] = {4,0xdc0,0xdf8,0xee0,0xff8,4096};
  for (unsigned i = 0; i < COUNT(bad); ++i) {
    f.e2k_code_page_offset = (uint16_t)bad[i];
    CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &code, &rs, &error));
    CHECK(!code.bytes && !code.size && !rs.items && !rs.count && error.message);
  }
  f.e2k_code_page_offset = 0;
  f.npins = 1;
  CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &code, &rs, &error));
  CHECK(!code.bytes && !rs.items && error.message);
  f.npins = 0;
  v[0] = (AirValue){.op=AIR_RAW_ASM};
  f.asms = (AirRawAsm[]){{0}}; f.nasms = 1;
  CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &code, &rs, &error));
  CHECK(!code.bytes && !rs.items && error.message);
  AirValue guarded[] = {ARG(0), {.op=AIR_BOUNDS_CHECK,.aux=4,.line=59}};
  AirBlock gb[] = {RET(0,2,0)};
  f = (AirFunction)FN(guarded,gb,1);
  f.e2k_stats = &stats;
  f.bc_base = 0x10000;
  f.bc_span = 32;
  f.bc_shadow = 0x20000;
  f.bc_fail_fn = 0x30dc0; /* Cannot jump into this bank. */
  CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &code, &rs, &error));
  CHECK(!code.bytes && !rs.items && error.message && error.line == 59);
  f.bc_fail_fn = 0x30000;
  f.bc_shadow = 0;
  CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &code, &rs, &error));
  CHECK(!code.bytes && !rs.items && error.message && error.line == 59);
  CHECK(!memcmp(&stats, &original, sizeof(stats)));
}

static void check_add_before_mul_no_alias(const AirMachineCode *code, uint32_t start_off) {
  int mul_src = -1, saw_add = 0, saw_mul = 0;
  size_t mul_off = 0;
  for (size_t off = start_off; off < code->size && !saw_mul;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    size_t len = air_e2k_decode(code->bytes + off, code->size - off, d);
    CHECK(len);
    for (unsigned ch = 0; ch < 6; ++ch) {
      const uint64_t *dec = d + AIR_E2K_DEC_HEADER + ch * AIR_E2K_DEC_STRIDE;
      const char *nm = (const char *)(uintptr_t)dec[AIR_E2K_DEC_NAME];
      if (!nm) continue;
      if (!strcmp(nm, "muld")) {
        saw_mul = 1;
        mul_src = (int)dec[AIR_E2K_DEC_SRC1];
        mul_off = off;
      }
    }
    off += len;
  }
  CHECK(saw_mul && mul_src >= 0 && mul_src < 0xc0);
  for (size_t off = start_off; off <= mul_off;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    size_t len = air_e2k_decode(code->bytes + off, code->size - off, d);
    CHECK(len);
    for (unsigned ch = 0; ch < 6; ++ch) {
      const uint64_t *dec = d + AIR_E2K_DEC_HEADER + ch * AIR_E2K_DEC_STRIDE;
      const char *nm = (const char *)(uintptr_t)dec[AIR_E2K_DEC_NAME];
      if (!nm) continue;
      if (!strcmp(nm, "addd") && dec[AIR_E2K_DEC_SRC1] < 0xc0 &&
          dec[AIR_E2K_DEC_SRC2] < 0xc0) {
        saw_add = 1;
        CHECK((int)dec[AIR_E2K_DEC_DST] != mul_src);
      }
    }
    off += len;
  }
  CHECK(saw_add);
}

/* Regression for producer coalescing into promoted frame / AirVar registers:
 * an earlier aliased LOAD/VGET live across the producer would be overwritten if
 * coalescing fails to check still-live aliases in the destination register. */
static void coalesce_live_alias_conflict(void) {
  uint32_t offsets[3];
  AirE2kBlockMap map = {offsets, COUNT(offsets)};

  test_name = "coalesce frame load/store live alias conflict";
  AirValue fv[] = {
    /* block 0 [0..5): frame[-8] = a0; if (a0 & 1) goto block 2 */
    ARG(0), IMM(1), BIN(AND, 0, 1),
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_STORE,.a=3,.b=0,.aux=8},
    /* block 1 [5..8): frame[-8] = a1 */
    ARG(1), {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_STORE,.a=6,.b=5,.aux=8},
    /* block 2 [8..20): x = LOAD(-8); y = a0 + a1; z = x * 3; STORE(-8, y); return z + LOAD(-8) */
    ARG(0), ARG(1),
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_LOAD,.a=10,.aux=8},
    BIN(ADD, 8, 9), IMM(3), BIN(MUL, 11, 13),
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_STORE,.a=15,.b=12,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_LOAD,.a=17,.aux=8},
    BIN(ADD, 14, 18),
  };
  AirBlock fb[] = {
    {.start=0,.end=5,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=5,.end=8,.exit=AIR_JMP,.target=2},
    {.start=8,.end=20,.exit=AIR_RET,.result=19},
  };
  AirFunction ff = FN(fv, fb, 2);
  ff.frame_size = 16;
  ff.e2k_opt_flags = AIR_E2K_OPT_GREG_SPILL | AIR_E2K_OPT_ADDR_FOLD;
  AirMachineCode code = {0};
  AirE2kStats stats = {0};
  ff.e2k_stats = &stats;
  ff.e2k_blocks = &map;
  CHECK(air_compile_copy(AIR_TARGET_E2K, &ff, &code));
  CHECK(offsets[2] < code.size);
  inspect(code.bytes, code.size, 0, &stats);
  CHECK(stats.direct_frame.loads == 0 && stats.direct_frame.stores == 0);
  check_add_before_mul_no_alias(&code, offsets[2]);
  air_machine_code_dispose(&code);
  ff.e2k_blocks = NULL;

  Image fi = build(&ff, NULL, 0);
  expect(fi, 2, (int64_t[]){11, 5}, 11 * 3 + 16);
  expect(fi, 2, (int64_t[]){10, 5}, 5 * 3 + 15);
  release(fi);

  test_name = "coalesce VGET/VSET live alias conflict";
  AirValue vv[] = {
    /* block 0 [0..4): v0 = a0; if (a0 & 1) goto block 2 */
    ARG(0), IMM(1), BIN(AND, 0, 1),
    {.op=AIR_VSET,.a=0,.imm=0},
    /* block 1 [4..6): v0 = a1 */
    ARG(1), {.op=AIR_VSET,.a=4,.imm=0},
    /* block 2 [6..15): x = VGET(v0); y = a0 + a1; z = x * 3; VSET(v0, y); return z + VGET(v0) */
    ARG(0), ARG(1),
    {.op=AIR_VGET,.imm=0},
    BIN(ADD, 6, 7), IMM(3), BIN(MUL, 8, 10),
    {.op=AIR_VSET,.a=9,.imm=0},
    {.op=AIR_VGET,.imm=0},
    BIN(ADD, 11, 13),
  };
  AirBlock vb[] = {
    {.start=0,.end=4,.exit=AIR_JNZ,.result=2,.target=2},
    {.start=4,.end=6,.exit=AIR_JMP,.target=2},
    {.start=6,.end=15,.exit=AIR_RET,.result=14},
  };
  AirFunction vf = FN(vv, vb, 2);
  vf.vars = (AirVar[]){{.type=AIR_I64}};
  vf.nvars = 1;
  vf.e2k_opt_flags = AIR_E2K_OPT_GREG_SPILL;
  AirMachineCode vcode = {0};
  AirE2kStats vstats = {0};
  vf.e2k_stats = &vstats;
  vf.e2k_blocks = &map;
  CHECK(air_compile_copy(AIR_TARGET_E2K, &vf, &vcode));
  CHECK(offsets[2] < vcode.size);
  inspect(vcode.bytes, vcode.size, 0, &vstats);
  CHECK(vstats.variables.loads == 0 && vstats.variables.stores == 0);
  check_add_before_mul_no_alias(&vcode, offsets[2]);
  air_machine_code_dispose(&vcode);
  vf.e2k_blocks = NULL;

  Image vi = build(&vf, NULL, 0);
  expect(vi, 2, (int64_t[]){11, 5}, 11 * 3 + 16);
  expect(vi, 2, (int64_t[]){10, 5}, 5 * 3 + 15);
  release(vi);
}

/* Regression for if-conversion over promoted frame-slot registers when
 * f->nvars == 0 (the common case for HolyC functions): writes to promoted
 * leaf window GPRs or non-leaf %g26..%g31 slots inside an if-converted arm
 * must be predicated with the arm guard, never emitted speculatively (,sm). */
static void ifconv_promoted_frame_reg(void) {
  test_name = "ifconv predicates promoted frame-slot writes when nvars==0";
  uint32_t opts = AIR_E2K_OPT_ADDR_FOLD | AIR_E2K_OPT_IFCONV |
                  AIR_E2K_OPT_GREG_SPILL | AIR_E2K_OPT_CALLEE_SAVED |
                  AIR_E2K_OPT_V5_PIPES | AIR_E2K_OPT_SCHED_L1 |
                  AIR_E2K_OPT_SCHED_L2;
  /* Helper callee: returns a0 + 1 so the caller is non-leaf and promotes
   * frame[-8] into a callee-saved %g26..%g31 register. */
  AirValue cv[] = {ARG(0), IMM(1), BIN(ADD, 0, 1)};
  AirBlock cb[] = {RET(0, 3, 2)};
  AirFunction cf = FN(cv, cb, 1);
  cf.e2k_opt_flags = opts;
  Image callee = build(&cf, NULL, 0);
  uintptr_t callee_addr = (uintptr_t)callee.entry;

  /* Caller (nvars == 0, private frame[-8]):
   *   frame[-8] = callee(a0);
   *   if ((a1 & 1) == 0) { frame[-8] = 0; }      // 1-arm ifconv skip
   *   if ((a1 & 2) == 0) { frame[-8] = frame[-8] + 100; }
   *   else               { frame[-8] = frame[-8] + 200; } // 2-arm diamond
   *   return callee(frame[-8]); */
  AirValue v[] = {
    /* block 0 [0..7): r = callee(a0); frame[-8] = r; jnz (a1 & 1) -> blk 2 */
    ARG(0), {.op=AIR_DATA_ADDR,.aux=0}, {.op=AIR_CALL,.a=1},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_STORE,.a=3,.b=2,.aux=8},
    ARG(1), IMM(1), BIN(AND, 5, 6),
    /* block 1 [8..11): frame[-8] = 0 */
    IMM(0), {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_STORE,.a=9,.b=8,.aux=8},
    /* block 2 [11..14): jnz (a1 & 2) -> blk 4 */
    ARG(1), IMM(2), BIN(AND, 11, 12),
    /* block 3 [14..20): frame[-8] = frame[-8] + 100; jmp blk 5 */
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_LOAD,.a=14,.aux=8},
    IMM(100), BIN(ADD, 15, 16),
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_STORE,.a=18,.b=17,.aux=8},
    /* block 4 [20..26): frame[-8] = frame[-8] + 200; jmp blk 5 */
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_LOAD,.a=20,.aux=8},
    IMM(200), BIN(ADD, 21, 22),
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_STORE,.a=24,.b=23,.aux=8},
    /* block 5 [26..30): return callee(frame[-8]) */
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_LOAD,.a=26,.aux=8},
    {.op=AIR_DATA_ADDR,.aux=0}, {.op=AIR_CALL,.a=28,.aux=1},
  };
  AirBlock b[] = {
    {.start=0,.end=8,.exit=AIR_JNZ,.result=7,.target=2},
    {.start=8,.end=11,.exit=AIR_NEXT},
    {.start=11,.end=14,.exit=AIR_JNZ,.result=13,.target=4},
    {.start=14,.end=20,.exit=AIR_JMP,.target=5},
    {.start=20,.end=26,.exit=AIR_NEXT},
    {.start=26,.end=30,.exit=AIR_RET,.result=29},
  };
  AirCall calls[] = {
    {.arg_start=0,.nargs=1},
    {.arg_start=1,.nargs=1},
  };
  AirCallArg cargs[] = {{.val=0}, {.val=27}};
  AirFunction f = FN(v, b, 2);
  f.frame_size = 16;
  f.calls = calls; f.ncalls = COUNT(calls);
  f.call_args = cargs; f.ncall_args = COUNT(cargs);
  f.e2k_opt_flags = opts;

  Image img = build(&f, &callee_addr, 1);
  /* Frame slot [-8] must be promoted into %g26 (zero direct frame memory ops)
   * and zero speculative (,sm) writes may target %g26..%g31. */
  CHECK(img.stats.direct_frame.loads == 0 && img.stats.direct_frame.stores == 0);
  unsigned pred_g26_writes = 0;
  for (size_t off = 0; off < img.stats.code_bytes;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    size_t len = air_e2k_decode(img.entry + off, img.stats.code_bytes - off, d);
    CHECK(len);
    for (unsigned ch = 0; ch < 6; ++ch) {
      const uint64_t *dec = d + AIR_E2K_DEC_HEADER + ch * AIR_E2K_DEC_STRIDE;
      const char *nm = (const char *)(uintptr_t)dec[AIR_E2K_DEC_NAME];
      if (!nm) continue;
      if (dec[AIR_E2K_DEC_DST] >= air_e2k_g(26) &&
          dec[AIR_E2K_DEC_DST] <= air_e2k_g(31) &&
          !(dec[AIR_E2K_DEC_ATTR] & AIR_E2K_D_STORE)) {
        CHECK(!(dec[AIR_E2K_DEC_ATTR] & AIR_E2K_D_SM));
        if (dec[AIR_E2K_DEC_PRED]) ++pred_g26_writes;
      }
    }
    off += len;
  }
  CHECK(pred_g26_writes >= 3);
  /* Verify all 4 (a1 & 1, a1 & 2) combinations when executing natively. */
  expect(img, 2, (int64_t[]){40, 0}, 0 + 100 + 1);
  expect(img, 2, (int64_t[]){40, 1}, (40 + 1) + 100 + 1);
  expect(img, 2, (int64_t[]){40, 2}, 0 + 200 + 1);
  expect(img, 2, (int64_t[]){40, 3}, (40 + 1) + 200 + 1);
  release(img);
  release(callee);
}

static void volatile_backend_option(void) {
  for (unsigned direct = 0; direct < 2; ++direct) {
    AirValue v[] = {ARG(0), {.op=AIR_LOAD,.a=0,.aux=8 | AIR_MEM_VOLATILE,.line=17}, IMM(42)};
    AirBlock b[] = {RET(0, COUNT(v), 2)};
    AirFunction f = FN(v, b, 1);
    AirMachineCode mc = {0};
    AirCompileError err = {0};
    int ok = direct ? air_compile_e2k(&f, &mc, NULL, &err) :
                      air_compile_detailed(AIR_TARGET_E2K, &f, &mc, NULL, &err);
    if (AIR_EXPERIMENTAL_E2K_VOLATILE) {
      CHECK(ok && mc.bytes && mc.size);
      air_machine_code_dispose(&mc);
    } else {
      CHECK(!ok && !mc.bytes && !mc.size && err.line == 17 && err.message &&
            !strcmp(err.message, "volatile AIR memory is unsupported on this target"));
    }
  }
}

static void invalid_memory_modes(void) {
  AirValue v[] = {ARG(0), {.op=AIR_LOAD,.a=0,.aux=8,.line=17}};
  AirBlock b[] = {RET(0, COUNT(v), 1)};
  AirFunction f = FN(v, b, 1);
  f.skip_verify = 1;
  for (unsigned mode = 0; mode < 2; ++mode) {
    f.is_aot = mode;
    for (unsigned j = 0; j < 5; ++j) {
      v[1].aux = j == 0 ? 8 | (2 * AIR_MEM_VOLATILE) :
                 (j == 1 ? 0 : j == 2 ? 8 | 32 : 8) | AIR_MEM_VOLATILE;
      v[1].imm = j == 3;
      v[1].a = j == 4;
      AirMachineCode mc = {0};
      AirRelocs rs = {0};
      AirCompileError err = {0};
      CHECK(!air_compile_detailed(AIR_TARGET_E2K, &f, &mc, &rs, &err));
      CHECK(!mc.bytes && !mc.size && !rs.items && !rs.count && err.line == 17);
      CHECK(!air_compile_e2k(&f, &mc, &rs, &err));
      CHECK(!mc.bytes && !mc.size && !rs.items && !rs.count && err.line == 17 &&
            err.message && !strcmp(err.message, "invalid AIR memory mode"));
    }
  }
}

/* Every AIR_E2K_OPT_* bit must survive the producer path (an embedder or a
 * test setting AirFunction.e2k_opt_flags) and still yield a valid image. The
 * bits are independent, so set them one at a time and then all together. */
static void opt_flag_producers(void) {
  test_name = "each E2K opt flag is a usable producer";
  static const uint32_t flags[] = {
    AIR_E2K_OPT_ALLOC_RR, AIR_E2K_OPT_GREG_SPILL, AIR_E2K_OPT_V5_PIPES,
    AIR_E2K_OPT_SCHED_L1, AIR_E2K_OPT_SCHED_L2, AIR_E2K_OPT_IFCONV,
    AIR_E2K_OPT_IPD_POLICY, AIR_E2K_OPT_ADDR_FOLD, AIR_E2K_OPT_FP_OPT,
    AIR_E2K_OPT_CALLEE_SAVED, AIR_E2K_OPT_TCO, AIR_E2K_OPT_PLS_PRED,
    AIR_E2K_OPT_HW_LOOP, AIR_E2K_OPT_DAM, AIR_E2K_OPT_AAU,
  };
  AirValue v[] = {ARG(0), ARG(1), BIN(ADD,0,1), IMM(3), BIN(MUL,2,3)};
  AirBlock b[] = {RET(0,5,4)};
  AirFunction f = FN(v,b,2);
  f.e2k_opt_flags = 0;
  Image base = build(&f, NULL, 0);
  unsigned changed = 0;
  uint32_t all = 0;
  for (unsigned i = 0; i < COUNT(flags); ++i) {
    f.e2k_opt_flags = flags[i];
    Image image = build(&f, NULL, 0);
    size_t common = image.stats.code_bytes < base.stats.code_bytes
        ? image.stats.code_bytes : base.stats.code_bytes;
    if (image.stats.code_bytes != base.stats.code_bytes ||
        memcmp(image.entry, base.entry, common)) ++changed;
    all |= flags[i];
    release(image);
  }
  f.e2k_opt_flags = all;
  Image combined = build(&f, NULL, 0);
  release(combined);
  release(base);
  CHECK(changed > 0);
}

static void dam_and_aau_backend(void) {
  const uint32_t v5_all =
    AIR_E2K_OPT_ALLOC_RR | AIR_E2K_OPT_GREG_SPILL | AIR_E2K_OPT_V5_PIPES |
    AIR_E2K_OPT_SCHED_L1 | AIR_E2K_OPT_SCHED_L2 | AIR_E2K_OPT_IFCONV |
    AIR_E2K_OPT_IPD_POLICY | AIR_E2K_OPT_ADDR_FOLD | AIR_E2K_OPT_FP_OPT |
    AIR_E2K_OPT_CALLEE_SAVED | AIR_E2K_OPT_TCO | AIR_E2K_OPT_PLS_PRED |
    AIR_E2K_OPT_HW_LOOP | AIR_E2K_OPT_DAM | AIR_E2K_OPT_AAU;

  test_name = "E2K-v5 DAM speculative load hoisting across may-alias store";
  {
    AirValue v[] = {
      ARG(0), ARG(1), ARG(2),
      {.op=AIR_STORE, .a=0, .b=2, .aux=8},
      {.op=AIR_LOAD,  .a=1, .aux=8},
      IMM(1),
      BIN(ADD, 4, 5),
    };
    AirBlock b[] = {RET(0, COUNT(v), 6)};
    AirFunction f = FN(v, b, 3);
    f.e2k_opt_flags = v5_all;
    Image img = build(&f, NULL, 0);
    CHECK(img.stats.dam_spec_loads == 1);
    int64_t a = 10, q = 41, same = 10;
    expect(img, 3, (int64_t[]){(intptr_t)&a, (intptr_t)&q, 99}, 42);
    expect(img, 3, (int64_t[]){(intptr_t)&same, (intptr_t)&same, 99}, 100);
    release(img);
  }

  test_name = "E2K-v5 DAM partial 4-byte store overlap recovery";
  {
    AirValue v[] = {
      ARG(0), ARG(1), ARG(2),
      {.op=AIR_STORE, .a=0, .b=2, .aux=4},
      {.op=AIR_LOAD,  .a=1, .aux=8},
      IMM(1),
      BIN(ADD, 4, 5),
    };
    AirBlock b[] = {RET(0, COUNT(v), 6)};
    AirFunction f = FN(v, b, 3);
    f.e2k_opt_flags = v5_all;
    Image img = build(&f, NULL, 0);
    CHECK(img.stats.dam_spec_loads == 1);
    uint64_t word64 = UINT64_C(0x0102030405060708);
    int32_t *hi32 = (int32_t *)((char *)&word64 + 4);
    expect(img, 3, (int64_t[]){(intptr_t)hi32, (intptr_t)&word64, 0x11223344},
           UINT64_C(0x1122334405060709));
    release(img);
  }

  test_name = "E2K-v5 AAU/APB 2-stream counted %lsr1 dot product";
  {
    AirVar vars[] = {
      {.type=AIR_I64}, {.type=AIR_I64}, {.type=AIR_I64},
      {.type=AIR_I64}, {.type=AIR_I64}
    };
    AirValue v[] = {
      IMM(0), {.op=AIR_VSET, .a=0, .imm=0},
      IMM(0), {.op=AIR_VSET, .a=2, .imm=1},
      ARG(0), {.op=AIR_VSET, .a=4, .imm=2},
      ARG(1), {.op=AIR_VSET, .a=6, .imm=3},
      ARG(2), {.op=AIR_VSET, .a=8, .imm=4},
      /* block 1: test */
      {.op=AIR_VGET, .imm=1},
      {.op=AIR_VGET, .imm=4},
      {.op=AIR_ICMP, .a=10, .b=11, .aux=AIR_CC_SGE},
      /* block 2: body */
      {.op=AIR_VGET, .imm=1},
      IMM(3), BIN(SHL, 13, 14),
      {.op=AIR_VGET, .imm=2}, BIN(ADD, 16, 15), {.op=AIR_LOAD, .a=17, .aux=8},
      {.op=AIR_VGET, .imm=3}, BIN(ADD, 19, 15), {.op=AIR_LOAD, .a=20, .aux=8},
      BIN(MUL, 18, 21),
      {.op=AIR_VGET, .imm=0}, BIN(ADD, 23, 22), {.op=AIR_VSET, .a=24, .imm=0},
      IMM(1), BIN(ADD, 13, 26), {.op=AIR_VSET, .a=27, .imm=1},
      /* block 3: ret */
      {.op=AIR_VGET, .imm=0},
    };
    AirBlock b[] = {
      {.start=0,  .end=10, .exit=AIR_NEXT},
      {.start=10, .end=13, .exit=AIR_JNZ, .result=12, .target=3},
      {.start=13, .end=29, .exit=AIR_JMP, .target=1},
      RET(29, 30, 29),
    };
    AirFunction f = FN(v, b, 3);
    f.vars = vars;
    f.nvars = COUNT(vars);
    f.e2k_opt_flags = v5_all;
    Image img = build(&f, NULL, 0);
    CHECK(img.stats.aau_streams == 2);
    int64_t arr_a[64], arr_b[64], ref64 = 0;
    for (int i = 0; i < 64; ++i) {
      arr_a[i] = i + 3;
      arr_b[i] = 2 * i + 1;
      ref64 += arr_a[i] * arr_b[i];
    }
    expect(img, 3, (int64_t[]){(intptr_t)arr_a, (intptr_t)arr_b, 64}, (uint64_t)ref64);
    expect(img, 3, (int64_t[]){(intptr_t)arr_a, (intptr_t)arr_b, 1},  3);
    expect(img, 3, (int64_t[]){(intptr_t)arr_a, (intptr_t)arr_b, 0},  0);
    release(img);
  }

  /* 3. Inverted-polarity 2-target AIR_JNZ if-conversion over chained AIR_SELECT
   *    with speculative NULL dereference on the untaken arm (merged,sm safety). */
  {
    AirVar vars[] = {{.type = AIR_I64}};
    AirValue v[] = {
      ARG(0),
      IMM(999), {.op = AIR_VSET, .a = 1, .imm = 0},
      IMM(0), {.op = AIR_ICMP, .a = 0, .b = 3, .aux = AIR_CC_NE},
      /* block 1: taken when ptr != NULL (b->target = 1, false_target = 2) */
      ARG(0), {.op = AIR_LOAD, .a = 5, .aux = 8},
      ARG(1), BIN(ADD, 6, 7),
      ARG(2), ARG(3),
      {.op = AIR_ICMP, .a = 8, .b = 9,  .aux = AIR_CC_SLT},
      {.op = AIR_ICMP, .a = 8, .b = 10, .aux = AIR_CC_SGT},
      {.op = AIR_SELECT, .type = AIR_I64, .a = 12, .b = 10, .c = 8},
      {.op = AIR_SELECT, .type = AIR_I64, .a = 11, .b = 9,  .c = 13},
      {.op = AIR_VSET, .a = 14, .imm = 0},
      /* block 2: join */
      {.op = AIR_VGET, .imm = 0},
    };
    AirBlock b[] = {
      {.start = 0,  .end = 5,  .exit = AIR_JNZ, .result = 4, .target = 1,
       .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 5,  .end = 16, .exit = AIR_NEXT},
      RET(16, 17, 16),
    };
    AirFunction f = FN(v, b, 4);
    f.vars = vars;
    f.nvars = COUNT(vars);
    f.e2k_opt_flags = v5_all;
    Image img = build(&f, NULL, 0);
    size_t off = 0;
    unsigned ibranches = 0;
    while (off < img.stats.code_bytes) {
      uint64_t dec[AIR_E2K_DEC_WORDS];
      size_t sz = air_e2k_decode(img.entry + off, img.stats.code_bytes - off, dec);
      CHECK(sz > 0 && !(dec[AIR_E2K_DEC_FLAGS] & AIR_E2K_D_UNKNOWN));
      if (dec[AIR_E2K_DEC_FLAGS] & AIR_E2K_D_IBRANCH) ++ibranches;
      off += sz;
    }
    CHECK(off == img.stats.code_bytes && ibranches == 0);
    int64_t cell = 50;
    expect(img, 4, (int64_t[]){0, -100, 10, 80}, 999);
    expect(img, 4, (int64_t[]){(intptr_t)&cell, -100, 10, 80}, 10);
    expect(img, 4, (int64_t[]){(intptr_t)&cell, 50, 10, 80}, 80);
    expect(img, 4, (int64_t[]){(intptr_t)&cell, 5, 10, 80}, 55);
    release(img);
  }
}

static void native_i32_e2k(void) {
  test_name = "native AIR_I32/AIR_U32 lowering and decode on E2K";
  CHECK(!air_target_native_i32(AIR_TARGET_E2K));
  AirVar vars[] = {{.type=AIR_I32, .uses=2}};
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I32,.imm=0},
    {.op=AIR_ARG,.type=AIR_I32,.imm=1},
    {.op=AIR_ADD,.type=AIR_I32,.a=0,.b=1},
    {.op=AIR_SUB,.type=AIR_I32,.a=0,.b=1},
    {.op=AIR_MUL,.type=AIR_I32,.a=2,.b=3},
    {.op=AIR_IMM,.type=AIR_I32,.imm=3},
    {.op=AIR_SAR,.type=AIR_I32,.a=4,.b=5},
    {.op=AIR_VSET,.type=AIR_I32,.a=6,.imm=0},
    {.op=AIR_ICMP,.type=AIR_U64,.a=6,.b=0,.aux=AIR_CC_SLT},
    /* block 1 */
    {.op=AIR_VGET,.type=AIR_I32,.imm=0},
    {.op=AIR_IMM,.type=AIR_I32,.imm=1},
    {.op=AIR_ADD,.type=AIR_I32,.a=9,.b=10},
    /* block 2 */
    {.op=AIR_VGET,.type=AIR_I32,.imm=0},
  };
  AirBlock b[] = {
    {.start=0,.end=9,.exit=AIR_JNZ,.result=8,.target=1},
    {.start=9,.end=12,.exit=AIR_RET,.result=11},
    {.start=12,.end=13,.exit=AIR_RET,.result=12},
  };
  AirFunction f = FN(v, b, 2);
  f.vars = vars;
  f.nvars = COUNT(vars);
  Image img = build(&f, NULL, 0);
  CHECK(img.stats.code_bytes > 0);
  /* Verify every emitted E2K bundle decodes cleanly under air_e2k_decode. */
  size_t off = 0, bundles = 0;
  while (off < img.stats.code_bytes) {
    uint64_t dec[AIR_E2K_DEC_WORDS];
    size_t sz = air_e2k_decode(img.entry + off, img.stats.code_bytes - off, dec);
    CHECK(sz > 0);
    off += sz;
    ++bundles;
  }
  CHECK(off == img.stats.code_bytes && bundles > 0);
  release(img);

  /* Also verify u32 div/rem/shr compile cleanly via public air_compile_detailed. */
  AirValue uv[] = {
    {.op=AIR_ARG,.type=AIR_U32,.imm=0},
    {.op=AIR_ARG,.type=AIR_U32,.imm=1},
    {.op=AIR_UDIV,.type=AIR_U32,.a=0,.b=1},
    {.op=AIR_UMOD,.type=AIR_U32,.a=0,.b=1},
    {.op=AIR_ADD,.type=AIR_U32,.a=2,.b=3},
    {.op=AIR_IMM,.type=AIR_U32,.imm=5},
    {.op=AIR_SHR,.type=AIR_U32,.a=4,.b=5},
  };
  AirBlock ub[] = {RET(0, COUNT(uv), 6)};
  AirFunction uf = FN(uv, ub, 2);
  AirMachineCode mc = {0};
  AirCompileError err = {0};
  CHECK(air_compile_detailed(AIR_TARGET_E2K, &uf, &mc, NULL, &err));
  CHECK(mc.bytes && mc.size > 0);
  air_machine_code_dispose(&mc);
}

int main(void) {
  volatile_backend_option();
  invalid_memory_modes();
  native_i32_e2k();
  leaves();
  control_flow();
  loop_entries();
  calls();
  pressure();
  small_memory();
  atomics();
  bounds();
  profile_copy();
  block_map();
  failures();
  coalesce_live_alias_conflict();
  ifconv_promoted_frame_reg();
  opt_flag_producers();
  dam_and_aau_backend();
  printf("e2k: %u compiled images, %u guest executions, rejection paths passed\n",
         builds, executions);
  return 0;
}
