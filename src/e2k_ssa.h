/* Bounded mem2reg for frame words in the jump-only e2k AOT ABI.
 * AIR SSA values are block-local, so each surviving cross-block merge
 * uses an existing implicit-phi AirVar. Its predecessors write their
 * reaching definitions, and the leaf allocator supplies the register.
 * No physical register, block, label, edge or input ID is invented. */
#pragma once
#include "air/block_cfg.h"

enum {
  E2K_SSA_MAX_VALUES = 1024, E2K_SSA_WORDS = 64,
  E2K_SSA_PROMOTED = 8, E2K_SSA_MAX_VARS = 32, E2K_SSA_BUDGET = 768
};

typedef struct {
  uint64_t def, need, in, live, succ, pred;
} E2kSsaBlock;

typedef struct {
  unsigned reads, writes;
  AirType type;
} E2kSsaWord;

typedef struct {
  /* The embedded arrays are borrowed by the ordinary optimizer/emitter.
   * A later pass that grows code must clone into its own reallocatable
   * storage; neither f.v nor f.vars can be realloc'd or freed alone. */
  AirFunction f;
  AirVar vars[E2K_SSA_MAX_VARS + E2K_SSA_PROMOTED];
  AirBlock blocks[AIR_CFG_MAX_BLOCKS];
  uint32_t slots, loads, stores, dead_stores, merge_live_ins;
  AirValue v[];
} E2kSsaCopy;

static int e2k_ssa_width(unsigned width) {
  return width == 1 || width == 2 || width == 4 || width == 8;
}

/* A no-calls compiler-owned negative frame is disjoint from explicitly
 * addressed incoming homes. Any other possible use of its address is
 * treated as escape, even in a currently unreachable block. */
static int e2k_ssa_operands(const AirFunction *f, const AirValue *v) {
  int arity = air_arity(v->op);
  if (arity < 0) return 0;
  if (arity >= 1) {
    AirOp base = f->v[v->a].op;
    if (base == AIR_STORE ||
        (base == AIR_FRAME_ADDR && v->op != AIR_LOAD && v->op != AIR_STORE))
      return 0;
  }
  if (arity >= 2 && (f->v[v->b].op == AIR_FRAME_ADDR || f->v[v->b].op == AIR_STORE))
    return 0;
  if (arity == 3 && (f->v[v->c].op == AIR_FRAME_ADDR || f->v[v->c].op == AIR_STORE))
    return 0;
  switch (v->op) {
  case AIR_CALL: case AIR_RAW_ASM: case AIR_LADDR: case AIR_SHORT_ADDR:
  case AIR_ATOMIC_RMW: case AIR_ATOMIC_CAS: case AIR_BITOP:
  case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_V128_BIN_MEM:
  case AIR_MEMCMP_SMALL: case AIR_BOUNDS_CHECK: case AIR_SEG_LOAD:
  case AIR_WASM_TRY: case AIR_WASM_LONGJMP: case AIR_WASM_AOT_YIELD:
    return 0;
  default: return 1;
  }
}

static uint64_t e2k_ssa_overlap(int64_t off, unsigned width) {
  uint64_t bits = 0;
  /* off is already bounded by the validated frame extent. Only 64
   * negative words are candidates, even when the frame is larger. */
  for (int64_t j = off; j < off + width; ++j)
    if (j < 0 && j >= -8 * E2K_SSA_WORDS)
      bits |= UINT64_C(1) << ((unsigned)(-j-1)/8);
  return bits;
}

static int e2k_ssa_scan(const AirFunction *f, E2kSsaBlock *blocks, E2kSsaWord *words,
                        uint8_t *access, uint64_t *mask) {
  uint64_t blocked=0, exposed=0, encountered=0;
  for (unsigned k=0;k<f->nb;++k) {
    const AirBlock *b=f->block+k;
    if (!air_cfg_successors(f,k,&blocks[k].succ)) return 0;
    if (air_exit_has_value(b->exit)) {
      AirOp value=f->v[b->result].op;
      if (value==AIR_STORE || value==AIR_FRAME_ADDR) return 0;
    }
    for (unsigned j=b->start;j<b->end;++j) {
      const AirValue *v=f->v+j;
      if (!e2k_ssa_operands(f,v)) return 0;
      if (v->op!=AIR_LOAD && v->op!=AIR_STORE) continue;
      /* Do not remove a scheduling memory barrier around unknown/faulting
       * guest memory. First arm considers only direct frame accesses. */
      const AirValue *addr=f->v+v->a;
      if (addr->op!=AIR_FRAME_ADDR || addr->aux || (v->aux&~63)) return 0;
      unsigned width=(unsigned)v->aux&15u;
      int64_t off=(int64_t)addr->imm;
      if (!e2k_ssa_width(width) || off<-(int64_t)f->frame_size ||
          off>(int64_t)f->neg_span+16-(int64_t)width) return 0;
      if (off>=0) {
        /* Don't lift ABI homes or reads of the synthetic frame header. */
        if (off<16 || off>f->neg_span || off+width>(int64_t)f->neg_span+8) return 0;
        continue;
      }
      if (off+width>0) return 0;
      uint64_t overlap=e2k_ssa_overlap(off,width);
      if (!overlap) continue;
      AirType type=v->op==AIR_LOAD?v->type:f->v[v->b].type;
      if (width!=8 || off%8 || !(air_int_width(type)==64 || type==AIR_F64) ||
          ((v->aux&32)!=0)!=(type==AIR_F64)) {
        blocked|=overlap;
        continue;
      }
      unsigned word=(unsigned)(-off/8-1);
      uint64_t bit=air_cfg_bit(word);
      if (encountered&bit) {
        if (words[word].type!=type) blocked|=bit;
      } else {
        words[word].type=type;
        encountered|=bit;
      }
      access[j]=(uint8_t)(word+1);
      if (v->op==AIR_LOAD) {
        ++words[word].reads;
        if (!(blocks[k].def&bit)) blocks[k].need|=bit;
      } else {
        ++words[word].writes;
        blocks[k].def|=bit;
      }
    }
    if (k) exposed|=blocks[k].need; /* Favor genuine block live-ins. */
  }
  *mask=encountered&exposed&~blocked;
  return *mask!=0;
}

static uint64_t e2k_ssa_reachable(E2kSsaBlock *blocks) {
  uint64_t seen=1, walk=1;
  while (walk) {
    unsigned k=air_cfg_take(&walk);
    uint64_t to=blocks[k].succ;
    walk|=to&~seen;
    seen|=to;
    while (to) blocks[air_cfg_take(&to)].pred|=air_cfg_bit(k);
  }
  return seen;
}

static uint64_t e2k_ssa_defined(E2kSsaBlock *blocks, uint64_t reach, uint64_t mask) {
  uint64_t work=reach&~UINT64_C(1);
  for (uint64_t nodes=work;nodes;) blocks[air_cfg_take(&nodes)].in=mask;
  work=reach;
  unsigned budget=E2K_SSA_BUDGET;
  while (work && budget) {
    --budget;
    unsigned k=air_cfg_take(&work);
    uint64_t out=blocks[k].in|blocks[k].def;
    for (uint64_t to=blocks[k].succ;to;) {
      unsigned j=air_cfg_take(&to);
      uint64_t in=blocks[j].in&out;
      if (blocks[j].in!=in) work|=air_cfg_bit(j);
      blocks[j].in=in;
    }
  }
  if (work) return 0;
  while (reach) {
    const E2kSsaBlock *b=blocks+air_cfg_take(&reach);
    mask&=~(b->need&~b->in);
  }
  return mask;
}

static int e2k_ssa_liveness(E2kSsaBlock *blocks, uint64_t reach, uint64_t mask) {
  uint64_t work=reach;
  unsigned budget=E2K_SSA_BUDGET;
  while (work && budget) {
    --budget;
    unsigned k=air_cfg_take(&work);
    uint64_t out=0;
    for (uint64_t to=blocks[k].succ;to;) out|=blocks[air_cfg_take(&to)].live;
    uint64_t in=(blocks[k].need|(out&~blocks[k].def))&mask;
    if (in!=blocks[k].live) work|=blocks[k].pred;
    blocks[k].live=in;
  }
  return !work;
}

/* Analyze without allocations. Copy only a proven profitable shape so
 * a refused experiment never mutates the owner's AIR or extra capacity. */
static E2kSsaCopy *e2k_ssa_copy(const AirFunction *f) {
  if (!f->is_aot || !(f->e2k_ssa_flags&AIR_E2K_SSA_FRAME) ||
      f->nb<2 || f->nb>AIR_CFG_MAX_BLOCKS ||
      f->nv>E2K_SSA_MAX_VALUES || f->nvars>E2K_SSA_MAX_VARS ||
      f->frame_size<8 || f->extra_frame || f->neg_span<0 ||
      f->ncalls || f->ncall_args || f->nasms || f->npins || f->bc_fail_fn ||
      f->bc_base || f->is_vararg) return NULL;
#if AIR_E2K_RESERVE_STUDY
  if (f->e2k_window) return NULL;
#endif
  E2kSsaBlock blocks[AIR_CFG_MAX_BLOCKS]={{0}};
  E2kSsaWord words[E2K_SSA_WORDS]={{0}};
  uint8_t access[E2K_SSA_MAX_VALUES]={0}, ids[E2K_SSA_WORDS];
  uint64_t checked;
  if (!e2k_ssa_scan(f,blocks,words,access,&checked)) return NULL;
  uint64_t reach=e2k_ssa_reachable(blocks), reachable_reads=0;
  for (uint64_t nodes=reach&~UINT64_C(1);nodes;)
    reachable_reads|=blocks[air_cfg_take(&nodes)].need;
  checked&=reachable_reads;
  checked=e2k_ssa_defined(blocks,reach,checked);
  uint64_t mask=0;
  unsigned count=0;
  while (checked && count<E2K_SSA_PROMOTED) {
    unsigned best=0, score=0;
    for (uint64_t candidates=checked;candidates;) {
      unsigned w=air_cfg_take(&candidates);
      unsigned value=words[w].reads*2+words[w].writes;
      if (words[w].reads && words[w].writes && value>score) { best=w; score=value; }
    }
    if (!score) break;
    uint64_t bit=air_cfg_bit(best);
    checked^=bit;
    mask|=bit;
    ids[best]=(uint8_t)(f->nvars+count++);
  }
  if (!mask || !e2k_ssa_liveness(blocks,reach,mask)) return NULL;
  E2kSsaCopy *w=malloc(sizeof *w+f->nv*sizeof *w->v);
  if (!w) return NULL;
  w->f=*f;
  memcpy(w->v,f->v,f->nv*sizeof *w->v);
  memcpy(w->blocks,f->block,f->nb*sizeof *w->blocks);
  if (f->nvars) memcpy(w->vars,f->vars,f->nvars*sizeof *w->vars);
  w->f.v=w->v; w->f.vcap=f->nv;
  w->f.block=w->blocks; w->f.bcap=f->nb;
  w->f.vars=w->vars; w->f.nvars=w->f.varcap=f->nvars+count;
  w->slots=count;
  w->stores=w->loads=w->dead_stores=w->merge_live_ins=0;
  for (uint64_t words_left=mask;words_left;) {
    unsigned word=air_cfg_take(&words_left);
    w->vars[ids[word]]=(AirVar){.type=words[word].type};
  }
  for (unsigned k=0;k<f->nb;++k) {
    const AirBlock *b=f->block+k;
    uint64_t live=0;
    for (uint64_t to=blocks[k].succ;to;) live|=blocks[air_cfg_take(&to)].live;
    uint64_t preds=blocks[k].pred;
    if (preds&(preds-1)) w->merge_live_ins+=(unsigned)__builtin_popcountll(blocks[k].live);
    /* No block address escapes, so old unreachable blocks can also use
     * a home without imposing extra initialization conditions. Keep
     * their stores rather than infer facts on a dead predecessor. */
    int reachable=(reach&air_cfg_bit(k))!=0;
    for (unsigned j=b->end;j-- > b->start;) {
      if (!access[j]) continue;
      unsigned word=(unsigned)access[j]-1;
      uint64_t bit=air_cfg_bit(word);
      if (!(mask&bit)) continue;
      AirValue *v=w->v+j;
      if (v->op==AIR_LOAD) {
        v->op=AIR_VGET; v->imm=ids[word];
        live|=bit;
        ++w->loads;
      } else if (reachable && !(live&bit)) {
        v->op=AIR_NOP; ++w->dead_stores;
      } else {
        v->op=AIR_VSET; v->imm=ids[word]; v->a=v->b; v->type=words[word].type;
        live&=~bit;
        ++w->stores;
      }
    }
  }
  return w;
}
