/* Exact loop-idiom recognition: admitted canonical loops and one rejected
 * control per precondition. The rewrite is structural, so the oracle checks
 * both the proof result and the edited function (air_valid plus the exact
 * intrinsic), and a rejected control must leave every array byte intact. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "air/cfg_loop_idiom.h"

enum { CAP_VALUES = 160, CAP_BLOCKS = 12, CAP_SLOTS = 6 };

typedef struct {
  AirFunction f;
  AirValue v[CAP_VALUES];
  AirBlock b[CAP_BLOCKS];
  AirVar slots[CAP_SLOTS];
  AirCall calls[1];
  uint8_t abi[4];
} Fixture;

typedef struct {
  unsigned pre, body, head, exit, latch;
  unsigned dst_slot, src_slot, index_slot;
  unsigned store, load;
} LoopIds;

typedef enum { LOOP_COPY, LOOP_FILL } LoopKind;
typedef enum { BASE_ARGS, BASE_FRAME, BASE_SAME_ARG } BaseMode;

static unsigned emit(Fixture *x, AirOp op, AirType t, unsigned a, unsigned b,
                     unsigned c, int aux, uint64_t imm) {
  unsigned n = x->f.nv++;
  assert(n < CAP_VALUES);
  x->v[n] = (AirValue){.op=op,.type=t,.a=a,.b=b,.c=c,.aux=aux,.imm=imm};
  return n;
}
static void begin(Fixture *x, unsigned k) { x->b[k].start = x->f.nv; }
static void end(Fixture *x, unsigned k, AirExit e, unsigned target, unsigned result) {
  x->b[k].end = x->f.nv;
  x->b[k].exit = e;
  x->b[k].target = target;
  x->b[k].result = result;
}

/* One canonical while loop in the physical order pre, body, head, exit,
 * latch, exactly the shape produced for a C counted loop. */
static LoopIds build_loop(Fixture *x, LoopKind kind, unsigned count,
                          unsigned width, BaseMode base) {
  memset(x, 0, sizeof *x);
  x->f = (AirFunction){.v=x->v,.vcap=CAP_VALUES,.block=x->b,.bcap=CAP_BLOCKS,
                       .vars=x->slots,.nvars=3,.varcap=CAP_SLOTS,
                       .argc=base==BASE_FRAME?0:2,.param_f64=x->abi,
                       .calls=x->calls,.ncalls=1,.loop_idioms=1};
  for (unsigned i = 0; i < 3; i++) x->slots[i].type = AIR_U64;
  LoopIds ids = {.pre=0,.body=1,.head=2,.exit=3,.latch=4,
                 .dst_slot=0,.src_slot=1,.index_slot=2};
  begin(x, ids.pre);
  unsigned dst0, src0;
  if (base == BASE_FRAME) {
    dst0 = emit(x, AIR_FRAME_ADDR, AIR_U64, 0,0,0, 0, (uint64_t)-64);
    src0 = emit(x, AIR_FRAME_ADDR, AIR_U64, 0,0,0, 0, (uint64_t)-32);
  } else {
    dst0 = emit(x, AIR_ARG, AIR_U64, 0,0,0, 0, 0);
    src0 = base == BASE_SAME_ARG ? dst0 : emit(x, AIR_ARG, AIR_U64, 0,0,0, 0, 1);
  }
  unsigned dst1 = emit(x, AIR_VSET, AIR_U64, dst0,0,0, 0, ids.dst_slot);
  (void)dst1;
  unsigned src1 = emit(x, AIR_VSET, AIR_U64, src0,0,0, 0, ids.src_slot);
  (void)src1;
  unsigned zero = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, 0);
  unsigned s0 = emit(x, AIR_SEXT, AIR_I64, zero,0,0, 4, 0);
  unsigned z0 = emit(x, AIR_ZEXT, AIR_U64, s0,0,0, 4, 0);
  unsigned z1 = emit(x, AIR_ZEXT, AIR_U64, z0,0,0, 4, 0);
  emit(x, AIR_VSET, AIR_U64, z1,0,0, 0, ids.index_slot);
  end(x, ids.pre, AIR_JMP, ids.head, 0);

  begin(x, ids.body);
  unsigned db = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, ids.dst_slot);
  unsigned iv1 = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, ids.index_slot);
  unsigned w1 = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, width);
  unsigned sc1 = emit(x, AIR_MUL, AIR_I64, iv1, w1, 0, 0, 0);
  unsigned da = emit(x, AIR_ADD, AIR_U64, db, sc1, 0, 0, 0);
  if (kind == LOOP_COPY) {
    unsigned sb = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, ids.src_slot);
    unsigned iv2 = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, ids.index_slot);
    unsigned w2 = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, width);
    unsigned sc2 = emit(x, AIR_MUL, AIR_I64, iv2, w2, 0, 0, 0);
    unsigned sa = emit(x, AIR_ADD, AIR_U64, sb, sc2, 0, 0, 0);
    ids.load = emit(x, AIR_LOAD, AIR_U64, sa,0,0, (int)width, 0);
    unsigned nx = emit(x, AIR_ZEXT, AIR_U64, ids.load,0,0, (int)width, 0);
    ids.store = emit(x, AIR_STORE, AIR_U64, da, nx, 0, (int)width, 0);
  } else {
    uint64_t pattern = width == 1 ? 0x5a : 0x5a5a5a5a;
    unsigned c = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, pattern);
    unsigned s = emit(x, AIR_SEXT, AIR_I64, c,0,0, 4, 0);
    unsigned z = emit(x, AIR_ZEXT, AIR_U64, s,0,0, (int)width, 0);
    ids.load = UINT_MAX;
    ids.store = emit(x, AIR_STORE, AIR_U64, da, z, 0, (int)width, 0);
  }
  end(x, ids.body, AIR_JMP, ids.latch, 0);

  begin(x, ids.head);
  unsigned ivh = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, ids.index_slot);
  unsigned bound = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, count);
  unsigned bs = emit(x, AIR_SEXT, AIR_I64, bound,0,0, 4, 0);
  unsigned bz = emit(x, AIR_ZEXT, AIR_U64, bs,0,0, 4, 0);
  unsigned cmp = emit(x, AIR_ICMP, AIR_U64, ivh, bz, 0, AIR_CC_ULT, 0);
  unsigned z = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, 0);
  unsigned ne = emit(x, AIR_ICMP, AIR_U64, cmp, z, 0, AIR_CC_NE, 0);
  end(x, ids.head, AIR_JNZ, ids.body, ne);

  begin(x, ids.exit);
  unsigned r = emit(x, AIR_IMM, AIR_U64, 0,0,0, 0, 0);
  end(x, ids.exit, AIR_RET, 0, r);

  begin(x, ids.latch);
  unsigned one = emit(x, AIR_IMM, AIR_U64, 0,0,0, 0, 1);
  unsigned oz = emit(x, AIR_ZEXT, AIR_U64, one,0,0, 4, 0);
  unsigned ivl = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, ids.index_slot);
  unsigned add = emit(x, AIR_ADD, AIR_U64, ivl, oz, 0, 0, 0);
  unsigned az = emit(x, AIR_ZEXT, AIR_U64, add,0,0, 4, 0);
  unsigned az2 = emit(x, AIR_ZEXT, AIR_U64, az,0,0, 4, 0);
  emit(x, AIR_VSET, AIR_U64, az2,0,0, 0, ids.index_slot);
  end(x, ids.latch, AIR_JMP, ids.head, 0);
  x->f.nb = 5;
  return ids;
}

static int matches(Fixture *x, unsigned header, AirLoopIdiom *out) {
  AirLoopIdiom p;
  if (!air_loop_idiom_match(&x->f, header, &p)) return 0;
  if (out) *out = p;
  return 1;
}

static unsigned find_memory(const Fixture *x, AirMemoryKind kind) {
  for (unsigned i = 0; i < x->f.nv; i++)
    if (air_memory_is(x->v[i].op,x->v[i].aux,kind)) return i;
  return UINT_MAX;
}

static void commit_and_check(Fixture *x, unsigned header, AirMemoryKind kind,
                             unsigned imm, int aux) {
  AirLoopIdiom p;
  assert(matches(x, header, &p));
  assert(air_loop_idiom_commit(&x->f, &p));
  assert(air_valid(&x->f));
  unsigned at = find_memory(x, kind);
  assert(at != UINT_MAX);
  assert(x->v[at].imm == imm);
  if (aux >= 0) assert(air_memory_fill_byte(x->v[at].aux) == (unsigned)aux);
}

static void rejects(Fixture *x, unsigned header) {
  Fixture saved = *x;
  AirLoopIdiom p;
  assert(!matches(x, header, &p));
  assert(!memcmp(&x->f, &saved.f, sizeof x->f));
  assert(!memcmp(x->v, saved.v, sizeof x->v));
  assert(!memcmp(x->b, saved.b, sizeof x->b));
}

static void test_positive(void) {
  Fixture x;
  LoopIds l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);
  commit_and_check(&x, l.head, AIR_MEM_FILL_BYTE, 17, 0x5a);

  l = build_loop(&x, LOOP_FILL, 3, 4, BASE_ARGS);
  commit_and_check(&x, l.head, AIR_MEM_FILL_BYTE, 12, 0x5a);

  l = build_loop(&x, LOOP_COPY, 17, 1, BASE_FRAME);
  commit_and_check(&x, l.head, AIR_MEM_COPY_SNAPSHOT, 17, -1);

  l = build_loop(&x, LOOP_COPY, 4, 4, BASE_FRAME);
  commit_and_check(&x, l.head, AIR_MEM_COPY_SNAPSHOT, 16, -1);

  l = build_loop(&x, LOOP_COPY, 17, 1, BASE_SAME_ARG);
  commit_and_check(&x, l.head, AIR_MEM_COPY_SNAPSHOT, 17, -1);
}

static unsigned first_in_block(const Fixture *x, unsigned block, AirOp op) {
  for (unsigned i = x->b[block].start; i < x->b[block].end; i++)
    if (x->v[i].op == op) return i;
  return UINT_MAX;
}

static void test_reject(void) {
  Fixture x;
  LoopIds l;
  l = build_loop(&x, LOOP_COPY, 17, 1, BASE_ARGS);       /* overlap unproven */
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 0, 1, BASE_ARGS);        /* zero trips */
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 129, 1, BASE_ARGS);      /* over 128 bytes */
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 33, 4, BASE_ARGS);       /* 132 bytes */
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* volatile store */
  x.v[l.store].aux |= AIR_MEM_VOLATILE;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* atomic in loop */
  x.v[l.store].op = AIR_ATOMIC_RMW;
  x.v[l.store].aux = 1;
  assert(air_valid(&x.f));
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_COPY, 17, 1, BASE_FRAME);      /* stride != width */
  unsigned mul = first_in_block(&x, l.body, AIR_MUL);
  assert(mul != UINT_MAX);
  x.v[x.v[mul].b].imm = 2;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* memory outside body */
  unsigned head_vget = first_in_block(&x, l.head, AIR_VGET);
  unsigned head_zero = first_in_block(&x, l.head, AIR_IMM);
  x.v[head_zero] = (AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=head_vget,.aux=1};
  assert(air_valid(&x.f));
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* second store */
  unsigned zx = x.v[l.store].b;
  x.v[zx] = (AirValue){.op=AIR_STORE,.type=AIR_U64,.a=x.v[l.store].a,.b=x.v[zx].a,.aux=1};
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* bound from a slot */
  unsigned bound = UINT_MAX;
  for (unsigned i = x.b[l.head].start; i < x.b[l.head].end; i++)
    if (x.v[i].op == AIR_IMM && x.v[i].imm == 17) bound = i;
  assert(bound != UINT_MAX);
  x.v[bound] = (AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=0};
  assert(air_valid(&x.f));
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 3, 4, BASE_ARGS);        /* nonuniform wide fill */
  for (unsigned i = x.b[l.body].start; i < x.b[l.body].end; i++)
    if (x.v[i].op == AIR_IMM && x.v[i].imm == 0x5a5a5a5a) x.v[i].imm = 0x11223344;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_COPY, 17, 1, BASE_FRAME);      /* store not from load */
  x.v[l.store].b = x.v[l.store].a;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_COPY, 4, 4, BASE_FRAME);       /* load narrower than store */
  x.v[l.load].aux = 1;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* base written in loop */
  unsigned sx = first_in_block(&x, l.body, AIR_SEXT);
  assert(sx != UINT_MAX);
  x.v[sx] = (AirValue){.op=AIR_VSET,.type=AIR_U64,.a=x.v[sx].a,.imm=l.dst_slot};
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* broken backedge */
  x.b[l.body].target = l.exit;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* nonzero counter init */
  x.v[x.b[l.pre].start + 4].imm = 1;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* body is a second branch */
  x.b[l.body].exit = AIR_JNZ;
  x.b[l.body].result = l.load;
  rejects(&x, l.head);

  l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);       /* call in the loop */
  x.v[l.store - 1].op = AIR_CALL;
  x.v[l.store - 1].aux = 0;
  x.v[l.store - 1].type = AIR_U64;
  assert(air_valid(&x.f));
  rejects(&x, l.head);
}

static void test_scan_gate(void) {
  Fixture x;
  LoopIds l = build_loop(&x, LOOP_FILL, 17, 1, BASE_ARGS);
  x.f.loop_idioms = 0;
  assert(air_rewrite_loop_idioms(&x.f) == 0);
  assert(find_memory(&x, AIR_MEM_FILL_BYTE) == UINT_MAX);
  x.f.loop_idioms = 1;
  assert(air_rewrite_loop_idioms(&x.f) == 1);
  assert(air_valid(&x.f));
  assert(find_memory(&x, AIR_MEM_FILL_BYTE) != UINT_MAX);
  assert(air_rewrite_loop_idioms(&x.f) == 0);
  (void)l;
}

/* Early-exit equality loop in the physical order C produces:
 * pre, body, bridge, header, success, latch, mismatch, bridge. */
static LoopIds build_compare(Fixture *x, unsigned count, unsigned width) {
  memset(x, 0, sizeof *x);
  x->f = (AirFunction){.v=x->v,.vcap=CAP_VALUES,.block=x->b,.bcap=CAP_BLOCKS,
                       .vars=x->slots,.nvars=3,.varcap=CAP_SLOTS,
                       .argc=2,.param_f64=x->abi,.loop_idioms=1};
  for (unsigned i = 0; i < 3; i++) x->slots[i].type = AIR_U64;
  LoopIds ids = {.pre=0,.body=1,.head=3,.exit=4,.latch=5,
                 .dst_slot=0,.src_slot=1,.index_slot=2};
  begin(x, 0);
  unsigned a0 = emit(x, AIR_ARG, AIR_U64, 0,0,0, 0, 0);
  unsigned b0 = emit(x, AIR_ARG, AIR_U64, 0,0,0, 0, 1);
  emit(x, AIR_VSET, AIR_U64, a0,0,0, 0, 0);
  emit(x, AIR_VSET, AIR_U64, b0,0,0, 0, 1);
  unsigned z = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, 0);
  unsigned zs = emit(x, AIR_SEXT, AIR_I64, z,0,0, 4, 0);
  unsigned zz = emit(x, AIR_ZEXT, AIR_U64, zs,0,0, 4, 0);
  unsigned zz2 = emit(x, AIR_ZEXT, AIR_U64, zz,0,0, 4, 0);
  emit(x, AIR_VSET, AIR_U64, zz2,0,0, 0, 2);
  end(x, 0, AIR_JMP, 3, 0);

  begin(x, 1);
  for (unsigned which = 0; which < 2; which++) {
    unsigned bv = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, which);
    unsigned iv = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, 2);
    unsigned w = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, width);
    unsigned sc = emit(x, AIR_MUL, AIR_I64, iv, w, 0, 0, 0);
    unsigned ad = emit(x, AIR_ADD, AIR_U64, bv, sc, 0, 0, 0);
    unsigned ld = emit(x, AIR_LOAD, AIR_U64, ad,0,0, (int)width, 0);
    unsigned nx = emit(x, AIR_ZEXT, AIR_U64, ld,0,0, (int)width, 0);
    emit(x, AIR_SEXT, AIR_I64, nx,0,0, 4, 0);
  }
  unsigned ne = emit(x, AIR_ICMP, AIR_U64, 16, 24, 0, AIR_CC_NE, 0);
  unsigned c0 = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, 0);
  unsigned cond = emit(x, AIR_ICMP, AIR_U64, ne, c0, 0, AIR_CC_NE, 0);
  end(x, 1, AIR_JNZ, 6, cond);

  begin(x, 2); end(x, 2, AIR_JMP, 7, 0);

  begin(x, 3);
  unsigned hv = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, 2);
  unsigned hb = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, count);
  unsigned hs = emit(x, AIR_SEXT, AIR_I64, hb,0,0, 4, 0);
  unsigned hz = emit(x, AIR_ZEXT, AIR_U64, hs,0,0, 4, 0);
  unsigned hc = emit(x, AIR_ICMP, AIR_U64, hv, hz, 0, AIR_CC_ULT, 0);
  unsigned h0 = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, 0);
  unsigned hn = emit(x, AIR_ICMP, AIR_U64, hc, h0, 0, AIR_CC_NE, 0);
  end(x, 3, AIR_JNZ, 1, hn);

  begin(x, 4);
  unsigned one = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, 1);
  unsigned os = emit(x, AIR_SEXT, AIR_I64, one,0,0, 4, 0);
  end(x, 4, AIR_RET, 0, os);

  begin(x, 5);
  unsigned l1 = emit(x, AIR_IMM, AIR_U64, 0,0,0, 0, 1);
  unsigned lz = emit(x, AIR_ZEXT, AIR_U64, l1,0,0, 4, 0);
  unsigned lv = emit(x, AIR_VGET, AIR_U64, 0,0,0, 0, 2);
  unsigned la = emit(x, AIR_ADD, AIR_U64, lv, lz, 0, 0, 0);
  unsigned lz2 = emit(x, AIR_ZEXT, AIR_U64, la,0,0, 4, 0);
  unsigned lz3 = emit(x, AIR_ZEXT, AIR_U64, lz2,0,0, 4, 0);
  emit(x, AIR_VSET, AIR_U64, lz3,0,0, 0, 2);
  end(x, 5, AIR_JMP, 3, 0);

  begin(x, 6);
  unsigned f0 = emit(x, AIR_IMM, AIR_I64, 0,0,0, 0, 0);
  unsigned fs = emit(x, AIR_SEXT, AIR_I64, f0,0,0, 4, 0);
  end(x, 6, AIR_RET, 0, fs);

  begin(x, 7); end(x, 7, AIR_JMP, 5, 0);
  x->f.nb = 8;
  return ids;
}

static void test_compare(void) {
  Fixture x;
  LoopIds l = build_compare(&x, 8, 1);
  AirLoopIdiom p;
  assert(matches(&x, l.head, &p));
  assert(p.kind == AIR_LOOP_IDIOM_COMPARE && p.count == 8 && p.bytes == 8 &&
         p.success == l.exit && p.fail == 6);
  assert(air_loop_idiom_commit(&x.f, &p));
  assert(air_valid(&x.f));
  unsigned at = find_memory(&x, AIR_MEM_COMPARE_DIFFERENT);
  assert(at != UINT_MAX && x.v[at].imm == 8);

  l = build_compare(&x, 64, 1);
  assert(matches(&x, l.head, &p) && p.count == 64);
  l = build_compare(&x, 4, 4);
  assert(matches(&x, l.head, &p) && p.width == 4 && p.bytes == 16);

  l = build_compare(&x, 8, 1);                     /* branch on equality */
  x.v[x.b[l.body].result].aux = AIR_CC_EQ;
  rejects(&x, l.head);

  l = build_compare(&x, 8, 1);                     /* success returns 0 */
  x.v[x.b[l.exit].result - 1].imm = 0;
  rejects(&x, l.head);

  l = build_compare(&x, 8, 1);                     /* mismatch returns 1 */
  x.v[x.b[6].start].imm = 1;
  rejects(&x, l.head);

  l = build_compare(&x, 8, 1);                     /* volatile load */
  unsigned ld = first_in_block(&x, l.body, AIR_LOAD);
  x.v[ld].aux |= AIR_MEM_VOLATILE;
  rejects(&x, l.head);

  l = build_compare(&x, 8, 1);                     /* load widths disagree */
  unsigned second = UINT_MAX, seen = 0;
  for (unsigned i = x.b[l.body].start; i < x.b[l.body].end; i++)
    if (x.v[i].op == AIR_LOAD && seen++) { second = i; break; }
  assert(second != UINT_MAX);
  x.v[second].aux = 2;
  rejects(&x, l.head);

  l = build_compare(&x, 0, 1);                     /* zero trips */
  rejects(&x, l.head);
  l = build_compare(&x, 129, 1);                   /* over 128 bytes */
  rejects(&x, l.head);
}

static void test_repeated_payload(void) {
  unsigned b = 0;
  for (unsigned byte = 0; byte < 256; byte++)
    for (unsigned width = 1; width <= 8; width++) {
      uint64_t pattern = air_small_fill_word(byte);
      assert(air_small_fill_byte(pattern, width, &b) && b == byte);
      for (unsigned j = 0; j < 8; j++) {
        uint64_t changed = pattern ^ (UINT64_C(1) << (j*8));
        if (width == 1) assert(air_small_fill_byte(changed, width, &b));
        else if (j < width) assert(!air_small_fill_byte(changed, width, &b));
        else assert(air_small_fill_byte(changed, width, &b) && b == byte);
      }
    }
  assert(!air_small_fill_byte(0, 0, &b));
  assert(!air_small_fill_byte(0, 9, &b));
}

int main(void) {
  test_repeated_payload();
  test_positive();
  test_reject();
  test_compare();
  test_scan_gate();
  printf("air loop idiom: 8 admitted, 25 controls rejected\n");
  return 0;
}
