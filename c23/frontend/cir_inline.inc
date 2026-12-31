/* Strictly costed intra-TU CIR CFG inliner, run right before cir_sroa_module()
 * and scoped_mem2reg so inlined callee locals promote directly to SSA registers.
 *
 * Targets small internal (static / static inline / always_inline) helpers that
 * AST expression-inlining skips (e.g. refcount/stackref/freelist fast/slow
 * helpers with guarded slow-path calls, memcpy-based unaligned loads/stores,
 * bitfield/hash helpers, small multi-block/switch helpers) while capping
 * per-caller and whole-TU growth to avoid I-cache bloat. */

enum {
  CIR_INLINE_MAX_INSTS = 352, CIR_INLINE_HINT_INSTS = 288,
  CIR_INLINE_LEAF_INSTS = 56, CIR_INLINE_MAX_BLOCKS = 64,
  CIR_INLINE_MAX_IDS = 352, CIR_INLINE_MAX_HOME = 64,
  CIR_INLINE_MAX_PARAMS = 16, CIR_INLINE_MAX_CALLER_GROWTH = 512,
  CIR_INLINE_MAX_CALLER_INSTS = 16384, CIR_INLINE_MAX_CALLER_BLOCKS = 1024,
  CIR_INLINE_LEAF_CALLER_INSTS = 32768, CIR_INLINE_LEAF_CALLER_BLOCKS = 1024,
  CIR_INLINE_MAX_MULTI_PER_CALLER = 20, CIR_INLINE_MAX_TOTAL_PER_CALLER = 64,
  CIR_INLINE_MAX_STRAIGHT_AGG_SITES = 128,
  CIR_INLINE_MAX_LEAF_PER_CALLER = 2048,
  /* A huge dispatch function has many short, disjoint paths. Admit only
   * small private leaves and separately bounded conditional record helpers. */
  CIR_INLINE_DISPATCH_BLOCKS = 16384, CIR_INLINE_DISPATCH_INSTS = 163840,
  CIR_INLINE_MAX_CALLER_IDS = 262144, CIR_INLINE_DISPATCH_GROWTH = 12288,
  CIR_INLINE_DISPATCH_SITES = 768, CIR_INLINE_DISPATCH_BRANCH_SITES = 96,
  CIR_INLINE_DISPATCH_BRANCH_GROWTH = 4096,
  CIR_INLINE_DISPATCH_GUARD_SITES = 320,
  CIR_INLINE_DISPATCH_GUARD_GROWTH = 16384, CIR_INLINE_DISPATCH_LOOP_SITES = 16,
  /* Bounded budgets for inline-hinted / hot-loop fast/slow guarded-call
   * helpers and whole-TU growth so giant dispatchers get refcount/freelist
   * helpers inlined without unbounded .text bloat. */
  CIR_INLINE_HINT_NORMAL_BLOCKS = 2048, CIR_INLINE_HINT_NORMAL_SITES = 256,
  CIR_INLINE_HINT_NORMAL_GROWTH = 8192, CIR_INLINE_HINT_DISPATCH_SITES = 1024,
  CIR_INLINE_HINT_DISPATCH_GROWTH = 49152, CIR_INLINE_MAX_TU_GROWTH = 131072,
  CIR_INLINE_MAX_POOL_LOCALS = 8, CIR_INLINE_POOL_SLOTS = 16,
  CIR_INLINE_POOL_THRESHOLD = 4,
  /* Single-caller non-escaped static functions inline with zero net TU
   * code-size growth (original definition is DCE'd), subject to bounded
   * caller caps so compile time never regresses. */
  CIR_INLINE_SINGLE_MAX_INSTS = 2048, CIR_INLINE_SINGLE_MAX_BLOCKS = 256,
  CIR_INLINE_SINGLE_MAX_IDS = 1600, CIR_INLINE_SINGLE_MAX_CALLS = 96,
  CIR_INLINE_SINGLE_MAX_HOME = 256, CIR_INLINE_SINGLE_CALLER_BLOCKS = 1024,
  CIR_INLINE_SINGLE_CALLER_INSTS = 8192, CIR_INLINE_SINGLE_CALLER_IDS = 32768,
};

_Static_assert (CIR_INLINE_MAX_IDS <= UINT16_MAX && CIR_INLINE_MAX_INSTS <= UINT16_MAX,
               "aggregate copy indices must fit in CirInlineInfo");
_Static_assert (CIR_INLINE_MAX_BLOCKS <= 64,
               "CFG bitmasks in cir_inline_screen use uint64_t");

typedef struct {
  const CirFn *fn;
  unsigned total_insts;
  unsigned eff_insts;
  unsigned nlocals;
  unsigned nreturns;
  unsigned ncalls;
  bool eligible;
  bool single_caller;
  bool non_internal;
  bool single_block_leaf;
  bool tiny_guard_call;
  bool small_loop_hint;
  bool has_backedge;
  bool has_indirect_call;
  bool agg_result, aggregate;
  CirId direct_ret_local;
  uint16_t param_mutated;
  /* Indices fit in uint16_t under the bounded callee screen. */
  uint16_t alias_local[CIR_INLINE_MAX_PARAMS];
  uint16_t alias_copy_pos[CIR_INLINE_MAX_PARAMS];
  /* Read-only scalar/pointer parameter homes (`local = LOCAL; STORE(local, param)`
   * read only via matching `LOAD(local)`): elided during inlining so caller `&x`
   * arguments do not lose `private_bytes` when stored into a dead param home. */
  uint16_t scalar_alias_local[CIR_INLINE_MAX_PARAMS];
  uint16_t scalar_alias_pos[CIR_INLINE_MAX_PARAMS];
  /* Single-store non-escaping scalar temporaries: elided completely to pure
   * SSA values so inlined helpers allocate zero unnecessary CIR_LOCAL slots. */
  uint8_t nsdef;
  uint16_t sdef_local[CIR_INLINE_MAX_PARAMS];
  uint16_t sdef_val[CIR_INLINE_MAX_PARAMS];
  uint16_t sdef_block[CIR_INLINE_MAX_PARAMS];
  uint16_t sdef_pos[CIR_INLINE_MAX_PARAMS];
  /* Multi-store non-escaping scalar locals defined before read in block 0 of a
   * multi-block callee: safe to pool across disjoint same-depth call sites. */
  uint8_t npool_locals;
  uint16_t pool_local[CIR_INLINE_MAX_POOL_LOCALS];
  CirType pool_type[CIR_INLINE_MAX_POOL_LOCALS];
} CirInlineInfo;

typedef struct {
  CirType ty;
  CirId local;
  uint8_t depth;
  bool is_ret;
} CirInlinePoolSlot;

typedef struct {
  CirInlinePoolSlot slots[CIR_INLINE_POOL_SLOTS];
  unsigned count;
  unsigned fresh_ret;
  unsigned fresh_local;
  bool aggressive_pool;
} CirInlinePool;

#include "cir_inline_screen.inc"
#include "cir_inline_clone.inc"
#include "cir_inline_cfg.inc"
#include "cir_inline_pieces.inc"

/* Single O(N) pass over module `m` to count direct call sites and detect
 * address-taken / recursive / inline-asm references per internal function. */
static void cir_inline_count_refs(const CirModule *m, const int *all_htab, size_t hcap,
                                  uint32_t *call_sites, uint32_t *global_sites,
                                  uint8_t *addr_taken, uint8_t *self_rec,
                                  uint8_t *has_asm_or_label, uint8_t *has_tiny_wrapper) {
  if (m->file_asm.len) {
    memset(addr_taken, 1, m->len);
    return;
  }
  for (size_t d = 0; d < m->ndata; d++) {
    for (size_t r = 0; r < m->data[d].nrelocs; r++) {
      int idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].symbol);
      if (idx >= 0) addr_taken[idx] = 1;
      idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].subtract);
      if (idx >= 0) addr_taken[idx] = 1;
    }
  }
  for (size_t l = 0; l < m->nlinks; l++) {
    int idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].name);
    if (idx >= 0) addr_taken[idx] = 1;
    idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].target);
    if (idx >= 0) addr_taken[idx] = 1;
  }
  bool any_nonempty_asm = false;
  for (size_t fi = 0; fi < m->len; fi++) {
    const CirFn *fn = m->fns[fi];
    if (!fn) continue;
    if (!fn->internal || fn->weak || fn->retain || fn->section ||
        fn->noipa || fn->noinline)
    addr_taken[fi] = 1;
    bool caller_is_tiny_wrap = (fn->len == 1 && fn->blocks[0].len <= 16);
    for (size_t b = 0; b < fn->len; b++) {
      const CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_LABEL_MARK) {
          has_asm_or_label[fi] = 1;
        } else if ((i->op == CIR_SYMBOL || i->op == CIR_TLS_ADDR) && i->sym) {
          int idx = cir_name_index_lookup(m, all_htab, hcap, i->sym);
          if (idx >= 0) addr_taken[idx] = 1;
        } else if (i->op == CIR_ASM && i->asm_data) {
          if (i->asm_data->text && *i->asm_data->text) {
            has_asm_or_label[fi] = 1;
            any_nonempty_asm = true;
          }
          for (size_t op = 0; op < i->asm_data->nops; op++) {
            int idx = cir_name_index_lookup(m, all_htab, hcap, i->asm_data->ops[op].symbol);
            if (idx >= 0) addr_taken[idx] = 1;
          }
        } else if (i->op == CIR_CALL && i->sym) {
          int idx = cir_name_index_lookup(m, all_htab, hcap, i->sym);
          if (idx < 0) continue;
          if ((size_t)idx == fi) {
            self_rec[idx] = 1;
            addr_taken[idx] = 1;
            continue;
          }
          const CirFn *callee = m->fns[idx];
          bool sig_ok = cir_private_direct_call(i) && !i->a && !i->b &&
          !(i->call_flags &(CIR_CALL_VARIADIC | CIR_CALL_MS_ABI |
                            CIR_CALL_RETURNS_TWICE |
                            CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)) &&
          cir_type_identical(callee->result, i->type) &&
          (callee->result.kind == CIR_VOID || i->id) &&
          callee->nparams == cir_nargs(i);
          if (sig_ok && callee->nparams) {
            const CirType *at = cir_arg_types(i);
            for (size_t p = 0; p < callee->nparams; p++)
            if (!at || !cir_type_identical(callee->params[p], at[p])) {
              sig_ok = false;
              break;
            }
          }
          if (sig_ok) {
            call_sites[idx]++;
            if (caller_is_tiny_wrap) has_tiny_wrapper[idx] = 1;
          } else {
            addr_taken[idx] = 1;
            if (!callee->internal && !i->a && !i->b &&
                !(i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI |
                                   CIR_CALL_RETURNS_TWICE |
                                   CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)))
            global_sites[idx]++;
          }
        }
      }
    }
  }
  if (any_nonempty_asm) {
    /* Conservatively mark any static symbol spelled inside non-empty inline asm. */
    for (size_t fi = 0; fi < m->len; fi++) {
      const CirFn *fn = m->fns[fi];
      if (!fn || !has_asm_or_label[fi]) continue;
      for (size_t b = 0; b < fn->len; b++) {
        const CirBlock *bb = &fn->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (i->op != CIR_ASM || !i->asm_data || !i->asm_data->text || !*i->asm_data->text)
          continue;
          const char *txt = i->asm_data->text;
          for (size_t t = 0; t < m->len; t++) {
            if (!addr_taken[t] && m->fns[t] && m->fns[t]->name &&
                strstr(txt, m->fns[t]->name))
            addr_taken[t] = 1;
          }
        }
      }
    }
  }
}

/* Remove internal functions that were inlined at least once and now have zero
 * remaining references from any live root (external/non-inlined/asm/data/link). */
static unsigned cir_inline_dce_dead_statics(CirModule *m, bool *touched,
                                            const int *all_htab, size_t hcap,
                                            const uint8_t *was_inlined,
                                            const uint8_t *has_asm_or_label) {
  if (!m || !m->len || m->file_asm.len) return 0;
  bool any_cand = false;
  for (size_t fi = 0; fi < m->len; fi++) {
    const CirFn *f = m->fns[fi];
    if (was_inlined[fi] && f && f->internal && !f->weak && !f->retain &&
        !f->section && !f->noipa && !f->noinline && !has_asm_or_label[fi]) {
      any_cand = true;
      break;
    }
  }
  if (!any_cand) return 0;

  uint8_t *keep = calloc(m->len, 1);
  size_t *q = malloc(m->len * sizeof *q);
  if (!keep || !q) {
    free(keep);
    free(q);
    return 0;
  }
  size_t qh = 0, qt = 0;

  for (size_t fi = 0; fi < m->len; fi++) {
    const CirFn *f = m->fns[fi];
    if (!was_inlined[fi] || !f || !f->internal || f->weak || f->retain ||
        f->section || f->noipa || f->noinline || has_asm_or_label[fi] ||
        (f->name && strstr(f->name, "__air_spec_"))) {
      keep[fi] = 1;
      q[qt++] = fi;
    }
  }
  for (size_t d = 0; d < m->ndata; d++) {
    for (size_t r = 0; r < m->data[d].nrelocs; r++) {
      int idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].symbol);
      if (idx >= 0 && !keep[idx]) {
        keep[idx] = 1;
        q[qt++] = (size_t)idx;
      }
      idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].subtract);
      if (idx >= 0 && !keep[idx]) {
        keep[idx] = 1;
        q[qt++] = (size_t)idx;
      }
    }
  }
  for (size_t l = 0; l < m->nlinks; l++) {
    int idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].name);
    if (idx >= 0 && !keep[idx]) {
      keep[idx] = 1;
      q[qt++] = (size_t)idx;
    }
    idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].target);
    if (idx >= 0 && !keep[idx]) {
      keep[idx] = 1;
      q[qt++] = (size_t)idx;
    }
  }

  while (qh < qt) {
    const CirFn *fn = m->fns[q[qh++]];
    if (!fn) continue;
    for (size_t b = 0; b < fn->len; b++) {
      const CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        const char *sym = cir_symbol(i);
        if (sym) {
          int idx = cir_name_index_lookup(m, all_htab, hcap, sym);
          if (idx >= 0 && !keep[idx]) {
            keep[idx] = 1;
            q[qt++] = (size_t)idx;
          }
        }
        if (i->op == CIR_ASM && i->asm_data) {
          for (size_t op = 0; op < i->asm_data->nops; op++) {
            int idx = cir_name_index_lookup(m, all_htab, hcap, i->asm_data->ops[op].symbol);
            if (idx >= 0 && !keep[idx]) {
              keep[idx] = 1;
              q[qt++] = (size_t)idx;
            }
          }
          if (i->asm_data->text && *i->asm_data->text) {
            for (size_t t = 0; t < m->len; t++) {
              if (!keep[t] && m->fns[t] && m->fns[t]->name &&
                  strstr(i->asm_data->text, m->fns[t]->name)) {
                keep[t] = 1;
                q[qt++] = t;
              }
            }
          }
        }
      }
    }
  }

  unsigned dropped = 0;
  size_t out = 0;
  for (size_t fi = 0; fi < m->len; fi++) {
    if (!keep[fi]) {
      dropped++;
      continue;
    }
    if (out != fi) {
      m->fns[out] = m->fns[fi];
      if (touched) touched[out] = touched[fi];
    }
    out++;
  }
  m->len = out;
  free(keep);
  free(q);
  return dropped;
}

static bool cir_inline_module(CirModule *m, bool *touched, bool dispatch_leaves,
                              bool join_splices, unsigned ptr_bits,
                              bool allow_local_global) {
  if (!m || m->len < 2) return false;
  CirInlineInfo *info = calloc(m->len, sizeof *info);
  if (!info) return false;

  /* Open-addressed hash tables:
   * - htab: eligible internal (and non-interposable local global) callees
   * - all_htab: all functions defined in m (for refcount, devirt, and DCE) */
  size_t hcap = 16;
  while (hcap < m->len * 2) hcap *= 2;
  int *htab = malloc(hcap * sizeof *htab);
  int *all_htab = malloc(hcap * sizeof *all_htab);
  uint32_t *call_sites = calloc(m->len, sizeof *call_sites);
  uint32_t *global_sites = calloc(m->len, sizeof *global_sites);
  uint32_t *rem_sites = calloc(m->len, sizeof *rem_sites);
  uint8_t *addr_taken = calloc(m->len, 1);
  uint8_t *self_rec = calloc(m->len, 1);
  uint8_t *has_asm_or_label = calloc(m->len, 1);
  uint8_t *has_tiny_wrapper = calloc(m->len, 1);
  uint8_t *local_global_ok = calloc(m->len, 1);
  uint8_t *was_inlined = calloc(m->len, 1);
  uint8_t *dead_callee = calloc(m->len, 1);
  if (!htab || !all_htab || !call_sites || !global_sites || !rem_sites ||
      !addr_taken || !self_rec || !has_asm_or_label || !has_tiny_wrapper ||
      !local_global_ok || !was_inlined || !dead_callee) {
    free(htab);
    free(all_htab);
    free(info);
    free(call_sites);
    free(global_sites);
    free(rem_sites);
    free(addr_taken);
    free(self_rec);
    free(has_asm_or_label);
    free(has_tiny_wrapper);
    free(local_global_ok);
    free(was_inlined);
    free(dead_callee);
    return false;
  }
  for (size_t i = 0; i < hcap; i++) htab[i] = all_htab[i] = -1;
  for (size_t f = 0; f < m->len; f++) {
    if (m->fns[f] && m->fns[f]->name)
    cir_name_index_insert(all_htab, hcap, m->fns[f]->name, (int)f);
  }
  cir_inline_count_refs(m, all_htab, hcap, call_sites, global_sites, addr_taken,
                        self_rec, has_asm_or_label, has_tiny_wrapper);
  memcpy(rem_sites, call_sites, m->len * sizeof *rem_sites);
  if (allow_local_global && !m->file_asm.len) {
    for (size_t f = 0; f < m->len; f++) {
      const CirFn *fn = m->fns[f];
      if (!fn || fn->internal || !fn->name || fn->weak || fn->noipa ||
          fn->noinline || fn->section || fn->variadic || fn->ms_abi ||
          fn->gnu_setjmp || fn->has_alloca || fn->preserve_none || fn->has_musttail ||
          self_rec[f] || !global_sites[f] || global_sites[f] > 2u)
      continue;
      const CirVisibility *vis = cir_symbol_visibility(m, fn->name);
      if (vis && vis->weak_undefined) continue;
      bool linked = false;
      for (size_t l = 0; l < m->nlinks; l++) {
        if ((m->links[l].name && !strcmp(m->links[l].name, fn->name)) ||
            (m->links[l].target && !strcmp(m->links[l].target, fn->name))) {
          linked = true;
          break;
        }
      }
      if (!linked) local_global_ok[f] = 1;
    }
  }

  const bool guarded = dispatch_leaves && join_splices;
  unsigned neligible = 0;
  bool any_hinted_callee = false;
  for (size_t f = 0; f < m->len; f++) {
    cir_inline_screen(m->fns[f], &info[f], guarded, local_global_ok[f] != 0);
    if (!info[f].eligible && !addr_taken[f] && !self_rec[f] &&
        (call_sites[f] == 1 ||
         (call_sites[f] == 2 &&
          (has_tiny_wrapper[f] ||
           (m->fns[f]->len <= 48 && m->fns[f]->next_id <= 256))))) {
      cir_inline_screen_single(m->fns[f], &info[f]);
      if (info[f].eligible && call_sites[f] == 2 && !has_tiny_wrapper[f] &&
          info[f].total_insts > 256)
      info[f].eligible = info[f].single_caller = false;
    }
    if (!info[f].eligible) continue;
    neligible++;
    if (!info[f].single_caller && !info[f].non_internal &&
        (m->fns[f]->inline_hint || m->fns[f]->always_inline))
    any_hinted_callee = true;
    cir_name_index_insert(htab, hcap, m->fns[f]->name, (int)f);
  }
  if (!neligible) {
    free(all_htab);
    free(htab);
    free(info);
    free(call_sites);
    free(global_sites);
    free(rem_sites);
    free(addr_taken);
    free(self_rec);
    free(has_asm_or_label);
    free(has_tiny_wrapper);
    free(local_global_ok);
    free(was_inlined);
    free(dead_callee);
    return false;
  }

  bool any = false;
  unsigned total_inlined = 0, leaf_inlined = 0, multi_inlined = 0,
      single_inlined = 0;
  size_t tu_added_insts = 0;

  /* Three-phase bottom-up schedule:
   *   phase 0 (2 rounds): small multi-caller helpers first so composed helpers
   *     stay compact and ready before callers run.
   *   phase 1 (2 rounds): round 0 processes normal callers first so single/low-
   *     fanout static callees inline before expanding; round 1 processes any
   *     surviving non-dead single-caller statics whose caller skipped them.
   *   phase 2: oversized / giant callers (>1024 blocks or >32768 insts). */
  for (unsigned phase = 0; phase < 3; phase++) {
    unsigned max_rounds = (phase == 0 || phase == 1) ? 2u : 1u;
    for (unsigned round = 0; round < max_rounds; round++) {
      bool round_changed = false;
      for (size_t fi = 0; fi < m->len; fi++) {
        CirFn *caller = m->fns[fi];
        if (!caller || !caller->len || dead_callee[fi] ||
            caller->len > CIR_INLINE_DISPATCH_BLOCKS ||
            caller->noipa || caller->ms_abi || caller->variadic ||
            caller->gnu_setjmp || caller->next_id > CIR_INLINE_MAX_CALLER_IDS)
        continue;
        /* Keep callers that start <= 65536 IDs under 65536 so scoped_mem2reg
         * and SROA remain active; allow already-giant (>65536) callers up to
         * CIR_INLINE_MAX_CALLER_IDS so huge evaluators still inline helpers. */
        const unsigned id_limit = caller->next_id <= 65536u ? 65536u
        : (unsigned)CIR_INLINE_MAX_CALLER_IDS;

        size_t caller_insts = 0;
        for (size_t b = 0; b < caller->len; b++) caller_insts += caller->blocks[b].len;
        bool oversized = caller->len > CIR_INLINE_LEAF_CALLER_BLOCKS ||
        caller_insts > CIR_INLINE_LEAF_CALLER_INSTS;
        bool small_helper = info[fi].eligible && !info[fi].single_caller;
        if (phase == 0) {
          if (!small_helper || oversized) continue;
        } else if (phase == 1) {
          if (small_helper || oversized) continue;
          if (round == 0 && info[fi].single_caller) continue;
          if (round == 1 && !info[fi].single_caller) continue;
        } else {
          if (!oversized) continue;
        }

        bool is_dispatcher = false, is_large_dispatch = false;
        for (size_t b = 0; b < caller->len && !is_large_dispatch; b++) {
          const CirBlock *q = &caller->blocks[b];
          const CirInst *t = &q->inst[q->len - 1];
          if (t->op == CIR_INDIRECT_JUMP) {
            is_dispatcher = is_large_dispatch = true;
          } else if (t->op == CIR_SWITCH && t->dispatch) {
            if (t->dispatch->count >= 32) is_dispatcher = true;
            if (t->dispatch->count >= 64) is_large_dispatch = true;
          }
        }
        if (oversized) {
          if (caller_insts > CIR_INLINE_DISPATCH_INSTS) continue;
          if (!is_large_dispatch && !any_hinted_callee) continue;
          if (!dispatch_leaves && !any_hinted_callee) continue;
        }

        const unsigned block_limit = (oversized || is_dispatcher)
            ? (unsigned)CIR_INLINE_DISPATCH_BLOCKS
        : (unsigned)CIR_INLINE_HINT_NORMAL_BLOCKS;
        bool allow_multi = (caller->len <= CIR_INLINE_MAX_CALLER_BLOCKS &&
                            caller_insts <= CIR_INLINE_MAX_CALLER_INSTS);

        uint8_t *depths = calloc(block_limit, 1);
        uint8_t *bdepth = calloc(block_limit, 1);
        if (depths && caller->len <= block_limit)
        cir_spec_block_depths(caller, depths);

        CirInlinePool pool = {.aggressive_pool = oversized || is_dispatcher};
        unsigned growth = 0, nmulti = 0, nleaf = 0;
        unsigned branch_growth = 0, nguards = 0, guard_growth = 0;
        unsigned nhint_sites = 0, hint_growth = 0, nloop_sites = 0;
        unsigned *order = NULL;
        bool fn_changed = false, spliced = false, had_indirect = false;
        bool cold_caller = (caller->source_heat == FE_HEAT_COLD);

        /* Pass 0 inlines direct calls; devirtualization runs between passes so
         * pass 1 can inline exposed tiny/guarded helpers (e.g. _PyFloat_ExactDealloc
         * exposed by PyStackRef_CLOSE_SPECIALIZED) up to bounded depth 2. */
        for (unsigned pass = 0; pass < 2; pass++) {
          if (pass == 1 && had_indirect) {
            if (cir_inline_devirt_fn(m, caller, all_htab, hcap)) {
              fn_changed = true;
              had_indirect = false;
            }
          }
          bool pass_changed = false;
          for (size_t b = 0; b < caller->len && nleaf < CIR_INLINE_MAX_LEAF_PER_CALLER; b++) {
            uint8_t cur_depth = (bdepth && b < block_limit) ? bdepth[b] : 0;
            if (cur_depth >= 2) continue;
            bool in_loop = (depths && b < block_limit && depths[b] > 0) ||
            caller->source_heat == FE_HEAT_HOT;
            size_t pos = 0;
            while (pos < caller->blocks[b].len && nleaf < CIR_INLINE_MAX_LEAF_PER_CALLER) {
              const CirInst *inst = &caller->blocks[b].inst[pos];
              if (inst->op != CIR_CALL || !inst->sym || inst->a || inst->b) {
                pos++;
                continue;
              }
              int idx = cir_name_index_lookup(m, htab, hcap, inst->sym);
              if (idx < 0 || (size_t)idx == fi || dead_callee[idx]) {
                pos++;
                continue;
              }
              const CirInlineInfo *ci = &info[idx];
              if (!ci->non_internal && !cir_private_direct_call(inst)) {
                pos++;
                continue;
              }
              bool callee_hinted = !ci->non_internal &&
              (ci->fn->inline_hint || ci->fn->always_inline);
              if (pass && !(ci->single_block_leaf || ci->tiny_guard_call || ci->fn->always_inline)) {
                pos++;
                continue;
              }
              if (cold_caller && !ci->fn->always_inline && !ci->single_block_leaf) {
                pos++;
                continue;
              }
              /* Whole-TU growth cap (exempt tiny always_inline and zero-growth single-caller). */
              bool exempt_tu = ci->single_caller
                  || (ci->fn->always_inline && ci->eff_insts <= 32);
              if (!exempt_tu && tu_added_insts + ci->eff_insts > CIR_INLINE_MAX_TU_GROWTH) {
                pos++;
                continue;
              }
              if (!cir_inline_site_ok(caller, inst, ci)) {
                pos++;
                continue;
              }

              bool guard = false, used_hint_budget = false,
                  used_loop_budget = false;
              if (ci->single_caller) {
                if (oversized || caller->preserve_none || caller->has_musttail ||
                    (!in_loop && !callee_hinted && caller->name && !strcmp(caller->name, "main")) ||
                    (inst->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)) ||
                    caller->len + ci->fn->len + 1 > CIR_INLINE_SINGLE_CALLER_BLOCKS ||
                    caller_insts + ci->total_insts > CIR_INLINE_SINGLE_CALLER_INSTS ||
                    caller->next_id + ci->fn->next_id + CIR_INLINE_MAX_PARAMS + 4 >
                        CIR_INLINE_SINGLE_CALLER_IDS) {
                  pos++;
                  continue;
                }
              } else if (oversized) {
                if (ci->non_internal ||
                    caller->next_id > id_limit - (CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2) ||
                    caller_insts + ci->eff_insts > CIR_INLINE_DISPATCH_INSTS) {
                  pos++;
                  continue;
                }
                bool loop_ok = ci->small_loop_hint
                    && nloop_sites < CIR_INLINE_DISPATCH_LOOP_SITES;
                if (callee_hinted &&
                    (ci->single_block_leaf || ci->tiny_guard_call || loop_ok ||
                     (ci->fn->always_inline && ci->fn->len <= 12 && ci->eff_insts <= 64))) {
                  if (!ci->single_block_leaf) {
                    if (caller->len + ci->fn->len + 1 > CIR_INLINE_DISPATCH_BLOCKS ||
                        caller->preserve_none || caller->has_musttail ||
                        (inst->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL))) {
                      pos++;
                      continue;
                    }
                    if (!exempt_tu &&
                        (nhint_sites >= CIR_INLINE_HINT_DISPATCH_SITES ||
                         hint_growth + ci->eff_insts > CIR_INLINE_HINT_DISPATCH_GROWTH)) {
                      pos++;
                      continue;
                    }
                    used_hint_budget = true;
                    used_loop_budget = loop_ok && !ci->tiny_guard_call;
                  }
                } else {
                  /* Plain static (non-inline) helpers in oversized dispatchers keep
                   * the exact bounded dispatch_leaves / guarded caps. */
                  if (!dispatch_leaves || !is_large_dispatch) {
                    pos++;
                    continue;
                  }
                  if (ci->single_block_leaf) {
                    if (ci->total_insts > 32 || ci->nlocals > 3 ||
                        nleaf >= CIR_INLINE_DISPATCH_SITES ||
                        growth + ci->total_insts > CIR_INLINE_DISPATCH_GROWTH) {
                      pos++;
                      continue;
                    }
                  } else if (caller->len + ci->fn->len + 1 > CIR_INLINE_DISPATCH_BLOCKS ||
                             caller->preserve_none || caller->has_musttail ||
                             (inst->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL))) {
                    pos++;
                    continue;
                  } else if (cir_inline_dispatch_branch(ci)) {
                    if (nmulti - nguards >= CIR_INLINE_DISPATCH_BRANCH_SITES ||
                        branch_growth + ci->total_insts > CIR_INLINE_DISPATCH_BRANCH_GROWTH) {
                      pos++;
                      continue;
                    }
                  } else {
                    if (!guarded || nguards >= CIR_INLINE_DISPATCH_GUARD_SITES ||
                        guard_growth + ci->total_insts > CIR_INLINE_DISPATCH_GUARD_GROWTH ||
                        !cir_inline_dispatch_guard(ci)) {
                      pos++;
                      continue;
                    }
                    guard = true;
                  }
                }
              } else {
                /* Non-oversized caller. */
                bool fast_helper = ci->fn->always_inline ||
                ((callee_hinted || in_loop || ci->non_internal) &&
                    (ci->single_block_leaf || ci->tiny_guard_call ||
                     ci->small_loop_hint));
                if (fast_helper) {
                  unsigned max_sites = is_dispatcher
                      ? (unsigned)CIR_INLINE_HINT_DISPATCH_SITES
                  : (unsigned)CIR_INLINE_HINT_NORMAL_SITES;
                  unsigned max_hgrowth = is_dispatcher
                      ? (unsigned)CIR_INLINE_HINT_DISPATCH_GROWTH
                  : (unsigned)CIR_INLINE_HINT_NORMAL_GROWTH;
                  unsigned max_cinsts = is_dispatcher
                      ? (unsigned)CIR_INLINE_DISPATCH_INSTS
                  : (unsigned)CIR_INLINE_LEAF_CALLER_INSTS;
                  if (caller->next_id > id_limit - (CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2) ||
                      caller_insts + ci->total_insts > max_cinsts ||
                      (!ci->single_block_leaf &&
                       (caller->len + ci->fn->len + 1 > block_limit ||
                        (!exempt_tu && (nhint_sites >= max_sites ||
                                        hint_growth + ci->total_insts > max_hgrowth))))) {
                    pos++;
                    continue;
                  }
                  if (!ci->single_block_leaf) used_hint_budget = true;
                } else {
                  bool tiny_leaf = ci->single_block_leaf ||
                  (!ci->ncalls && !ci->nlocals && ci->fn->len <= 4
                      && ci->total_insts <= 24);
                  unsigned max_growth = callee_hinted
                      ? 1024u : (unsigned)CIR_INLINE_MAX_CALLER_GROWTH;
                  unsigned max_multi = callee_hinted ? 28u : 16u;
                  if (!ci->aggregate && (
                      caller_insts > 16384 || caller->next_id > 32768 ||
                      (!tiny_leaf && (nmulti + nleaf >= CIR_INLINE_MAX_TOTAL_PER_CALLER ||
                                      nmulti >= max_multi || growth + ci->total_insts > max_growth)))) {
                    pos++;
                    continue;
                  }
                  if (!ci->single_block_leaf) {
                    unsigned sites = (ci->aggregate && ci->fn->len == 1)
                        || tiny_leaf
                        ? CIR_INLINE_MAX_STRAIGHT_AGG_SITES : CIR_INLINE_MAX_TOTAL_PER_CALLER;
                    unsigned multi_cap = tiny_leaf ? 64u : callee_hinted ? 28u
                    : (unsigned)CIR_INLINE_MAX_MULTI_PER_CALLER;
                    if (!allow_multi ||
                        nmulti >= multi_cap ||
                        nmulti + nleaf >= sites ||
                        (!tiny_leaf && growth + ci->total_insts > max_growth) ||
                        caller_insts + ci->total_insts > CIR_INLINE_MAX_CALLER_INSTS ||
                        caller->len + ci->fn->len + 1 > CIR_INLINE_MAX_CALLER_BLOCKS) {
                      pos++;
                      continue;
                    }
                  } else if (caller_insts + ci->total_insts > CIR_INLINE_LEAF_CALLER_INSTS) {
                    pos++;
                    continue;
                  }
                }
              }

              size_t old_len = caller->len;
              size_t next_pos = pos + 1;
              if (!cir_inline_one_ex(caller, b, pos, ci, &next_pos, &pool, cur_depth, ptr_bits)) {
                pos++;
                continue;
              }
              /* Keep indices stable during the scan. Link the appended callee
               * and continuation right after their call site, then apply that
               * order during the final compaction. */
              if (caller->len > old_len && caller->len <= block_limit) {
                if (depths) {
                  uint8_t d = b < block_limit ? depths[b] : 0;
                  for (size_t j = old_len; j < caller->len; ++j) depths[j] = d;
                }
                if (bdepth) {
                  for (size_t j = old_len; j + 1 < caller->len; ++j)
                  bdepth[j] = (uint8_t)(cur_depth + 1u);
                  bdepth[caller->len - 1] = cur_depth;
                }
                if (!order) {
                  order = malloc(block_limit * sizeof *order);
                  if (order) {
                    for (unsigned j = 0; j < old_len; ++j) order[j] = j + 1;
                    order[old_len - 1] = UINT_MAX;
                  }
                }
                if (order) {
                  for (size_t j = old_len; j < caller->len; ++j) order[j] =
                      (unsigned)j + 1;
                  order[caller->len - 1] = order[b];
                  order[b] = (unsigned)old_len;
                }
              }
              was_inlined[idx] = 1;
              spliced |= ci->fn->len > 1;
              had_indirect |= ci->has_indirect_call;
              caller_insts += ci->eff_insts;
              if (ci->single_caller) {
                if (rem_sites[idx] > 0) rem_sites[idx]--;
                if (rem_sites[idx] == 0) dead_callee[idx] = 1;
                single_inlined++;
              } else {
                tu_added_insts += ci->eff_insts;
                if (used_loop_budget) nloop_sites++;
                if (used_hint_budget) {
                  nhint_sites++;
                  hint_growth += ci->eff_insts;
                  if (ci->single_block_leaf) leaf_inlined++;
                  else multi_inlined++;
                } else if (!ci->single_block_leaf) {
                  if (guard) {
                    ++nguards;
                    guard_growth += ci->total_insts;
                  }
                  else if (oversized) branch_growth += ci->total_insts;
                  else growth += ci->total_insts;
                  nmulti++;
                  multi_inlined++;
                } else {
                  nleaf++;
                  if (oversized) growth += ci->total_insts;
                  leaf_inlined++;
                }
              }
              total_inlined++;
              fn_changed = true;
              pass_changed = true;
              /* On multi-block split, block b ended at pos; advance to next block. */
              if (ci->fn->len != 1 || ci->nreturns != 1 ||
                  ci->fn->blocks[0].len > CIR_INLINE_MAX_INSTS) break;
              pos = next_pos;
            }
          }
          if (!pass_changed && !had_indirect) break;
        }
        if (had_indirect && cir_inline_devirt_fn(m, caller, all_htab, hcap))
        fn_changed = true;
        if (!oversized) fn_changed |= cir_inline_packed_pair(caller);
        if (fn_changed) {
          if (spliced || (caller->has_musttail && (oversized || join_splices)))
          cir_join_forward(caller, order);
          if (!oversized && spliced)
          cir_inline_thread_branches(caller);
          cir_inline_dce_symbols(caller);
          free(order);
          free(depths);
          free(bdepth);
          bool was_elig = info[fi].eligible;
          cir_inline_screen(caller, &info[fi], guarded, local_global_ok[fi] != 0);
          if (!info[fi].eligible && !addr_taken[fi] && !self_rec[fi] && call_sites[fi] == 1)
          cir_inline_screen_single(caller, &info[fi]);
          if (!was_elig && info[fi].eligible) {
            cir_name_index_insert(htab, hcap, caller->name, (int)fi);
            if (!info[fi].single_caller && !info[fi].non_internal &&
                (caller->inline_hint || caller->always_inline))
            any_hinted_callee = true;
          }
          if (touched) touched[fi] = true;
          any = true;
          round_changed = true;
        } else {
          free(order);
          free(depths);
          free(bdepth);
        }
      }
      if (phase == 0 && !round_changed) break;
    }
  }

  unsigned dced = any ? cir_inline_dce_dead_statics(m, touched, all_htab, hcap,
                                                    was_inlined, has_asm_or_label)
  : 0u;

  free(all_htab);
  free(htab);
  free(info);
  free(call_sites);
  free(global_sites);
  free(rem_sites);
  free(addr_taken);
  free(self_rec);
  free(has_asm_or_label);
  free(has_tiny_wrapper);
  free(local_global_ok);
  free(was_inlined);
  free(dead_callee);
  static int inline_trace = -1;
  if (inline_trace < 0) inline_trace = getenv("AIR_INLINE_TRACE") != NULL;
  if (any && inline_trace)
  fprintf(stderr, "AIR_INLINE_TRACE total=%u leaf=%u multi=%u single=%u dced=%u\n",
            total_inlined, leaf_inlined, multi_inlined, single_inlined, dced);
  return any;
}
