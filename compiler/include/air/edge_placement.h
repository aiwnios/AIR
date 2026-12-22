/* Sink a closed integer expression from a fork into its sole demanding arm.
 * Values stay in the same array; moving the block boundary costs no new SSA
 * definitions or slots. The only value crossing the old edge is a virtual slot. */
#pragma once

enum { AIR_EDGE_WINDOW = 20, AIR_EDGE_TAIL = 4 };

static inline int air_edge_pure(AirOp op) {
  switch (op) {
  case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_VGET: case AIR_COPY:
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_ICMP: case AIR_SELECT: return 1;
  default: return 0; /* In particular: loads, div/rem, calls and FP. */
  }
}

/* The slot is not observable on this path if overwritten before a read,
 * or if the path returns without reading it. Follow only short forward
 * unconditional chains, and give up on a second fork or unknown effect. */
static int air_edge_ignores_slot(const AirFunction *f, unsigned k, uint64_t slot) {
  unsigned budget=32;
  for (unsigned hops=0; hops<4; ++hops) {
    const AirBlock *b=&f->block[k];
    for (unsigned i=b->start;i<b->end;i++) {
      if (!budget--) return 0;
      const AirValue *v=&f->v[i];
      if (v->op==AIR_VSET && v->imm==slot) return 1;
      if ((v->op==AIR_VGET && v->imm==slot) || v->op==AIR_CALL ||
          v->op==AIR_RAW_ASM || v->op==AIR_X64_PAUSE || v->op==AIR_WASM_TRY ||
          v->op==AIR_WASM_LONGJMP || v->op==AIR_WASM_AOT_YIELD) return 0;
    }
    if (b->exit==AIR_RET || b->exit==AIR_TRAP) return 1;
    if (b->exit==AIR_NEXT) k++;
    else if (b->exit==AIR_JMP && b->target>k) k=b->target;
    else return 0;
  }
  return 0;
}

/* Fallthrough already has one known predecessor. Explicit branch targets
 * may have another; address-taken/opaque entries are outside this model. */
static uint64_t air_edge_nonprivate(const AirFunction *f) {
  uint64_t targets=0;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if (b->exit==AIR_JMPI || b->exit==AIR_SWITCH) return UINT64_MAX;
    if (b->exit==AIR_JMP || b->exit==AIR_JNZ) targets |= UINT64_C(1)<<b->target;
  }
  for (unsigned i=0;i<f->nv;i++)
    if (f->v[i].op==AIR_LADDR || f->v[i].op==AIR_WASM_TRY) return UINT64_MAX;
  return targets;
}

/* Return the beginning of a contiguous closed expression ending in the
 * assignment at right-1. No input from the predecessor may cross the new
 * block boundary. Reject trivial copies: skipping one would not pay. */
static unsigned air_edge_closed_expr(const AirFunction *f, unsigned first, unsigned right) {
  unsigned lo=f->v[right-1].a, work=0;
  if (lo<first || right-lo>AIR_EDGE_WINDOW) return right;
  for (unsigned i=right-1; i>lo;) {
    const AirValue *v=&f->v[--i];
    if (!air_edge_pure(v->op) || air_is_float_type(v->type)) return right;
    int n=air_arity(v->op);
    if (n>=1 && v->a<lo) lo=v->a;
    if (n>=2 && v->b<lo) lo=v->b;
    if (n>=3 && v->c<lo) lo=v->c;
    if (lo<first || right-lo>AIR_EDGE_WINDOW) return right;
    work |= n && v->op!=AIR_COPY;
  }
  return work ? lo : right;
}

static int air_edge_independent_tail(const AirFunction *f, const AirBlock *b,
                                     unsigned lo, unsigned right, uint64_t slot) {
  if (b->result>=lo && b->result<right) return 0;
  for (unsigned i=right;i<b->end;i++) {
    const AirValue *v=&f->v[i];
    if (!air_edge_pure(v->op) || air_is_float_type(v->type) ||
        (v->op==AIR_VGET && v->imm==slot)) return 0;
    int n=air_arity(v->op);
    if ((n>=1 && v->a>=lo && v->a<right) || (n>=2 && v->b>=lo && v->b<right) ||
        (n>=3 && v->c>=lo && v->c<right)) return 0;
  }
  return 1;
}

static void air_edge_remap(AirValue *v, unsigned floor, int delta) {
  int n=air_arity(v->op);
  if (n>=1 && v->a>=floor) v->a+=delta;
  if (n>=2 && v->b>=floor) v->b+=delta;
  if (n>=3 && v->c>=floor) v->c+=delta;
}

static int air_edge_reads_slot(const AirFunction *f, const AirBlock *b, uint64_t slot) {
  for (unsigned i=b->start;i<b->end && i-b->start<8;i++) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_VGET && v->imm==slot) return 1;
    if (!air_edge_pure(v->op)) break;
  }
  return 0;
}

/* A branch condition often immediately follows the store. Move at most
 * four independent condition instructions ahead of the closed expression. */
static inline void air_place_edge_values(AirFunction *f) {
  if (f->nb<3 || f->nb>64 || f->nv>1024 || !f->nvars || f->nasms) return;
  int classified=0;
  uint64_t targets=0;
  for (unsigned k=0;k+2<f->nb;k++) {
    AirBlock *b=&f->block[k], *fall=b+1;
    if (b->exit!=AIR_JNZ || b->target<=k+1 || b->end-b->start<4 ||
        fall->start==fall->end) continue;
    unsigned right=b->end;
    while (right>b->start && b->end-right<AIR_EDGE_TAIL &&
           f->v[right-1].op!=AIR_VSET) --right;
    if (right==b->start || f->v[right-1].op!=AIR_VSET) continue;
    uint64_t slot=f->v[right-1].imm;
    if (!air_edge_reads_slot(f,fall,slot) || !air_edge_ignores_slot(f,b->target,slot))
      continue;
    unsigned lo=air_edge_closed_expr(f,b->start,right);
    if (lo==right || !air_edge_independent_tail(f,b,lo,right,slot)) continue;
    if (!classified) { targets=air_edge_nonprivate(f); classified=1; }
    if (targets & (UINT64_C(1)<<(k+1))) continue;

    unsigned tail=b->end-right, moved=right-lo;
    if (tail) {
      AirValue cond[AIR_EDGE_TAIL];
      memcpy(cond,f->v+right,tail*sizeof *cond);
      memmove(f->v+lo+tail,f->v+lo,moved*sizeof *cond);
      for (unsigned j=0;j<tail;j++) {
        air_edge_remap(&cond[j],right,-(int)moved);
        f->v[lo+j]=cond[j];
      }
      for (unsigned j=lo+tail;j<b->end;j++) air_edge_remap(&f->v[j],lo,(int)tail);
      if (b->result>=right) b->result-=moved;
    }
    b->end=fall->start=lo+tail;
  }
}
