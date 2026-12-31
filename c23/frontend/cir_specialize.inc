/* Bounded intra-TU constant specialization & readonly scalar data folding.
 * Runs in prepare_cir_for_air() right before cir_inline_module() so folded
 * constants and specialized clones simplify before inlining, SROA, and AIR.
 *
 * Sub-pass A: Fold non-volatile/non-atomic integer CIR_LOADs from TU-internal
 *             readonly CirData with no relocations (e.g. static const scalars
 *             and small constant tables).
 * Sub-pass B: All-callers private constant argument propagation for non-escaped
 *             internal functions (zero code-size growth).
 * Sub-pass C: Budgeted cloning of small non-escaped internal functions at call
 *             sites passing distinct integer constants to parameters that
 *             control branches, switches, selects, shifts, or divisions. */

enum {
  CIR_SPEC_MAX_PARAMS = 16, CIR_SPEC_MAX_CLONE_PARAMS = 12,
  CIR_SPEC_MAX_CLONE_BLOCKS = 32, CIR_SPEC_MAX_CLONE_INSTS = 256,
  CIR_SPEC_MAX_CLONE_IDS = 512, CIR_SPEC_MAX_PER_FN = 4,
  CIR_SPEC_MAX_CLONES_TU = 8, CIR_SPEC_MAX_INSTS_TU = 1024,
  CIR_SPEC_MAX_DATA_BYTES = 64,
};

static bool cir_spec_int_type(CirType t) {
  return t.kind == CIR_INT
      && !(t.flags &(CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
  t.bits > 0 && t.bits <= 64 && t.size > 0 && t.size <= 8;
}

static uint64_t cir_spec_norm(uint64_t v, CirType t) {
  if (t.flags & CIR_BOOL) return v != 0 ? 1ULL : 0ULL;
  if (t.bits >= 64) return v;
  uint64_t mask = (UINT64_C(1) << t.bits) - 1ULL;
  v &= mask;
  if (!(t.flags & CIR_UNSIGNED)) {
    uint64_t sign = UINT64_C(1) << (t.bits - 1u);
    if (v & sign) v |= ~mask;
  }
  return v;
}

static bool cir_spec_same_int_type(CirType a, CirType b) {
  return cir_spec_int_type(a) && cir_spec_int_type(b) &&
  a.bits == b.bits && a.size == b.size &&
  (a.flags &(CIR_UNSIGNED | CIR_BOOL)) == (b.flags &(CIR_UNSIGNED | CIR_BOOL));
}

#include "cir_cfg_edit.inc"

#include "cir_specialize_fold.inc"
#include "cir_specialize_memory.inc"
#include "cir_specialize_clone.inc"
#ifndef AIR_EXPERIMENTAL_C_OUTPUT_INLINE
#  define AIR_EXPERIMENTAL_C_OUTPUT_INLINE 1
#endif
#if AIR_EXPERIMENTAL_C_OUTPUT_INLINE
static bool cir_output_inline(CirModule *, const CirSpecCalls *, size_t, bool *);
#endif
static bool cir_specialize_module(CirModule *m, bool **touched_io
#if AIR_EXPERIMENTAL_C_OUTPUT_INLINE
                                  , const CirOptions *options
#endif
) {
  if (!m || !m->len) return false;
  bool *touched = touched_io ? *touched_io : NULL;
  bool any = false;
  unsigned nfolded_data = 0, nprop_params = 0, nclones = 0,
      nrewritten_calls = 0;

  /* Sub-pass A: readonly internal scalar CirData folding. */
  any |= cir_spec_fold_readonly_data(m, touched, &nfolded_data);

  /* Lower dense constant-return switches (e.g. air_arity) to readonly LUTs
   * before inlining so they execute branchlessly and inline cleanly. */
  any |= cir_spec_switch_to_lut(m, touched);

  /* Fold constant branches/switches in small internal functions (e.g. endianness
   * or sizeof guards) and prune dead blocks before the inliner screens them. */
  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *f = m->fns[fi];
    if (!f || !f->internal || f->noipa || f->len < 2 || f->len > 32 ||
        !f->next_id || f->next_id > 512)
    continue;
    if (cir_spec_fold_fn(f)) {
      any = true;
      if (touched && fi < m->len) touched[fi] = true;
    }
  }

  size_t orig_len = m->len;
  if (orig_len < 2) goto trace;

  size_t hcap = 16;
  while (hcap < orig_len * 2u) hcap *= 2u;
  int *htab = malloc(hcap * sizeof *htab);
  uint8_t *escaped = calloc(orig_len, 1);
  if (!htab || !escaped) {
    free(htab);
    free(escaped);
    goto trace;
  }
  for (size_t i = 0; i < hcap; i++) htab[i] = -1;

  unsigned nelig = 0;
  for (size_t fi = 0; fi < orig_len; fi++) {
    const CirFn *f = m->fns[fi];
    if (!f || !f->name || !f->internal || f->weak || f->noipa || f->retain ||
        f->variadic || f->ms_abi || f->gnu_setjmp || f->section || !f->len ||
        !f->nparams || f->nparams > CIR_SPEC_MAX_PARAMS) {
      escaped[fi] = 1;
      continue;
    }
    cir_name_index_insert(htab,hcap,f->name,(int)fi);
    nelig++;
  }
  if (!nelig) {
    free(htab);
    free(escaped);
    goto trace;
  }

  /* Mark any private function whose address escapes or is referenced outside
   * matching private direct calls. */
  for (size_t d = 0; d < m->ndata; d++) {
    for (size_t r = 0; r < m->data[d].nrelocs; r++) {
      int idx = cir_name_index_lookup(m, htab, hcap, m->data[d].relocs[r].symbol);
      if (idx >= 0) escaped[idx] = 1;
      idx = cir_name_index_lookup(m, htab, hcap, m->data[d].relocs[r].subtract);
      if (idx >= 0) escaped[idx] = 1;
    }
  }
  for (size_t l = 0; l < m->nlinks; l++) {
    int idx = cir_name_index_lookup(m, htab, hcap, m->links[l].name);
    if (idx >= 0) escaped[idx] = 1;
    idx = cir_name_index_lookup(m, htab, hcap, m->links[l].target);
    if (idx >= 0) escaped[idx] = 1;
  }
  CirSpecCalls *calls = fe_alloc((orig_len + CIR_SPEC_MAX_CLONES_TU) * sizeof *calls);
  for (size_t fi = 0; fi < orig_len; fi++) {
    const CirFn *caller = m->fns[fi];
    if (!caller) continue;
    for (size_t b = 0; b < caller->len; b++) {
      const CirBlock *bb = &caller->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if ((i->op == CIR_SYMBOL || i->op == CIR_TLS_ADDR) && i->sym) {
          int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
          if (idx >= 0) escaped[idx] = 1;
        } else if (i->op == CIR_ASM && i->asm_data) {
          for (size_t op = 0; op < i->asm_data->nops; op++) {
            int idx = cir_name_index_lookup(m, htab, hcap, i->asm_data->ops[op].symbol);
            if (idx >= 0) escaped[idx] = 1;
          }
        } else if (i->op == CIR_CALL && i->sym) {
          int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
          if (idx < 0 || escaped[idx]) continue;
          if (!cir_spec_call_matches_fn(i, m->fns[idx])) escaped[idx] = 1;
          else if (caller->next_id) cir_spec_record(&calls[fi], &bb->inst[k], b, idx);
        }
      }
    }
  }

  /* A later reference may have disqualified an earlier direct call. */
  for (size_t fi = 0; fi < orig_len; fi++) {
    CirSpecCalls *c = &calls[fi];
    size_t out = 0;
    for (size_t j = 0; j < c->len; j++) {
      if (escaped[c->sites[j].target]) continue;
      if (out != j) c->sites[out] = c->sites[j];
      out++;
    }
    c->len = out;
    cir_spec_refresh(m, fi, c);
  }

  /* Sub-pass B: All-callers constant argument propagation (up to 2 rounds). */
  uint8_t(*pstate)[CIR_SPEC_MAX_PARAMS] = calloc(orig_len, sizeof *pstate);
  uint64_t(*pval)[CIR_SPEC_MAX_PARAMS] = calloc(orig_len, sizeof *pval);
  unsigned *ncalls = calloc(orig_len, sizeof *ncalls);
  if (pstate && pval && ncalls) {
    for (unsigned round = 0; round < 2; round++) {
      memset(pstate, 0, orig_len * sizeof *pstate);
      memset(ncalls, 0, orig_len * sizeof *ncalls);
      for (size_t fi = 0; fi < orig_len; fi++) {
        for (size_t j = 0; j < calls[fi].len; j++) {
          const CirSpecSite *site = &calls[fi].sites[j];
          int idx = site->target;
          const CirFn *callee = m->fns[idx];
          if ((size_t)idx != fi) ncalls[idx]++;
          for (size_t p = 0; p < callee->nparams; p++) {
            if (!cir_spec_int_type(callee->params[p])) {
              pstate[idx][p] = 2;
              continue;
            }
            if (site->forwarded & (1u << p)) continue;
            if (!(site->known & (1u << p))) pstate[idx][p] = 2;
            else if (!pstate[idx][p]) {
              pstate[idx][p] = 1;
              pval[idx][p] = site->vals[p];
            } else if (pval[idx][p] != site->vals[p]) pstate[idx][p] = 2;
          }
        }
      }

      bool round_changed = false;
      for (size_t fi = 0; fi < orig_len; fi++) {
        if (escaped[fi] || !ncalls[fi]) continue;
        CirFn *f = m->fns[fi];
        uint32_t pmask = 0;
        for (size_t p = 0; p < f->nparams; p++)
        if (pstate[fi][p] == 1) pmask |= 1u << (unsigned)p;
        if (!pmask) continue;
        bool fn_ch = false;
        for (size_t b = 0; b < f->len; b++) {
          CirBlock *bb = &f->blocks[b];
          for (size_t k = 0; k < bb->len; k++) {
            CirInst *i = &bb->inst[k];
            if (i->op == CIR_PARAM && i->imm < f->nparams &&
                (pmask & (1u << (unsigned)i->imm))) {
              CirInst rep = {
                .loc = i->loc, .type = i->type, .id = i->id,
                .op = CIR_CONST, .imm = pval[fi][i->imm], .hi = 0
              };
              *i = rep;
              fn_ch = true;
            }
          }
        }
        if (fn_ch) {
          cir_spec_fold_fn(f);
          /* Folding may prune unreachable blocks or merge/reallocate block
           * instruction arrays via cir_spec_prune_cfg(), invalidating cached
           * CirInst* pointers and block indices in calls[fi]. */
          if (calls[fi].len) {
            cir_spec_rescan_caller(m, fi, htab, hcap, escaped, &calls[fi]);
            cir_spec_refresh(m, fi, &calls[fi]);
          }
          if (touched) touched[fi] = true;
          nprop_params += (unsigned)__builtin_popcount(pmask);
          round_changed = true;
          any = true;
        }
      }
      if (!round_changed) break;
    }
  }
  free(pstate);
  free(pval);
  free(ncalls);

  /* Sub-pass C: Selective constant-argument cloning for branch-controlling
   * parameters of small non-escaped private functions. */
  uint32_t *sens = calloc(orig_len, sizeof *sens);
  unsigned *fn_insts = calloc(orig_len, sizeof *fn_insts);
  CirSpecVariant(*vars)[CIR_SPEC_MAX_PER_FN] = calloc(orig_len, sizeof *vars);
  uint8_t *nvars = calloc(orig_len, 1);
  if (sens && fn_insts && vars && nvars) {
    unsigned ncands = 0;
    for (size_t fi = 0; fi < orig_len; fi++) {
      if (escaped[fi]) continue;
      if (!cir_spec_cloneable(m->fns[fi], &fn_insts[fi])) continue;
      sens[fi] = cir_spec_sensitive_params(m->fns[fi]);
      if (sens[fi]) ncands++;
    }
    if (ncands) {
      /* Gather distinct constant-argument tuples at all call sites, weighted by
       * caller loop nesting depth and source heat so hot call paths win budget. */
      for (size_t fi = 0; fi < orig_len; fi++) {
        const CirFn *caller = m->fns[fi];
        if (!calls[fi].len || caller->source_heat == FE_HEAT_COLD) continue;
        uint8_t *bdepth = NULL;
        unsigned heat_mul = caller->source_heat == FE_HEAT_HOT ? 4u : 1u;
        for (size_t j = 0; j < calls[fi].len; j++) {
          const CirSpecSite *site = &calls[fi].sites[j];
          int idx = site->target;
          uint32_t mask = site->known & sens[idx];
          if (!mask || (size_t)idx == fi) continue;
          if (!bdepth) {
            bdepth = fe_alloc(caller->len);
            cir_spec_block_depths(caller, bdepth);
          }
          unsigned depth = bdepth[site->block];
          unsigned site_w = (1u << (depth > 3u ? 3u : depth)) * heat_mul;
          const CirFn *callee = m->fns[idx];
          const uint64_t *vals = site->vals;
          bool found = false;
          for (unsigned v = 0; v < nvars[idx]; v++) {
            if (cir_spec_variant_matches(&vars[idx][v],mask,vals,callee->nparams)) {
              vars[idx][v].count++;
              vars[idx][v].hot_weight += site_w;
              found = true;
              break;
            }
          }
          if (!found && nvars[idx] < CIR_SPEC_MAX_PER_FN) {
            CirSpecVariant *sv = &vars[idx][nvars[idx]++];
            sv->mask = mask;
            memcpy(sv->vals, vals, sizeof sv->vals);
            sv->count = 1;
            sv->hot_weight = site_w;
            sv->clone_name = NULL;
          }
        }
        free(bdepth);
      }

      /* Prioritize hottest call-path specializations under the per-TU budget,
       * skipping cold single-site clones of medium/large straight-line helpers
       * while crediting callees that themselves contain a loop. */
      typedef struct {
        size_t fi;
        unsigned v;
        unsigned score;
      } SpecPick;
      SpecPick picks[128];
      unsigned npicks = 0;
      for (size_t fi = 0; fi < orig_len && npicks < 128; fi++) {
        if (!nvars[fi]) continue;
        uint8_t cdepth[CIR_SPEC_MAX_CLONE_BLOCKS];
        cir_spec_block_depths(m->fns[fi], cdepth);
        unsigned callee_loop = 0;
        for (size_t cb = 0; cb < m->fns[fi]->len; cb++)
        if (cdepth[cb] > callee_loop) callee_loop = cdepth[cb];
        unsigned callee_mul = callee_loop ? 4u : 1u;
        for (unsigned v = 0; v < nvars[fi] && npicks < 128; v++) {
          unsigned hw = vars[fi][v].hot_weight * callee_mul;
          if (hw < 2u && fn_insts[fi] > 48u) continue;
          unsigned sc = hw * 64u / (fn_insts[fi] + 16u);
          if (!sc) sc = 1u;
          picks[npicks++] = (SpecPick){fi, v, sc};
        }
      }
      for (unsigned a = 0; a < npicks; a++) {
        unsigned best = a;
        for (unsigned b = a + 1; b < npicks; b++)
        if (picks[b].score > picks[best].score) best = b;
        if (best != a) {
          SpecPick t = picks[a];
          picks[a] = picks[best];
          picks[best] = t;
        }
      }
      unsigned cloned_insts = 0, serial = 0;
      for (unsigned pi = 0; pi < npicks && nclones < CIR_SPEC_MAX_CLONES_TU; pi++) {
        size_t fi = picks[pi].fi;
        unsigned v = picks[pi].v;
        if (cloned_insts + fn_insts[fi] > CIR_SPEC_MAX_INSTS_TU) continue;
        const CirFn *src = m->fns[fi];
        CirFn *cl = cir_spec_clone_fn(m, src, serial++, vars[fi][v].mask, vars[fi][v].vals);
        if (!cl) break;
        vars[fi][v].clone_name = cl->name;
        cloned_insts += fn_insts[fi];
        nclones++;
        any = true;
      }

      if (nclones) {
        /* Grow touched[] to cover the newly appended clones. */
        if (touched_io && *touched_io && m->len > orig_len) {
          bool *nt = realloc(*touched_io, m->len * sizeof *nt);
          if (nt) {
            for (size_t j = orig_len; j < m->len; j++) nt[j] = true;
            *touched_io = nt;
            touched = nt;
          } else {
            free(*touched_io);
            *touched_io = NULL;
            touched = NULL;
          }
        }
        /* Rewrite matching direct call sites across the module (including
         * recursive self-calls inside the newly created clones). */
        for (size_t fi = 0; fi < m->len; fi++) {
          CirFn *caller = m->fns[fi];
          if (fi >= orig_len) {
            for (size_t b = 0; b < caller->len; b++) {
              CirBlock *bb = &caller->blocks[b];
              for (size_t k = 0; k < bb->len; k++) {
                CirInst *i = &bb->inst[k];
                if (i->op != CIR_CALL || !i->sym) continue;
                int idx = cir_name_index_lookup(m, htab, hcap, i->sym);
                if (idx >= 0 && nvars[idx]) cir_spec_record(&calls[fi], i, b, idx);
              }
            }
            cir_spec_refresh(m, fi, &calls[fi]);
          }
          bool caller_ch = false;
          for (size_t j = 0; j < calls[fi].len; j++) {
            CirSpecSite *site = &calls[fi].sites[j];
            int idx = site->target;
            uint32_t mask = site->known & sens[idx];
            if (!mask) continue;
            for (unsigned v = 0; v < nvars[idx]; v++) {
              CirSpecVariant *sv = &vars[idx][v];
              if (sv->clone_name &&
                  cir_spec_variant_matches(sv, mask, site->vals, m->fns[idx]->nparams)) {
                site->call->sym = sv->clone_name;
                caller_ch = true;
                nrewritten_calls++;
                break;
              }
            }
          }
          if (caller_ch && touched && fi < m->len) touched[fi] = true;
        }
      }
    }
  }
#if AIR_EXPERIMENTAL_C_OUTPUT_INLINE
  /* Last consumer of the original direct-site index. A splice invalidates
   * the site pointers for its caller. Never revisit them for cloning. */
  const char *output_inline = getenv("AIR_C23_OUTPUT_INLINE");
  if ((output_inline?!strcmp(output_inline,"1"):air_features_test(&options->features,AIR_OPT_FEATURE_C_OUTPUT_INLINE)) &&
      options->features_valid && !options->debug_input && !options->pgo_gen_path &&
      !options->pgo_use_path && !m->kernel_image && !m->llvm_source_name)
  any |= cir_output_inline(m, calls, orig_len, touched);
#endif
  for (size_t fi = 0; fi < m->len; fi++) free(calls[fi].sites);
  free(calls);
  free(sens);
  free(fn_insts);
  free(vars);
  free(nvars);
  free(htab);
  free(escaped);

  trace :
  {
    static int spec_trace = -1;
    if (spec_trace < 0) spec_trace = getenv("AIR_SPEC_TRACE") != NULL;
    if (any && spec_trace)
    fprintf(stderr, "AIR_SPEC_TRACE data=%u prop_params=%u clones=%u sites=%u\n",
              nfolded_data, nprop_params, nclones, nrewritten_calls);
  }
  return any;
}
