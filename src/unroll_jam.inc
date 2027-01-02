/* Pair adjacent rows of a rectangular in-place map. Both iterations run
 * the same inner loop, so keep its control flow and add just the second
 * update. No extra entry, exit, tail, speculative access or FP arithmetic. */
#include "air/block_inline.h"

enum { JAM_MAX_BODY = 24, JAM_MAX_TRIP = 64 };

typedef struct {
  unsigned body, load, row_delta, pointer_delta;
} AirJamPlan;

/* Counted loops emitted by native C often have one or two SEXTs after
 * the add. With these bounds even the last update fits signed 32 bits.
 * No truncation is permitted on the pointer update. */
static int jam_increment(const AirFunction *f, unsigned id, unsigned slot,
                         int counter, unsigned *delta) {
  const AirValue *v = f->v;
  if (counter)
    while ((v[id].op == AIR_SEXT && v[id].aux == 4) || v[id].op == AIR_COPY) id = v[id].a;
  if (v[id].op != AIR_ADD) return 0;
  unsigned a = v[id].a, b = v[id].b;
  if (v[a].op != AIR_VGET || v[a].imm != slot ||
      v[b].op != AIR_IMM || !v[b].imm || v[b].imm > INT32_MAX / 2 ||
      (counter && v[b].imm > UINT16_MAX)) return 0;
  *delta = b;
  return 1;
}

/* The inner latch writes only j. The outer latch writes only k and
 * the row pointer. The two counter slots and the pointer are distinct. */
static int jam_count(const AirFunction *f, AirUnrollPlan *p, unsigned pointer,
                     unsigned *delta, unsigned *stride, unsigned inner_iv) {
  if (!air_unroll_header(f, p, 1) || p->memory ||
      (p->cc != AIR_CC_SLT && p->cc != AIR_CC_ULT) ||
      !air_unroll_initial(f, p) || p->start > UINT16_MAX) return 0;
  const AirBlock *b = &f->block[p->latch];
  unsigned iv = 0, ptr = 0;
  for (unsigned i = b->start; i < b->end; i++) {
    const AirValue *v = &f->v[i];
    if (air_int_width(v->type) < 32) return 0;
    if (v->op == AIR_VSET) {
      if (v->imm == p->slot) {
        if (iv++ || !jam_increment(f, v->a, p->slot, 1, delta)) return 0;
      } else if (stride && v->imm == pointer) {
        if (ptr++ || !jam_increment(f, v->a, pointer, 0, stride)) return 0;
      } else if (stride && v->imm != inner_iv && f->v[v->a].op == AIR_VGET &&
                 f->v[v->a].imm == inner_iv) {
        /* The inner counter is reset to a constant on every row. Its
         * final value is identical for both rows. A separate exit home
         * can receive it once provided no loop operation reads that home. */
        for (unsigned j = 0; j < f->nv; j++)
          if (f->v[j].op == AIR_VGET && f->v[j].imm == v->imm &&
              (j < f->block[p->exit].start || j >= f->block[p->exit].end)) return 0;
      } else return 0;
    } else if (!air_unroll_header_pure(v->op)) return 0;
  }
  if (!iv || ptr != (stride != NULL)) return 0;
  p->step = (int64_t)f->v[*delta].imm;
  p->continue_true = 1;
  return air_unroll_trip_count(p, JAM_MAX_TRIP);
}

/* Exact byte address row + j * width. Compare the slots, since the two
 * expressions need not have been commoned before integer legalization. */
static int jam_address(const AirValue *v, unsigned id, unsigned pointer,
                       unsigned column, unsigned width) {
  if (v[id].op != AIR_ADD) return 0;
  unsigned base = v[id].a, mul = v[id].b;
  if (v[base].op != AIR_VGET || v[base].imm != pointer ||
      v[mul].op != AIR_MUL) return 0;
  unsigned j = v[mul].a, scale = v[mul].b;
  while ((v[j].op == AIR_SEXT && v[j].aux == 4) ||
         (v[j].op == AIR_ZEXT && v[j].aux == 4) ||
         v[j].op == AIR_COPY)
    j = v[j].a;
  return v[j].op == AIR_VGET && v[j].imm == column &&
         v[scale].op == AIR_IMM && v[scale].imm == width;
}

static int jam_body(const AirFunction *f, const AirUnrollPlan *inner,
                    unsigned pointer, AirJamPlan *plan) {
  const AirBlock *b = &f->block[plan->body];
  const AirValue *v = f->v;
  if (b->end == b->start || b->end - b->start > JAM_MAX_BODY) return 0;
  const AirValue *store = &v[b->end - 1];
  if (store->op != AIR_STORE || air_mem_is_volatile(store) ||
      air_mem_has_unknown_mode(store)) return 0;
  unsigned width = store->aux & 15;
  if (width != 4 && width != 8) return 0;
  /* Small positive offsets and stride make distinct rows disjoint even
   * modulo 2^64. The changing outer IV cannot feed the second update. */
  uint64_t last = inner->start + (inner->trip - 1) * (uint64_t)inner->step;
  if ((last + 1) * width > v[plan->pointer_delta].imm ||
      !jam_address(v, store->a, pointer, inner->slot, width)) return 0;
  unsigned load = UINT_MAX;
  for (unsigned i = b->start; i < b->end - 1; i++) {
    if (air_int_width(v[i].type) < 32 && !air_is_float_type(v[i].type)) return 0;
    switch (v[i].op) {
    case AIR_LOAD:
      if (load != UINT_MAX || v[i].aux != store->aux ||
          !jam_address(v, v[i].a, pointer, inner->slot, width)) return 0;
      load = i;
      break;
    case AIR_VGET:
      if (v[i].imm != pointer && v[i].imm != inner->slot) return 0;
      /* Only the load address may vary between rows. */
      if (load != UINT_MAX) return 0;
      break;
    case AIR_IMM: case AIR_COPY: case AIR_ADD: case AIR_SUB: case AIR_MUL:
    case AIR_NEG: case AIR_BNOT: case AIR_XOR: case AIR_AND: case AIR_OR:
    case AIR_SEXT: case AIR_ZEXT: case AIR_FNEG:
      break;
    default: return 0;
    }
    if (i > load) {
      int n = air_mode_arity(v[i].op, v[i].aux);
      if ((n >= 1 && v[i].a < load) || (n >= 2 && v[i].b < load)) return 0;
    }
  }
  if (load == UINT_MAX || store->a >= load || store->b < load) return 0;
  plan->load = load;
  return 1;
}

/* pre -> outer? -> init -> inner? -> body -> inner latch -> inner
 *                          false -> empty -> outer latch -> outer
 * Require every predecessor, including edges from unreachable blocks.
 * The outer false edge alone leaves the nest. */
static int jam_plan(const AirFunction *f, AirJamPlan *plan) {
  if (f->nb < 9 || f->nb > AIR_CFG_MAX_BLOCKS || f->nv > 1024 ||
      f->nasms || f->npins || f->nswitches || f->has_setjmp || f->bc_fail_fn ||
      f->x64_cfi || f->x64_debug || f->x64_place_raw || f->block_counts ||
      f->branch_prob || f->ncir_hazard_certs || f->e2k_blocks) return 0;
  const AirBlock *b = f->block;
  uint64_t pred[AIR_CFG_MAX_BLOCKS] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    uint64_t edges;
    if (!air_cfg_successors(f, k, &edges)) return 0;
    while (edges) pred[air_cfg_take(&edges)] |= air_cfg_bit(k);
  }
  for (unsigned h = 1; h < f->nb; h++) {
    if (b[h].exit != AIR_JNZ) continue;
    unsigned h_exit = air_jnz_false(&b[h], h);
    unsigned init = b[h].target;
    if (b[init].exit != AIR_JMP) continue;
    unsigned j = b[init].target;
    if (b[j].exit != AIR_JNZ) continue;
    unsigned j_ft = air_jnz_false(&b[j], j);
    unsigned body = b[j].target, outer_latch;
    uint64_t nest_extra = 0;
    if (b[j_ft].exit == AIR_JMP && b[j_ft].start == b[j_ft].end &&
        pred[j_ft] == air_cfg_bit(j)) {
      outer_latch = b[j_ft].target;
      nest_extra = air_cfg_bit(j_ft);
      if (pred[outer_latch] != air_cfg_bit(j_ft)) continue;
    } else {
      outer_latch = j_ft;
      if (pred[outer_latch] != air_cfg_bit(j)) continue;
    }
    if (b[body].exit != AIR_JMP || b[outer_latch].exit != AIR_JMP ||
        b[outer_latch].target != h) continue;
    unsigned latch = b[body].target;
    if (b[latch].exit != AIR_JMP || b[latch].target != j) continue;
    uint64_t nest = air_cfg_bit(h) | air_cfg_bit(init) | air_cfg_bit(j) |
        air_cfg_bit(body) | air_cfg_bit(latch) | nest_extra | air_cfg_bit(outer_latch);
    uint64_t outside = pred[h] & ~nest;
    unsigned want_cnt = nest_extra ? 7u : 6u;
    if ((unsigned)__builtin_popcountll(nest) != want_cnt || (nest & (1 | air_cfg_bit(h_exit))) ||
        __builtin_popcountll(outside) != 1 || pred[init] != air_cfg_bit(h) ||
        pred[j] != (air_cfg_bit(init) | air_cfg_bit(latch)) ||
        pred[body] != air_cfg_bit(j) || pred[latch] != air_cfg_bit(body)) continue;
    unsigned pre = air_cfg_take(&outside);
    if (b[pre].exit != AIR_JMP || b[pre].target != h) continue;
    AirUnrollPlan inner = {.header=j, .preheader=init, .latch=latch};
    AirUnrollPlan outer = {.header=h, .preheader=pre, .latch=outer_latch, .exit=h_exit};
    unsigned step;
    if (!jam_count(f, &inner, UINT_MAX, &step, NULL, UINT_MAX)) continue;
    unsigned i = b[init].start;
    for (; i < b[init].end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_IMM && !(v->op == AIR_VSET && v->imm == inner.slot)) break;
    }
    if (i != b[init].end || b[body].start == b[body].end) continue;
    const AirValue *store = &f->v[b[body].end-1];
    if (store->op != AIR_STORE || f->v[store->a].op != AIR_ADD) continue;
    const AirValue *base = &f->v[f->v[store->a].a];
    if (base->op != AIR_VGET || air_int_width(base->type) != 64) continue;
    unsigned pointer = (unsigned)base->imm;
    if (air_int_width(f->vars[pointer].type) != 64 ||
        !jam_count(f, &outer, pointer, &plan->row_delta, &plan->pointer_delta, inner.slot) ||
        outer.slot == inner.slot || pointer == inner.slot || pointer == outer.slot ||
        (outer.trip & 1)) continue;
    plan->body = body;
    if (jam_body(f, &inner, pointer, plan)) return 1;
  }
  return 0;
}

/* Clone only after proof. Insert before the final store so the existing
 * splice helper fixes up later calls and their argument tables. The normal
 * x64 optimizer then simplifies the shared address and threads the CFG. */
static int jam_copy(const AirFunction *f, AirFunction *w) {
  AirJamPlan p;
  if (!jam_plan(f, &p) || !air_function_clone(f, w)) return 0;
  w->x64_opt_flags = f->x64_opt_flags;
  w->x64_icache_entry_align = f->x64_icache_entry_align;
  air_function_restore_trial_features(w, f);
  w->x64_opt_stats = f->x64_opt_stats;
  w->enable_unroll = 0;
  unsigned at = f->block[p.body].end - 1;
  AirValue add[JAM_MAX_BODY + 3];
  add[0] = f->v[at];
  /* Keep the original load address single-use when possible, for x64
   * base+scaled-index selection. Only extend the store address. */
  add[1] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=f->v[p.pointer_delta].imm};
  add[2] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=add[0].a, .b=at+1};
  unsigned offset = at + 3 - p.load;
  for (unsigned i = p.load; i < at; i++) {
    AirValue v = f->v[i];
    if (i == p.load) v.a = at + 2;
    else {
      int n = air_mode_arity(v.op, v.aux);
      if (n >= 1) v.a += offset;
      if (n >= 2) v.b += offset;
    }
    add[3 + i - p.load] = v;
  }
  /* Both updates are exact even when the two adds share a literal. */
  w->v[p.row_delta].imm = 2 * f->v[p.row_delta].imm;
  w->v[p.pointer_delta].imm = 2 * f->v[p.pointer_delta].imm;
  if (air_inline_insert_values(w, p.body, at, add, offset)) {
    w->v[at + offset].a = at + 2;
    w->v[at + offset].b += offset;
    if (air_valid(w)) return 1;
  }
  air_function_free(w);
  return 0;
}
