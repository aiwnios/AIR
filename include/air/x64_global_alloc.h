/* Opt-in x86-64 System V scalar allocation. Verified AIR value IDs are
 * block-local. The emitter's folded operands and exit uses determine their
 * live ranges, which can split at calls and under pressure. Stable AirVar
 * homes use cross-block liveness in x64_var_holes.h. */
#pragma once

#include "block_ir.h"
#include "x64_region_freq.h"

/* ------------------------------------------------------------------ */
/* Units and the register sweep                                        */
/* ------------------------------------------------------------------ */

typedef struct {
  unsigned start, end, value;
  uint64_t weight;
  int reg, spill;
  int prev;           /* previous piece of the same value, or -1 */
  unsigned save_at;   /* position of the save when this piece ends at a call */
  unsigned cut;       /* pressure eviction, before this instruction */
  int8_t prefix_reg;  /* original register before cut */
  uint8_t after_call; /* starts on the far side of a call split */
  uint8_t remat;      /* estimated cost per read, no spill store */
  unsigned freq;      /* execution weight of this block */
} X64Unit;

typedef struct {
  X64Unit *u;
  unsigned n, cap;
  int *end_head;   /* per position: units ending there */
  int *end_next;
} X64UnitSet;

static inline void x64_units_dispose(X64UnitSet *us) {
  free(us->u);
  free(us->end_head);
  free(us->end_next);
  memset(us, 0, sizeof *us);
}

static int x64_units_add(X64UnitSet *us, X64Unit u) {
  if (us->n >= 100000u) return -1; /* bound call and pressure splits */
  if (us->n == us->cap) {
    unsigned nc = us->cap ? us->cap * 2 : 256;
    if (nc > 100000u) nc=100000u;
    X64Unit *p = (X64Unit *)realloc(us->u, (size_t)nc * sizeof *p);
    if (!p) return -1;
    us->u = p;
    us->cap = nc;
  }
  us->u[us->n] = u;
  return (int)us->n++;
}

static inline int x64_unit_less(X64Unit *a, X64Unit *b) {
  if (a->start != b->start) return a->start < b->start;
  if (a->weight != b->weight) return a->weight > b->weight;
  return a->value < b->value;
}
AIR_DEFINE_SORT(x64_sort_units, X64Unit *, x64_unit_less)

/* Nearest call-class barrier at or after pos, or UINT_MAX. */
static unsigned x64_next_call(const unsigned *calls, unsigned ncalls, unsigned pos) {
  unsigned lo = 0, hi = ncalls;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (calls[mid] < pos) lo = mid + 1; else hi = mid;
  }
  return lo < ncalls ? calls[lo] : UINT_MAX;
}

/* Position of the first entry in a sorted array that is >= pos. */
static unsigned x64_lower_bound(const unsigned *v, unsigned n, unsigned pos) {
  unsigned lo = 0, hi = n;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (v[mid] < pos) lo = mid + 1; else hi = mid;
  }
  return lo;
}

static int x64_has_in_range(const unsigned *v, unsigned n, unsigned start, unsigned end) {
  unsigned j = x64_lower_bound(v, n, start);
  return j < n && v[j] < end;
}

/* Weight per block: PGO counts when present, else CFG/dominance natural-loop
 * nesting depth (never lexical backward block indices). Falls back to uniform
 * weight 1 when the CFG cannot be analyzed (e.g. indirect jumps). */
static void x64_global_block_weights_ps(const AirFunction *f, unsigned *weight, AirPassState *ps) {
  if (f->block_counts) {
    for (unsigned k = 0; k < f->nb; k++) {
      uint32_t c = f->block_counts[k];
      weight[k] = c ? c : 1u;
    }
    return;
  }
  const AirLoopInfo *li = (ps && ps->f == f) ? air_ps_loops(ps) : NULL;
  uint8_t *depth = li ? NULL : air_loop_depths_for_fn(f, 6u);
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned d = li ? air_ps_loop_depth(li, k, 6u) : (depth ? depth[k] : 0u);
    weight[k] = d > 3u ? 512u : (1u << d);
  }
  free(depth);
}

static inline void x64_global_block_weights(const AirFunction *f, unsigned *weight) {
  x64_global_block_weights_ps(f, weight, NULL);
}

/* True when the value needs no register home of its own. */
static int x64_global_skips_value(const AirFunction *f, const AirAllocation *a, unsigned i) {
  const AirValue *v = &f->v[i];
  if (a->spill[i] < -1) return 1; /* fused/folded into an operand */
  if (!a->last[i] || v->op == AIR_IMM || v->op == AIR_NOP ||
      v->op == AIR_VSET || v->op == AIR_PIN_SET || v->op == AIR_STORE ||
      v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
      v->op == AIR_BOUNDS_CHECK || v->op == AIR_RAW_ASM ||
      v->op == AIR_V128_STORE || v->op == AIR_PREFETCH || v->op == AIR_X64_PAUSE || v->op == AIR_X64_V128_MOVNTDQ)
    return 1;
  if (v->op == AIR_ATOMIC_RMW && a->last[i] == i + 1 &&
      air_rmw_op_valid(air_rmw_decode(v->aux).op))
    return 1;
  return 0;
}

typedef struct {
  unsigned pos;
  int reg, slot;
  unsigned value;
  uint8_t load;
} X64PendingMove;

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

/* A value's saved copy is immutable. Its frame word is required no
 * earlier than the definition and no later than its last machine read,
 * even when a call splits it into several register segments. Color that
 * enclosing interval once. On scratch exhaustion retain unique homes. */
static void x64_color_spill_words(const AirFunction *f,AirAllocation *a,const int *of) {
  if(a->slots<2) return;
  unsigned n=f->nv, words=a->slots;
  int *mem=malloc(((size_t)n*2+2+(size_t)words*2)*sizeof *mem);
  if(!mem) return;
  int *head=mem,*next=head+n+2,*map=next+n,*avail=map+words;
  for(unsigned i=0;i<n+2;i++) head[i]=-1;
  /* Exact-width free lists avoid partial overlap (XMM/YMM/ZMM all alias
   * one physical register file, but need 2/4/8 adjacent frame words).
   * Non-overlapping ranges of the same width reuse a whole aligned home. */
  int free_head[4] = {-1,-1,-1,-1};
  unsigned count=0;
  for(unsigned v=0;v<n;v++) {
    for(int q=head[v];q>=0;q=next[q]) {
      unsigned c = x64_spill_class(&f->v[q]);
      int base = map[of[q]];
      avail[base] = free_head[c];
      free_head[c] = base;
    }
    if(of[v]<0) continue;
    unsigned c = x64_spill_class(&f->v[v]);
    int base=free_head[c];
    if(base>=0) free_head[c]=avail[base];
    else base=x64_temp_slot(&count,&f->v[v]);
    /* Original unique homes may have less padding in a different order.
     * Keep those on the rare layout that would grow the original frame. */
    if(count>words){free(mem);return;}
    map[of[v]]=base;
    unsigned end=a->last[v]; next[v]=head[end]; head[end]=(int)v;
  }
  for(unsigned v=0;v<n;v++) if(a->spill[v]>=0) a->spill[v]=map[a->spill[v]];
  for(unsigned j=0;j<a->seg_count;j++) if(a->segments[j].spill>=0)
    a->segments[j].spill=map[a->segments[j].spill];
  for(unsigned j=0;j<a->nmoves;j++) if(a->seg_moves[j].slot>=0)
    a->seg_moves[j].slot=map[a->seg_moves[j].slot];
  a->slots=count;
  free(mem);
}

/* Address plans replace the corresponding input (both inputs for LEA).
 * Count the base and index where the machine consumes them. */
static unsigned x64_machine_inputs(const AirValue *v, const X64Layout *L,
                                   unsigned i, unsigned ids[5]) {
  int n = air_arity(v->op);
  unsigned count = 0;
  const X64AddrPlan *p = L && L->n_addr_plans ? x64_addr_plan_at(L,i,0) : NULL;
  if (p) {
    ids[count++] = p->base;
    ids[count++] = p->index;
    if (p->is_lea) return count;
  } else if (n >= 1) ids[count++] = v->a;
  if (n >= 2) {
    p = v->op == AIR_MEMCPY_SMALL && L && L->n_addr_plans ? x64_addr_plan_at(L,i,1) : NULL;
    if (p) {
      ids[count++] = p->base;
      ids[count++] = p->index;
    } else ids[count++] = v->b;
  }
  if (n == 3) ids[count++] = v->c;
  return count;
}

/* Per-value sorted machine reads. Keep repeated call arguments, and split
 * the counts at call boundaries without rescanning a long interval. */
typedef struct {
  unsigned *off, *pos;
} X64Reads;

static inline void x64_add_read(X64Reads *reads, unsigned nv, unsigned id, unsigned at) {
  if (id >= nv) return; /* frame base / absent index */
  if (reads->pos) reads->pos[--reads->off[id]] = at;
  else reads->off[id]++;
}

static int x64_index_reads(const AirFunction *f, const AirAllocation *a,
                           const X64Layout *L, const unsigned char *region, X64Reads *reads) {
  reads->off = calloc((size_t)f->nv + 1, sizeof *reads->off);
  if (!reads->off) return 0;
  /* Fill backwards from cumulative ends, leaving the starting offsets. */
  for (int pass = 0; pass < 2; pass++) {
    unsigned arg_budget = 1u << 20;
    for (unsigned k = 0; k < f->nb; k++) {
      if (region && !region[k]) continue;
      const AirBlock *b = &f->block[k];
      if (air_exit_has_value(b->exit)) {
        if (a->spill[b->result] == AIR_MASKED_BRANCH_FUSED) {
          AirMaskedBranch m = air_selected_masked_branch(f,b);
          x64_add_read(reads,f->nv,m.a,b->end);
          if (!m.literal) x64_add_read(reads,f->nv,m.b,b->end);
        } else x64_add_read(reads,f->nv,b->result,b->end);
      }
      for (unsigned i = b->end; i-- > b->start;) {
        if (!a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if (v->op == AIR_CALL) {
          const AirCall *c = &f->calls[v->aux];
          if (c->nargs > arg_budget) return 0;
          arg_budget -= c->nargs;
          if (!c->is_short) x64_add_read(reads,f->nv,v->a,i);
          if (c->has_vargc_val) x64_add_read(reads,f->nv,c->vargc_val,i);
          for (unsigned j = 0; j < c->nargs; j++)
            x64_add_read(reads,f->nv,f->call_args[c->arg_start+j].val,i);
        } else {
          unsigned ids[5], n = x64_machine_inputs(v,L,i,ids);
          for (unsigned j = 0; j < n; j++) x64_add_read(reads,f->nv,ids[j],i);
        }
      }
    }
    if (!pass) {
      unsigned total = 0;
      for (unsigned i = 0; i <= f->nv; i++) {
        total += reads->off[i];
        reads->off[i] = total;
      }
      reads->pos = malloc((size_t)(total ? total : 1) * sizeof *reads->pos);
      if (!reads->pos) return 0;
    }
  }
  return 1;
}

static unsigned x64_read_index(const X64Reads *reads, unsigned id, unsigned pos) {
  unsigned lo = reads->off[id], hi = reads->off[id+1];
  return lo + x64_lower_bound(reads->pos + lo, hi-lo, pos);
}

static unsigned x64_read_count(const X64Reads *reads, unsigned id, unsigned from, unsigned end) {
  return x64_read_index(reads,id,end) - x64_read_index(reads,id,from);
}

static unsigned x64_next_read(const X64Reads *reads, unsigned id, unsigned from, unsigned end) {
  unsigned j = x64_read_index(reads,id,from);
  return j < reads->off[id+1] && reads->pos[j] < end ? reads->pos[j] : end;
}

/* Short local vector bridge probes run without a global read index. */
static unsigned x64_next_direct_use(const AirFunction *f, const AirAllocation *a,
                                     const X64Layout *L,
                                     unsigned id, unsigned from, unsigned end) {
  for (unsigned i = from; i < end; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (v->op == AIR_CALL) {
      if (v->aux >= 0 && (unsigned)v->aux < f->ncalls) {
        const AirCall *c = &f->calls[(unsigned)v->aux];
        if (!c->is_short && v->a == id) return i;
        if (c->has_vargc_val && c->vargc_val == id) return i;
        for (unsigned j = 0; j < c->nargs; j++)
          if (f->call_args[c->arg_start + j].val == id) return i;
      }
      continue;
    }
    unsigned ids[5], n = x64_machine_inputs(v,L,i,ids);
    for (unsigned j = 0; j < n; j++) if (ids[j] == id) return i;
  }
  return end;
}

/* A single address argument can be made directly in its ABI register after
 * the call mover has consumed all register sources. Only avoid intervals
 * split at an earlier call. Keep ordinary call affinity for a single piece.
 * Liveness counts each argument, target and variadic count separately. */
static int x64_global_arg_remat(const AirFunction *f, const AirAllocation *a,
                                const X64Layout *L, unsigned blk, unsigned id) {
  unsigned end = a->last[id];
  if (!end || end > f->block[blk].end || f->v[end - 1].op != AIR_CALL ||
      !a->block_flags || blk >= a->bcap || !(a->block_flags[blk] & AIR_BLK_VALID) ||
      !a->uses || a->uses[id] != 1) return 0;
  const AirValue *v = &f->v[end - 1];
  const AirCall *c = &f->calls[v->aux];
  if (c->x64_ms_abi || c->x64_tls_gd || c->sysv_ret_abi || c->is_sibling_tail ||
      c->has_vargc_val || (!c->is_short && v->a == id) ||
      c->nargs > AIR_X64_MAX_GPR_ARGS + AIR_X64_MAX_XMM_ARGS)
    return 0;
  unsigned gpr = 0;
  int found = 0;
  for (unsigned j = 0; j < c->nargs; j++) {
    const AirCallArg *arg = &f->call_args[c->arg_start + j];
    if (arg->on_stack.size || arg->is_f64 == AIR_ARG_XMM128) return 0;
    if (arg->val == id) {
      if (arg->is_f64 || gpr >= L->abi.n_int_args) return 0;
      found = 1;
    }
    if (!arg->is_f64) gpr++;
  }
  return found;
}

/* Units are contiguous by value until pressure prefixes are appended.
 * Count one backing store per immutable value, reads of spilled suffixes,
 * and reloads at call boundaries. Charge a push/pop at entry frequency. */
static uint64_t x64_sweep_cost(const AirFunction *f, const X64UnitSet *us,
                               const X64Reads *reads, unsigned saved, unsigned cs_mask) {
  unsigned entry = f->block_counts && f->block_counts[0] ? f->block_counts[0] : 1;
  uint64_t cost = (uint64_t)entry * 2 * __builtin_popcount(saved);
  int backed = 0;
  for (unsigned i = 0; i < us->n; i++) {
    const X64Unit *u = &us->u[i];
    unsigned v = u->value, loads = 0;
    int reg = u->cut ? u->prefix_reg : u->reg;
    if (u->prev < 0) backed = 0;
    else if (reg >= 0 && (us->u[u->prev].reg != reg ||
             air_is_xmm_type(f->v[v].type) || !(cs_mask & (1u << reg))))
      loads++; /* a new register after a call */
    if (u->reg < 0)
      loads += x64_read_count(reads,v,u->cut ? u->cut : u->start,u->end);
    if (!backed && !u->remat && (loads || u->reg < 0)) {
      cost += u->freq;
      backed = 1;
    }
    cost += (uint64_t)u->freq * loads * (u->remat ? u->remat : 1);
  }
  return cost;
}

/* GPRs below XMMs. Exclude all cross-block colors, even during holes. */
static unsigned x64_recovery_pool(const X64Holes *holes, const int *gp, int ng,
                                   const int *xp, int nx) {
  unsigned pool = 0;
  for (int j = 0; j < ng; j++) pool |= 1u << gp[j];
  for (int j = 0; j < nx; j++) pool |= 1u << (16+xp[j]);
  if (holes) pool &= ~(holes->palette[0] | ((unsigned)holes->palette[1] << 16));
  return pool;
}

/* A recovery window ends at every call, even for preserved registers. */
static unsigned x64_recovery_clobbers(const AirFunction *f, unsigned i) {
  const AirValue *v = &f->v[i];
  switch (v->op) {
  case AIR_CALL: case AIR_BOUNDS_CHECK: case AIR_RAW_ASM:
    return UINT_MAX;
  case AIR_UMULHI: case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    return AIR_X64_WORD_DIV_FIXED_MASK;
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
    return f->v[v->b].op == AIR_IMM ? 0 : 1u << 1;
  default: return 0;
  }
}

/* Recover a run of repeated scalar spill reads in a free register.
 * Existing moves use the assigned units' registers at their boundaries:
 * stores run before loads, so an ending register is reusable immediately.
 * Keep the original index for the tail so call links remain valid. */
static void x64_recover_spills(const AirFunction *f, X64UnitSet *us, const X64Reads *reads,
                               unsigned pool, unsigned last_arg_pos) {
  unsigned *busy = calloc((size_t)f->nv + 1, sizeof *busy);
  if (!busy) return;
  unsigned original = us->n;
  for (unsigned i = 0; i < f->nv; i++)
    busy[i] = i < last_arg_pos ? UINT_MAX : x64_recovery_clobbers(f,i);
  busy[f->nv] = UINT_MAX;
  for (unsigned i = 0; i < original; i++) {
    const X64Unit *u = &us->u[i];
    if (u->reg < 0) continue;
    unsigned bit = 1u << (u->reg + 16 * !!air_is_xmm_type(f->v[u->value].type));
    for (unsigned p = u->start; p < u->end; p++) busy[p] |= bit;
  }
  unsigned blk = 0;
  for (unsigned i = 0; i < original; i++) {
    X64Unit u = us->u[i];
    unsigned v = u.value;
    if (u.spill < 0 || u.remat || f->v[v].type == AIR_SVEC) continue;
    /* Only the original suffixes can spill. They remain in value order. */
    while (blk+1 < f->nb && v >= f->block[blk].end) blk++;
    unsigned end = u.end < f->block[blk].end ? u.end : f->block[blk].end;
    unsigned bank = air_is_xmm_type(f->v[v].type) ? 16 : 0;
    unsigned candidates = pool & (0xffffu << bank);
    unsigned j = x64_read_index(reads,v,u.start+1);
    unsigned stop = x64_read_index(reads,v,end);
    while (j+1 < stop) {
      unsigned start = reads->pos[j++], last = start, p = start;
      if (start == u.start) continue; /* keep a nonempty stack prefix */
      unsigned free_regs = candidates, best = 0;
      /* Limit the search distance per read, even in enormous blocks. */
      while (j < stop && reads->pos[j] - start < 64) {
        unsigned next = reads->pos[j];
        while (p <= next && free_regs) free_regs &= ~busy[p++];
        if (!free_regs) break;
        best = free_regs;
        last = next;
        j++;
      }
      if (last == start) continue;
      X64Unit prefix = u;
      prefix.end = start;
      prefix.save_at = 0;
      int pred = x64_units_add(us,prefix);
      if (pred < 0) goto done;
      X64Unit mid = u;
      unsigned bit = __builtin_ctz(best);
      mid.prev = pred;
      mid.start = start;
      mid.end = last+1;
      mid.reg = (int)(bit-bank);
      mid.spill = -1;
      mid.after_call = 0;
      if (mid.end == u.end) {
        us->u[i] = mid;
      } else {
        mid.save_at = 0;
        int idx = x64_units_add(us,mid);
        if (idx < 0) { us->n--; goto done; }
        u.prev = idx;
        u.start = mid.end;
        u.after_call = 0;
        us->u[i] = u;
      }
      for (p = start; p <= last; p++) busy[p] |= 1u << bit;
    }
  }
done:
  free(busy);
}

/* VGETs of a stack AirVar (including stack-assigned cross-block values)
 * have distinct SSA ids. Track copies left in ordinary allocation registers
 * after all home binding. A write through any name sharing the physical
 * slot invalidates the old copies. Never extend a copy over an edge. */
static void x64_recover_var_reads(const AirFunction *f, const AirAllocation *a,
                                  X64Layout *L, const unsigned char *region, unsigned pool) {
  for (unsigned k = 0; k < f->nb; k++) {
    if (region && !region[k]) continue;
    const AirBlock *b = &f->block[k];
    unsigned valid = 0, owner[32];
    for (unsigned i = b->start; i < b->end; i++) {
      if (valid && a->nmoves) {
        for (unsigned j = a->move_off[i]; j < a->move_off[i+1]; j++) {
          const AirSegMove *m = &a->seg_moves[j];
          if (m->load) valid &= ~(1u << (m->reg + 16 * !!air_is_xmm_type(f->v[m->value].type)));
        }
      }
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      valid &= ~x64_recovery_clobbers(f,i);
      int r = a->reg[i];
      unsigned bank = air_is_xmm_type(v->type) ? 16 : 0;
      if (v->op == AIR_VGET && !v->aux && a->var_reg[v->imm] < 0 &&
          v->type == f->vars[v->imm].type) {
        for (unsigned mask = valid; mask; mask &= mask-1) {
          unsigned src = __builtin_ctz(mask);
          if (owner[src] != v->imm) continue;
          if (!L->reload_from) {
            L->reload_from = calloc(f->nv,1);
            if (!L->reload_from) return;
          }
          L->reload_from[i] = (uint8_t)(1 + (src & 15));
          break;
        }
        if (r >= 0 && (pool & (1u << (bank+r)))) {
          /* An FP VGET may disappear into its consumer. Only cache a
           * guaranteed definition (VSET or an existing recovered copy). */
          if (bank && L->scalar_fp_mem && !(L->reload_from && L->reload_from[i])) {
            valid &= ~(1u << (bank+r));
            continue;
          }
          valid |= 1u << (bank+r);
          owner[bank+r] = (unsigned)v->imm;
        }
      } else if (v->op == AIR_VSET && a->var_reg[v->imm] < 0) {
        for (unsigned mask = valid; mask; mask &= mask-1) {
          unsigned src = __builtin_ctz(mask);
          if (a->var_slot[owner[src]] == a->var_slot[v->imm]) valid &= ~(1u << src);
        }
        int slot;
        air_home_at(a,v->a,i,&r,&slot);
        if (!v->aux && r >= 0 && f->v[v->a].type == f->vars[v->imm].type &&
            v->type == f->vars[v->imm].type && (pool & (1u << (bank+r)))) {
          valid |= 1u << (bank+r);
          owner[bank+r] = (unsigned)v->imm;
        }
      } else if (r >= 0) {
        valid &= ~(1u << (bank+r));
      }
    }
  }
}

/* Allocate every value of one function. Returns 0 to leave the function to
 * the per-block scan (no state is modified in that case).
 *
 * gpr_pool/xmm_pool are the caller-saved pools the per-block scan uses;
 * cs_pool are callee-saved GPRs left free by AirVar/frame promotion. */
static int x64_global_allocate_impl(const AirFunction *f, AirAllocation *a, X64Layout *L,
                               const int *gpr_pool, int ngpr,
                               const int *xmm_pool, int nxmm,
                               const int *cs_pool, int n_cs,
                               const unsigned char *region) {
  int ok = 0;
  unsigned *bw = (unsigned *)malloc((size_t)f->nb * sizeof *bw);
  unsigned *events=NULL, *calls=NULL, *divs=NULL, *shifts=NULL;
  int *piece_last = (int *)malloc((size_t)f->nv * sizeof *piece_last);
  int *slot_of = (int *)malloc((size_t)f->nv * sizeof *slot_of);
  X64UnitSet us = {0};
  X64Reads reads = {0};
  X64PendingMove *pend = NULL;
  const X64Holes *holes = L->holes;
  uint16_t cs_mask = holes ? (uint16_t)(holes->palette[0] & (holes->regional_splits ? a->saved_gprs : 0xffffu)) : 0;
  for (int j=0; j<n_cs; ++j) cs_mask |= (uint16_t)(1u<<cs_pool[j]);
  unsigned ncall = 0, ndiv = 0, nshift = 0, npend = 0, pend_cap = 0, nslots = 0;
  if (!bw || !piece_last || !slot_of) goto done;
  if (!x64_index_reads(f,a,L,region,&reads)) goto done;
  x64_global_block_weights_ps(f, bw, L->ps);
  /* Sparse barrier tables. A position belongs to at most one class, and
   * classic-only blocks cannot clobber a selected block's local SSA value. */
  for(unsigned pass=0;pass<2;pass++) {
    for(unsigned k=0;k<f->nb;k++) {
      if(region && !region[k])continue;
      for(unsigned i=f->block[k].start;i<f->block[k].end;i++) {
        AirOp op=f->v[i].op;
        if(op==AIR_CALL || op==AIR_BOUNDS_CHECK){if(pass)calls[ncall]=i;ncall++;}
        else if(op==AIR_UMULHI || op==AIR_SDIV || op==AIR_UDIV ||
                op==AIR_SMOD || op==AIR_UMOD){if(pass)divs[ndiv]=i;ndiv++;}
        else if((op==AIR_SHL || op==AIR_SHR || op==AIR_SAR) &&
                f->v[f->v[i].b].op!=AIR_IMM){if(pass)shifts[nshift]=i;nshift++;}
      }
    }
    if(!pass) {
      size_t n=(size_t)ncall+ndiv+nshift;
      events=malloc((n?n:1)*sizeof *events);if(!events)goto done;
      calls=events;divs=calls+ncall;shifts=divs+ndiv;ncall=ndiv=nshift=0;
    }
  }
  for(unsigned i=0;i<f->nv;i++)piece_last[i]=slot_of[i]=-1;

  us.end_head = (int *)malloc(((size_t)f->nv + 2) * sizeof *us.end_head);
  if (!us.end_head) goto done;
  for (unsigned i = 0; i <= f->nv + 1; i++) us.end_head[i] = -1;

  /* ---- Build allocation units ---- */
  /* AIR value IDs are local to a block. Use the backend-planned last
   * read: fused addressing/conditions may consume an operand later than
   * its apparent IR use. Only named AirVars carry values over CFG edges. */
  int remat_on = (f->x64_opt_flags & AIR_X64_OPT_REMAT) != 0 &&
                 !L->abi.explicit_profile && !f->x64_debug && !f->x64_cfi &&
                 !f->nasms;
  unsigned blk = 0, remats = 0;
  for (unsigned v=0; v<f->nv; ++v) {
    while(blk+1<f->nb && v>=f->block[blk].end)blk++;
    if ((region && !region[blk]) || a->reg[v] >= 0 || x64_global_skips_value(f,a,v)) continue;
    {
      unsigned s=v, e=a->last[v];
      if (e <= s || e > f->block[blk].end + 1u) goto done;
      unsigned block_end = f->block[blk].end;
      unsigned cur = s;
      int after = 0;
      for (;;) {
        unsigned c = x64_next_call(calls, ncall, cur == v ? v + 1 : cur);
        if (c == UINT_MAX || c >= e) break;
        if (c + 1 >= e) break;      /* dies at the call: no split needed */
        if (c + 1 >= block_end) break; /* reload would land on the exit */
        if (cur == v && remat_on && !L->classic_pop && a->spill[v] == -1 &&
            (f->v[v].op == AIR_DATA_ADDR || f->v[v].op == AIR_FRAME_ADDR) &&
            x64_global_arg_remat(f, a, L, blk, v)) {
          a->spill[v] = X64_REMAT;
          remats++;
          break;
        }
        X64Unit u = {.reg = -1, .spill = -1, .prev = piece_last[v]};
        u.value = v;
        u.start = cur;
        u.end = c + 1;
        u.freq = bw[blk];
        u.save_at = c;
        u.after_call = (uint8_t)after;
        int idx = x64_units_add(&us, u);
        if (idx < 0) goto done;
        piece_last[v] = idx;
        cur = c + 1;
        after = 1;
      }
      if (a->spill[v] == X64_REMAT) continue;
      X64Unit u = {.reg = -1, .spill = -1, .prev = piece_last[v]};
      u.value = v;
      u.start = cur;
      u.end = e;
      u.freq = bw[blk];
      u.after_call = (uint8_t)after;
      int idx = x64_units_add(&us, u);
      if (idx < 0) goto done;
      piece_last[v] = idx;
    }
  }


  /* Block weights die with unit construction; don't carry them into the
   * sweep or overlap sweep indices with the segment-materialization peak. */
  free(bw);bw=NULL;

  /* ---- Sweep: assign registers in start order ---- */
  us.end_next = (int *)malloc((size_t)(us.n ? us.n : 1) * sizeof *us.end_next);
  X64Unit **order = (X64Unit **)malloc((size_t)(us.n ? us.n : 1) * sizeof *order);
  if (!us.end_next || !order) { free(order); goto done; }
  for (unsigned i = 0; i < us.n; i++) {
    X64Unit *u = &us.u[i];
    unsigned v = u->value;
    if (remat_on && a->spill[v] == -1 && f->v[v].op != AIR_PIN_ADDR) {
      u->remat = (uint8_t)x64_remat_cost(f,v);
      if (!u->remat && f->v[v].op == AIR_LOAD && u->prev < 0 && !u->save_at &&
          x64_remat_load_plan(f, a, L, v, NULL, NULL))
        u->remat = 1;
    }
    unsigned n = x64_read_count(&reads,v,u->start,u->end);
    /* A spill writes the definition once. A rematerialized address only
     * pays for recomputation at the reads of this particular piece. */
    u->weight = (uint64_t)u->freq * (u->remat ? n * u->remat : n + (u->start == v));
    us.end_next[i] = us.end_head[us.u[i].end];
    us.end_head[us.u[i].end] = (int)i;
    order[i] = &us.u[i];
  }
  x64_sort_units(order, us.n);

  /* Retry at most once, only if an opening we declined was paid for
   * later. Orders, reads, constraints and the initial mask stay immutable.
   * Keep the first assignment on ties or scratch allocation failure. */
  uint16_t initial = a->saved_gprs, paid = 0, declined = 0;
  X64Unit *first_plan = NULL;
  uint64_t first_cost = 0;
  unsigned first_cuts = 0;
  int holders[2][16];
  unsigned busy_g[16] = {0}, busy_x[16] = {0};
  /* Incoming argument registers stay reserved until the entry prefix has
     consumed them (same rule as the per-block scan). */
  unsigned last_arg_pos = 0;
  {
    const AirBlock *b0 = &f->block[0];
    for (unsigned i = b0->start; i < b0->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_ARG && a->last[i] && L->arg_is_reg[v->imm] &&
          !air_x64_vec_arg_bytes(f->param_f64[v->imm]))
        last_arg_pos = i + 1;
    }
    for (unsigned i = 0; i < f->argc; i++) {
      if (!L->arg_is_reg[i]) continue;
      int r = L->arg_loc[i];
      if (r < 0 || r >= 16) continue;
      if (f->param_f64[i]) { if (last_arg_pos > busy_x[r]) busy_x[r] = last_arg_pos; }
      else if (last_arg_pos > busy_g[r]) busy_g[r] = last_arg_pos;
    }
  }

sweep:
  for (unsigned r = 0; r < 16; r++) holders[0][r] = holders[1][r] = -1;
  unsigned ep = 0, cuts = 0;
  for (unsigned oi = 0; oi < us.n; oi++) {
    X64Unit *u = order[oi];
    unsigned p = u->start;
    for (; ep <= p && ep <= f->nv; ep++) {
      for (int e = us.end_head[ep]; e >= 0; e = us.end_next[e]) {
        X64Unit *x = &us.u[e];
        int *h=holders[!!air_is_xmm_type(f->v[x->value].type)];
        if (x->reg >= 0 && h[x->reg] == e) h[x->reg] = -1;
      }
    }
    int is_fpr = air_is_xmm_type(f->v[u->value].type);
    int *holder = holders[!!is_fpr];
    unsigned first = u->start == u->value ? u->value + 1 : u->start;
    /* Marshal receivers/arguments without assigning a source a register
     * overwritten by an earlier argument. Post-call segments are free to
     * take volatile homes again. */
    unsigned c=x64_next_call(calls,ncall,first);
    int crosses=c<u->end;
    if(crosses && c+1==u->end && !is_fpr && f->v[c].op==AIR_CALL &&
       x64_parallel_call_ok(f,L,&f->calls[f->v[c].aux]))
      crosses=0; /* Parallel copies safely marshal integer last uses. */
    /* A vector saved immediately before the call need not occupy memory
     * for the whole pre-call segment. Do not retain call arguments here:
     * their ordered ABI setup may overwrite other still-needed operands. */
    if (crosses && f->v[u->value].type == AIR_SVEC &&
        u->save_at == c && f->v[c].op == AIR_CALL) {
      const AirCall *call=&f->calls[f->v[c].aux];
      unsigned j=0;
      while(j<call->nargs && f->call_args[call->arg_start+j].val!=u->value) j++;
      if(j==call->nargs) crosses=0;
    }
    int need_cs = crosses;
    /* Restrict every path to a register, including continuing a segment,
     * inheriting an operand and evicting the old holder. A split cannot
     * bridge a call in an XMM register. */
    unsigned available = x64_hole_free(holes, !!is_fpr, p, u->end);
    unsigned forbid = holes ? holes->palette[!!is_fpr] & ~available : 0;
    if (!is_fpr) {
      if (x64_has_in_range(divs, ndiv, u->start, u->end)) forbid |= AIR_X64_WORD_DIV_FIXED_MASK;
      if (x64_has_in_range(shifts, nshift, u->start, u->end)) forbid |= 1u << 1;
    }
    /* IPRA: compute the exact clobber mask of an upcoming/preceding private
     * call when available. Scalar values (non-SVEC) in registers omitted from
     * ipra_clob survive the call with zero spill/reload. */
    int ipra_ok_val = (f->v[u->value].type != AIR_SVEC);
    unsigned next_call_clob = 0;
    if (ipra_ok_val && u->save_at && f->v[u->save_at].op == AIR_CALL &&
        f->calls[(unsigned)f->v[u->save_at].aux].ipra_valid)
      next_call_clob = x64_call_clob_mask(f, u->save_at, is_fpr, is_fpr ? 0u : cs_mask);
    else if (u->save_at)
      next_call_clob = is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
    unsigned prev_call_clob = is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
    if (ipra_ok_val && u->prev >= 0 && u->after_call && us.u[u->prev].save_at)
      prev_call_clob = x64_call_clob_mask(f, us.u[u->prev].save_at, is_fpr, is_fpr ? 0u : cs_mask);

    int pick = -1;
    /* Continue in the previous home when it is still free: no move. */
    if (u->prev >= 0) {
      int r = us.u[u->prev].reg;
      unsigned preserved = u->after_call ? (~prev_call_clob & 0xffffu)
                                         : (is_fpr ? 0u : cs_mask);
      if (need_cs) preserved &= is_fpr ? 0u : cs_mask;
      const unsigned *busy = is_fpr ? busy_x : busy_g;
      if (r >= 0 && holder[r] < 0 && busy[r] <= p &&
          !(forbid & (1u << (unsigned)r)) &&
          (!(u->after_call || need_cs) || (preserved & (1u << (unsigned)r))))
        pick = r;
    }
    const AirValue *def=&f->v[u->value];
    if(pick<0 && !need_cs && p==u->value && def->op==AIR_ARG &&
       L->arg_is_reg[def->imm] && !f->param_stack && !air_x64_vec_arg_bytes(f->param_f64[def->imm])) {
      int r=L->arg_loc[def->imm];
      const int *pool=is_fpr?xmm_pool:gpr_pool; int count=is_fpr?nxmm:ngpr;
      /* Reading one's own still-reserved input does not overwrite another
       * argument. Keep the reservation for subsequent entry captures. */
      for(int j=0;j<count;j++) if(pool[j]==r && holder[r]<0 && !(forbid&(1u<<r))) {
        pick=r;break;
      }
    }
    /* The emitter reads these operands before writing its result. COPY and
     * arithmetic can inherit an exactly typed, dying input; for SUB and FP
     * only choose the left operand, retaining source order and exceptions. */
    unsigned candidates[2], ncopy=0;
    if(p==u->value) switch(def->op) {
    case AIR_ADD:case AIR_AND:case AIR_OR:case AIR_XOR:case AIR_MUL:
      candidates[1]=def->b; ncopy=2; candidates[0]=def->a;break;
    case AIR_SELECT:
      /* Inheriting fv (c) or tv (b) turns mov+cmovcc into a single cmovcc. */
      candidates[0]=def->c; candidates[1]=def->b; ncopy=2; break;
    /* These read their left GPR/XMM before writing the result. A cast still
     * emits its conversion; it need not copy merely for changing IR type.
     * Variable shifts continue to exclude RCX via the fixed-register mask. */
    case AIR_SHL:case AIR_SHR:case AIR_SAR:case AIR_ZERO:case AIR_LOAD:
    case AIR_NEG:case AIR_BNOT:case AIR_SEXT:case AIR_ZEXT:
    case AIR_X64_ROR_IMM:case AIR_X64_BMI:case AIR_X64_CRC32:
    case AIR_X64_TZCNT:case AIR_X64_CTZ:case AIR_X64_BSR32:case AIR_X64_BSR64:
    case AIR_V128_LANE_RR:
    case AIR_COPY:case AIR_SUB:case AIR_FADD:case AIR_FSUB:case AIR_FMUL:case AIR_FDIV:
    case AIR_FNEG:case AIR_FABS:case AIR_FSQRT:case AIR_FCONVERT:
      candidates[0]=def->a;ncopy=1;break;
    case AIR_V256_FMADD_RR:
      candidates[0]=def->aux ? def->a : def->c; ncopy=1; break;
    default:break;
    }
    for(unsigned j=0;j<ncopy && pick<0;j++) {
      unsigned src=candidates[j];
      if(a->last[src]!=p+1 || ((is_fpr || air_is_xmm_type(f->v[src].type)) &&
                                 def->type!=f->v[src].type)) continue;
      for(int r=0;r<16;r++) if(holder[r]>=0 &&
          us.u[holder[r]].value==src && !(forbid&(1u<<r)) &&
          (is_fpr?busy_x[r]:busy_g[r])<=p &&
          (!need_cs || (!is_fpr && (cs_mask&(1u<<r))))) {pick=r; break;}
    }
    if (pick < 0 && is_fpr) {
      /* Prefer an XMM register not clobbered by the upcoming IPRA call. */
      if (!need_cs && u->save_at && ipra_ok_val && next_call_clob != 0xffffu) {
        for (int j = 0; j < nxmm && pick < 0; j++) {
          int r = xmm_pool[j];
          if (holder[r] < 0 && busy_x[r] <= p && !(next_call_clob & (1u << (unsigned)r)))
            pick = r;
        }
      }
      for (int j = 0; !need_cs && j < nxmm && pick < 0; j++) {
        int r = xmm_pool[j];
        if (holder[r] < 0 && busy_x[r] <= p) pick = r;
      }
    } else if (pick < 0) {
      if (need_cs) {
        for (int j = 0; j < n_cs && pick < 0; j++) {
          int r = cs_pool[j];
          if (holder[r] < 0 && busy_g[r] <= p && !(forbid & (1u << (unsigned)r))) pick = r;
        }
      } else {
        /* At a final parallel call, prefer the actual argument register.
         * Before an IPRA call, prefer a volatile GPR that survives the call. */
        int hint = c < u->end ? x64_outgoing_arg_reg(f, a, L, u->value) : -1;
        if (u->save_at && ipra_ok_val && hint < 0 && next_call_clob != (~cs_mask & 0xffffu)) {
          for (int j = 0; j < ngpr && pick < 0; j++) {
            int r = gpr_pool[j];
            if (holder[r] < 0 && busy_g[r] <= p && !(forbid & (1u << (unsigned)r)) &&
                !(next_call_clob & (1u << (unsigned)r)))
              pick = r;
          }
        }
        if (pick < 0) for (int j = 0; j < ngpr; j++) {
          int r = gpr_pool[j];
          if (holder[r] >= 0 || busy_g[r] > p || (forbid & (1u << r))) continue;
          if (pick < 0 || r == hint) pick = r;
          if (hint < 0 || r == hint) break;
        }
        /* A callee-saved register already saved for another value costs
           nothing extra; a fresh one costs one push/pop pair, so only open
           one for hot/loop intervals or very long straight-line spans. */
        for (int j = 0; j < n_cs && pick < 0; j++) {
          int r = cs_pool[j];
          if (holder[r] >= 0 || busy_g[r] > p || (forbid & (1u << (unsigned)r))) continue;
          if (((a->saved_gprs | paid) & (1u << r)) || u->freq > 1 || u->end - u->start >= 16)
            pick = r;
          else declined |= (uint16_t)(1u << r);
        }
      }
    }
    if (pick < 0 && available && !(is_fpr && need_cs)) {
      const unsigned *busy = is_fpr ? busy_x : busy_g;
      unsigned hole_avail = (holes && holes->regional_splits && !is_fpr && need_cs) ? (available & cs_mask) : available;
      for (; hole_avail; hole_avail &= hole_avail - 1) {
        unsigned r = __builtin_ctz(hole_avail);
        if (holder[r] < 0 && busy[r] <= p && !(forbid & (1u << r))) {
          pick = r;
          break;
        }
      }
    }
    /* Prefer rematerializable occupants or distant reads. Preserve
     * the register prefix when it has already served a use. */
    if (pick < 0) {
      int victim = -1, victim_remat = 0;
      unsigned farthest = 0;
      unsigned limit = p + 128 < u->end ? p + 128 : u->end;
      if (limit > f->nv) limit = f->nv;
      for (int r = 0; r < 16; r++) {
        if (holder[r] < 0 || (is_fpr ? busy_x[r] : busy_g[r]) > p ||
            (forbid & (1u << r)) ||
            (need_cs && (is_fpr || !(cs_mask & (1u << r))))) continue;
        X64Unit *old = &us.u[holder[r]];
        if (old->start == p) continue;
        int old_remat = old->remat != 0;
        if (!old_remat) {
          double old_prio = (double)old->weight / ((old->end-old->start)*0.5 + 25.0);
          double u_prio = (double)u->weight / ((u->end-u->start)*0.5 + 25.0);
          if (old_prio >= u_prio) {
            if (old->end <= u->end) continue;
            /* A later end alone must not displace a dense stream of
             * reads (e.g. the shared base of an unrolled byte loop).
             * Compare the reads lost during the incoming lifetime. */
            unsigned lost = x64_read_count(&reads,old->value,p,u->end);
            if ((uint64_t)old->freq * lost > u->weight) continue;
          }
        }
        unsigned next = x64_next_read(&reads, old->value, p, limit);
        if (old->end <= u->end && !old_remat && next <= p + 1u) continue;
        if (victim < 0 || old_remat > victim_remat ||
            (old_remat == victim_remat &&
             (next > farthest ||
              (next == farthest && old->end > us.u[holder[victim]].end)))) {
          victim = r;
          victim_remat = old_remat;
          farthest = next;
        }
      }
      if (victim >= 0) {
        X64Unit *old = &us.u[holder[victim]];
        unsigned from = old->start == old->value ? old->start + 1 : old->start;
        if (x64_next_read(&reads, old->value, from, p) < p) {
          cuts++;
          old->cut = p;
          old->prefix_reg = (int8_t)victim;
        }
        old->reg = -1;
        pick = victim;
      }
    }
    if (pick >= 0) {
      u->reg = pick;
      holder[pick] = (int)(u - us.u);
      if (!is_fpr && (cs_mask & (1u<<pick))) a->saved_gprs |= (uint16_t)(1u << (unsigned)pick);
    }
  }
  if (first_plan) {
    if (x64_sweep_cost(f,&us,&reads,a->saved_gprs,cs_mask) >= first_cost) {
      memcpy(us.u, first_plan, us.n * sizeof *us.u);
      a->saved_gprs = paid;
      cuts = first_cuts;
    }
    free(first_plan);
  } else if (declined & a->saved_gprs) {
    first_plan = malloc(us.n * sizeof *first_plan);
    if (first_plan) {
      paid = a->saved_gprs;
      first_cost = x64_sweep_cost(f,&us,&reads,paid,cs_mask);
      first_cuts = cuts;
      memcpy(first_plan, us.u, us.n * sizeof *us.u);
      for (unsigned i = 0; i < us.n; i++) {
        us.u[i].reg = -1;
        us.u[i].cut = 0;
      }
      a->saved_gprs = initial;
      goto sweep;
    }
  }
  /* Commit spill words only for the winning assignment. */
  for (unsigned i = 0; i < us.n; i++) {
    X64Unit *u = &us.u[i];
    if (u->reg >= 0) continue;
    if (slot_of[u->value] < 0) slot_of[u->value] = x64_temp_slot(&nslots,&f->v[u->value]);
    u->spill = slot_of[u->value];
  }
  free(order);free(events);events=NULL;
  free(us.end_head);us.end_head=NULL;
  free(us.end_next);us.end_next=NULL;

  /* Append prefixes only after dropping the sorted pointers. Reallocation
   * can now move the unit array. Keep the suffix at the original index so
   * subsequent call pieces still link to it. At the budget limit the
   * ordinary whole-piece spill is already a valid assignment. */
  unsigned original = us.n;
  for (unsigned i = 0; cuts && i < original; i++) {
    if (!us.u[i].cut) continue;
    cuts--;
    X64Unit prefix = us.u[i];
    prefix.end = prefix.cut;
    prefix.cut = prefix.save_at = 0;
    prefix.reg = prefix.prefix_reg;
    prefix.spill = -1;
    int idx = x64_units_add(&us, prefix);
    if (idx < 0) break;
    us.u[i].start = prefix.end;
    us.u[i].prev = idx;
    us.u[i].after_call = 0;
  }

  if (nslots && !L->abi.explicit_profile && !L->classic_pop && !f->nasms) {
    unsigned pool = x64_recovery_pool(holes,gpr_pool,ngpr,xmm_pool,nxmm);
    for (int j = 0; j < n_cs; j++) pool |= a->saved_gprs & (1u << cs_pool[j]);
    x64_recover_spills(f,&us,&reads,pool,last_arg_pos);
  }
  free(reads.off); reads.off = NULL;
  free(reads.pos); reads.pos = NULL;

  /* ---- Segments and moves ---- */
  a->seg_off = (unsigned *)malloc(((size_t)f->nv + 1) * sizeof *a->seg_off);
  if (!a->seg_off) goto done;
  a->seg_off[0] = 0;
  /* Only one value's split chain is reversed at a time. */
  unsigned maxpieces=1;
  for(unsigned v=0;v<f->nv;v++){
    unsigned n=0;for(int q=piece_last[v];q>=0;q=us.u[q].prev)n++;
    if(n>maxpieces)maxpieces=n;
  }
  unsigned *pieces = malloc((size_t)maxpieces * sizeof *pieces);
  if (!pieces) goto done;
  unsigned remat_budget = 1u << 20;
  for (unsigned v = 0; v < f->nv; v++) {
    unsigned np = 0;
    for (int q = piece_last[v]; q >= 0; q = us.u[q].prev) pieces[np++] = (unsigned)q;
    /* reverse into start order */
    for (unsigned i = 0; i < np / 2; i++) {
      unsigned t = pieces[i]; pieces[i] = pieces[np - 1 - i]; pieces[np - 1 - i] = t;
    }
    /* Guarded immutable-address rematerialization parity for the global
     * allocator: if a one-instruction flag-preserving address (FRAME_ADDR,
     * DATA_ADDR, SHORT_ADDR, LADDR, ABS_ADDR32) would spill or bridge across
     * a call/hole, recompute it instead of allocating a stack slot & saving. */
    int need_spill = 0;
    for (unsigned j = 0; j < np; j++)
      if (us.u[pieces[j]].spill >= 0) { need_spill = 1; break; }
    if (!need_spill && np >= 2) {
      for (unsigned j = 1; j < np; j++) {
        X64Unit *pa = &us.u[pieces[j - 1]], *pb = &us.u[pieces[j]];
        int hole = pb->start > pa->end;
        int callsplit = pa->save_at && pb->start == pa->end;
        int is_xf = air_is_xmm_type(f->v[v].type);
        int survives = pa->reg >= 0 && (f->v[v].type != AIR_SVEC) &&
                       (callsplit
                          ? !(x64_call_clob_mask(f, pa->save_at, is_xf, is_xf ? 0u : cs_mask) & (1u << (unsigned)pa->reg))
                          : (!is_xf && (cs_mask & (1u << (unsigned)pa->reg))));
        if (pb->reg != pa->reg || hole || (callsplit && !survives)) {
          need_spill = 1;
          break;
        }
      }
    }
    int can_remat = 0;
    if (remat_on && need_spill && a->spill[v] == -1 &&
        f->v[v].op != AIR_PIN_ADDR &&
        (x64_remat_cost(f, v) ||
         (f->v[v].op == AIR_LOAD && x64_remat_load_plan(f, a, L, v, NULL, NULL))) &&
        remat_budget >= f->nv + f->nb) {
      remat_budget -= f->nv + f->nb;
      if (!x64_remat_blocked(f, v)) can_remat = 1;
    }
    if (can_remat) {
      for (unsigned j = 0; j < np; j++)
        if (us.u[pieces[j]].reg < 0 && us.u[pieces[j]].spill >= 0)
          us.u[pieces[j]].spill = X64_REMAT;
      remats++;
    }
    /* A value can have several homes over its lifetime. A save before a
       reload is enough to bridge any change; the spill slot is the only
       state that survives a call or a hole in between. */
    int backed=np && us.u[pieces[0]].spill>=0;
    for (unsigned j = 1; j < np; j++) {
      X64Unit *pa = &us.u[pieces[j - 1]], *pb = &us.u[pieces[j]];
      int hole = pb->start > pa->end;
      int callsplit = pa->save_at && pb->start == pa->end;
      int is_xf = air_is_xmm_type(f->v[v].type);
      int survives = pa->reg >= 0 && (f->v[v].type != AIR_SVEC) &&
                     (callsplit
                        ? !(x64_call_clob_mask(f, pa->save_at, is_xf, is_xf ? 0u : cs_mask) & (1u << (unsigned)pa->reg))
                        : (!is_xf && (cs_mask & (1u << (unsigned)pa->reg))));
      int store = !can_remat && !backed && pa->reg >= 0 &&
                  (pb->reg != pa->reg || hole || (callsplit && !survives));
      int load = pb->reg >= 0 &&
                 (pb->reg != pa->reg || hole || (callsplit && !survives));
      if (!store && !load) continue;
      if(store) backed=1; /* immutable SSA: one save feeds later reloads */
      int slot = can_remat ? X64_REMAT : slot_of[v];
      if (!can_remat && slot < 0) slot = slot_of[v] = x64_temp_slot(&nslots,&f->v[v]);
      unsigned spos = callsplit ? pa->save_at : pa->end;
      if (store || load) {
        if (npend + 2 > pend_cap) {
          unsigned nc = pend_cap ? pend_cap * 2 : 256;
          X64PendingMove *q = (X64PendingMove *)realloc(pend, (size_t)nc * sizeof *q);
          if (!q) { free(pieces); goto done; }
          pend = q;
          pend_cap = nc;
        }
        if (store) pend[npend++] = (X64PendingMove){spos, pa->reg, slot, v, 0};
        if (load) pend[npend++] = (X64PendingMove){pb->start, pb->reg, slot, v, 1};
      }
    }
    unsigned first_seg = a->seg_count;
    for (unsigned j = 0; j < np; j++) {
      X64Unit *u = &us.u[pieces[j]];
      AirSegment sg = {u->start, u->end, u->reg, u->spill};
      if (j == 0 && sg.start > v) sg.start = v; /* definition lookup */
      if (a->seg_count > first_seg) {
        AirSegment *prev = &a->segments[a->seg_count - 1];
        if (prev->reg == sg.reg && prev->spill == sg.spill && prev->end == sg.start) {
          prev->end = sg.end;
          continue;
        }
      }
      if (a->seg_count == a->seg_cap) {
        unsigned nc = a->seg_cap ? a->seg_cap * 2 : 256;
        AirSegment *q = (AirSegment *)realloc(a->segments, (size_t)nc * sizeof *q);
        if (!q) { free(pieces); goto done; }
        a->segments = q;
        a->seg_cap = nc;
      }
      a->segments[a->seg_count++] = sg;
    }
    a->seg_off[v + 1] = a->seg_count;
    if (a->seg_count > first_seg) {
      a->reg[v] = a->segments[first_seg].reg;
      a->spill[v] = a->segments[first_seg].spill;
    }
  }
  free(pieces);free(piece_last);piece_last=NULL;
  free(us.u);us.u=NULL;

  /* Counting sort of moves by (position, save-before-load). Keep both
   * pointers null when there are no moves: the emitter tests nmoves first. */
  if(npend) {
  a->move_off = (unsigned *)calloc((size_t)f->nv + 1, sizeof *a->move_off);
  if (!a->move_off) goto done;
  for (unsigned j = 0; j < npend; j++) a->move_off[pend[j].pos + 1]++;
  for (unsigned i = 0; i < f->nv; i++) a->move_off[i + 1] += a->move_off[i];
  a->seg_moves = (AirSegMove *)malloc((size_t)(npend ? npend : 1) * sizeof *a->seg_moves);
  if (!a->seg_moves) goto done;
  {
    unsigned *fill = (unsigned *)malloc(((size_t)f->nv + 1) * sizeof *fill);
    if (!fill) goto done;
    memcpy(fill, a->move_off, ((size_t)f->nv + 1) * sizeof *fill);
    /* stores first: walk saves, then loads */
    for (int pass = 0; pass < 2; pass++)
      for (unsigned j = 0; j < npend; j++) {
        if ((int)pend[j].load != pass) continue;
        unsigned at = fill[pend[j].pos]++;
        a->seg_moves[at] = (AirSegMove){pend[j].value, pend[j].reg, pend[j].slot,
                                       (uint8_t)pend[j].load};
      }
    free(fill);
  }
  }
  free(pend);pend=NULL;
  a->nmoves = npend;
  a->move_cap = npend;
  a->slots = nslots;
  x64_color_spill_words(f,a,slot_of);
  L->remat_values += remats;
  ok = 1;

done:
  free(bw);
  free(reads.off);
  free(reads.pos);
  free(events);
  free(piece_last);
  free(slot_of);
  free(pend);
  x64_units_dispose(&us);

  return ok;
}

static int x64_global_block_supported_mode(const AirFunction *f,unsigned k,int closed_exit) {
  const AirBlock *b=&f->block[k];
  if(b->exit==AIR_JMPI&&!closed_exit)return 0;
  for(unsigned i=b->start;i<b->end;i++) {
    switch(f->v[i].op) {
    case AIR_RAW_ASM:
      /* An indirect edge may begin exactly at a leading zero-byte label:
       * it does not skip a local definition. Keep all interior markers on
       * classic allocation, regardless of what the source language promises. */
      if(i!=b->start || !air_x64_elf_label(&f->asms[f->v[i].aux]))return 0;
      break;
    case AIR_CALL: {
      const AirCall *c=&f->calls[f->v[i].aux];
      if(c->sysv_ret_abi || c->ret_f64!=!!air_is_float_type(f->v[i].type)) return 0;
      break;
    }
    /* Width conversion and unary integer emitters have one source and
     * no implicit clobber. RIP-relative LEA defines just its chosen GPR. */
    /* The small-copy emitter reads both addresses once with distinct
     * reserved scratch registers and uses only tmp0/xmm_tmp0 for data.
     * Its internal forward/backward paths rejoin without any SSA result. */
    case AIR_V128_LOAD: case AIR_V128_STORE: case AIR_V128_LANE_RR:
    case AIR_V128_SPLAT_RR: case AIR_V256_FMADD_RR:
    case AIR_VEC_CMP_MASK: case AIR_SVEC_REDUCE:
    case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_PREFETCH: case AIR_X64_PAUSE:
    case AIR_SEXT: case AIR_ZEXT: case AIR_NEG: case AIR_BNOT: case AIR_DATA_ADDR:
    case AIR_NOP: case AIR_ARG: case AIR_IMM: case AIR_COPY:
    case AIR_VGET: case AIR_VSET: case AIR_FRAME_ADDR: case AIR_LOAD: case AIR_STORE:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_ZERO: case AIR_ICMP: case AIR_SELECT:
    case AIR_X64_ROR_IMM: case AIR_X64_CTZ: case AIR_X64_TZCNT:
    case AIR_X64_BSR32: case AIR_X64_BSR64: case AIR_X64_BMI: case AIR_X64_CRC32:
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: case AIR_FMA:
    case AIR_FCMP: case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
    case AIR_BITCAST_I2F: case AIR_BITCAST_F2I:
    /* Scalar unary FP operations define their chosen XMM and use only
     * the reserved temporaries. They impose no fixed-register clobber. */
    case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCONVERT:
    case AIR_UDIV: case AIR_SDIV: case AIR_UMOD: case AIR_SMOD: break;
    default: return 0;
    }
  }
  return 1;
}

static int x64_global_block_supported(const AirFunction *f,unsigned k) {
  return x64_global_block_supported_mode(f,k,0);
}

/* Stage in a private allocation so that a declined bounded attempt cannot
 * leave first homes, move indices or a partially populated saved mask behind. */
static int x64_global_allocate(const AirFunction *f, AirAllocation *a, X64Layout *L,
                               const int *gp,int ng,const int *xp,int nx,
                               const int *cs,int nc,
                               int fixed_homes, unsigned *leaf_reserved, unsigned incoming,
                               int has_vec, unsigned char **regions) {
  if (AIR_X64_WIN64 || !f->nv || f->nv>131072 || !f->nb || f->nb>AIR_MAX_BLOCKS ||
      f->sysv_ret_abi || L->opaque_asm || f->npins || f->x64_gnu_setjmp || f->has_setjmp || f->is_vararg) return 0;
  /* An ELF label fragment has no bytes or clobbers, but a computed
   * jump can land on it. Allocate interior-label blocks and indirect exits
   * with the original scan, even if the remaining instructions qualify.
   * Any real assembly anywhere still rejects this path. */
  unsigned char *region=NULL;
  int all_supported=0;
  unsigned max_all_nb = (f->heavy_opt && f->is_aot) ? 1024u : 256u;
  if(f->nb<=max_all_nb && f->nv<=32768 && !f->nasms) {
    all_supported=1;
    for(unsigned k=0;k<f->nb;k++) if(!x64_global_block_supported(f,k)){all_supported=0;break;}
  }
  if(!all_supported) {
    /* Large dispatchers: don't run a whole-CFG allocator. Global scalar
     * units are already block-local. Limit the selected integer/copy
     * regions, preserve stable slot homes on every entry/exit, and let the
     * classic scan allocate all other blocks. Unit creation has its own cap. */
    region=calloc(f->nb,1);if(!region)return 0;
    unsigned nr=0,nv=0;
    /* JMPI consumes its destination at b->end (x64_index_reads).
       Region-local ranges end at that boundary, and inter-block values
       use unchanged AirVar homes. No edge moves or materialized hub. */
    int closed=f->nasms&&air_flow_sparse_dispatch(f)&&air_valid(f)&&
               air_closed_elf_labels_after_valid(f,NULL);
    for(unsigned k=0;k<f->nb && nv<65536;k++) {
      const AirBlock *b=&f->block[k];unsigned n=b->end-b->start;
      if(n<4 || n>256 || nv+n>65536 || !x64_global_block_supported_mode(f,k,closed))continue;
      int opportunity=0;
      for(unsigned i=b->start;i<b->end && !opportunity;i++){
        const AirValue *v=&f->v[i];
        switch(v->op) {
        case AIR_VSET: opportunity=i>b->start && v->a==i-1;break;
        case AIR_V128_LANE_RR: case AIR_V256_FMADD_RR: opportunity=1;break;
        case AIR_COPY: case AIR_ADD:case AIR_SUB:case AIR_MUL:
        case AIR_AND:case AIR_OR:case AIR_XOR:
          opportunity=a->last[i] && a->last[v->a]==i+1;break;
        default:break;
        }
      }
      if(opportunity){region[k]=1;nr++;nv+=n;}
    }
    if(!nr){free(region);return 0;}
  }
  AirAllocation t=*a;
  t.segments=NULL; t.seg_off=NULL; t.seg_moves=NULL; t.move_off=NULL;
  t.seg_count=t.seg_cap=t.nmoves=t.move_cap=0;
  size_t bytes=(size_t)f->nv*sizeof *t.reg;
  t.reg=malloc(bytes); t.spill=malloc(bytes);
  int ok=0;
  if(t.reg && t.spill) {
    /* reg was optimizer scratch, not initialized first homes. Constants
     * and dead definitions must remain -1 for rematerialization. */
    for(unsigned i=0;i<f->nv;i++) t.reg[i]=-1;
    memcpy(t.spill,a->spill,bytes);
    /* Slot sharing must precede the snapshot proof. Stage the changed
     * variable maps as well, so a failed scan leaves classic homes intact. */
    int homes[256], slots[256];
    uint64_t active[64];
    int has_vec_var = 0;
    for (unsigned vi = 0; has_vec && vi < f->nvars; vi++)
      if (f->vars[vi].type == AIR_SVEC) { has_vec_var = 1; break; }
    int use_classic_holes = !has_vec_var && !region && !fixed_homes && f->nvars && f->nvars <= 64 && f->nb <= 64 && a->var_slots;
    int use_wide_holes = !has_vec_var && !use_classic_holes && !fixed_homes && f->nvars && f->nvars <= 256 && f->nb <= 1024 && a->var_slots;
    int wide_changed = 0;
    X64WideSlotFacts wide_facts = {0};
    if (use_wide_holes && L->ps && L->ps->f == f)
      wide_facts.loops = air_ps_loops(L->ps);
    size_t var_bytes = (size_t)f->nvars * sizeof *homes;
    if (use_classic_holes) {
      t.var_reg = memcpy(homes, a->var_reg, var_bytes);
      t.var_slot = memcpy(slots, a->var_slot, var_bytes);
      if (x64_share_var_holes(f, &t, active) < 0) {
        t.var_reg = a->var_reg;
        t.var_slot = a->var_slot;
      }
    } else if (use_wide_holes) {
      t.var_reg = memcpy(homes, a->var_reg, var_bytes);
      t.var_slot = memcpy(slots, a->var_slot, var_bytes);
      wide_changed = x64_share_var_holes_wide(f, &t, &wide_facts) > 0;
    }
    x64_bind_slot_reads(f, &t, L, *leaf_reserved, region);
    ok=x64_global_allocate_impl(f,&t,L,gp,ng,xp,nx,cs,nc,region);
    if(ok) {
      if (L->holes)
        for (unsigned i = 0; i < f->nv; i++)
          for (unsigned j = t.seg_off[i]; j < t.seg_off[i+1]; j++) {
            int r = t.segments[j].reg;
            if (r >= 0 && (L->holes->palette[!!air_is_xmm_type(f->v[i].type)] & (1u << r)))
              L->holes->segmented++;
          }
      if (t.var_reg == homes) {
        if (!L->abi.explicit_profile && !L->classic_pop) {
          unsigned available = 0;
          for (int j = 0; j < ng; j++) available |= 1u << gp[j];
          int regional_on = (f->x64_opt_flags & AIR_OPT_FEATURES)
              ? air_function_feature_enabled(f, AIR_OPT_FEATURE_REGIONAL_SPLIT)
              : (getenv("AIR_REGIONAL_SPLIT") && !strcmp(getenv("AIR_REGIONAL_SPLIT"), "1"));
          int allow_inv = regional_on || (((f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) || f->heavy_opt) && f->is_aot);
          /* Scratch-register availability: lend L->tmp2 (r10) to loop homes
           * across blocks proven never to touch tmp2. */
          if (allow_inv && !AIR_X64_WIN64 && !f->nasms && !f->npins && !f->has_setjmp &&
              !f->x64_gnu_setjmp && !f->is_vararg && L->tmp2 < 16 &&
              L->tmp2 != L->tmp0 && L->tmp2 != L->tmp1 &&
              !(L->holes && L->holes->edge_plans))
            available |= 1u << L->tmp2;
          unsigned fixed_clob = AIR_X64_WORD_DIV_FIXED_MASK | (1u << 1);
          if (allow_inv) {
            fixed_clob = 0;
            for (unsigned vi = 0; vi < f->nv; vi++) {
              AirOp op = f->v[vi].op;
              if (op == AIR_SDIV || op == AIR_UDIV || op == AIR_SMOD ||
                  op == AIR_UMOD || op == AIR_UMULHI)
                fixed_clob |= AIR_X64_WORD_DIV_FIXED_MASK;
              else if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
                       f->v[vi].b < f->nv && f->v[f->v[vi].b].op != AIR_IMM)
                fixed_clob |= 1u << 1;
            }
          }
          available &= ~(incoming | fixed_clob | t.saved_gprs | *leaf_reserved);
          unsigned extra = use_classic_holes
              ? x64_loop_homes_ex(f, &t, L, active, available, allow_inv)
              : x64_loop_homes_wide(f, &t, L, region, available, allow_inv, &wide_facts);
          if (extra) {
            if (extra & (1u << L->tmp2)) L->tmp2_used = 1;
            x64_bind_slot_reads(f, &t, L, extra, use_classic_holes ? NULL : region);
            *leaf_reserved |= extra;
            wide_changed = 1;
          }
        }
        if (use_classic_holes || wide_changed) {
          memcpy(a->var_reg, homes, var_bytes);
          memcpy(a->var_slot, slots, var_bytes);
          a->var_slots = t.var_slots;
        }
      }
      memcpy(a->reg,t.reg,bytes); memcpy(a->spill,t.spill,bytes);
      a->saved_gprs=t.saved_gprs; a->slots=t.slots;
      a->segments=t.segments; a->seg_off=t.seg_off; a->seg_moves=t.seg_moves; a->move_off=t.move_off;
      a->seg_count=t.seg_count; a->seg_cap=t.seg_cap; a->nmoves=t.nmoves; a->move_cap=t.move_cap;
    } else air_allocation_segments_dispose(&t);
    x64_wide_slot_facts_dispose(&wide_facts);
  }
  if(ok)*regions=region;else free(region);
  free(t.reg); free(t.spill);
  return ok;
}
