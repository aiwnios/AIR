/* AirVar liveness across actual AIR edges. GPRs must already be saved
 * for named variables. A separate SysV XMM palette may only hold values
 * whose live ranges avoid every call. */
#pragma once

#include "x64_region_freq.h"
#include "cfg_wide_liveness.h"
#include <stddef.h>
#include <stdint.h>
#ifdef AIR_X64_SORT_IMPLEMENT
#include "sort.h"
#endif

typedef struct { unsigned id; uint64_t score; } X64VHOrder;
static inline int x64vh_cmp(const void *pa, const void *pb) {
  const X64VHOrder *a = pa, *b = pb;
  if (a->score != b->score) return a->score > b->score ? -1 : 1;
  return a->id < b->id ? -1 : a->id != b->id;
}
/* Hot sort, instantiated once in src/x64_sysv.c. Score descending, id
 * ascending is a total order (ids are unique). */
#ifdef AIR_X64_SORT_IMPLEMENT
static inline int x64vh_less(X64VHOrder a, X64VHOrder b) {
  return x64vh_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(x64vh_sort_impl, X64VHOrder, x64vh_less)
void x64vh_sort(X64VHOrder *arr, size_t n) { x64vh_sort_impl(arr, n); }
#else
void x64vh_sort(X64VHOrder *arr, size_t n);
#endif

static void x64vh_join(uint64_t *dst, const uint64_t *src, unsigned w) {
  for (unsigned j = 0; j < w; ++j) dst[j] |= src[j];
}

/* JMPI uses one shared join of all legal target live-ins. With no
 * producer-supplied closed-label fact, this is every block, not just edges
 * we happened to observe or labels present in a sample. */
static void x64vh_out(const AirFunction *f, unsigned k, const uint64_t *in,
                      const uint64_t *indirect, unsigned w, uint64_t *out) {
  const AirBlock *b = &f->block[k];
  memset(out, 0, w * sizeof *out);
  switch (b->exit) {
  case AIR_RET: case AIR_TRAP: break;
  case AIR_NEXT: memcpy(out,in+(size_t)(k+1)*w,w*sizeof *out); break;
  case AIR_JNZ: x64vh_join(out,in+(size_t)air_jnz_false(b,k)*w,w); /* fall through */
  case AIR_JMP: x64vh_join(out,in+(size_t)b->target*w,w); break;
  case AIR_JMPI: memcpy(out,indirect,w*sizeof *out); break;
  case AIR_SWITCH: {
    const AirSwitch *sw = &f->switches[b->target];
    x64vh_join(out,in+(size_t)sw->default_block*w,w);
    for (unsigned j = 0; j < sw->count; j++)
      x64vh_join(out,in+(size_t)f->switch_cases[sw->start+j].block*w,w);
    break;
  }
  default: break; /* air_valid below rejects unknown exit kinds. */
  }
}

static void x64vh_color(const AirFunction *f, AirAllocation *a, const X64Layout *l,
                        int *label_proof, unsigned xmm) {
  enum { MAX_VARS=2048, MAX_BLOCKS=8192, MAX_SWEEPS=128, MAX_WORD_OPS=32*1024*1024 };
  unsigned n = f->nvars, nb = f->nb, w = (n+63u)/64u;
  if (AIR_X64_WIN64 ||
      (!f->is_aot && !(f->x64_opt_flags & (AIR_X64_OPT_VAR_HOME_REUSE | AIR_X64_OPT_GLOBAL_REGALLOC))) ||
      !n || n > MAX_VARS || !nb || nb > MAX_BLOCKS ||
      f->nv > 262144u || f->nswitch_cases > 65536u || f->npins || f->has_setjmp ||
      f->x64_gnu_setjmp || f->is_vararg || l->abi.explicit_profile ||
      l->opaque_asm || (!xmm && !a->saved_gprs) || (!f->skip_verify && !air_valid(f))) return;
  unsigned ind = 0;
  for (unsigned k=0;k<nb;k++) ind += f->block[k].exit==AIR_JMPI;
  if (f->nasms) {
    if (!ind) return;
    if (label_proof) {
      /* air_valid above checked the very same immutable, scheduled AIR.
       * Hand only the positive structural proof to this allocation call. */
      if (!x64g_label_records_after_valid(f,l,0)) return;
      *label_proof = 1;
    } else if (!x64g_label_shape(f,l,0)) return;
  }
  unsigned pal = 0;
  for (unsigned v=0;v<n;v++)
    if (!air_is_xmm_type(f->vars[v].type) && (unsigned)a->var_reg[v]<16)
      pal |= 1u << (unsigned)a->var_reg[v];
  pal &= a->saved_gprs;
  if (xmm) {
    if (ind || f->nasms || f->bc_fail_fn || f->x64_no_sse) return;
    pal = xmm;
  }
  if (!pal) return;

  size_t nw = (size_t)nb*w;
  uint64_t *sets=calloc(3*nw,sizeof *sets), *adj=calloc((size_t)n*w,sizeof *adj);
  uint8_t *targets=calloc(nb,1), *read=calloc(n,1);
  X64VHOrder *ord=calloc(n,sizeof *ord);
  if (!sets||!adj||!targets||!read||!ord) goto done;
  uint64_t *use=sets, *def=sets+nw, *in=sets+2*nw;
  uint64_t out[(MAX_VARS+63)/64], jump[(MAX_VARS+63)/64]={0};
  uint64_t occ[16][(MAX_VARS+63)/64]={{0}};
  uint16_t *xmm_clob=xmm?calloc(n,sizeof *xmm_clob):NULL;
  if (xmm && !xmm_clob) goto done;
  unsigned nt=0, certified=!!f->nasms;
  for (unsigned v=0;v<n;v++) {
    ord[v].id=v;
    if ((unsigned)a->var_reg[v]<16 && !!air_is_xmm_type(f->vars[v].type)==!!xmm)
      occ[a->var_reg[v]][v/64] |= UINT64_C(1)<<(v%64);
  }
  const AirLoopInfo *cached_li = (!f->block_counts && l && l->ps && l->ps->f == f)
      ? air_ps_loops(l->ps) : NULL;
  uint8_t *depth = (f->block_counts || cached_li) ? NULL : air_loop_depths_for_fn(f, 6u);
  for (unsigned k=0;k<nb;k++) {
    size_t off=(size_t)k*w;
    const AirBlock *b=&f->block[k];
    uint64_t bw;
    if (f->block_counts) bw = f->block_counts[k];
    else {
      unsigned d = cached_li ? air_ps_loop_depth(cached_li, k, 6u) : (depth ? depth[k] : 0u);
      bw = 1u << (3u * (d > 4u ? 4u : d));
    }

    for (unsigned i=b->start;i<b->end;i++) {
      const AirValue *v=&f->v[i];
      if (v->op==AIR_RAW_ASM) {
        targets[k]=1;
        if(v->imm!=AIR_X64_CLOSED_LABEL_MARK && v->imm!=AIR_X64_CLOSED_GRAPH_LABEL_MARK)certified=0;
      }
      if (v->op==AIR_LADDR) targets[v->aux]=1;
      if (!a->last[i] || (v->op!=AIR_VGET && v->op!=AIR_VSET) ||
          !!air_is_xmm_type(f->vars[v->imm].type)!=!!xmm) continue;
      unsigned x=(unsigned)v->imm,j=x/64;
      uint64_t bit=UINT64_C(1)<<(x%64);
      ord[x].score += bw;
      if (v->op==AIR_VSET) def[off+j]|=bit;
      else { use[off+j]|=bit&~def[off+j]; read[x]=1; }
    }
  }
  free(depth);
  if(ind&&!certified)memset(targets,1,nb);
  for(unsigned k=0;k<nb;k++)nt+=targets[k];
  if(ind&&!nt) { memset(targets,1,nb); nt=nb; } /* Missing target provenance. */
  unsigned sweep=0;
  int cop_done = 0, adj_done = 0;
  if (!xmm && !ind && n >= 2u && n <= 256u) {
    int has_pred0 = 0;
    for (unsigned k = 0; k < nb && !has_pred0; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit == AIR_JMP && b->target == 0u) has_pred0 = 1;
      else if (b->exit == AIR_JNZ && (b->target == 0u || air_jnz_false(b, k) == 0u)) has_pred0 = 1;
      else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
        const AirSwitch *sw = &f->switches[b->target];
        if (sw->default_block == 0u) has_pred0 = 1;
        for (unsigned ci = 0; ci < sw->count && !has_pred0; ci++)
          if (f->switch_cases[sw->start + ci].block == 0u) has_pred0 = 1;
      }
    }
    if (!has_pred0) {
      const uint64_t (*src_intf)[4] = NULL;
      uint64_t local_intf[256][4];
      const AirCoprocOps *cop = air_get_coproc_ops();
      if (f->precomputed_interf &&
          (f->precomputed_interf_nv == (n | 0x80000000u) ||
           (f->precomputed_interf_nv == n && !f->use_cfg_analysis &&
            !f->loop_vectorize && !f->enable_unroll))) {
        src_intf = (const uint64_t (*)[4])f->precomputed_interf;
      } else if (cop && cop->liveness_and_interference &&
                 cop->liveness_and_interference(local_intf, f, a, n)) {
        src_intf = (const uint64_t (*)[4])local_intf;
      }
      if (src_intf) {
        for (unsigned j = 0; j < w; j++) in[j] = use[j];
        for (unsigned v = 0; v < n; v++)
          for (unsigned j = 0; j < w; j++)
            adj[(size_t)v * w + j] = src_intf[v][j];
        cop_done = 1;
        adj_done = 1;
      }
    }
  }
  if (!cop_done && !ind && w <= 16u) {
    uint64_t *tmp_out = calloc((size_t)nb * w, sizeof *tmp_out);
    if (tmp_out) {
      if (air_cfg_wide_slot_live(f, w, MAX_SWEEPS, use, def, in, tmp_out))
        cop_done = 1;
      else
        memset(in, 0, (size_t)nb * w * sizeof *in);
      free(tmp_out);
    }
  }
  size_t sweep_cost=((size_t)3*nb+f->nswitch_cases)*w;
  if (!cop_done) for(;;) {
    if (++sweep>MAX_SWEEPS || sweep*sweep_cost>MAX_WORD_OPS) goto done;
    int changed=0;
    if(ind) for(unsigned k=0;k<nb;k++)
      if(targets[k]) x64vh_join(jump,in+(size_t)k*w,w);
    for(unsigned k=nb;k--;) {
      size_t off=(size_t)k*w;
      x64vh_out(f,k,in,jump,w,out);
      for(unsigned j=0;j<w;j++) {
        uint64_t next=use[off+j]|(out[j]&~def[off+j]);
        if(next!=in[off+j]) { in[off+j]=next; changed=1; }
      }
    }
    if(!changed)break;
  }
  /* A definition interferes with everything live after the write, even if
   * the definition's result is dead. Reads also constrain jointly-live
   * entry values with no local definition. Capture snapshots taken by VGET
   * remain governed by the physical next-write checks in the SSA allocator. */
  if (!adj_done) {
  for(unsigned k=0;k<nb;k++) {
    const AirBlock *b=&f->block[k];
    x64vh_out(f,k,in,jump,w,out);
    for(unsigned i=b->end;i-- > b->start;) {
      const AirValue *v=&f->v[i];
      if (xmm && v->op == AIR_CALL) {
        unsigned cm = x64_call_clob_mask(f, i, 1, 0);
        for (unsigned j = 0; j < w; j++)
          for (uint64_t m = out[j]; m; m &= m - 1) {
            unsigned vi = j * 64u + (unsigned)__builtin_ctzll(m);
            xmm_clob[vi] |= (f->vars[vi].type == AIR_SVEC) ? 0xffffu : (uint16_t)cm;
          }
      }
      if(!a->last[i] || (v->op!=AIR_VGET && v->op!=AIR_VSET) ||
         !!air_is_xmm_type(f->vars[v->imm].type)!=!!xmm)continue;
      unsigned x=(unsigned)v->imm;
      uint64_t bit=UINT64_C(1)<<(x%64);
      x64vh_join(adj+(size_t)x*w,out,w);
      if(v->op==AIR_VSET) out[x/64]&=~bit;
      else out[x/64]|=bit;
    }
  }
  /* Make the conflict matrix undirected prior to assigning any new home. */
  for(unsigned v=0;v<n;v++)
    for(unsigned j=0;j<w;j++)
      for(uint64_t m=adj[(size_t)v*w+j];m;m&=m-1) {
        unsigned u=j*64u+(unsigned)__builtin_ctzll(m);
        adj[(size_t)u*w+v/64] |= UINT64_C(1)<<(v%64);
      }
  }
  x64vh_sort(ord,n);
  unsigned reused=0;
  for(unsigned idx=0;idx<n;idx++) {
    unsigned v=ord[idx].id;
    if(a->var_reg[v]>=0 || !read[v] || !ord[idx].score ||
       (in[v/64] & (UINT64_C(1)<<(v%64))))continue;
    if (xmm && (xmm_clob[v] & pal) == pal) continue;
    unsigned legal=0;
    for(unsigned m=pal & ~(xmm ? (unsigned)xmm_clob[v] : 0u);m;m&=m-1) {
      unsigned r=(unsigned)__builtin_ctz(m), j=0;
      for(;j<w;j++)if(occ[r][j]&adj[(size_t)v*w+j])break;
      if(j==w)legal |= 1u<<r;
    }
    if(!legal)continue;
    int r=__builtin_ctz(legal);
    a->var_reg[v]=r;
    occ[r][v/64] |= UINT64_C(1)<<(v%64);
    ++reused;
  }
  if(!xmm && f->x64_opt_stats) {
    f->x64_opt_stats->home_reused+=reused;
    f->x64_opt_stats->home_indirect_sources+=ind;
    f->x64_opt_stats->home_indirect_targets+=ind?nt:0;
  }
done:
  free(xmm_clob);
  free(ord); free(read); free(targets); free(adj); free(sets);
}

static void x64vh_reuse_checked(const AirFunction *f, AirAllocation *a, const X64Layout *l,
                                int *label_proof) {
  x64vh_color(f,a,l,label_proof,0);
}

static inline void x64vh_reuse(const AirFunction *f, AirAllocation *a, const X64Layout *l) {
  x64vh_reuse_checked(f,a,l,NULL);
}

/* Fallback AirVar spill-slot coloring for non-x64ra allocation paths.
 * Computes conservative CFG liveness over all AirVars (joining all legal
 * indirect targets at AIR_JMPI) and packs non-interfering spilled AirVars
 * into shared 8-byte (or aligned multi-slot SVEC) stack slots. Entry live-in
 * variables always keep private unshared slots. Returns 1 when a->var_slot[]
 * and a->var_slots have been populated, 0 to fall back to linear assignment. */
static int x64vh_color_slots(const AirFunction *f, AirAllocation *a, const X64Layout *l) {
  enum { MAX_VARS=4096, MAX_BLOCKS=16384, MAX_SWEEPS=128, MAX_WORD_OPS=64*1024*1024 };
  unsigned n = f->nvars, nb = f->nb, w = (n + 63u) / 64u;
  if (!f->is_aot || n <= 8u || n > MAX_VARS || !nb || nb > MAX_BLOCKS ||
      f->nv > 262144u || f->nswitch_cases > 131072u || f->npins || f->has_setjmp ||
      f->x64_gnu_setjmp || f->is_vararg || l->abi.explicit_profile ||
      l->opaque_asm || (!f->skip_verify && !air_valid(f))) return 0;
  unsigned nspilled = 0;
  for (unsigned v = 0; v < n; v++)
    if (a->var_reg[v] < 0) nspilled++;
  if (nspilled <= 1u) return 0;
  unsigned ind = 0;
  for (unsigned k = 0; k < nb; k++) ind += f->block[k].exit == AIR_JMPI;
  int certified = !!f->nasms;
  if (f->nasms && (!ind || !x64g_label_shape(f, l, 0))) certified = 0;

  size_t nw = (size_t)nb * w;
  uint64_t *sets = calloc(3u * nw, sizeof *sets);
  uint64_t *adj = calloc((size_t)n * w, sizeof *adj);
  uint64_t *tmp = calloc(2u * w, sizeof *tmp);
  uint8_t *targets = calloc(nb, 1);
  uint8_t *touched = calloc(n, 1);
  uint64_t *slot_occ = NULL;
  unsigned slot_cap = 0;
  int ok = 0;
  if (!sets || !adj || !tmp || !targets || !touched) goto done;
  uint64_t *use = sets, *def = sets + nw, *in = sets + 2u * nw;
  uint64_t *out = tmp, *jump = tmp + w;

  for (unsigned k = 0; k < nb; k++) {
    size_t off = (size_t)k * w;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_RAW_ASM) {
        targets[k] = 1;
        if (v->imm != AIR_X64_CLOSED_LABEL_MARK && v->imm != AIR_X64_CLOSED_GRAPH_LABEL_MARK)
          certified = 0;
      }
      if (v->op == AIR_LADDR) targets[v->aux] = 1;
      if (!a->last[i] || (v->op != AIR_VGET && v->op != AIR_VSET)) continue;
      unsigned x = (unsigned)v->imm;
      if (x >= n) goto done;
      unsigned j = x / 64u;
      uint64_t bit = UINT64_C(1) << (x % 64u);
      touched[x] = 1;
      if (v->op == AIR_VSET) def[off + j] |= bit;
      else use[off + j] |= bit & ~def[off + j];
    }
  }
  if (ind && !certified) memset(targets, 1, nb);
  unsigned nt = 0;
  for (unsigned k = 0; k < nb; k++) nt += targets[k];
  if (ind && !nt) memset(targets, 1, nb);

  unsigned sweep = 0;
  int slot_cop_done = 0;
  if (!ind && w <= 16u) {
    uint64_t *tmp_out = calloc((size_t)nb * w, sizeof *tmp_out);
    if (tmp_out) {
      if (air_cfg_wide_slot_live(f, w, MAX_SWEEPS, use, def, in, tmp_out))
        slot_cop_done = 1;
      else
        memset(in, 0, (size_t)nb * w * sizeof *in);
      free(tmp_out);
    }
  }
  size_t sweep_cost = ((size_t)3u * nb + f->nswitch_cases) * w;
  if (!slot_cop_done) for (;;) {
    if (++sweep > MAX_SWEEPS || sweep * sweep_cost > MAX_WORD_OPS) goto done;
    int changed = 0;
    if (ind) {
      memset(jump, 0, w * sizeof *jump);
      for (unsigned k = 0; k < nb; k++)
        if (targets[k]) x64vh_join(jump, in + (size_t)k * w, w);
    }
    for (unsigned k = nb; k--;) {
      size_t off = (size_t)k * w;
      x64vh_out(f, k, in, jump, w, out);
      for (unsigned j = 0; j < w; j++) {
        uint64_t next = use[off + j] | (out[j] & ~def[off + j]);
        if (next != in[off + j]) { in[off + j] = next; changed = 1; }
      }
    }
    if (!changed) break;
  }

  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    x64vh_out(f, k, in, jump, w, out);
    for (unsigned i = b->end; i-- > b->start;) {
      const AirValue *v = &f->v[i];
      if (!a->last[i] || (v->op != AIR_VGET && v->op != AIR_VSET)) continue;
      unsigned x = (unsigned)v->imm;
      uint64_t bit = UINT64_C(1) << (x % 64u);
      x64vh_join(adj + (size_t)x * w, out, w);
      if (v->op == AIR_VSET) out[x / 64u] &= ~bit;
      else out[x / 64u] |= bit;
    }
  }
  for (unsigned v = 0; v < n; v++) {
    adj[(size_t)v * w + v / 64u] |= UINT64_C(1) << (v % 64u);
    for (unsigned j = 0; j < w; j++)
      for (uint64_t m = adj[(size_t)v * w + j]; m; m &= m - 1) {
        unsigned u = j * 64u + (unsigned)__builtin_ctzll(m);
        adj[(size_t)u * w + v / 64u] |= UINT64_C(1) << (v % 64u);
      }
  }

  unsigned used_slots = a->var_slots;
  slot_cap = 64u;
  while (slot_cap < used_slots + 16u) slot_cap *= 2u;
  slot_occ = calloc((size_t)slot_cap * w, sizeof *slot_occ);
  if (!slot_occ) goto done;

  for (unsigned v = 0; v < n; v++) {
    if (a->var_reg[v] >= 0) { a->var_slot[v] = -1; continue; }
    unsigned nslots = f->vars[v].type == AIR_SVEC ? (air_var_vec_bytes(&f->vars[v]) >> 3) : 1u;
    if (!nslots) nslots = 1u;
    int entry_live = (in[v / 64u] & (UINT64_C(1) << (v % 64u))) != 0;
    unsigned s;
    if (entry_live || !touched[v]) {
      /* Entry live-in or unreferenced slots get dedicated unshared homes. */
      s = (used_slots + nslots - 1u) & ~(nslots - 1u);
    } else {
      for (s = a->var_slots;; s++) {
        if (s & (nslots - 1u)) continue;
        if (s + nslots > used_slots) break;
        int clash = 0;
        for (unsigned d = 0; d < nslots && !clash; d++) {
          const uint64_t *occ = slot_occ + (size_t)(s + d) * w;
          const uint64_t *av = adj + (size_t)v * w;
          for (unsigned j = 0; j < w; j++)
            if (occ[j] & av[j]) { clash = 1; break; }
        }
        if (!clash) break;
      }
    }
    if (s + nslots > slot_cap) {
      unsigned ncap = slot_cap;
      while (ncap < s + nslots) ncap *= 2u;
      uint64_t *ns = realloc(slot_occ, (size_t)ncap * w * sizeof *ns);
      if (!ns) goto done;
      memset(ns + (size_t)slot_cap * w, 0, (size_t)(ncap - slot_cap) * w * sizeof *ns);
      slot_occ = ns;
      slot_cap = ncap;
    }
    a->var_slot[v] = (int)s;
    if (s + nslots > used_slots) used_slots = s + nslots;
    if (entry_live || !touched[v]) {
      /* Block any other variable from sharing this dedicated slot. */
      for (unsigned d = 0; d < nslots; d++)
        memset(slot_occ + (size_t)(s + d) * w, 0xff, w * sizeof *slot_occ);
    } else {
      for (unsigned d = 0; d < nslots; d++)
        slot_occ[(size_t)(s + d) * w + v / 64u] |= UINT64_C(1) << (v % 64u);
    }
  }
  a->var_slots = used_slots;
  ok = 1;
done:
  free(slot_occ);
  free(touched);
  free(targets);
  free(tmp);
  free(adj);
  free(sets);
  return ok;
}
