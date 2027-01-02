/* Lazy cached per-function analysis manager (AirPassState).
 *
 * Eliminates repeated AirFlow, AirLoopInfo, AirAaFacts, X64RegionFreq,
 * AirAnalysis, and AirKnownBits rebuilds across optimization and codegen
 * passes while preserving surgical invalidation contracts:
 *   - AIR_MUT_NONE   : invalidates nothing.
 *   - AIR_MUT_VALUES : invalidates ANALYSIS | KNOWN; preserves FLOW | LOOPS | FREQ and position-independent AA.
 *   - AIR_MUT_SLOTS  : invalidates ANALYSIS | KNOWN; preserves FLOW | LOOPS | FREQ and position-independent AA.
 *   - AIR_MUT_CFG    : invalidates FLOW | LOOPS | FREQ | ANALYSIS | KNOWN;
 *                      preserves position-independent AA provenance.
 *   - AIR_MUT_MEM    : invalidates AA | ANALYSIS | KNOWN; preserves FLOW | LOOPS | FREQ.
 *
 * Header-only with static inline helpers so all targets and header-hygiene
 * checks (-Wall -Wextra -Werror=unused-function) compile cleanly. */
#pragma once

#include "flow_projection.h"
#include "block_loop_info.h"
#include "block_aa.h"
#include "x64_region_freq.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Cache validity & pass mutation bitmasks
 * ------------------------------------------------------------------------- */

enum {
  AIR_CACHE_ANALYSIS = 1u << 0,
  AIR_CACHE_FLOW     = 1u << 1,
  AIR_CACHE_LOOPS    = 1u << 2,
  AIR_CACHE_AA       = 1u << 3,
  AIR_CACHE_KNOWN    = 1u << 4,
  AIR_CACHE_FREQ     = 1u << 5,
  AIR_CACHE_ALL      = AIR_CACHE_ANALYSIS | AIR_CACHE_FLOW | AIR_CACHE_LOOPS |
                       AIR_CACHE_AA | AIR_CACHE_KNOWN | AIR_CACHE_FREQ
};

enum {
  AIR_CACHE_IDX_ANALYSIS = 0,
  AIR_CACHE_IDX_FLOW     = 1,
  AIR_CACHE_IDX_LOOPS    = 2,
  AIR_CACHE_IDX_AA       = 3,
  AIR_CACHE_IDX_KNOWN    = 4,
  AIR_CACHE_IDX_FREQ     = 5,
  AIR_CACHE_IDX_COUNT    = 6
};

enum {
  AIR_MUT_NONE   = 0u,
  AIR_MUT_VALUES = 1u << 0, /* Value ops/operands/order/count changed; CFG edges intact */
  AIR_MUT_SLOTS  = 1u << 1, /* AirVar slot defs/uses/compaction changed; CFG edges intact */
  AIR_MUT_CFG    = 1u << 2, /* Blocks, edges, or terminators changed */
  AIR_MUT_MEM    = 1u << 3, /* Memory ops, pointer escapes, or call effects changed */
  AIR_MUT_ALL    = AIR_MUT_VALUES | AIR_MUT_SLOTS | AIR_MUT_CFG | AIR_MUT_MEM
};

/* ---------------------------------------------------------------------------
 * Lightweight O(V + B) per-function IR summary (AirAnalysis)
 * ------------------------------------------------------------------------- */

typedef struct {
  unsigned nv, nb, nvars;
  uint32_t *val_block;   /* nv: block index owning value i */
  uint16_t *uses;        /* nv: saturating intra-block use counts */
  uint16_t *block_flags; /* nb: AIR_BLK_HAS_* summary bitmask */
  uint32_t *var_defs;    /* nvars: AIR_VSET count per slot */
  uint32_t *var_uses;    /* nvars: AIR_VGET count per slot */
  uint16_t fn_flags;     /* OR of block_flags[0..nb-1] */
  uint8_t has_indirect;  /* 1 if any AIR_JMPI or AIR_LADDR */
  uint8_t has_backedge;  /* 1 if any backward JMP/JNZ or AIR_SWITCH */
  uint8_t has_calls;     /* 1 if fn_flags & AIR_BLK_HAS_CALL */
  uint8_t has_mem;       /* 1 if fn_flags & AIR_BLK_HAS_LOAD_STORE */
  void *slab;
} AirAnalysis;

static inline void air_analysis_free(AirAnalysis *an) {
  if (!an) return;
  free(an->slab);
  *an = (AirAnalysis){0};
}

static inline void air_analysis_note_use(AirAnalysis *an, unsigned id) {
  if (id < an->nv && an->uses[id] < UINT16_MAX) an->uses[id]++;
}

static inline int air_analysis_build(const AirFunction *f, AirAnalysis *an) {
  if (!an) return 0;
  *an = (AirAnalysis){0};
  if (!f || !f->nb || !f->block || (f->nv && !f->v)) return 0;
  unsigned nv = f->nv, nb = f->nb, nvars = f->nvars;
  size_t sz_u32 = ((size_t)nv + 2u * (size_t)nvars) * sizeof(uint32_t);
  size_t sz_u16 = ((size_t)nv + (size_t)nb) * sizeof(uint16_t);
  size_t total = sz_u32 + sz_u16;
  void *slab = total ? calloc(1, total) : NULL;
  if (total && !slab) return 0;
  an->slab = slab;
  an->nv = nv;
  an->nb = nb;
  an->nvars = nvars;
  unsigned char *cur = (unsigned char *)slab;
  if (nv) {
    an->val_block = (uint32_t *)cur;
    cur += (size_t)nv * sizeof(uint32_t);
  }
  if (nvars) {
    an->var_defs = (uint32_t *)cur;
    cur += (size_t)nvars * sizeof(uint32_t);
    an->var_uses = (uint32_t *)cur;
    cur += (size_t)nvars * sizeof(uint32_t);
  }
  if (nv) {
    an->uses = (uint16_t *)cur;
    cur += (size_t)nv * sizeof(uint16_t);
  }
  if (nb) {
    an->block_flags = (uint16_t *)cur;
  }

  uint16_t fn_flags = 0;
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->end < b->start || b->end > nv) {
      air_analysis_free(an);
      return 0;
    }
    if (b->exit == AIR_JMPI) an->has_indirect = 1;
    if (air_block_has_backedge(b, k))
      an->has_backedge = 1;
    if (b->exit == AIR_SWITCH) an->has_backedge = 1;
    if (air_exit_has_value(b->exit)) air_analysis_note_use(an, b->result);

    uint16_t bf = AIR_BLK_VALID;
    for (unsigned i = b->start; i < b->end; i++) {
      an->val_block[i] = k;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      if (v->type == AIR_SVEC) bf |= AIR_BLK_HAS_SVEC;
      if (v->op == AIR_LADDR) an->has_indirect = 1;
      switch (v->op) {
      case AIR_CALL: {
        bf |= AIR_BLK_HAS_CALL;
        const AirCall *c = aa_call_record(f, v);
        if (c) {
          if (!c->is_short) air_analysis_note_use(an, v->a);
          for (unsigned j = 0; j < c->nargs; j++)
            air_analysis_note_use(an, f->call_args[c->arg_start + j].val);
          if (c->has_vargc_val) air_analysis_note_use(an, c->vargc_val);
        }
        continue;
      }
      case AIR_RAW_ASM: case AIR_BOUNDS_CHECK: case AIR_X64_PAUSE: case AIR_FENCE:
      case AIR_WASM_TRY: case AIR_WASM_LONGJMP: case AIR_WASM_AOT_YIELD:
        bf |= AIR_BLK_HAS_BARRIER; break;
      case AIR_ADD: case AIR_SUB: case AIR_MUL:
        bf |= AIR_BLK_HAS_ADDR_OP; break;
      case AIR_FRAME_ADDR:
        bf |= AIR_BLK_HAS_ADDR_OP | AIR_BLK_HAS_FRAME_ADDR; break;
      case AIR_SHL: case AIR_SHR: case AIR_SAR:
        if (v->op == AIR_SHL) bf |= AIR_BLK_HAS_ADDR_OP;
        if (v->b < nv && f->v[v->b].op != AIR_IMM) bf |= AIR_BLK_HAS_VAR_SHIFT;
        break;
      case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: case AIR_UMULHI:
        bf |= AIR_BLK_HAS_DIV; break;
      case AIR_VSET:
        bf |= AIR_BLK_HAS_VSET;
        if (v->imm < nvars) an->var_defs[v->imm]++;
        break;
      case AIR_VGET:
        if (v->imm < nvars) an->var_uses[v->imm]++;
        break;
      case AIR_PIN_GET: case AIR_PIN_SET: case AIR_PIN_ADDR:
        bf |= AIR_BLK_HAS_PIN; break;
      case AIR_FMA:
        bf |= AIR_BLK_HAS_FMA; break;
      case AIR_STACK_ALLOC: case AIR_STACK_RESTORE:
        bf |= AIR_BLK_HAS_DYN_STACK; break;
      case AIR_SYSV_VA_START:
        bf |= AIR_BLK_HAS_VA_START; break;
      case AIR_LOAD: case AIR_STORE:
        bf |= AIR_BLK_HAS_LOAD_STORE; break;
      default: break;
      }
      int ar = air_mode_arity(v->op, v->aux);
      if (ar >= 1) air_analysis_note_use(an, v->a);
      if (ar >= 2) air_analysis_note_use(an, v->b);
      if (ar == 3) air_analysis_note_use(an, v->c);
    }
    an->block_flags[k] = bf;
    fn_flags |= bf;
  }
  an->fn_flags = fn_flags;
  an->has_calls = (uint8_t)((fn_flags & AIR_BLK_HAS_CALL) != 0);
  an->has_mem = (uint8_t)((fn_flags & AIR_BLK_HAS_LOAD_STORE) != 0);
  return 1;
}

/* ---------------------------------------------------------------------------
 * Persistent per-value & per-slot Known-Bits cache (AirKnownState)
 *
 * Uses AirKnownBits { zero, one, sign_bits } from canonicalize.h, propagated
 * in O(nv) forward passes and retained across downstream passes & codegen.
 * ------------------------------------------------------------------------- */

enum {
  AIR_KB_FLAG_ZEXT8  = 1u << 0,
  AIR_KB_FLAG_ZEXT16 = 1u << 1,
  AIR_KB_FLAG_ZEXT32 = 1u << 2,
  AIR_KB_FLAG_SEXT8  = 1u << 3,
  AIR_KB_FLAG_SEXT16 = 1u << 4,
  AIR_KB_FLAG_SEXT32 = 1u << 5,
  AIR_KB_FLAG_BOOL   = 1u << 6, /* value proven in {0, 1} */
  AIR_KB_FLAG_CONST  = 1u << 7  /* all 64 bits known: (zero | one) == ~0ULL */
};

typedef struct {
  unsigned nv, nvars;
  AirKnownBits *val;     /* nv entries */
  AirKnownBits *var;     /* nvars entries (definite-init VSET meet) */
  uint8_t *val_flags;    /* nv entries: AIR_KB_FLAG_* */
  uint8_t *var_ext_mask; /* nvars entries: 6-bit air_kb_ext_mask */
  void *slab;
} AirKnownState;

static inline void air_known_state_free(AirKnownState *ks) {
  if (!ks) return;
  free(ks->slab);
  *ks = (AirKnownState){0};
}

static inline uint8_t air_kb_pack_flags(AirKnownBits kb) {
  uint8_t fl = air_kb_ext_mask(kb);
  if (air_kb_is_zero_one(kb)) fl |= AIR_KB_FLAG_BOOL;
  if ((kb.zero | kb.one) == UINT64_MAX) fl |= AIR_KB_FLAG_CONST;
  return fl;
}

static inline uint8_t air_kb_ctz64(uint64_t x) {
  if (!x) return 64u;
  return (uint8_t)__builtin_ctzll(x);
}

static inline AirKnownBits air_kb_add_approx(AirKnownBits a, AirKnownBits b) {
  if ((a.zero | a.one) == UINT64_MAX && (b.zero | b.one) == UINT64_MAX)
    return air_kb_const(a.one + b.one);
  /* Trailing known-zero bits are preserved by addition. */
  uint8_t za = air_kb_ctz64(~a.zero);
  uint8_t zb = air_kb_ctz64(~b.zero);
  uint8_t tz = za < zb ? za : zb;
  if (tz >= 64u) return air_kb_const(0u);
  if (tz > 0u) {
    uint64_t z = (UINT64_C(1) << tz) - 1u;
    return (AirKnownBits){z, 0u, 1u};
  }
  return air_kb_unknown();
}

static inline AirKnownBits air_kb_mul_approx(AirKnownBits a, AirKnownBits b) {
  if ((a.zero | a.one) == UINT64_MAX && (b.zero | b.one) == UINT64_MAX)
    return air_kb_const(a.one * b.one);
  uint8_t za = air_kb_ctz64(~a.zero);
  uint8_t zb = air_kb_ctz64(~b.zero);
  unsigned tz = (unsigned)za + (unsigned)zb;
  if (tz >= 64u) return air_kb_const(0u);
  if (tz > 0u) {
    uint64_t z = (UINT64_C(1) << tz) - 1u;
    return (AirKnownBits){z, 0u, 1u};
  }
  return air_kb_unknown();
}

static inline AirKnownBits air_kb_eval_step(const AirFunction *f, unsigned i,
                                            const AirKnownBits *vals,
                                            const AirKnownBits *vars,
                                            unsigned nvars) {
  const AirValue *v = &f->v[i];
  if (v->op == AIR_IMM && v->symbol_kind == AIR_SYMBOL_NONE)
    return air_kb_const(v->imm);
  if (v->op == AIR_ICMP || v->op == AIR_FCMP || v->op == AIR_ZERO ||
      v->type == AIR_BOOL)
    return air_kb_bool();
  if (v->op == AIR_LOAD) return air_kb_load(v->aux);
  if (v->op == AIR_ARG && f->obj_facts) {
    for (unsigned k = 0; k < f->nobj_facts; k++) {
      const AirObjFact *of = &f->obj_facts[k];
      if (of->kind == AIR_OBJ_PARAM && of->size == (unsigned)v->imm &&
          (of->ext_bytes == 1u || of->ext_bytes == 2u || of->ext_bytes == 4u)) {
        if (of->flags & AIR_OBJ_ZEXT) return air_kb_zext(air_kb_unknown(), of->ext_bytes);
        if (of->flags & AIR_OBJ_SEXT) return air_kb_sext(air_kb_unknown(), of->ext_bytes);
      }
    }
  }
  if (v->op == AIR_VGET && vars && v->imm < nvars) return vars[v->imm];
  switch (v->op) {
  case AIR_COPY:
    return v->a < i ? vals[v->a] : air_kb_unknown();
  case AIR_ZEXT:
    if (v->aux == 1 || v->aux == 2 || v->aux == 4)
      return air_kb_zext(v->a < i ? vals[v->a] : air_kb_unknown(), (unsigned)v->aux);
    return air_kb_unknown();
  case AIR_SEXT:
    if (v->aux == 1 || v->aux == 2 || v->aux == 4)
      return air_kb_sext(v->a < i ? vals[v->a] : air_kb_unknown(), (unsigned)v->aux);
    return air_kb_unknown();
  case AIR_BNOT:
    return v->a < i ? air_kb_bnot(vals[v->a]) : air_kb_unknown();
  case AIR_AND:
    return air_kb_and(v->a < i ? vals[v->a] : air_kb_unknown(),
                      v->b < i ? vals[v->b] : air_kb_unknown());
  case AIR_OR:
    return air_kb_or(v->a < i ? vals[v->a] : air_kb_unknown(),
                     v->b < i ? vals[v->b] : air_kb_unknown());
  case AIR_XOR:
    return air_kb_xor(v->a < i ? vals[v->a] : air_kb_unknown(),
                      v->b < i ? vals[v->b] : air_kb_unknown());
  case AIR_ADD:
    return air_kb_add_approx(v->a < i ? vals[v->a] : air_kb_unknown(),
                             v->b < i ? vals[v->b] : air_kb_unknown());
  case AIR_MUL:
    return air_kb_mul_approx(v->a < i ? vals[v->a] : air_kb_unknown(),
                             v->b < i ? vals[v->b] : air_kb_unknown());
  case AIR_SHL:
    if (v->b < f->nv && f->v[v->b].op == AIR_IMM && !f->v[v->b].symbol_kind)
      return air_kb_shl_imm(v->a < i ? vals[v->a] : air_kb_unknown(),
                            (unsigned)f->v[v->b].imm);
    return air_kb_unknown();
  case AIR_SHR:
    if (v->b < f->nv && f->v[v->b].op == AIR_IMM && !f->v[v->b].symbol_kind)
      return air_kb_shr_imm(v->a < i ? vals[v->a] : air_kb_unknown(),
                            (unsigned)f->v[v->b].imm);
    return air_kb_unknown();
  case AIR_SAR:
    if (v->b < f->nv && f->v[v->b].op == AIR_IMM && !f->v[v->b].symbol_kind)
      return air_kb_sar_imm(v->a < i ? vals[v->a] : air_kb_unknown(),
                            (unsigned)f->v[v->b].imm);
    return air_kb_unknown();
  case AIR_SELECT:
    return air_kb_meet(v->b < i ? vals[v->b] : air_kb_unknown(),
                       v->c < i ? vals[v->c] : air_kb_unknown());
  default:
    return air_kb_unknown();
  }
}

static inline int air_known_state_build(const AirFunction *f, AirKnownState *ks) {
  if (!ks) return 0;
  *ks = (AirKnownState){0};
  if (!f || !f->nb || !f->block || (f->nv && !f->v)) return 0;
  unsigned nv = f->nv, nvars = f->nvars;
  size_t sz_kb = ((size_t)nv + (size_t)nvars) * sizeof(AirKnownBits);
  size_t sz_u8 = (size_t)nv + (size_t)nvars;
  size_t total = sz_kb + sz_u8;
  void *slab = total ? calloc(1, total) : NULL;
  if (total && !slab) return 0;
  ks->slab = slab;
  ks->nv = nv;
  ks->nvars = nvars;
  unsigned char *cur = (unsigned char *)slab;
  if (nv) {
    ks->val = (AirKnownBits *)cur;
    cur += (size_t)nv * sizeof(AirKnownBits);
  }
  if (nvars) {
    ks->var = (AirKnownBits *)cur;
    cur += (size_t)nvars * sizeof(AirKnownBits);
  }
  if (nv) {
    ks->val_flags = cur;
    cur += nv;
  }
  if (nvars) {
    ks->var_ext_mask = cur;
  }

  for (unsigned s = 0; s < nvars; s++) ks->var[s] = air_kb_unknown();

  /* Pass 1: single forward pass over all values (intra-block SSA). */
  for (unsigned i = 0; i < nv; i++)
    ks->val[i] = air_kb_eval_step(f, i, ks->val, NULL, 0);

  /* Pass 2: definite-init entry-spine AirVar meet (matching block_ir.h
   * soundness) + single forward refinement for VGET consumers. */
  if (nvars && nvars <= 4096u) {
    uint8_t *meta = (uint8_t *)calloc((size_t)nvars * 3u, 1);
    if (meta) {
      uint8_t *var_init = meta;
      uint8_t *var_seen_get = meta + nvars;
      uint8_t *var_seen_set = var_seen_get + nvars;
      unsigned spine = 0, spine_steps = 0;
      uint64_t spine_seen = 0;
      while (spine < f->nb && spine_steps++ < 32u) {
        if (spine < 64u) {
          if (spine_seen & (UINT64_C(1) << spine)) break;
          spine_seen |= UINT64_C(1) << spine;
        }
        const AirBlock *sb = &f->block[spine];
        for (unsigned i = sb->start; i < sb->end; i++) {
          const AirValue *v = &f->v[i];
          if (v->op == AIR_VGET && v->imm < nvars) var_seen_get[v->imm] = 1;
          else if (v->op == AIR_VSET && v->imm < nvars && !var_seen_get[v->imm])
            var_init[v->imm] = 1;
        }
        if (f->nasms) break;
        if (sb->exit == AIR_JMP && sb->target < f->nb) {
          spine = sb->target;
        } else if (sb->exit == AIR_NEXT && spine + 1u < f->nb) {
          spine = spine + 1u;
        } else if (sb->exit == AIR_JNZ && sb->target < f->nb &&
                   air_jnz_false(sb, spine) < f->nb) {
          unsigned a_blk = sb->target, b_blk = air_jnz_false(sb, spine);
          int a_ret = f->block[a_blk].exit == AIR_RET || f->block[a_blk].exit == AIR_TRAP;
          int b_ret = f->block[b_blk].exit == AIR_RET || f->block[b_blk].exit == AIR_TRAP;
          if (a_ret == b_ret) break;
          unsigned exit_blk = a_ret ? a_blk : b_blk;
          unsigned cont_blk = a_ret ? b_blk : a_blk;
          for (unsigned i = f->block[exit_blk].start; i < f->block[exit_blk].end; i++)
            if (f->v[i].op == AIR_VGET && f->v[i].imm < nvars)
              var_seen_get[f->v[i].imm] = 1;
          spine = cont_blk;
        } else {
          break;
        }
      }
      int any_var_fact = 0;
      for (unsigned i = 0; i < nv; i++) {
        const AirValue *v = &f->v[i];
        if (v->op != AIR_VSET || v->imm >= nvars || !var_init[v->imm]) continue;
        unsigned slot = (unsigned)v->imm;
        if (v->a < nv && f->v[v->a].op == AIR_VGET && f->v[v->a].imm == slot)
          continue;
        AirKnownBits src = (v->a < nv && !v->symbol_kind && !f->v[v->a].symbol_kind)
                               ? ks->val[v->a]
                               : air_kb_unknown();
        if (!var_seen_set[slot]) {
          ks->var[slot] = src;
          var_seen_set[slot] = 1;
        } else {
          ks->var[slot] = air_kb_meet(ks->var[slot], src);
        }
      }
      for (unsigned s = 0; s < nvars; s++) {
        if (!var_seen_set[s]) ks->var[s] = air_kb_unknown();
        ks->var_ext_mask[s] = air_kb_ext_mask(ks->var[s]);
        if (ks->var[s].zero || ks->var[s].one || ks->var[s].sign_bits > 1u)
          any_var_fact = 1;
      }
      free(meta);
      if (any_var_fact) {
        for (unsigned i = 0; i < nv; i++)
          ks->val[i] = air_kb_eval_step(f, i, ks->val, ks->var, nvars);
      }
    }
  }

  for (unsigned i = 0; i < nv; i++) ks->val_flags[i] = air_kb_pack_flags(ks->val[i]);
  return 1;
}

static inline AirKnownBits air_ps_known_of(const AirKnownState *ks, unsigned id) {
  if (!ks || !ks->val || id >= ks->nv) return air_kb_unknown();
  return ks->val[id];
}

static inline uint8_t air_ps_known_flags(const AirKnownState *ks, unsigned id) {
  if (!ks || !ks->val_flags || id >= ks->nv) return 0u;
  return ks->val_flags[id];
}

/* ---------------------------------------------------------------------------
 * Shared Lazy Analysis Cache (AirPassState)
 * ------------------------------------------------------------------------- */

/* Both pointees live in the caller's lowering result until the synchronous
 * pipeline returns. The source index may move exactly once on identity
 * handoff. No heap object or larger public pass state is needed. */
typedef struct {
  AirFlow *source;
  const AirFlowRemap *remap;
} AirFlowPending;

/* Nonzero normally means a stale value map. The pending state cannot
 * coexist with a valid graph; legacy getters already clear this byte when
 * a graph is built. No new bit escapes in the public validity mask. */
enum { AIR_FLOW_PENDING = 2 };
typedef struct AirPassState {
  const AirFunction *f;
  uint32_t valid;            /* bitmask of AIR_CACHE_* */
  uint32_t flow_vcap;        /* nv capacity allocated inside flow.block[] */
  uint8_t  flow_compressed;  /* 1 if flow uses synthetic compressed JMPI hub */
  uint8_t  flow_has_indirect;/* 1 if flow includes indirect JMPI targets */
  uint8_t  flow_values_dirty;/* 1: stale value map; 2: borrowing pending lowering */
  uint8_t  freq_consistent;  /* 1 if freq was built with consistent flow solver */
  AirAnalysis   analysis;
  union {
    AirFlow flow;                   /* default active member */
    const AirFlowPending *pending;  /* only while flow_values_dirty == AIR_FLOW_PENDING */
  };
  AirLoopInfo   loops;
  AirAaFacts    aa;
  AirKnownState known;
  X64RegionFreq freq;
  /* Observability counters */
  uint32_t hits;
  uint32_t rebuilds;
  uint32_t hit_by[AIR_CACHE_IDX_COUNT];
  uint32_t rebuild_by[AIR_CACHE_IDX_COUNT];
} AirPassState;

static inline void air_pass_state_init(AirPassState *ps, const AirFunction *f) {
  if (!ps) return;
  *ps = (AirPassState){0};
  ps->f = f;
}

/* Leave a real empty AirFlow before any ordinary free/rebind operation.
 * Dropping a recipe never owns/frees the producer's graph or arrays. */
static inline void air_ps_drop_pending_flow(AirPassState *ps) {
  if (ps->flow_values_dirty == AIR_FLOW_PENDING) {
    ps->flow_values_dirty = 0;
    ps->flow = (AirFlow){0};
  }
}

static inline void air_pass_state_dispose(AirPassState *ps) {
  if (!ps) return;
  air_ps_drop_pending_flow(ps);
  air_analysis_free(&ps->analysis);
  air_loop_info_free(&ps->loops);
  air_flow_free(&ps->flow);
  air_aa_facts_dispose(&ps->aa);
  air_known_state_free(&ps->known);
  x64_region_freq_free(&ps->freq);
  *ps = (AirPassState){0};
}

/* Surgical cache invalidation according to pass mutation mask. */
static inline void air_pass_invalidate(AirPassState *ps, unsigned mut_mask) {
  if (!ps || mut_mask == AIR_MUT_NONE) return;
  /* AA is not purely object-level: restrict roots and offsets are keyed
   * by value ID, and frame-base facts by AirVar slot. Count checks in the
   * getter do not detect a same-size permutation or slot reassignment.
   * Keep object-level facts across order-only edits, but never reuse these
   * positional tables. Edits to memory/escape semantics still need MUT_MEM. */
  if ((mut_mask & (AIR_MUT_VALUES | AIR_MUT_SLOTS | AIR_MUT_CFG)) &&
      (ps->aa.value_root || ps->aa.var_frame_known))
    ps->valid &= ~(uint32_t)AIR_CACHE_AA;
  if (mut_mask & AIR_MUT_VALUES) {
    ps->valid &= ~(uint32_t)(AIR_CACHE_ANALYSIS | AIR_CACHE_KNOWN);
    if (ps->valid & AIR_CACHE_FLOW) ps->flow_values_dirty = 1;
  }
  if (mut_mask & AIR_MUT_SLOTS) {
    ps->valid &= ~(uint32_t)(AIR_CACHE_ANALYSIS | AIR_CACHE_KNOWN);
  }
  if (mut_mask & AIR_MUT_CFG) {
    air_ps_drop_pending_flow(ps);
    /* Preserve object-level AA provenance across CFG-only edits. */
    ps->valid &= ~(uint32_t)(AIR_CACHE_FLOW | AIR_CACHE_LOOPS |
                             AIR_CACHE_FREQ | AIR_CACHE_ANALYSIS |
                             AIR_CACHE_KNOWN);
    ps->flow_values_dirty = 0;
  }
  if (mut_mask & AIR_MUT_MEM) {
    ps->valid &= ~(uint32_t)(AIR_CACHE_AA | AIR_CACHE_ANALYSIS | AIR_CACHE_KNOWN);
  }
}

/* Switch the bound AirFunction (e.g. guarded unroll copy or lowered IR).
 * Retains accumulated hit/rebuild counters across the pipeline. */
static inline void air_pass_state_rebind(AirPassState *ps, const AirFunction *f) {
  if (!ps) return;
  if (ps->f == f) return;
  air_ps_drop_pending_flow(ps);
  ps->f = f;
  ps->valid = 0;
  ps->flow_values_dirty = 0;
}

/* Install only after successful canonical destruction. Transfer the final
 * borrowed input graph to the lowering owner if SSA did not replace it;
 * otherwise drop the now-obsolete pre-SSA graph. Value-dependent analyses
 * must not cross this boundary. */
static inline void air_ps_defer_lowering(AirPassState *ps, const AirFunction *out,
                                         const AirFlowPending *p) {
  air_ps_drop_pending_flow(ps);
  air_pass_state_rebind(ps, out);
  if (p->source->off) {
    air_flow_free(&ps->flow);
    ps->flow_vcap = 0;
  } else {
    *p->source = ps->flow;
    ps->flow = (AirFlow){0};
  }
  ps->valid = 0;
  ps->pending = p;
  ps->flow_values_dirty = AIR_FLOW_PENDING;
}

/* Validate exact edge ordinals against the old CSR. An enlarged value map
 * must not be written before the slab is reallocated. */
static inline int air_ps_flow_check_edges(AirFlow *g, const AirFunction *f,
                                          unsigned cap, const unsigned *targets,
                                          unsigned nt, int compressed, int write_map) {
  if (!g->off || !g->to || !f || !f->block || (write_map && f->nv > cap) || (nt && !targets))
    return 0;
  int hub = nt > 1 && compressed;
  unsigned want_n = f->nb + (hub ? 1u : 0u);
  if (g->n != want_n) return 0;
  unsigned end = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = f->block + k;
    unsigned n;
    if (b->start != end || b->end < b->start || b->end > f->nv ||
        !air_flow_edge_count(f, k, nt, hub, &n) || n != g->off[k + 1] - g->off[k])
      return 0;
    for (unsigned j = 0; j < n; ++j)
      if (air_flow_edge_at(f, k, j, targets, hub) != g->to[g->off[k] + j])
        return 0;
    if (write_map) for (unsigned i = b->start; i < b->end; ++i) g->block[i] = k;
    end = b->end;
  }
  if (end != f->nv) return 0;
  if (hub) {
    if (g->off[f->nb + 1] - g->off[f->nb] != nt) return 0;
    for (unsigned j = 0; j < nt; ++j)
      if (g->to[g->off[f->nb] + j] != targets[j]) return 0;
  }
  return 1;
}

/* Once the exact ordered topology was checked, grow only the value-map
 * slab. CSR destinations/predecessors, dominators, SCCs and dominance
 * intervals are separately allocated and use block IDs, not slab pointers.
 * The worklist is idle and scratch marks are reset. Failure changes nothing. */
static inline int air_ps_flow_grow_value_map(AirPassState *ps, const AirFunction *f) {
  if (!ps || !f || !(ps->valid & AIR_CACHE_FLOW)) return 0;
  AirFlow *g = &ps->flow;
  unsigned n = g->n, nv = f->nv;
  if (nv > AIR_MAX_VALUES) return 0;
  size_t words = (size_t)4u*n + 2u + nv + ((2u*n+3u)/4u);
  uint32_t *slab = calloc(words, sizeof *slab);
  if (!slab) return 0;
  AirFlow next = *g;
  next.off = slab;
  next.roff = next.off + n + 1u;
  next.block = next.roff + n + 1u;
  next.queue = next.block + nv;
  next.tail = next.queue + n;
  next.queued = (uint8_t *)(next.tail + n);
  next.reachable = next.queued + n;
  memcpy(next.off, g->off, ((size_t)n+1u)*sizeof *g->off);
  memcpy(next.roff, g->roff, ((size_t)n+1u)*sizeof *g->roff);
  memcpy(next.reachable, g->reachable, n);
  for(unsigned b=0;b<f->nb;b++)
    for(unsigned i=f->block[b].start;i<f->block[b].end;i++)
      next.block[i]=b;
  free(g->off);
  *g=next;
  ps->flow_vcap=nv;
  ps->flow_values_dirty=0;
  return 1;
}

/* Lazy getter: AirAnalysis */
static inline const AirAnalysis *air_ps_analysis(AirPassState *ps) {
  if (!ps || !ps->f) return NULL;
  if ((ps->valid & AIR_CACHE_ANALYSIS) &&
      ps->analysis.nv == ps->f->nv && ps->analysis.nb == ps->f->nb &&
      ps->analysis.nvars == ps->f->nvars) {
    ps->hits++;
    ps->hit_by[AIR_CACHE_IDX_ANALYSIS]++;
    return &ps->analysis;
  }
  air_analysis_free(&ps->analysis);
  if (!air_analysis_build(ps->f, &ps->analysis)) {
    ps->valid &= ~(uint32_t)AIR_CACHE_ANALYSIS;
    return NULL;
  }
  ps->valid |= AIR_CACHE_ANALYSIS;
  ps->rebuilds++;
  ps->rebuild_by[AIR_CACHE_IDX_ANALYSIS]++;
  return &ps->analysis;
}

static inline void air_ps_trace_summary(const AirPassState *ps, const char *tag);

/* Lazy getter: indexed AirFlow (CSR + dominators + SCC).
 * When physical == 1, requires physical edges (no synthetic JMPI hub). */
static inline AirFlow *air_ps_flow_targets(AirPassState *ps,
                                           const unsigned *targets,
                                           unsigned nt, int physical) {
  if (!ps || !ps->f) return NULL;
  const AirFunction *f = ps->f;
  int want_compressed = !physical && nt > 1;
  int want_indirect = nt > 0;
  const AirFlowPending *pending = NULL;
  if (ps->flow_values_dirty == AIR_FLOW_PENDING && ps->pending) {
    pending = ps->pending;
    air_ps_drop_pending_flow(ps);
    const AirFlowRemap *m = pending->remap;
    if (want_indirect || !pending->source->idom || f->nb != m->live+m->splits) {
      pending = NULL;
    } else if (!m->splits && m->live == pending->source->n) {
      /* Existing dirty-map path verifies the actual final successor ordinals
       * before reuse, growing only the value map when necessary. */
      ps->flow = *pending->source;
      *pending->source = (AirFlow){0};
      ps->valid |= AIR_CACHE_FLOW;
      ps->flow_values_dirty = 1;
    }
  }
  uint32_t keep = 0;
  if ((ps->valid & AIR_CACHE_FLOW) && ps->flow.idom &&
      ps->flow_has_indirect == (uint8_t)want_indirect &&
      (!physical || !ps->flow_compressed)) {
    if (!ps->flow_values_dirty && f->nv <= ps->flow_vcap &&
        ps->flow.n == f->nb + (ps->flow_compressed ? 1u : 0u)) {
      ps->hits++;
      ps->hit_by[AIR_CACHE_IDX_FLOW]++;
      return &ps->flow;
    }
    if (ps->flow.block && f->nv <= ps->flow_vcap &&
        air_ps_flow_check_edges(&ps->flow, f, ps->flow_vcap, targets, nt,
                                ps->flow_compressed, 1)) {
      ps->flow_values_dirty = 0;
      if (pending) air_ps_trace_summary(ps, "canon-identity");
      ps->hits++;
      ps->hit_by[AIR_CACHE_IDX_FLOW]++;
      return &ps->flow;
    }
    /* An enlarged map does not invalidate topology. Reuse the exact CSR
     * and indexed graph after the same ordered successor check. Loop/freq
     * cache eligibility is unchanged; on allocation failure use the old
     * full rebuild fallback without corrupting any owned pointer. */
    if ((!ps->flow.block || f->nv > ps->flow_vcap) && want_compressed == ps->flow_compressed &&
        air_ps_flow_check_edges(&ps->flow, f, 0, targets, nt, want_compressed, 0)) {
      if (air_ps_flow_grow_value_map(ps, f)) {
        if (pending) air_ps_trace_summary(ps, "canon-identity");
        ps->hits++;
        ps->hit_by[AIR_CACHE_IDX_FLOW]++;
        return &ps->flow;
      }
      keep = ps->valid & (AIR_CACHE_LOOPS | AIR_CACHE_FREQ);
    }
  }
  /* Equal counts alone never establish equality: restore only facts whose
   * exact ordered graph was checked above, and only after a successful build. */
  air_flow_free(&ps->flow);
  ps->valid &= ~(uint32_t)(AIR_CACHE_FLOW | AIR_CACHE_LOOPS | AIR_CACHE_FREQ);
  int built = air_flow_build_mode(f, &ps->flow, targets, nt, want_compressed);
  int projected = built && pending && pending->source->idom &&
      air_flow_project_index(pending->source, pending->remap, &ps->flow);
  /* Even a rejected projection uses the same actual CSR for full indexing.
   * No scratch value/slot or graph from the producer enters the fallback. */
  if (!built || (!projected && !air_flow_index(&ps->flow))) {
    air_flow_free(&ps->flow);
    ps->valid &= ~(uint32_t)(AIR_CACHE_LOOPS | AIR_CACHE_FREQ);
    return NULL;
  }
  ps->flow_vcap = f->nv;
  ps->flow_compressed = (uint8_t)(want_compressed != 0);
  ps->flow_has_indirect = (uint8_t)(want_indirect != 0);
  ps->flow_values_dirty = 0;
  ps->valid |= AIR_CACHE_FLOW | keep;
  if (projected) {
    ps->hits++;
    ps->hit_by[AIR_CACHE_IDX_FLOW]++;
    air_ps_trace_summary(ps, pending->remap->splits ? "canon-split" : "canon-compact");
  } else {
    ps->rebuilds++;
    ps->rebuild_by[AIR_CACHE_IDX_FLOW]++;
    if (pending) air_ps_trace_summary(ps, "canon-fallback");
  }
  return &ps->flow;
}

static inline AirFlow *air_ps_flow_mode(AirPassState *ps, int physical) {
  return air_ps_flow_targets(ps, NULL, 0, physical);
}

static inline AirFlow *air_ps_flow(AirPassState *ps) {
  return air_ps_flow_targets(ps, NULL, 0, 0);
}

/* A caller can have borrowed the exact physical CSR of an indirect dispatch.
 * Looking it up again without its target set is a different request and can
 * free the borrowed storage. Loop and frequency consumers need that same
 * graph, not a reconstruction that drops its computed-goto edges. */
static inline AirFlow *air_ps_derived_flow(AirPassState *ps, int physical) {
  if ((ps->valid & AIR_CACHE_FLOW) && ps->flow_has_indirect) {
    if (!ps->flow.idom || ps->flow_values_dirty || ps->f->nv > ps->flow_vcap ||
        ps->flow.n != ps->f->nb + !!ps->flow_compressed ||
        (physical && ps->flow_compressed)) return NULL;
    ps->hits++;
    ps->hit_by[AIR_CACHE_IDX_FLOW]++;
    return &ps->flow;
  }
  return air_ps_flow_mode(ps, physical);
}

/* Lazy getter: AirLoopInfo natural-loop nest tree. */
static inline const AirLoopInfo *air_ps_loops(AirPassState *ps) {
  if (!ps || !ps->f) return NULL;
  if ((ps->valid & AIR_CACHE_LOOPS) && ps->loops.nb == ps->f->nb) {
    ps->hits++;
    ps->hit_by[AIR_CACHE_IDX_LOOPS]++;
    return &ps->loops;
  }
  AirFlow *g = air_ps_derived_flow(ps, 0);
  if (!g) {
    ps->valid &= ~(uint32_t)AIR_CACHE_LOOPS;
    return NULL;
  }
  air_loop_info_free(&ps->loops);
  if (!air_loop_info_build(ps->f, g, &ps->loops)) {
    air_loop_info_free(&ps->loops);
    ps->valid &= ~(uint32_t)AIR_CACHE_LOOPS;
    return NULL;
  }
  ps->valid |= AIR_CACHE_LOOPS;
  ps->rebuilds++;
  ps->rebuild_by[AIR_CACHE_IDX_LOOPS]++;
  return &ps->loops;
}

/* Lazy getter: AirAaFacts pointer-root & private-frame alias facts. */
static inline const AirAaFacts *air_ps_aa(AirPassState *ps) {
  if (!ps || !ps->f) return NULL;
  if ((ps->valid & AIR_CACHE_AA) &&
      ps->aa.nvalues == ps->f->nv &&
      ps->aa.nvars == ps->f->nvars &&
      (!ps->aa.obj_frame_private || ps->aa.nobj_facts == ps->f->nobj_facts)) {
    ps->hits++;
    ps->hit_by[AIR_CACHE_IDX_AA]++;
    return &ps->aa;
  }
  air_aa_facts_dispose(&ps->aa);
  if (!air_aa_facts_build(ps->f, &ps->aa)) {
    air_aa_facts_dispose(&ps->aa);
    ps->valid &= ~(uint32_t)AIR_CACHE_AA;
    return NULL;
  }
  ps->valid |= AIR_CACHE_AA;
  ps->rebuilds++;
  ps->rebuild_by[AIR_CACHE_IDX_AA]++;
  return &ps->aa;
}

/* Lazy getter: persistent per-value & per-slot AirKnownBits. */
static inline const AirKnownState *air_ps_known(AirPassState *ps) {
  if (!ps || !ps->f) return NULL;
  if ((ps->valid & AIR_CACHE_KNOWN) &&
      ps->known.nv == ps->f->nv && ps->known.nvars == ps->f->nvars) {
    ps->hits++;
    ps->hit_by[AIR_CACHE_IDX_KNOWN]++;
    return &ps->known;
  }
  air_known_state_free(&ps->known);
  if (!air_known_state_build(ps->f, &ps->known)) {
    air_known_state_free(&ps->known);
    ps->valid &= ~(uint32_t)AIR_CACHE_KNOWN;
    return NULL;
  }
  ps->valid |= AIR_CACHE_KNOWN;
  ps->rebuilds++;
  ps->rebuild_by[AIR_CACHE_IDX_KNOWN]++;
  return &ps->known;
}

/* Lazy getter: X64RegionFreq block & edge execution frequency model. */
static inline const X64RegionFreq *air_ps_freq_mode(AirPassState *ps, int consistent) {
  if (!ps || !ps->f) return NULL;
  if ((ps->valid & AIR_CACHE_FREQ) && ps->freq.freq &&
      (!consistent || ps->freq_consistent) &&
      ps->freq.nb >= ps->f->nb) {
    ps->hits++;
    ps->hit_by[AIR_CACHE_IDX_FREQ]++;
    return &ps->freq;
  }
  AirFlow *g = air_ps_derived_flow(ps, consistent ? 1 : 0);
  if (!g) {
    ps->valid &= ~(uint32_t)AIR_CACHE_FREQ;
    return NULL;
  }
  x64_region_freq_free(&ps->freq);
  if (!x64_region_freq_build_mode(ps->f, g, &ps->freq, consistent ? 1 : 0)) {
    x64_region_freq_free(&ps->freq);
    ps->valid &= ~(uint32_t)AIR_CACHE_FREQ;
    return NULL;
  }
  ps->freq_consistent = (uint8_t)(consistent != 0);
  ps->valid |= AIR_CACHE_FREQ;
  ps->rebuilds++;
  ps->rebuild_by[AIR_CACHE_IDX_FREQ]++;
  return &ps->freq;
}

static inline const X64RegionFreq *air_ps_freq(AirPassState *ps) {
  return air_ps_freq_mode(ps, 0);
}

/* Clamped natural-loop nesting depth helper over cached AirLoopInfo. */
static inline uint8_t air_ps_loop_depth(const AirLoopInfo *li, AirBlockId b,
                                        uint8_t max_depth) {
  uint8_t d = air_loop_depth_of(li, b);
  return (max_depth && d > max_depth) ? max_depth : d;
}

/* AirPassState-aware jump threading: invalidates CFG caches only on rewrite. */
static inline unsigned air_cfg_thread_jumps_ps(AirFunction *f, unsigned budget,
                                               unsigned *pruned_out,
                                               AirPassState *ps) {
  unsigned threaded = air_cfg_thread_jumps(f, budget, pruned_out);
  if (threaded && ps) air_pass_invalidate(ps, AIR_MUT_CFG);
  return threaded;
}

/* Optional stderr summary when AIR_PASS_STATE_TRACE=1 is set. */
static inline void air_ps_trace_summary(const AirPassState *ps, const char *tag) {
  if (!ps || (!ps->hits && !ps->rebuilds)) return;
  static int trace_init = -1;
  int trace = __atomic_load_n(&trace_init, __ATOMIC_ACQUIRE);
  if (trace < 0) {
    trace = getenv("AIR_PASS_STATE_TRACE") != NULL ? 1 : 0;
    __atomic_store_n(&trace_init, trace, __ATOMIC_RELEASE);
  }
  if (!trace) return;
  fprintf(stderr,
          "AIR_PASS_STATE %s nb=%u nv=%u hits=%u rebuilds=%u "
          "[an=%u/%u flow=%u/%u loop=%u/%u aa=%u/%u kb=%u/%u freq=%u/%u]\n",
          tag ? tag : "fn", ps->f ? ps->f->nb : 0u, ps->f ? ps->f->nv : 0u,
          ps->hits, ps->rebuilds,
          ps->hit_by[0], ps->rebuild_by[0],
          ps->hit_by[1], ps->rebuild_by[1],
          ps->hit_by[2], ps->rebuild_by[2],
          ps->hit_by[3], ps->rebuild_by[3],
          ps->hit_by[4], ps->rebuild_by[4],
          ps->hit_by[5], ps->rebuild_by[5]);
}
