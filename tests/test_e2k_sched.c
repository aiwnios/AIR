#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air/e2k.h"
#include "../src/e2k_sched.h"

#define R air_e2k_r
#define B air_e2k_b
#define G air_e2k_g
#define U air_e2k_u5
#define P air_e2k_pred
#define REG air_e2k_reg
#define IMM air_e2k_imm
#define OP(name, d, a, b) (AirE2kInsn){.op=AIR_E2K_##name,.dst=(d),.src1=(a),.src2=(b)}
#define LEN(a) ((unsigned)(sizeof(a) / sizeof((a)[0])))
#define EMPTY AIR_E2K_NO_OP

/* Every input appears once in a real packet. Check emitted bytes and the
 * correspondence between the HS channel masks, index map and issue time. */
static void check(const AirE2kInsn *insn, unsigned n, unsigned iset, const AirE2kSchedule *s) {
  unsigned char *seen = calloc(n ? n : 1, 1);
  unsigned cycle = 0;
  assert(seen);
  for (unsigned j = 0; j < s->count; j++) {
    const AirE2kPacket *p = &s->packets[j];
    uint8_t bytes[64];
    size_t size = air_e2k_pack(&p->bundle, bytes, sizeof(bytes));
    assert(size && !(size % 8) && size <= sizeof(bytes));
    assert(((bytes[0] >> 4 & 7) + 1u) * 8 == size);
    assert(p->cycle == cycle);
    cycle += 1 + p->bundle.nops;
    unsigned channels = 0;
    for (unsigned ch = 0; ch < 6; ch++) {
      unsigned id = p->channel_to_op[ch];
      if (id == EMPTY) continue;
      assert(id < n && !seen[id]++);
      const AirE2kInsn *i = &insn[id];
      if (i->control == AIR_E2K_PREP_MOVTD) assert(ch == 0);
      else {
        assert(i->control == AIR_E2K_ALS);
        assert(air_e2k_channels_iset(i->op, iset) & (1u << ch));
      }
      assert(!i->channels || i->channels & (1u << ch));
      channels |= 1u << ch;
    }
    assert(channels == p->bundle.channels && channels == (unsigned)(bytes[3] >> 2));
    if (p->prep != EMPTY) {
      assert(p->prep < n && !seen[p->prep]++);
      AirE2kControl c = insn[p->prep].control;
      assert(c == AIR_E2K_PREP_DISP || c == AIR_E2K_PREP_RETURN);
    }
    if (p->transfer != EMPTY) {
      assert(j + 1 == s->count && p->transfer == n - 1 && !seen[p->transfer]++);
      AirE2kControl c = insn[p->transfer].control;
      assert(c == AIR_E2K_CT || c == AIR_E2K_IBRANCH);
    }
  }
  assert(cycle == s->cycles);
  for (unsigned j = 0; j < n; j++) assert(seen[j]);
  free(seen);
}

static AirE2kSchedule run(const AirE2kInsn *i, unsigned n, unsigned iset) {
  AirE2kSchedule s = {0};
  assert(air_e2k_schedule(i, n, iset, &s));
  check(i, n, iset, &s);
  return s;
}

static unsigned cycleof(const AirE2kSchedule *s, unsigned id) {
  for (unsigned j = 0; j < s->count; j++) {
    const AirE2kPacket *p = &s->packets[j];
    if (p->prep == id || p->transfer == id) return p->cycle;
    for (unsigned ch = 0; ch < 6; ch++)
      if (p->channel_to_op[ch] == id) return p->cycle;
  }
  abort();
}

static void width_and_literals(void) {
  AirE2kInsn code[12];
  for (unsigned j = 0; j < LEN(code); j++)
    code[j] = OP(ADDD, R(j), R(17), IMM(j));
  AirE2kSchedule s = run(code, LEN(code), 3);
  assert(s.count == 2 && s.cycles == 2);
  assert(s.packets[0].bundle.channels == 63 && s.packets[1].bundle.channels == 63);
  air_e2k_schedule_dispose(&s);

  /* Three distinct 64-bit relocation sites cannot share a four-word LTS.
   * Literal folding must not accidentally merge late-bound zeros. */
  for (unsigned j = 0; j < 3; j++) code[j].src2 = air_e2k_literal64(0);
  s = run(code, 3, 5);
  assert(s.count == 2);
  for (unsigned j = 0; j < s.count; j++) {
    unsigned used = 0;
    for (unsigned ch = 0; ch < 6; ch++) {
      if (s.packets[j].channel_to_op[ch] == EMPTY) continue;
      unsigned off = (unsigned)air_e2k_literal_offset(&s.packets[j].bundle, ch);
      assert(off && off <= 56 && !(off % 4) && !(used & (3u << (off / 4))));
      used |= 3u << (off / 4);
    }
  }
  air_e2k_schedule_dispose(&s);

  for (unsigned j = 0; j < 6; j++) code[j].src2 = IMM(UINT64_C(0x8877665544332211));
  s = run(code, 6, 3);
  assert(s.count == 1);
  air_e2k_schedule_dispose(&s);

  /* E8C2 v5 issues 6 independent FP ops in one wide instruction (v3 takes 2). */
  AirE2kInsn fp6[6];
  for (unsigned j = 0; j < 6; j++)
    fp6[j] = OP(FADDD, R(j), R(16 + j), REG(R(24 + j)));
  s = run(fp6, 6, 5);
  assert(s.count == 1 && s.cycles == 1 && s.packets[0].bundle.channels == 63);
  air_e2k_schedule_dispose(&s);
  s = run(fp6, 6, 3);
  assert(s.count == 2 && s.cycles == 2);
  air_e2k_schedule_dispose(&s);

  /* Multi-pass L2 scheduler must never produce more cycles than baseline L0. */
  AirE2kInsn mix[18];
  for (unsigned j = 0; j < 6; j++) {
    mix[3*j + 0] = OP(LDD, R(16 + j), R(0), IMM(j * 8));
    mix[3*j + 1] = OP(ADDD, R(24 + j), R(16 + j), IMM(UINT64_C(0x123456789abcdef0) + j));
    mix[3*j + 2] = OP(STD, R(24 + j), R(1), IMM(j * 8));
  }
  AirE2kSchedule s0 = {0}, s2 = {0};
  assert(air_e2k_schedule_ex(mix, 18, 5, 0, &s0));
  assert(air_e2k_schedule_ex(mix, 18, 5, AIR_E2K_OPT_SCHED_L1 | AIR_E2K_OPT_SCHED_L2, &s2));
  check(mix, 18, 5, &s0);
  check(mix, 18, 5, &s2);
  assert(s2.cycles <= s0.cycles);
  air_e2k_schedule_dispose(&s0);
  air_e2k_schedule_dispose(&s2);
}

static void inputs_and_timing(void) {
  AirE2kInsn code[] = {OP(ADDD,R(1),R(2),REG(R(3))),
                       OP(SUBD,R(2),R(3),REG(R(4))),
                       OP(ADDD,R(2),R(1),REG(R(2)))};
  AirE2kSchedule s = run(code, LEN(code), 3);
  /* The first read observes incoming R(2); its subsequent overwrite
   * can be co-issued, while the two true dependencies cannot. */
  assert(cycleof(&s, 0) == cycleof(&s, 1) && cycleof(&s, 1) < cycleof(&s, 2));
  air_e2k_schedule_dispose(&s);

  /* GPR, based, global, and predicate indices are separate namespaces. */
  AirE2kInsn banks[] = {OP(ADDD,R(0),U(0),IMM(1)), OP(ADDD,B(0),U(0),IMM(2)),
                        OP(ADDD,G(0),U(0),IMM(3)), OP(CMPEDB,0,U(0),IMM(4))};
  s = run(banks, LEN(banks), 3);
  assert(s.count == 1);
  air_e2k_schedule_dispose(&s);

  AirE2kInsn chain[] = {OP(LDD,R(2),R(1),IMM(0)), OP(ADDD,R(3),R(2),IMM(1))};
  chain[0].channels = 1;
  chain[1].channels = 2;
  s = run(chain, 2, 3);
  assert(cycleof(&s, 1) == 3 && s.packets[0].bundle.nops == 2);
  air_e2k_schedule_dispose(&s);
  chain[1].channels = 8;
  s = run(chain, 2, 5);
  assert(cycleof(&s, 1) == 4);
  air_e2k_schedule_dispose(&s);
  s = run(chain, 2, 6);
  assert(cycleof(&s, 1) == 5);
  air_e2k_schedule_dispose(&s);

  chain[0] = OP(MULD,R(2),R(1),REG(R(1)));
  s = run(chain, 2, 3);
  assert(cycleof(&s, 1) == 6);
  air_e2k_schedule_dispose(&s);
  chain[1] = OP(FADDD,R(3),R(2),REG(R(1)));
  s = run(chain, 2, 3);
  assert(cycleof(&s, 1) == 4);
  air_e2k_schedule_dispose(&s);
  chain[0] = OP(FDIVD,R(2),R(1),REG(R(1)));
  s = run(chain, 2, 3);
  assert(cycleof(&s, 1) == 14 && s.count == 3);
  air_e2k_schedule_dispose(&s);

  /* A guest call can compute its software link without making RRD a
   * region boundary. Bind the real packet address after co-issue; an
   * integer use must not schedule this two-cycle result like ADDD. */
  AirE2kInsn ip[] = {OP(RRD_IP,R(8),0,IMM(0)),
                    OP(ADDD,R(1),R(3),IMM(1)), OP(ADDD,R(8),R(8),IMM(16))};
  ip[1].channels = 2;
  for (unsigned iset = 3; iset <= 6; ++iset) {
    ip[2].channels = 2;
    s = run(ip, LEN(ip), iset);
    assert(cycleof(&s, 0) == 0 && cycleof(&s, 1) == 0 && cycleof(&s, 2) == 2);
    assert(s.packets[0].channel_to_op[0] == 0 && s.packets[0].channel_to_op[1] == 1);
    air_e2k_schedule_dispose(&s);
    ip[2].channels = 8;
    s = run(ip, LEN(ip), iset);
    assert(cycleof(&s, 2) == 4);
    air_e2k_schedule_dispose(&s);
  }

  /* Independent divider users still cannot issue one cycle apart. */
  chain[1] = OP(FDIVD,R(3),R(1),REG(R(1)));
  s = run(chain, 2, 3);
  assert(cycleof(&s, 1) == 2);
  air_e2k_schedule_dispose(&s);
  /* A producer with an ALC5-only user should prefer the upper cluster. */
  chain[0] = OP(ADDD,R(1),U(0),IMM(7));
  s = run(chain, 2, 3);
  assert(cycleof(&s, 1) == 1 && (s.packets[0].bundle.channels & 0x38));
  air_e2k_schedule_dispose(&s);
}

static void memory(void) {
  AirE2kInsn code[] = {OP(STD,R(1),R(2),IMM(8)), OP(LDD,R(3),R(2),IMM(8))};
  AirE2kSchedule s = run(code, 2, 3);
  assert(s.count == 3 && s.cycles == 3 && !s.packets[1].bundle.channels);
  assert(s.packets[0].bundle.stores && !s.packets[0].bundle.nops);
  assert(s.packets[2].bundle.loads);
  air_e2k_schedule_dispose(&s);

  code[0].memory = 7; code[1].memory = 8;
  code[1].src2 = IMM(16);
  s = run(code, 2, 3);
  assert(cycleof(&s, 0) == cycleof(&s, 1));
  /* A separate packet at the region boundary protects a following load. */
  assert(s.count == 2 && !s.packets[1].bundle.channels);
  air_e2k_schedule_dispose(&s);
  code[0].channels = 4;
  code[1].channels = 8;
  s = run(code, 2, 3);
  assert(cycleof(&s, 0) != cycleof(&s, 1));
  air_e2k_schedule_dispose(&s);

  AirE2kInsn data[] = {OP(ADDD,R(4),R(2),IMM(1)), OP(STD,R(4),R(8),IMM(8))};
  data[0].channels = 1;
  data[1].channels = 32;
  s = run(data, 2, 3);
  assert(cycleof(&s, 1) == 1);
  air_e2k_schedule_dispose(&s);
  data[1].src1 = R(4);
  s = run(data, 2, 3);
  assert(cycleof(&s, 1) == 2);
  air_e2k_schedule_dispose(&s);
}

static void volatile_memory(void) {
  AirE2kInsn code[] = {
    OP(LDD,R(4),R(1),IMM(0)), OP(LDD,R(5),R(2),IMM(0)),
    OP(SDIVD,R(7),R(8),REG(R(9))), OP(STD,R(5),R(3),IMM(0)),
    OP(LDW,R(6),R(1),IMM(0)), OP(ADDD,R(10),R(11),IMM(1))
  };
  code[0].memory = 7; /* An ordinarily independent frame bucket. */
  code[3].volatile_memory = code[1].volatile_memory = 1;
  for (unsigned isa = 3; isa <= 5; isa += 2) {
    for (unsigned mode = 0; mode < 3; ++mode) {
      unsigned flags = mode == 0 ? 0 : mode == 1 ? AIR_E2K_OPT_SCHED_L1 : AIR_E2K_OPT_SCHED_L2;
      AirE2kSchedule s = {0};
      assert(air_e2k_schedule_ex(code, LEN(code), isa, flags, &s));
      check(code, LEN(code), isa, &s);
      for (unsigned j = 0; j < 4; ++j) assert(cycleof(&s, j) < cycleof(&s, j+1));
      assert(cycleof(&s, 5) <= cycleof(&s, 1)); /* Pure ALU still packs. */
      air_e2k_schedule_dispose(&s);
    }
  }
  AirE2kSchedule s = {0};
  AirE2kInsn marked = code[1];
  marked.speculative = 1;
  assert(!air_e2k_schedule(&marked, 1, 3, &s));
  marked = code[1]; marked.condition = P(0, 0);
  assert(!air_e2k_schedule(&marked, 1, 3, &s));
  marked = code[1]; marked.memory = 7;
  assert(!air_e2k_schedule(&marked, 1, 3, &s));
  marked = code[5]; marked.volatile_memory = 1;
  assert(!air_e2k_schedule(&marked, 1, 3, &s));
}

static void controls(void) {
  AirE2kInsn code[] = {OP(CMPEDB,2,R(1),REG(R(2))), OP(MERGED,R(3),R(1),REG(R(2))),
                      {.control=AIR_E2K_IBRANCH,.condition=P(2,1),.src2=IMM(16)}};
  code[1].condition = P(2,0);
  AirE2kSchedule s = run(code, 3, 3);
  assert(cycleof(&s, 1) == 2 && cycleof(&s, 2) == 3);
  air_e2k_schedule_dispose(&s);
  s = run(code, 3, 6);
  assert(cycleof(&s, 1) == 1 && cycleof(&s, 2) == 3);
  air_e2k_schedule_dispose(&s);
  code[0].op = AIR_E2K_FCMPEQDB;
  s = run(code, 3, 3);
  assert(cycleof(&s, 1) == 4 && cycleof(&s, 2) == 5);
  air_e2k_schedule_dispose(&s);
  s = run(code + 1, 2, 3);
  assert(s.count == 1 && s.packets[0].transfer == 1);
  air_e2k_schedule_dispose(&s);

  AirE2kInsn ctl[] = {{.control=AIR_E2K_PREP_DISP,.dst=1,.src2=IMM(8)},
                      OP(ADDD,B(1),R(1),REG(R(2))),
                      {.control=AIR_E2K_CT,.dst=1}};
  s = run(ctl, 3, 3);
  assert(cycleof(&s, 0) == 0 && cycleof(&s, 1) == 0 && cycleof(&s, 2) == 5);
  air_e2k_schedule_dispose(&s);
  ctl[0] = (AirE2kInsn){.control=AIR_E2K_PREP_MOVTD,.dst=1,.src2=REG(R(3))};
  ctl[1] = OP(MOVTD,B(1),0,REG(R(3)));
  s = run(ctl, 3, 3);
  assert(s.packets[0].channel_to_op[0] == 0 && cycleof(&s, 2) == 9);
  assert(!cycleof(&s, 1));
  air_e2k_schedule_dispose(&s);

  ctl[2].dst = 3;
  s = run(ctl + 1, 2, 3);
  assert(s.count == 1 && s.packets[0].transfer == 1);
  air_e2k_schedule_dispose(&s);
  ctl[1].condition = P(7, 0);
  s = run(ctl + 1, 2, 3);
  assert(s.count == 2 && s.packets[1].transfer == 1);
  air_e2k_schedule_dispose(&s);
  ctl[0] = (AirE2kInsn){.control=AIR_E2K_PREP_RETURN};
  ctl[2].dst = 3;
  s = run(ctl, 3, 3);
  assert(cycleof(&s, 2) == 6 && !s.packets[s.count - 1].bundle.channels);
  air_e2k_schedule_dispose(&s);
}

static void reject(void) {
  AirE2kSchedule s = {0};
  AirE2kInsn a[] = {OP(ADDD,R(1),R(2),IMM(4)),OP(ADDD,R(2),R(1),IMM(4))};
  assert(!air_e2k_schedule(NULL, 1, 3, &s));
  assert(!air_e2k_schedule(a, 2, 2, &s));
  assert(!air_e2k_schedule(a, 2, 7, &s));
  assert(!air_e2k_schedule(a, UINT32_MAX, 3, &s));
  assert(!air_e2k_schedule(a, 2, 3, NULL));
  assert(air_e2k_schedule(NULL, 0, 3, &s));
  a[1].channels = 64;
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[1] = OP(MERGED,R(1),R(2),REG(R(3)));
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[1] = OP(ADDD,R(64),R(2),REG(R(3)));
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[1] = OP(ADDD,R(1),R(2),REG(U(1)));
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[1].op = AIR_E2K_OPCODE_COUNT;
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[1] = OP(GETSP,R(1),0,IMM(0));
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[1] = (AirE2kInsn){.control=AIR_E2K_PREP_MOVTD,.dst=2,.src2=REG(R(3)),.condition=P(0,0)};
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[1] = (AirE2kInsn){.control=AIR_E2K_CT,.dst=4};
  assert(!air_e2k_schedule(a, 2, 3, &s));
  a[0] = (AirE2kInsn){.control=AIR_E2K_IBRANCH,.src2=IMM(16)};
  assert(!air_e2k_schedule(a, 2, 3, &s));
  assert(!s.packets && !s.count && !s.cycles);
  air_e2k_schedule_dispose(&s);
  air_e2k_schedule_dispose(NULL);
}

typedef struct {
  uint64_t reg[256], mem[32], pred[32];
} State;

static uint32_t seed = 0x315ea1u;
static uint32_t rnd(void) {
  seed ^= seed << 13;
  seed ^= seed >> 17;
  seed ^= seed << 5;
  return seed;
}

static uint64_t random_word(void) {
  uint64_t hi = rnd();
  return hi << 32 | rnd();
}

static unsigned random_reg(void) {
  unsigned n = rnd() % 28;
  return n < 16 ? R(n) : n < 24 ? B(n - 16) : G(n - 24);
}

/* Execute each packet against one immutable snapshot. Unlike the scheduler,
 * this reference has no model of dependencies, latencies, or alias groups. */
static void step(const State *in, State *out, const AirE2kInsn *i) {
  uint64_t a = i->src1 >= 0xc0 && i->src1 < 0xe0 ? i->src1 - 0xc0 : in->reg[i->src1];
  uint64_t b = i->src2.kind ? i->src2.value : in->reg[i->src2.value];
  unsigned dst = i->dst;
  unsigned p = i->condition;
  int enabled = !p || (in->pred[p & 31] ^ ((p >> 5) & 1));
  if (i->op == AIR_E2K_MERGED) {
    out->reg[dst] = enabled ? b : a;
    return;
  }
  if (!enabled) return;
  switch (i->op) {
    case AIR_E2K_ADDD: out->reg[dst] = a + b; break;
    case AIR_E2K_SUBD: out->reg[dst] = a - b; break;
    case AIR_E2K_XORD: out->reg[dst] = a ^ b; break;
    case AIR_E2K_MULD: out->reg[dst] = a * b; break;
    case AIR_E2K_CMPEDB: out->pred[dst] = a == b; break;
    case AIR_E2K_CMPBDB: out->pred[dst] = a < b; break;
    case AIR_E2K_LDD: out->reg[dst] = in->mem[(a + b) / 8]; break;
    case AIR_E2K_STD: out->mem[(a + b) / 8] = in->reg[dst]; break;
    default: abort();
  }
}

static void differential(void) {
  static const AirE2kOpcode ops[] = {
    AIR_E2K_ADDD,AIR_E2K_SUBD,AIR_E2K_XORD,AIR_E2K_MULD,
    AIR_E2K_CMPEDB,AIR_E2K_CMPBDB,AIR_E2K_MERGED,AIR_E2K_LDD,AIR_E2K_STD};
  for (unsigned round = 0; round < 512; round++) {
    State ref = {0};
    for (unsigned j = 0; j < LEN(ref.reg); j++) ref.reg[j] = random_word();
    for (unsigned j = 0; j < LEN(ref.mem); j++) ref.mem[j] = random_word();
    for (unsigned j = 0; j < LEN(ref.pred); j++) ref.pred[j] = rnd() & 1;
    State machine = ref;
    AirE2kInsn code[128] = {0};
    for (unsigned j = 0; j < LEN(code); j++) {
      AirE2kInsn *i = &code[j];
      i->op = ops[rnd() % LEN(ops)];
      i->dst = random_reg();
      i->src1 = rnd() % 8 ? random_reg() : U(rnd() % 32);
      i->src2 = rnd() % 4 ? REG(random_reg()) : IMM(random_word());
      if (i->op == AIR_E2K_CMPEDB || i->op == AIR_E2K_CMPBDB) i->dst = rnd() % 6;
      if (i->op == AIR_E2K_MERGED || !(rnd() % 7)) i->condition = P(rnd() % 6, rnd() & 1);
      if (i->op == AIR_E2K_LDD || i->op == AIR_E2K_STD) {
        unsigned cell = rnd() % 12;
        i->memory = cell < 6 ? cell + 1 : 0;
        i->src1 = U(0);
        i->src2 = IMM(cell * 8);
      }
      if (!(rnd() % 5)) {
        unsigned mask = air_e2k_channels(i->op);
        unsigned ch = rnd() % 6;
        while (!(mask & (1u << ch))) ch = (ch + 1) % 6;
        i->channels = 1u << ch;
      }
      step(&ref, &ref, i);
    }
    AirE2kSchedule s = run(code, LEN(code), 3 + round % 4);
    for (unsigned j = 0; j < s.count; ++j) {
      State before = machine;
      for (unsigned ch = 0; ch < 6; ch++) {
        unsigned id = s.packets[j].channel_to_op[ch];
        if (id != EMPTY) step(&before, &machine, &code[id]);
      }
    }
    assert(!memcmp(&ref, &machine, sizeof(ref)));
    AirE2kSchedule replay = run(code, LEN(code), 3 + round % 4);
    assert(replay.count == s.count && replay.cycles == s.cycles);
    for (unsigned j = 0; j < s.count; j++) {
      uint8_t x[64], y[64];
      size_t size = air_e2k_pack(&s.packets[j].bundle, x, sizeof(x));
      assert(size == air_e2k_pack(&replay.packets[j].bundle, y, sizeof(y)));
      assert(!memcmp(x, y, size));
      assert(!memcmp(s.packets[j].channel_to_op, replay.packets[j].channel_to_op,
                     sizeof(s.packets[j].channel_to_op)));
    }
    air_e2k_schedule_dispose(&s);
    air_e2k_schedule_dispose(&replay);
  }
}

static void wide_dag(void) {
  enum { N = 32768 };
  AirE2kInsn *code = calloc(N, sizeof(*code));
  assert(code);
  for (unsigned j = 0; j < N - 1; j++)
    code[j] = OP(ADDD,B(j % 128),R(1),IMM(j % 16));
  /* One write has to wait for every preceding read of R(1). */
  code[N - 1] = OP(ADDD,R(1),U(0),IMM(9));
  AirE2kSchedule s = run(code, N, 3);
  assert(cycleof(&s, N - 1) + 1 == s.cycles);
  assert(s.cycles == (N + 5) / 6);
  air_e2k_schedule_dispose(&s);
  free(code);
}

static void dam_and_aau_schedule(void) {
  /* DAM lock load (mas=0x4, ,sm) hoists ahead of may-alias store to cycle 0;
   * DAM check load (mas=0x3) stays >=2c after store and >=3c after lock in its
   * own non-store packet, and feeds consumer in 1c (cycle 4 vs 6 unspeculated). */
  AirE2kInsn plain[] = {
    OP(STD, R(2), R(0), IMM(0)),
    OP(LDD, R(3), R(1), IMM(0)),
    OP(ADDD, R(4), R(3), IMM(1)),
  };
  AirE2kSchedule sp = run(plain, LEN(plain), 5);
  assert(cycleof(&sp, 2) >= 5);
  air_e2k_schedule_dispose(&sp);

  AirE2kInsn dam[] = {
    {.op=AIR_E2K_LDD, .dst=R(3), .src1=R(1), .src2=IMM(0),
     .speculative=1, .mas=AIR_E2K_MAS_DAM_LOCK},
    OP(STD, R(2), R(0), IMM(0)),
    {.op=AIR_E2K_LDD, .dst=R(3), .src1=R(1), .src2=IMM(0),
     .mas=AIR_E2K_MAS_DAM_CHECK},
    OP(ADDD, R(4), R(3), IMM(1)),
  };
  AirE2kSchedule sd = run(dam, LEN(dam), 5);
  assert(cycleof(&sd, 0) == 0 && cycleof(&sd, 1) == 0);
  /* LOCK->CHECK is 1c (MEM edge keeps CHECK >=2c after store); CHECK->use is 2c
   * (relcc2 finding I11 avoidance), completing at cycle 4 vs 5+ unspeculated. */
  assert(cycleof(&sd, 2) == 2 && cycleof(&sd, 3) == 4);
  for (unsigned j = 0; j < sd.count; ++j)
    if (sd.packets[j].cycle == cycleof(&sd, 2))
      assert(!sd.packets[j].bundle.stores);
  air_e2k_schedule_dispose(&sd);

  /* AAU mova occupies AAS virtual channels (zero ALC slots): 6 ALS ops + 2 mova
   * ops pack into ONE single wide instruction, with 5c mova->consumer latency. */
  AirE2kInsn aau[10];
  for (unsigned j = 0; j < 6; ++j)
    aau[j] = OP(ADDD, R(j), R(16), IMM(j));
  aau[6] = (AirE2kInsn){.control=AIR_E2K_MOVA, .dst=G(18),
                        .src1=(AIR_E2K_MOVA_D << 12) | 1u, .src2=IMM(0)};
  aau[7] = (AirE2kInsn){.control=AIR_E2K_MOVA, .dst=G(19),
                        .src1=(AIR_E2K_MOVA_D << 12) | 1u, .src2=IMM(1)};
  aau[8] = OP(ADDD, R(20), G(18), REG(G(19)));
  aau[9] = (AirE2kInsn){.control=AIR_E2K_CT_LOOP, .dst=1, .src1=1};
  AirE2kSchedule sa = {0};
  assert(air_e2k_schedule_ex(aau, LEN(aau), 5,
                             AIR_E2K_OPT_SCHED_L1 | AIR_E2K_SCHED_LOOP_MODE, &sa));
  assert(sa.packets[0].bundle.channels == 63 && sa.packets[0].bundle.aa_mask != 0);
  assert(sa.packets[0].bundle.loop_mode == 1);
  assert(cycleof(&sa, 8) >= 5);
  air_e2k_schedule_dispose(&sa);

  /* relcc2 YAML divider reservation masks: E8C2 FSQRTS conflicts at +1..+5 and
   * +9..+12 -> first free gap is 6; SDIVD conflicts at [1,2] on v3 vs [1] on v5. */
  AirE2kInsn sq[] = {OP(FSQRTS, R(2), 0, REG(R(0))), OP(FSQRTS, R(3), 0, REG(R(1)))};
  AirE2kSchedule ssq = run(sq, 2, 5);
  assert(cycleof(&ssq, 1) == 6);
  air_e2k_schedule_dispose(&ssq);

  AirE2kInsn dv[] = {OP(SDIVD, R(2), R(0), REG(R(1))), OP(SDIVD, R(3), R(4), REG(R(5)))};
  AirE2kSchedule sdv3 = run(dv, 2, 3), sdv5 = run(dv, 2, 5);
  assert(cycleof(&sdv3, 1) == 3 && cycleof(&sdv5, 1) == 2);
  air_e2k_schedule_dispose(&sdv3);
  air_e2k_schedule_dispose(&sdv5);
}

int main(void) {
  width_and_literals();
  inputs_and_timing();
  memory();
  volatile_memory();
  controls();
  reject();
  differential();
  wide_dag();
  dam_and_aau_schedule();
  puts("e2k schedule: packet, latency, control, memory, DAM/AAU and 512 differential cases passed");
  return 0;
}
