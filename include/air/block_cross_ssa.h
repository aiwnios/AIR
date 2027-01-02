#pragma once
#include "block_gvn.h"
#include "coproc.h"
#include "ssa_csr_rows.h"
#include "cross_source.h"
#include "x64_reduce.h"

/* IDs are one based. Initial definitions retain scheduled AIR index + 1.
 * Zero means no reaching definition, never an implicit zero initializer. */
typedef struct {
  AirBlockId block;
  AirSlotId slot;
  AirValueId id;
  uint32_t first, count, next;
} AirCrossPhi;
typedef struct {
  AirBlockId pred;
  uint32_t edge;
  AirValueId value;
  /* PRE may materialize one pure two-input expression on this edge. */
  AirValueId lhs, rhs;
} AirCrossInput;
typedef struct {
  AirType type;
  AirValueId root, name;
  AirBlockId block;
  AirSlotId home;
  uint32_t phi;
  uint8_t bytes; /* concrete SIMD width, zero for scalars */
} AirCrossValue;
typedef AirPlacementDfLink AirCrossLink;
typedef struct { unsigned id; AirValue old; } AirCrossFpUndo;
/* Private analysis view: canonical destruction produces typed machine
 * homes, not CIR identities. Keep the externally passed AirCrossRequest
 * layout unchanged. The retained opaque prefix maps back to original
 * producer slots; new SSA homes have no single source identity. */
typedef struct {
  unsigned canonical_slots, nopaque;
  const uint32_t *opaque_orig;
} AirCrossSourceView;
typedef struct {
  AirFlow graph;
  /* Reachable-predecessor CSR, owned only when compaction removes edges.
   * Keep the original reverse CSR intact for borrowed pass-state graphs. */
  unsigned *private_reverse;
  const AirFunction *f;
  /* Explicitly borrowed writable scheduled values for a native trial.
   * Sparse undo entries restore the source on every success or decline. */
  AirValue *fp_mutable;
  AirCrossFpUndo *fp_undo;
  unsigned fp_nundo,fp_capundo;
  /* Monotone literal facts indexed by stable synthetic phi IDs. Lazy and
   * separate from machine allocation; unknown is distinct from zero. */
  uint64_t *fp_phi_bits;
  unsigned fp_phi_n;
  AirCrossRequest *request;
  const AirCrossSourceView *source_view;
  AirCrossValue *value;
  AirCrossPhi *phi;
  AirCrossInput *input;
  AirValueId max_id;
  uint8_t *live;
  unsigned np, ni, pcap, icap, vcap, budget;
  uint32_t *head, *edge, *eligible;
  uint8_t *indirect_entry; /* physical computed-goto targets, not a synthetic block */
  /* Optional certified immutable export writer, one-based scheduled ID.
   * Never maps a mutable source local, and never changes the AIR wire. */
  uint32_t *direct;
  /* Optional unified SSA LICM hoist plan (populated by air_cross_licm). */
  uint32_t *hoist_edge, *hoist_ehead, *hoist_etail, *hoist_next, *hoist_pre, *hoist_map;
  uint8_t *hoist_ext;
  unsigned nhoisted;
} AirCross;

/* Machine homes are eligible by their IR type; source identities are a
 * separate fact. In particular, a coalesced SSA home has no CIR identity. */
static inline const AirCrossSource *air_cross_source_at(const AirCross *x,
                                                         unsigned slot) {
  const AirCrossRequest *r = x->request;
  const AirCrossSourceView *view = x->source_view;
  if (view) {
    if (!view->opaque_orig || slot >= view->nopaque || !view->opaque_orig[slot]) return NULL;
    slot = view->opaque_orig[slot] - 1u;
  }
  return r->source && slot < r->count && r->source[slot].cir ? r->source + slot : NULL;
}

static inline int air_cross_slot_local(const AirCross *x, unsigned slot) {
  const AirCrossRequest *r = x->request;
  if (x->source_view) return slot < x->source_view->canonical_slots;
  return r->source && slot < r->count && r->source[slot].local;
}

static inline int air_cross_canonical_type(AirType t) {
  return t == AIR_I64 || t == AIR_U64 || t == AIR_I32 || t == AIR_U32 ||
         t == AIR_F64 || t == AIR_F32 || t == AIR_BOOL;
}

/* A value may be assigned to several locals. Ask for the origin of
 * the particular definition/use, before following its canonical root. */
static inline const AirCrossSource *air_cross_origin(const AirCross *x, AirValueId id) {
  AirSlotId slot;
  if (!id || id > x->max_id)
    return NULL;
  if (id > x->f->nv) {
    if (!x->live[id])
      return NULL;
    unsigned p = x->value[id].phi;
    if (!p)
      return NULL;
    slot = x->phi[p].slot;
  } else {
    const AirValue *v = &x->f->v[id - 1];
    if (v->op != AIR_VSET && v->op != AIR_VGET)
      return NULL;
    slot = v->imm;
  }
  if (slot >= x->f->nvars || !x->eligible[slot]) return NULL;
  if (!x->source_view)
    return slot < x->request->count ? x->request->source + slot : NULL;
  const AirCrossSource *source = air_cross_source_at(x, slot);
  return source && source->type == x->f->vars[slot].type ? source : NULL;
}

static inline void air_cross_free(AirCross *x) {
  air_flow_free(&x->graph);
  free(x->private_reverse);
  free(x->live);
  while(x->fp_nundo){
    const AirCrossFpUndo *u=x->fp_undo+--x->fp_nundo;
    memcpy(x->fp_mutable+u->id-1,&u->old,sizeof u->old);
  }
  free(x->fp_undo);free(x->fp_phi_bits);
  free(x->value);
  free(x->phi);
  free(x->input);
  free(x->head);
  free(x->direct);free(x->indirect_entry);
  free(x->hoist_edge);free(x->hoist_ehead);free(x->hoist_etail);
  free(x->hoist_next);free(x->hoist_pre);free(x->hoist_map);free(x->hoist_ext);
  *x = (AirCross){0};
}

static inline void *air_cross_reserve(void *old, unsigned *cap, unsigned need, size_t stride) {
  if (need <= *cap)
    return old;
  if (need > 2 * AIR_MAX_VALUES)
    return NULL;
  unsigned n = *cap ? *cap : 16;
  while (n < need)
    n *= 2;
  void *p = realloc(old, n * stride);
  if (p)
    *cap = n;
  return p;
}
#define AIR_CROSS_GROW(array, capacity, need)                                                      \
  do {                                                                                             \
    void *grown = air_cross_reserve(array, &(capacity), need, sizeof *(array));                    \
    if (!grown)                                                                                    \
      goto fail;                                                                                   \
    (array) = grown;                                                                               \
  } while (0)

static inline int air_cross_phi(AirCross *x, AirBlockId b, AirSlotId slot, AirValueId id) {
  AirFlow *g = &x->graph;
  unsigned n = g->roff[b + 1] - g->roff[b];
  if (!air_flow_charge(&x->budget, n + 1))
    return 0;
  AIR_CROSS_GROW(x->phi, x->pcap, x->np + 2);
  AIR_CROSS_GROW(x->input, x->icap, x->ni + n);
  if (!id) {
    id = x->f->nv + x->np + 1;
    AIR_CROSS_GROW(x->value, x->vcap, id + 1);
    x->value[id] = (AirCrossValue){x->f->vars[slot].type, id, id, b, 0, 0,
                                     air_var_vec_bytes(x->f->vars + slot)};
  }
  unsigned p = ++x->np;
  x->phi[p] = (AirCrossPhi){b, slot, id, x->ni, n, x->head[b]};
  x->value[id].phi = x->head[b] = p;
  for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++)
    x->input[x->ni++] = (AirCrossInput){.pred = g->from[j], .edge = x->edge[j]};
  return 1;
fail:
  return 0;
}

/* Sparse DF lists. Paths for a join share their suffix, so stop at
 * the first runner already visited for this join. */
static inline int air_cross_frontiers(AirCross *x, unsigned *seen, unsigned *front,
                                      AirCrossLink **links, unsigned *used, unsigned *cap) {
  AirFlow *g = &x->graph;
  AirCrossLink *df = *links;
  for (unsigned b = 0; b < g->n; b++) {
    if (g->roff[b + 1] - g->roff[b] < 2)
      continue;
    for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++) {
      for (unsigned a = g->from[j]; a != g->idom[b] && seen[a] != b + 1; a = g->idom[a]) {
        if (!air_flow_charge(&x->budget, 1))
          goto fail;
        seen[a] = b + 1;
        AIR_CROSS_GROW(df, *cap, *used + 2);
        df[++*used] = (AirCrossLink){b, front[a]};
        front[a] = *used;
      }
    }
  }
  *links = df;
  return 1;
fail:
  *links = df;
  return 0;
}

/* The frontend's exported identity is a hint, not a proof: scheduling,
 * cloning and other passes may have changed the writer(s). The existing
 * full-view/type access validation runs first. Require one reachable
 * writer and strict same-block ordering or block dominance at every read.
 * Unknown or malformed cases retain the ordinary mutable-slot proof. */
static inline unsigned air_cross_export_writer(AirCross *x, unsigned a,
                                                unsigned first, const unsigned *link,
                                                unsigned *reads) {
  const AirFunction *f = x->f;
  const AirFlow *g = &x->graph;
  const AirCrossSource *source = air_cross_source_at(x, a);
  if (x->source_view || !source || source->local ||
      f->vars[a].type == AIR_SVEC)
    return 0;
  unsigned writer = 0, nr = 0;
  for (unsigned k = first; k; k = link[k - 1]) {
    if (f->v[k - 1].op == AIR_VSET) {
      if (writer) return 0;
      writer = k;
    } else ++nr;
  }
  if (!writer || !nr) return 0;
  unsigned b = g->block[writer - 1];
  for (unsigned k = first; k; k = link[k - 1]) {
    if (k == writer) continue;
    unsigned use = g->block[k - 1];
    if (use == b ? writer >= k : !air_flow_dominates(g, b, use))
      return 0;
  }
  *reads = nr;
  return writer;
}

static inline int air_cross_place(AirCross *x,AirCsrRequestFlags csr_flags) {
  const AirFunction *f = x->f;
  AirFlow *g = &x->graph;
  unsigned n = g->n, m = f->nv, s = f->nvars;
  uint32_t *buf = calloc(6 * n + m + s, sizeof *buf);
  AirCrossLink *df = NULL;
  unsigned used = 0, cap = 0;
  if (!buf)
    return 0;
  uint32_t *seen = buf, *front = seen + n, *def = front + n, *live = def + n, *placed = live + n,
           *work = placed + n, *link = work + n, *access = link + m;
  if (g->roff[1])
    goto fail;
  /* Preserve the original placement path and work budget when disabled. */
  if (!x->direct && !air_cross_frontiers(x, seen, front, &df, &used, &cap))
    goto fail;
  for (unsigned i = m; i--;) {
    const AirValue *v = f->v + i;
    if ((air_mem_is_volatile(v)&&!air_flow_sparse_dispatch(f)) || air_mem_has_unknown_mode(v))
      goto fail;
    if (!g->reachable[g->block[i]]) {
      x->value[i + 1] = (AirCrossValue){v->type, i + 1, i + 1, g->block[i], 0, 0, air_val_vec_bytes(v)};
      continue;
    }
    if (v->op != AIR_VGET && v->op != AIR_VSET)
      continue;
    unsigned a = v->imm;
    if (v->type != f->vars[a].type || v->aux || v->symbol_kind ||
        (v->op == AIR_VSET && f->v[v->a].type != v->type) ||
        (!air_int_width(v->type) && v->type != AIR_F64 && v->type != AIR_F32 &&
         v->type != AIR_BOOL && v->type != AIR_SVEC))
      x->eligible[a] = 0;
    link[i] = access[a];
    access[a] = i + 1;
  }
  if (x->direct) {
    int mutable = 0;
    for (unsigned a = 0; a < s; a++) {
      if (!x->eligible[a] || !access[a]) continue;
      unsigned reads = 0;
      x->direct[a] = air_cross_export_writer(x, a, access[a], link, &reads);
      if (x->direct[a]) {
        ++x->request->direct_exports;
        x->request->direct_reads += reads;
      } else {
        mutable = 1;
        const AirCrossSource *source = air_cross_source_at(x, a);
        if (source && !source->local && !x->source_view)
          ++x->request->direct_rejected;
      }
    }
    if (mutable && !air_cross_frontiers(x, seen, front, &df, &used, &cap))
      goto fail;
  }
  int cross_cop_done = 0;
  AIR_CSR_PHASE_BEGIN(csr_phase,n,s,x->budget,csr_flags);
  if (!x->indirect_entry && !air_flow_sparse_dispatch(f) && used &&
      n >= 16u && n <= 1024u && s >= 16u && s <= 256u && f->is_aot && (csr_flags&AIR_CSR_CROSS)) {
    unsigned active=0;
    for(unsigned a=0;a<s;++a)active+=x->eligible[a]&&access[a]&&(!x->direct||!x->direct[a]);
    AIR_CSR_PHASE_ACTIVE(csr_phase,active);
    if(active>=16u){
      AirCsrPlacementRows rows={0};
      if(air_csr_rows_open(&rows,f,g,front,df,x->budget)){
        for(unsigned a=0;a<s;++a)if(x->eligible[a]&&access[a]&&(!x->direct||!x->direct[a]))
          air_csr_rows_add_slot(&rows,a,access[a],link);
        if(air_csr_rows_solve(&rows,x->request->native_scalar_residency)){
          if((csr_flags&AIR_CSR_TRACE))
            fprintf(stderr,"CSR_ROWS cross blocks=%u slots=%u active=%u words=%zu charge=%u\n",
                    n,s,active,rows.words,(x->budget-rows.budget));
          AIR_CSR_PHASE_PACKED(csr_phase);
          cross_cop_done=1;x->budget=rows.budget;
          for(unsigned a=0;a<s;++a){
            if(!x->eligible[a]||!access[a]||(x->direct&&x->direct[a]))continue;
            if(rows.rejected[a>>6]&(UINT64_C(1)<<(a&63u))){x->eligible[a]=0;continue;}
            if(air_cross_slot_local(x,a))++x->request->promoted;
            for(unsigned t=0;t<n;++t)if(air_csr_rows_has(rows.phi,rows.nw,t,a))
              if(!air_cross_phi(x,t,a,0)){air_csr_rows_close(&rows);goto fail;}
          }
        }
        air_csr_rows_close(&rows);
      }
    }
  }
  if (!cross_cop_done && !x->indirect_entry && !air_flow_sparse_dispatch(f) &&
      n >= 16u && n <= 1024u && s >= 16u && s <= 256u) {
    const AirCoprocOps *cop = air_get_coproc_ops();
    if (cop && cop->csr_fixpoint) {
      unsigned nw = (s + 63u) >> 6;
      size_t words = (size_t)n * nw;
      uint64_t *c_buf = (uint64_t *)calloc(words * 6u, sizeof(uint64_t));
      uint32_t *rdf_off = (uint32_t *)calloc(n + 1u, sizeof(uint32_t));
      uint32_t *rdf_to = used ? (uint32_t *)malloc((size_t)used * sizeof(uint32_t)) : NULL;
      if (c_buf && rdf_off && (!used || rdf_to)) {
        uint64_t *c_gen = c_buf, *c_def = c_gen + words, *c_in = c_def + words,
                 *c_out = c_in + words, *c_phi = c_out + words, *c_nln = c_phi + words;
        for (unsigned a = 0; a < s; a++) {
          if (!x->eligible[a] || !access[a] || (x->direct && x->direct[a])) continue;
          uint64_t bit = UINT64_C(1) << (a & 63u);
          unsigned wi = a >> 6, stamp = a + 1u;
          for (unsigned k = access[a]; k; k = link[k - 1u]) {
            unsigned b = g->block[k - 1u];
            if (def[b] == stamp) continue;
            if (f->v[k - 1u].op == AIR_VSET) {
              def[b] = stamp;
              c_def[(size_t)b * nw + wi] |= bit;
            } else {
              c_gen[(size_t)b * nw + wi] |= bit;
            }
          }
        }
        int conv1 = 0, conv2 = 0;
        if (cop->csr_fixpoint(n, nw, n + 4u, g->off, g->to,
                              c_gen, c_def, c_in, c_out, &conv1) && conv1) {
          /* Reject entry-live variables when native_scalar_residency is active. */
          for (unsigned a = 0; a < s; a++) {
            if (!x->eligible[a] || !access[a] || (x->direct && x->direct[a])) continue;
            uint64_t bit = UINT64_C(1) << (a & 63u);
            unsigned wi = a >> 6;
            if (x->request->native_scalar_residency && (c_in[wi] & bit)) {
              x->eligible[a] = 0;
              for (unsigned b = 0; b < n; b++) {
                c_def[(size_t)b * nw + wi] &= ~bit;
                c_in[(size_t)b * nw + wi] &= ~bit;
              }
            }
          }
          for (size_t q = 0; q < words; q++) c_nln[q] = ~c_in[q];
          /* Build reversed Dominance Frontier CSR (t -> b iff t in DF(b)). */
          for (unsigned b = 0; b < n; b++)
            for (unsigned j = front[b]; j; j = df[j].next)
              rdf_off[df[j].to + 1u]++;
          for (unsigned b = 0; b < n; b++) rdf_off[b + 1u] += rdf_off[b];
          uint32_t *cur_r = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
          if (cur_r) {
            memcpy(cur_r, rdf_off, (size_t)n * sizeof(uint32_t));
            for (unsigned b = 0; b < n; b++)
              for (unsigned j = front[b]; j; j = df[j].next)
                rdf_to[cur_r[df[j].to]++] = b;
            free(cur_r);
            /* Solve W = DEF | ((revDF * W > 0) & IN), so c_out = revDF * W, PHI = c_out & IN! */
            if (cop->csr_fixpoint(n, nw, n + 4u, rdf_off, rdf_to,
                                  c_def, c_nln, c_phi, c_out, &conv2) && conv2) {
              cross_cop_done = 1;
              for (unsigned a = 0; a < s; a++) {
                if (!x->eligible[a] || !access[a] || (x->direct && x->direct[a])) continue;
                if (air_cross_slot_local(x, a))
                  x->request->promoted++;
                uint64_t bit = UINT64_C(1) << (a & 63u);
                unsigned wi = a >> 6;
                for (unsigned t = 0; t < n; t++) {
                  if ((c_out[(size_t)t * nw + wi] & c_in[(size_t)t * nw + wi]) & bit) {
                    if (!air_cross_phi(x, t, a, 0)) {
                      free(rdf_to); free(rdf_off); free(c_buf);
                      goto fail;
                    }
                  }
                }
              }
            }
          }
        }
      }
      free(rdf_to);
      free(rdf_off);
      free(c_buf);
      if (!cross_cop_done) memset(def, 0, (size_t)n * sizeof *def);
    }
  }
  if (!cross_cop_done) for (unsigned a = 0; a < s; a++) {
    if (!x->eligible[a] || !access[a] || (x->direct && x->direct[a]))
      continue;
    unsigned stamp = a + 1, nd = 0, nl = 0;
    for (unsigned k = access[a]; k; k = link[k - 1]) {
      unsigned b = g->block[k - 1];
      if (def[b] == stamp)
        continue;
      if (f->v[k - 1].op == AIR_VSET) {
        def[b] = stamp;
        work[nd++] = b;
      } else if (live[b] != stamp) {
        live[b] = stamp;
        g->queue[nl++] = b;
      }
    }
    int dynamic_phi=0;
    while (nl) {
      unsigned b = g->queue[--nl];
      /* A dynamic predecessor cannot dispatch to a per-successor copy
         block. Keep slots live into any computed-goto target in their
         original global homes, rather than inventing a phi transfer. */
      if((x->indirect_entry&&x->indirect_entry[b])||
         (air_flow_sparse_dispatch(f)&&g->roff[b+1]-g->roff[b]>=32)){
        dynamic_phi=1;break;
      }
      if (!air_flow_charge(&x->budget, 1 + g->roff[b + 1] - g->roff[b]))
        goto fail;
      for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++) {
        unsigned pred = g->from[j];
        if (live[pred] != stamp && def[pred] != stamp) {
          live[pred] = stamp;
          g->queue[nl++] = pred;
        }
      }
    }
    if (dynamic_phi || (x->request->native_scalar_residency && live[0] == stamp)) {
      x->eligible[a] = 0;
      continue;
    }
    if (air_cross_slot_local(x, a)) x->request->promoted++;
    while (nd) {
      unsigned b = work[--nd];
      for (unsigned j = front[b]; j; j = df[j].next) {
        if (!air_flow_charge(&x->budget, 1))
          goto fail;
        unsigned t = df[j].to;
        if (live[t] != stamp || placed[t] == stamp)
          continue;
        if (!air_cross_phi(x, t, a, 0))
          goto fail;
        placed[t] = stamp;
        if (def[t] != stamp)
          work[nd++] = t;
      }
    }
  }
  AIR_CSR_PHASE_END(csr_phase,"cross",n,s,x->budget);
  free(df);
  free(buf);
  return 1;
fail:
  free(df);
  free(buf);
  return 0;
}

static inline int air_cross_binary(const AirValue *v) {
  if (v->aux || v->symbol_kind || !air_int_width(v->type))
    return 0;
  switch (v->op) {
  case AIR_ADD:
  case AIR_SUB:
  case AIR_MUL:
  case AIR_AND:
  case AIR_OR:
  case AIR_XOR:
    return 1;
  default:
    return 0;
  }
}

/* A congruence class is not a definition. Search a bounded chain for
 * an actual dominating instance, including sibling instances for PRE. */
static inline AirValueId air_cross_find(AirCross *x, const uint32_t *prev, AirValueId id,
                                        AirBlockId b) {
  for (unsigned i = 0; id && i < AIR_GVN_PROBES; i++, id = prev[id])
    if (air_flow_dominates(&x->graph, x->value[id].block, b))
      return id;
  return 0;
}
static inline int air_cross_literal(AirCross *x, unsigned id) {
  if (!id || id > x->f->nv)
    return 0;
  const AirValue *v = &x->f->v[id - 1];
  return v->op == AIR_IMM && !v->symbol_kind && !v->aux;
}
static inline void air_cross_number(AirCross *x, AirGvn *vn, uint32_t *last, uint32_t *prev,
                                    unsigned id) {
  AirCrossValue *d = x->value + id;
  const AirValue *v = x->f->v + id - 1;
  AirGvnKey key = {.op = v->op, .type = v->type};
  if (air_cross_literal(x, id))
    key.imm = v->imm;
  else if (air_cross_binary(v)) {
    key.lhs = x->value[v->a + 1].name;
    key.rhs = x->value[v->b + 1].name;
    if (air_op_commutes(v->op, v->aux) && key.lhs > key.rhs) {
      unsigned tmp = key.lhs;
      key.lhs = key.rhs;
      key.rhs = tmp;
    }
  } else
    return;
  d->name = air_gvn_intern(vn, key, id);
  if (v->op == AIR_IMM)
    return;
  unsigned leader = air_cross_find(x, prev, last[d->name], d->block);
  if (leader && x->request->gvn) {
    d->root = leader;

  } else {
    prev[id] = last[d->name];
    last[d->name] = id;
  }
}
static inline int air_cross_pre(AirCross *x, uint32_t *last, uint32_t *prev) {
  const AirFunction *f = x->f;
  AirFlow *g = &x->graph;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = f->v + i;
    AirCrossValue *d = x->value + i + 1;
    unsigned b = d->block, j = g->roff[b];
    if (!g->reachable[b] || d->root != i + 1 || !air_cross_binary(v) || g->cyclic[b] ||
        g->roff[b + 1] - j != 2)
      continue;
    unsigned a = x->value[v->a + 1].root, c = x->value[v->b + 1].root;
    unsigned have[2];
    for (unsigned k = 0; k < 2; k++)
      have[k] = air_cross_find(x, prev, last[d->name], g->from[j + k]);
    if (!have[0] && !have[1])
      continue;
    unsigned missing = have[0] ? 1 : 0, pred = g->from[j + missing];
    if (!have[missing] &&
        ((!air_cross_literal(x, a) && !air_flow_dominates(g, x->value[a].block, pred)) ||
         (!air_cross_literal(x, c) && !air_flow_dominates(g, x->value[c].block, pred))))
      continue;
    /* Reuse the old ID for the phi. Earlier aliases still refer to it. */
    if (!air_cross_phi(x, b, AIR_FLOW_NONE, i + 1))
      return 0;
    for (unsigned k = 0; k < 2; k++) {
      AirCrossInput *in = x->input + x->ni - 2 + k;
      in->value = have[k];
      if (!have[k]) {
        /* One synthetic typed edge definition per partially available
         * expression. The phi itself keeps the original join ID. */
        in->value = f->nv + x->np;
        AIR_CROSS_GROW(x->value, x->vcap, in->value + 1);
        x->value[in->value] = (AirCrossValue){v->type, in->value, x->value[i + 1].name, pred, 0, 0, 0};
        in->lhs = a;
        in->rhs = c;
      }
    }
    x->request->partial++;
  }
  return 1;
fail:
  return 0;
}

static inline int air_cross_rename(AirCross *x) {
  const AirFunction *f = x->f;
  AirFlow *g = &x->graph;
  unsigned m = f->nv, n = g->n, h = 16;
  while (h < 2 * m)
    h *= 2;
  unsigned ids = m + 1;
  /* With value numbering and PRE disabled, this walk only versions slots,
   * aliases and copies. No hash key, previous occurrence or leader is ever
   * read or written on that path. Do not reserve scratch for those tables. */
  if (!x->request->gvn && !x->request->pre) h = ids = 0;
  AirGvn vn = {.mask = h ? h - 1 : 0};
  unsigned *buf = calloc(h + 2 * ids + m + 1 + x->np + f->nvars + g->off[n], sizeof *buf);
  if (!buf)
    return 0;
  if (ids) {
    vn.keys = calloc(ids, sizeof *vn.keys);
    if (!vn.keys)
      goto fail;
  }
  vn.hash = buf;
  unsigned *last = buf + h, *prev = last + ids, *undo = prev + ids, *cur = undo + m + 1 + x->np,
           *ordinal = cur + f->nvars;
  for (unsigned b = 0; b < n; b++)
    for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++)
      ordinal[x->edge[j]] = j - g->roff[b];
  unsigned top = 0, b = 0;
  for (;;) {
    g->queue[top++] = b;
    g->tail[b] = g->child[b];
    for (unsigned p = x->head[b]; p; p = x->phi[p].next) {
      AirCrossPhi *phi = x->phi + p;
      undo[phi->id] = cur[phi->slot];
      cur[phi->slot] = phi->id;
    }
    const AirBlock *bb = &f->block[b];
    for (unsigned i = bb->start; i < bb->end; i++) {
      const AirValue *v = f->v + i;
      unsigned id = i + 1;
      AirCrossValue *d = &x->value[id];
      *d = (AirCrossValue){v->type, id, id, b, 0, 0, air_val_vec_bytes(v)};
      if ((v->op == AIR_VSET || v->op == AIR_VGET) && x->eligible[v->imm]) {
        unsigned slot = v->imm;
        unsigned writer = x->direct ? x->direct[slot] : 0;
        if (writer) {
          if (v->op == AIR_VSET) {
            if (writer != id) goto fail;
            d->root = x->value[v->a + 1].root;
          } else {
            /* The dominator walk already visited the certified writer. */
            d->root = x->value[writer].root;
          }
          if (!d->root || x->value[d->root].type != d->type) goto fail;
        } else {
          if (v->op == AIR_VSET) {
            undo[id] = cur[slot];
            cur[slot] = x->value[v->a + 1].root;
          }
          if (!cur[slot]) goto fail;
          d->root = cur[slot];
        }
        d->name = x->value[d->root].name;
      } else if (v->op == AIR_COPY && !v->aux && !v->symbol_kind && v->type == f->v[v->a].type) {
        d->root = x->value[v->a + 1].root;
        d->name = x->value[d->root].name;
      } else if (x->request->gvn || x->request->pre)
        air_cross_number(x, &vn, last, prev, id);
    }
    for (unsigned e = g->off[b]; e < g->off[b + 1]; e++)
      for (unsigned p = x->head[g->to[e]]; p; p = x->phi[p].next) {
        AirCrossPhi *phi = x->phi + p;
        if (!cur[phi->slot])
          goto fail;
        x->input[phi->first + ordinal[e]].value = cur[phi->slot];
      }
    /* Restore versions on the way out, without recursion or a slot
     * snapshot per block. Each assignment is its own undo record. */
    while (top) {
      b = g->queue[top - 1];
      unsigned child = g->tail[b];
      if (child != AIR_FLOW_NONE) {
        g->tail[b] = g->next[child];
        b = child;
        break;
      }
      bb = f->block + b;
      for (unsigned i = bb->end; i-- > bb->start;) {
        const AirValue *v = f->v + i;
        if (v->op == AIR_VSET && x->eligible[v->imm] &&
          (!x->direct || !x->direct[v->imm]))
          cur[v->imm] = undo[i + 1];
      }
      for (unsigned p = x->head[b]; p; p = x->phi[p].next)
        cur[x->phi[p].slot] = undo[x->phi[p].id];
      top--;
    }
    if (!top)
      break;
  }
  if (x->request->pre && !air_cross_pre(x, last, prev))
    goto fail;
  free(buf);
  free(vn.keys);
  return 1;
fail:
  free(buf);
  free(vn.keys);
  return 0;
}

/* A reference count would keep a dead cycle of loop phis alive. Start
 * from the same observable roots as block liveness, except that promoted
 * writes have become SSA definitions. Keep use sites distinct from their
 * canonical values so a dead alias never requests an allocator home. */
enum { AIR_CROSS_LIVE = 1, AIR_CROSS_USE = 2 };
static inline void air_cross_mark(AirCross *x, AirValueId *stack, unsigned *top, AirValueId id,
                                  unsigned flags) {
  if (!x->live[id])
    stack[(*top)++] = id;
  x->live[id] |= AIR_CROSS_LIVE | flags;
}

#include "block_cross_fixedpoint.h"

static inline int air_cross_prune(AirCross *x) {
  const AirFunction *f = x->f;
  x->max_id = f->nv + x->np;
  x->live = calloc(x->max_id + 1, sizeof *x->live);
  AirValueId *stack = malloc(x->max_id * sizeof *stack);
  if (!stack || !x->live) {
    free(stack);
    return 0;
  }
  unsigned top = 0;
#define CROSS_USE(i) air_cross_mark(x, stack, &top, (i) + 1, AIR_CROSS_USE)
  for (unsigned b = 0; b < f->nb; b++) {
    const AirBlock *bb = f->block + b;
    if (!x->graph.reachable[b]) {
      /* These blocks were deliberately excluded from renaming. */
      memset(x->live + bb->start + 1, AIR_CROSS_LIVE, bb->end - bb->start);
      continue;
    }
    if (air_exit_has_value(bb->exit))
      CROSS_USE(bb->result);
    for (unsigned i = bb->start; i < bb->end; i++) {
      const AirValue *v = f->v + i;
      if (v->op == AIR_VSET && x->eligible[v->imm])
        continue;
      if (air_mode_has_side_effect(v->op, v->aux) && !air_rem_is_nontrapping(f, v))
        CROSS_USE(i);
    }
  }
  /* Each definition enters the stack at most once. Call descriptor work
   * was bounded by air_flow_safe and phi inputs by the placement budget. */
  while (top) {
    AirValueId id = stack[--top];
    const AirCrossValue *d = x->value + id;
    if (d->root != id) {
      if (id <= f->nv && air_cross_binary(f->v + id - 1))
        x->request->reused++;
      if (!d->root || d->root > x->max_id) {
        free(stack);
        return 0;
      }
      air_cross_mark(x, stack, &top, d->root, 0);
      continue;
    }
    if (d->phi) {
      const AirCrossPhi *phi = x->phi + d->phi;
      for (unsigned j = 0; j < phi->count; j++) {
        const AirCrossInput *in = x->input + phi->first + j;
        /* A live phi must have a concrete incoming definition for each
         * retained edge. A malformed trial must decline, not make
         * sentinel value zero live and inspect its uninitialized root. */
        if (!in->value || in->value > x->max_id ||
            (in->lhs && (in->lhs > x->max_id || !in->rhs ||
                         in->rhs > x->max_id))) {
          free(stack);
          return 0;
        }
        if (in->lhs) {
          /* Synthetic PRE definitions have no original instruction. */
          x->live[in->value] = AIR_CROSS_LIVE;
          air_cross_mark(x, stack, &top, in->lhs, 0);
          air_cross_mark(x, stack, &top, in->rhs, 0);
        } else {
          air_cross_mark(x, stack, &top, in->value, 0);
        }
      }
      continue;
    }
    const AirValue *v = f->v + id - 1;
    if (v->op == AIR_CALL) {
      const AirCall *c = f->calls + v->aux;
      if (!c->is_short)
        CROSS_USE(v->a);
      for (unsigned j = 0; j < c->nargs; j++)
        CROSS_USE(f->call_args[c->arg_start + j].val);
      if (c->has_vargc_val)
        CROSS_USE(c->vargc_val);
    } else {
      int ar = air_mode_arity(v->op, v->aux);
      if (ar >= 1)
        CROSS_USE(v->a);
      if (ar >= 2)
        CROSS_USE(v->b);
      if (ar == 3)
        CROSS_USE(v->c);
    }
  }
#undef CROSS_USE
  free(stack);

  /* Compact before planning edges or homes. Keep SSA IDs stable and
   * rebuild only the indices into the two packed phi arrays. */
  unsigned np = 0, ni = 0;
  memset(x->head, 0, f->nb * sizeof *x->head);
  for (unsigned p = 1; p <= x->np; p++) {
    AirCrossPhi phi = x->phi[p];
    if (!x->live[phi.id]) {
      x->value[phi.id].phi = 0;
      if (phi.slot == AIR_FLOW_NONE)
        x->request->partial--;
      continue;
    }
    if (ni != phi.first)
      memmove(x->input + ni, x->input + phi.first, phi.count * sizeof *x->input);
    phi.first = ni;
    ni += phi.count;
    phi.next = x->head[phi.block];
    x->phi[++np] = phi;
    x->value[phi.id].phi = x->head[phi.block] = np;
  }
  x->request->phis = x->np = np;
  x->request->inputs = x->ni = ni;
  return 1;
}

/* Typed virtual slots are private by construction. Validate every access
 * before renaming: the ordinary verifier also accepts legacy scalar views
 * of vector homes. Those, scalable widths and destructive BIN_RR are not
 * interchangeable with full-width SSA snapshots. */
static inline int air_cross_vectors(const AirFunction *f) {
  unsigned slots = 0;
  if (f->x64_no_sse) return 0;
  for (unsigned a = 0; a < f->nvars; ++a)
    if (f->vars[a].type == AIR_SVEC) {
      unsigned w = f->vars[a].vec_bytes;
      if (w != 16 && w != 32 && w != 64) return 0;
      ++slots;
    }
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = f->v + i;
    unsigned w = air_val_vec_bytes(v);
    if (v->op == AIR_SVEC_REDUCE) {
      if (!x64_can_reduce(f, v)) return 0;
      continue;
    }
    if (v->op == AIR_V128_BIN_RR || (v->op >= AIR_SVEC_VL && v->op <= AIR_SVEC_EXTRACT))
      return 0;
    if (v->op == AIR_V128_LOAD && !w) return 0;
    if (v->op == AIR_V128_STORE &&
        (!air_val_vec_bytes(f->v + v->b) || (w && w != air_val_vec_bytes(f->v + v->b))))
      return 0;
    if (v->op == AIR_V128_SPLAT_RR && w == 16 && v->imm < 4) return 0;
    if (v->op == AIR_CALL) {
      const AirCall *call = f->calls + v->aux;
      for (unsigned j = 0; j < call->nargs; ++j)
        if (f->v[f->call_args[call->arg_start + j].val].type == AIR_SVEC) return 0;
    }
    if (v->op == AIR_VGET || v->op == AIR_VSET) {
      if (w != air_var_vec_bytes(f->vars + v->imm) ||
          (w && (v->aux || v->symbol_kind)) ||
          (v->op == AIR_VSET && w != air_val_vec_bytes(f->v + v->a)))
        return 0;
    }
    if (v->op == AIR_COPY && w != air_val_vec_bytes(f->v + v->a)) return 0;
    if (!w) continue;
    if (!v->vec_bytes || (w != 16 && !(w == 32 && (f->target_features & AIR_FEATURE_AVX2)) &&
                         !(w == 64 && (f->target_features & AIR_FEATURE_AVX512F))))
      return 0;
    switch (v->op) {
    case AIR_VGET: case AIR_VSET: case AIR_COPY:
    case AIR_V128_LOAD: case AIR_V128_STORE: case AIR_V128_LANE_RR:
    case AIR_V128_SPLAT_RR: case AIR_V256_FMADD_RR:
      break;
    default:
      return 0;
    }
  }
  for (unsigned b = 0; b < f->nb; ++b)
    if (air_exit_has_value(f->block[b].exit) && f->v[f->block[b].result].type == AIR_SVEC)
      return 0;
  return slots != 0;
}

/* The cross lowerer requires actual edge ordinals, not an analysis hub.
 * An indexed graph created before scheduling may be transferred to it
 * only after fresh value-map and topology verification. */
static inline int air_cross_prepare_flow_mode(const AirFunction *f,AirFlow *g,int simd,int project_hints) {
  int allow_meta = project_hints;
  if(air_flow_sparse_dispatch(f)&&!simd) {
    int indirect=0;for(unsigned b=0;b<f->nb;++b)indirect|=f->block[b].exit==AIR_JMPI;
    return (!f->source_hints||project_hints)&&air_flow_dispatch_cfg_ex(f,g,indirect,1,allow_meta);
  }
  return air_flow_prepare_ex(f,g,allow_meta)&&(!simd||air_cross_vectors(f));
}
static inline int air_cross_prepare_flow(const AirFunction *f,AirFlow *g,int simd) {
  return air_cross_prepare_flow_mode(f,g,simd,0);
}
static inline int air_cross_refresh_flow_mode(const AirFunction *f,AirFlow *g,unsigned cap,int allow_meta) {
  int sparse=air_flow_sparse_dispatch(f);unsigned *targets=NULL,nt=0;int ok=0;
  if(!air_flow_safe_ex(f,sparse||allow_meta,allow_meta))return 0;
  if(sparse) {
    if(!air_ssa_indirect_targets(f,&targets,&nt))goto done;
    if(nt) {unsigned nj=0;for(unsigned b=0;b<f->nb;++b)nj+=f->block[b].exit==AIR_JMPI;
      if(nj>262144u/nt)goto done;}
    else for(unsigned i=0;i<f->nv;++i)if(f->v[i].op==AIR_RAW_ASM||f->v[i].op==AIR_LADDR)goto done;
  } else {
    if(!allow_meta&&f->nasms)goto done;
    for(unsigned i=0;i<f->nv;++i)if(f->v[i].op==AIR_LADDR||(!allow_meta&&f->v[i].op==AIR_RAW_ASM))goto done;
  }
  ok=air_flow_refresh_values(g,f,cap,targets,nt)&&air_flow_index(g);
done:free(targets);return ok;
}
static inline int air_cross_refresh_flow(const AirFunction *f,AirFlow *g,unsigned cap) {
  return air_cross_refresh_flow_mode(f,g,cap,0);
}

/* Import a supplied direct-SSA AirFunction (f->ssa_mode != 0) straight into
 * AirCross in O(nv + nedge_args) — SKIPPING VGET/VSET scanning, dominance-
 * frontier construction, phi placement, and renaming completely! */
static inline int air_cross_import_ssa(AirCross *x, const AirFunction *f,
                                       AirCrossRequest *r, int simd) {
  if (!x || !f || !r || !f->ssa_mode || !f->nb || f->nv > AIR_MAX_VALUES)
    return 0;
  if (!x->graph.idom && !air_cross_prepare_flow_mode(f, &x->graph, simd, r->native_scalar_residency || simd))
    return 0;
  AirFlow *g = &x->graph;
  unsigned n = g->n, e = g->off[n];
  if (n != f->nb || g->roff[n] != e) return 0;
  x->f = f;
  x->request = r;
  x->budget = 32u * (f->nv + n + e + 16u);
  x->head = calloc(n + e + (f->nvars ? f->nvars : 1u), sizeof *x->head);
  if (!x->head) return 0;
  x->edge = x->head + n;
  x->eligible = x->edge + e;

  /* Map reverse CSR indices to forward physical edge indices. */
  memcpy(g->tail, g->roff, n * sizeof *g->tail);
  for (unsigned b = 0; b < n; b++) {
    for (unsigned j = g->off[b]; j < g->off[b + 1]; j++) {
      unsigned t = g->to[j], k = g->tail[t]++;
      if (k >= g->roff[t + 1] || g->from[k] != b) return 0;
      x->edge[k] = j;
    }
  }

  /* Populate AirCrossValue[1..f->nv] directly from f->v[0..f->nv-1]. */
  x->vcap = f->nv + 1u;
  x->value = calloc(x->vcap, sizeof *x->value);
  x->live = calloc(x->vcap, 1);
  if (!x->value || !x->live) return 0;
  x->max_id = f->nv;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    unsigned id = i + 1u;
    x->value[id] = (AirCrossValue){
      .type = v->type, .root = id, .name = id,
      .block = g->block[i], .home = 0, .phi = 0,
      .bytes = (uint8_t)air_val_vec_bytes(v)
    };
    if (v->op != AIR_NOP) x->live[id] = AIR_CROSS_LIVE | AIR_CROSS_USE;
  }

  /* Populate AirCrossPhi and AirCrossInput directly from block AIR_PHIs & f->edge_args[]. */
  unsigned total_phis = 0, total_inputs = 0;
  for (unsigned b = 0; b < f->nb; b++) {
    if (!g->reachable[b]) continue;
    unsigned np = air_block_nparams(&f->block[b]);
    unsigned rdeg = g->roff[b + 1] - g->roff[b];
    total_phis += np;
    total_inputs += np * rdeg;
  }
  if (total_phis) {
    x->pcap = total_phis + 2u;
    x->phi = calloc(x->pcap, sizeof *x->phi);
    x->icap = total_inputs ? total_inputs : 1u;
    x->input = calloc(x->icap, sizeof *x->input);
    if (!x->phi || !x->input) return 0;
    for (unsigned b = 0; b < f->nb; b++) {
      if (!g->reachable[b]) continue;
      const AirBlock *bk = &f->block[b];
      unsigned ps = air_block_param_start(bk);
      unsigned np = air_block_nparams(bk);
      if (!np) continue;
      unsigned rdeg = g->roff[b + 1] - g->roff[b];
      for (unsigned col = 0; col < np; col++) {
        unsigned pid = ps + col;
        if (f->v[pid].op != AIR_PHI) continue;
        unsigned p = ++x->np;
        unsigned first_in = x->ni;
        x->phi[p] = (AirCrossPhi){
          .block = b, .slot = 0, .id = pid + 1u,
          .first = first_in, .count = rdeg, .next = x->head[b]
        };
        x->value[pid + 1u].phi = x->head[b] = p;
        for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++) {
          unsigned pred = g->from[j];
          unsigned fwd_e = x->edge[j];
          unsigned local_ord = fwd_e - g->off[pred];
          unsigned ef = air_block_edge_first(&f->block[pred]);
          unsigned arg_val = 0;
          if (ef != UINT32_MAX && f->edge_arg_off && f->edge_args) {
            unsigned pe = ef + local_ord;
            unsigned a0 = f->edge_arg_off[pe];
            unsigned av = f->edge_args[a0 + col];
            if (av < f->nv) arg_val = av + 1u;
          }
          if (!arg_val) return 0;
          x->input[x->ni++] = (AirCrossInput){.pred = pred, .edge = fwd_e, .value = arg_val};
        }
      }
    }
  }
  r->phis = x->np;
  r->inputs = x->ni;
  r->placement_steps = 0; /* zero IDF work: supplied SSA! */
  return 1;
}

static inline int air_cross_build_slots_flags(AirCross *x, const AirFunction *f, AirCrossRequest *r,
                                        int simd, int private_slots,AirCsrRequestFlags csr_flags) {
  if (f && f->ssa_mode) return air_cross_import_ssa(x, f, r, simd);
  if (!f || !r || (r->count && !r->source) || f->nv > AIR_MAX_VALUES ||
      f->nvars > AIR_MAX_VALUES || (f->nv && !f->v) || (f->nvars && !f->vars)) return 0;
  if (!simd && !r->native_scalar_residency) {
    for (unsigned i = 0; i < f->nv; ++i)
      if (f->v[i].type == AIR_SVEC) return 0;
    for (unsigned i = 0; i < f->nvars; ++i)
      if (f->vars[i].type == AIR_SVEC) return 0;
  } else if (!simd) {
    for (unsigned i = 0; i < f->nv; ++i)
      if (f->v[i].type == AIR_SVEC && !air_val_vec_bytes(&f->v[i])) return 0;
    for (unsigned i = 0; i < f->nvars; ++i)
      if (f->vars[i].type == AIR_SVEC && !air_var_vec_bytes(&f->vars[i])) return 0;
  }
  if(!x->graph.idom&&!air_cross_prepare_flow_mode(f,&x->graph,simd,r->native_scalar_residency||simd))return 0;
  if(air_flow_sparse_dispatch(f)&&!simd){
    int indirect=0;for(unsigned b=0;b<f->nb;b++)indirect|=f->block[b].exit==AIR_JMPI;
    if(indirect){
      x->indirect_entry=calloc(f->nb,1);if(!x->indirect_entry)return 0;
      for(unsigned b=0;b<f->nb;b++)if(f->block[b].exit==AIR_JMPI){
        for(unsigned j=x->graph.off[b];j<x->graph.off[b+1];j++)x->indirect_entry[x->graph.to[j]]=1;
        break; /* Every source has the same conservative target union. */
      }
    }
  }
  AirFlow *g = &x->graph;
  unsigned n = g->n, e = g->off[n];
  x->f = f;
  x->request = r;
  x->budget = 32 * (f->nv + n + e);
  x->head = calloc(n + e + f->nvars, sizeof *x->head);
  if (!x->head)
    return 0;
  x->edge = x->head + n;
  x->eligible = x->edge + e;
  r->direct_exports = r->direct_reads = r->direct_rejected = r->placement_steps = 0;
  if (x->source_view) {
    for (unsigned a = 0; a < x->source_view->canonical_slots && a < f->nvars; a++)
      x->eligible[a] = air_cross_canonical_type(f->vars[a].type);
  } else {
    for (unsigned a = 0; a < r->count && a < f->nvars; a++)
      x->eligible[a] = r->source[a].cir && r->source[a].type == f->vars[a].type;
  }
  /* Don't allocate a proof map or rescan access lists in functions with
   * only mutable or unsupported source slots. OOM keeps the old path. */
  if (r->use_direct_exports && f->is_aot && !x->source_view)
    for (unsigned a = 0; a < r->count && a < f->nvars; a++)
      if (x->eligible[a] && !r->source[a].local && f->vars[a].type != AIR_SVEC) {
        x->direct = calloc(f->nvars, sizeof *x->direct);
        break;
      }
  /* Backends operating on scheduled AIR can rename private machine-word
   * slots without inventing frontend source identities. Placement checks
   * every read and write and rejects inconsistent views. */
  if (private_slots)
    for (unsigned a = 0; a < f->nvars; a++) {
      AirType t = f->vars[a].type;
      x->eligible[a] = t == AIR_I64 || t == AIR_U64 || t == AIR_I32 || t == AIR_U32 ||
                       t == AIR_F64 || t == AIR_BOOL;
    }
  if (simd)
    for (unsigned a = 0; a < f->nvars; a++)
      if (f->vars[a].type == AIR_SVEC) x->eligible[a] = 1;
  /* A borrowed graph must remain a full forward/reverse CSR pair for
   * future consumers. Reject a previously compacted/inconsistent graph.
   * Build the ordinal map against the original reverse CSR order. */
  if (g->roff[n] != e) return 0;
  memcpy(g->tail, g->roff, n * sizeof *g->tail);
  unsigned removed = 0;
  for (unsigned b = 0; b < n; b++) {
    if (!g->reachable[b]) removed += g->off[b + 1] - g->off[b];
    for (unsigned j = g->off[b]; j < g->off[b + 1]; j++) {
      unsigned t = g->to[j], k = g->tail[t]++;
      if (k >= g->roff[t + 1] || g->from[k] != b) return 0;
      x->edge[k] = j;
    }
  }
  /* Only if an unreachable incoming edge exists, create a private
   * compacted reverse CSR. Preserve forward ordinals and all cached
   * pass-state graph arrays; the all-reachable path allocates nothing. */
  if (removed) {
    x->private_reverse = malloc(((size_t)n + 1 + e - removed) * sizeof(unsigned));
    if (!x->private_reverse) return 0;
    unsigned *roff = x->private_reverse, *from = roff + n + 1;
    unsigned kept = 0;
    for (unsigned b = 0; b < n; b++) {
      roff[b] = kept;
      for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++)
        if (g->reachable[g->from[j]]) {
          from[kept] = g->from[j];
          x->edge[kept++] = x->edge[j];
        }
    }
    roff[n] = kept;
    g->roff = roff;
    g->from = from;
  }
  AIR_CROSS_GROW(x->value, x->vcap, f->nv + 1);
  unsigned before = x->budget;
  if (!air_cross_place(x,csr_flags)) return 0;
  r->placement_steps = before - x->budget;
  if (!air_cross_rename(x)) return 0;
#if defined(AIR_EXPERIMENT_SSA_FIXEDPOINT)
  if (!simd) air_cross_fixedpoint(x);
#else
  if (!simd && air_function_feature_enabled(f,AIR_OPT_FEATURE_CROSS_FIXEDPOINT))
    air_cross_fixedpoint(x);
#endif
  return air_cross_prune(x);
fail:
  return 0;
}
#undef AIR_CROSS_GROW

static inline int air_cross_build_slots(AirCross *x,const AirFunction *f,AirCrossRequest *r,int simd,int private_slots) {
  return air_cross_build_slots_flags(x,f,r,simd,private_slots,air_csr_request_flags());
}

static inline int air_cross_build_mode(AirCross *x, const AirFunction *f, AirCrossRequest *r,
                                       int simd) {
  return air_cross_build_slots(x, f, r, simd, 0);
}

static inline int air_cross_build(AirCross *x, const AirFunction *f, AirCrossRequest *r) {
  return air_cross_build_mode(x, f, r, 0);
}

/* Only the allocator adapter assigns homes. All source reads of one
 * edge precede all destination writes, including on loop backedges. */
typedef struct {
  unsigned block, value;
} AirCrossSnapshot;
typedef struct {
  unsigned id;           /* Cross-SSA value root ID (1..max_id) */
  unsigned reg_home;     /* 1-based location index for register residence in region */
  unsigned spill_home;   /* 1-based location index for spill residence outside region */
  uint8_t *member;       /* nb-byte mask: 1 => value resides in reg_home in block b */
  uint8_t *live_in;      /* nb-byte mask: 1 => value is live-in before phis at block b */
  uint8_t def_in_region; /* 1 => definition of id lies inside member[d->block] */
  uint8_t store_at_def;  /* 1 => also back spill_home at def (FTLC store_at_definitions) */
  int next_for_val;      /* next disjoint region split for the same value id, or -1 */
} AirCrossRegionSplit;
typedef struct AirCrossLower AirCrossLower;
struct AirCrossLower {
  AirCross *x;
  AirFunction out;
  uint32_t *map, *scratch;
  AirSourceEdge *hint_rows; AirSourceHints hints; int project_hints;
  /* Optional PGO projection across split edges (owned when allocated). */
  const float *edge_share;
  uint32_t *pgo_counts;
  uint16_t *pgo_probs;
  /* Optional block-local materialization of immutable cross SSA roots.
   * This is not keyed by physical home: distinct roots may share a color. */
  AirCrossSnapshot *snapshots;
  unsigned snapshot_reads, snapshot_reuses;
  int reuse_snapshots, overflow;
  /* Optional precolored prefix. One entry describes a physical location,
   * shared by disjoint SSA ranges. Negative registers denote actual spills. */
  int *regs;
  AirVar *locations;
  unsigned nlocations;
  /* Physical liveness at original boundaries and after edge insertion. */
  unsigned *borders, *live_out;
  /* Optional immutable spill reload loan, using an already allocated
   * physical handle. Only ordinary reads in certified loop members use it. */
  unsigned loan_id, loan_home, loan_pre, loan_read;
  uint8_t *loan_members;
  /* Optional native consumer of an entire colored phi edge. Null preserves
   * the compatibility adapter and all shared/portable callers. Return 1
   * only after recording the actual final transfer block and physical plan;
   * 0 emits the old copies, -1 rejects this private trial. */
  int (*direct_edge)(AirCrossLower *, unsigned edge, unsigned ordinal,
                     unsigned block, unsigned target, void *ctx);
  void *direct_edge_ctx;
  const unsigned *opaque_map; /* original slot -> adapter slot; valid only for retained slots */
  const unsigned *block_map, *split_map; /* borrowed from map, native verification only */
  /* General profile-weighted regional live-range splits & spill evictions. */
  AirCrossRegionSplit *splits;
  unsigned nsplits, split_cap;
  int *split_of; /* max_id+1 entries: index into splits[], or -1 */
  unsigned region_evictions, region_reloads, region_stores;
  double weighted_spill_before, weighted_spill_after;
};
static inline void air_cross_dispose(AirCrossLower *l) {
  AirFunction *o = &l->out;
  free(o->v);
  free(o->block);
  free(o->vars);
  free(o->calls);
  free(o->call_args);
  free(o->switches);
  free(o->switch_cases);
  free(o->block_lines);
  free(l->borders);
  free(l->live_out);
  free(l->loan_members);
  if (l->splits) {
    for (unsigned i = 0; i < l->nsplits; i++) {
      free(l->splits[i].member);
      free(l->splits[i].live_in);
    }
    free(l->splits);
  }
  free(l->hint_rows);
  free(l->pgo_counts);
  free(l->pgo_probs);
  free(l->split_of);
  free(l->regs);
  free(l->locations);
  free(l->map);
  free(l->snapshots);
  *l = (AirCrossLower){0};
}
static inline void air_cross_home(AirCrossLower *l, unsigned id) {
  AirCrossValue *d = l->x->value + id;
  if (!d->home) {
    l->out.vars[l->out.nvars] = (AirVar){.type = d->type, .vec_bytes = d->bytes};
    d->home = ++l->out.nvars;
  }
}
static inline unsigned air_cross_emit(AirCrossLower *l, AirValue v) {
  AirFunction *o = &l->out;
  if (o->nv == o->vcap) {
    l->overflow = 1;
    return 0;
  }
  if (v.op == AIR_VSET || v.op == AIR_VGET)
    o->vars[v.imm].uses++;
  o->v[o->nv] = v;
  return o->nv++;
}
static inline int air_cross_has_split(const AirCrossLower *l, unsigned id) {
  return l->x && l->split_of && l->splits && id && id <= l->x->max_id && l->split_of[id] >= 0;
}
static inline const AirCrossRegionSplit *air_cross_split_at(const AirCrossLower *l,
                                                            unsigned id, unsigned b) {
  if (!air_cross_has_split(l, id))
    return NULL;
  for (int idx = l->split_of[id]; idx >= 0; idx = l->splits[idx].next_for_val) {
    if ((unsigned)idx < l->nsplits && l->splits[idx].member[b])
      return &l->splits[idx];
  }
  return NULL;
}
static inline unsigned air_cross_home_at(const AirCrossLower *l, unsigned id, unsigned b) {
  const AirCrossRegionSplit *sp = air_cross_split_at(l, id, b);
  return sp ? sp->reg_home : l->x->value[id].home;
}
static inline unsigned air_cross_read_home(AirCrossLower *l, unsigned id, unsigned home) {
  AirCrossValue *d = l->x->value + id;
  if (air_cross_literal(l->x, id))
    return air_cross_emit(l, l->x->f->v[id - 1]);
  if (!home) {
    l->overflow = 1;
    return 0;
  }
  return air_cross_emit(l, (AirValue){.op = AIR_VGET, .type = d->type, .vec_bytes = d->bytes, .imm = home - 1});
}
static inline unsigned air_cross_read(AirCrossLower *l, unsigned id) {
  return air_cross_read_home(l, id, l->x->value[id].home);
}
static inline unsigned air_cross_read_at(AirCrossLower *l, unsigned id, unsigned b) {
  return air_cross_read_home(l, id, air_cross_home_at(l, id, b));
}
/* A predecessor with a single exit can pass a local register directly. */
/* The block-local AIR operand contract still needs a snapshot at the
 * first use of a cross-block SSA identity, but not at each alias. Never
 * cache edge transfers or loop loans: their physical inputs can differ.
 * Local register allocation sees the full snapshot lifetime via map[]. */
static inline unsigned air_cross_block_read(AirCrossLower *l, unsigned id, unsigned b) {
  AirCrossValue *d = l->x->value + id;
  if (air_cross_has_split(l, id))
    return air_cross_read_at(l, id, b);
  if (!d->home && l->x->f->ssa_mode && id && id <= l->x->f->nv &&
      l->x->f->v[id - 1].op == AIR_FRAME_ADDR)
    return air_cross_emit(l, l->x->f->v[id - 1]);
  if (!l->snapshots || d->bytes || !d->home ||
      (d->type != AIR_U64 && d->type != AIR_I64 &&
       d->type != AIR_U32 && d->type != AIR_I32 && d->type != AIR_BOOL &&
       d->type != AIR_F64 && d->type != AIR_F32) ||
      air_cross_literal(l->x, id) || l->loan_id == id)
    return air_cross_read(l, id);
  AirCrossSnapshot *s = l->snapshots + id;
  if (s->block == b + 1) {
    ++l->snapshot_reuses;
    return s->value;
  }
  s->block = b + 1;
  ++l->snapshot_reads;
  return s->value = air_cross_read(l, id);
}
static inline int air_cross_local_input(AirCross *x, unsigned pred, unsigned id) {
  return !x->value[id].phi && x->value[id].block == pred &&
         x->graph.off[pred + 1] - x->graph.off[pred] == 1;
}
static inline unsigned air_cross_input_read(AirCrossLower *l, unsigned pred, unsigned id) {
  return air_cross_local_input(l->x, pred, id) ? l->map[id - 1] : air_cross_read_at(l, id, pred);
}

/* Only after coloring can a transfer become a no-op. Unassigned
 * operands (including rematerialized literals) never compare equal. */
static inline int air_cross_move(const AirCross *x, const AirCrossPhi *phi,
                                 const AirCrossInput *in) {
  const AirCrossValue *d = x->value + phi->id;
  return d->root == phi->id && in->value != phi->id &&
         (in->lhs || !d->home || d->home != x->value[in->value].home);
}
static inline int air_cross_move_at(const AirCrossLower *l, const AirCrossPhi *phi,
                                    const AirCrossInput *in) {
  if (!l->nsplits)
    return air_cross_move(l->x, phi, in);
  const AirCross *x = l->x;
  const AirCrossValue *d = x->value + phi->id;
  if (d->root != phi->id)
    return 0;
  if (in->lhs)
    return 1;
  unsigned dst = air_cross_home_at(l, phi->id, phi->block);
  unsigned src = air_cross_home_at(l, in->value, in->pred);
  if (in->value == phi->id && dst == src)
    return 0;
  if (!dst || dst != src)
    return 1;
  const AirCrossRegionSplit *sp = air_cross_split_at(l, phi->id, phi->block);
  if (sp && sp->store_at_def)
    return 1;
  return 0;
}

/* Three-phase edge transition:
 *   1. Region-exit saves (reg -> spill) free registers before phi writes/reloads.
 *   2. Parallel phi copies read all sources (at pred homes) before writing dests (at succ homes).
 *   3. Region-entry reloads (spill -> reg) populate registers for the successor region. */
static inline void air_cross_copies(AirCrossLower *l, unsigned e, unsigned ordinal) {
  AirCross *x = l->x;
  unsigned pred = x->graph.block[0]; /* unused placeholder */
  (void)pred;
  unsigned succ = x->graph.to[e];
  unsigned src_block = 0;
  if (l->nsplits) {
    /* Recover predecessor block via binary search on g->off[]. */
    unsigned lo = 0, hi = x->graph.n;
    while (lo + 1 < hi) {
      unsigned mid = (lo + hi) / 2;
      if (x->graph.off[mid] <= e) lo = mid;
      else hi = mid;
    }
    src_block = lo;
    for (unsigned k = 0; k < l->nsplits; k++) {
      const AirCrossRegionSplit *sp = &l->splits[k];
      if (sp->def_in_region && !sp->store_at_def && sp->live_in[succ] &&
          sp->member[src_block] && !sp->member[succ]) {
        const AirCrossValue *d = x->value + sp->id;
        unsigned val = air_cross_read_home(l, sp->id, sp->reg_home);
        air_cross_emit(l, (AirValue){.op = AIR_VSET, .type = d->type, .vec_bytes = d->bytes,
                                     .a = val, .imm = sp->spill_home - 1});
        l->region_stores++;
      }
    }
  }
  unsigned first = x->head[succ];
  for (unsigned p = first; p; p = x->phi[p].next) {
    const AirCrossInput *in = x->input + x->phi[p].first + ordinal;
    if (!air_cross_move_at(l, x->phi + p, in))
      continue;
    if (!in->lhs)
      l->scratch[p] = air_cross_input_read(l, in->pred, in->value);
    else {
      AirValue expr = x->f->v[x->phi[p].id - 1];
      expr.a = air_cross_input_read(l, in->pred, in->lhs);
      expr.b = air_cross_input_read(l, in->pred, in->rhs);
      l->scratch[p] = air_cross_emit(l, expr);
    }
  }
  for (unsigned p = first; p; p = x->phi[p].next) {
    if (!air_cross_move_at(l, x->phi + p, x->input + x->phi[p].first + ordinal))
      continue;
    AirCrossValue *d = x->value + x->phi[p].id;
    unsigned dst = air_cross_home_at(l, x->phi[p].id, succ);
    air_cross_emit(
        l, (AirValue){.op = AIR_VSET, .type = d->type, .vec_bytes = d->bytes, .a = l->scratch[p], .imm = dst - 1});
    const AirCrossRegionSplit *sp = air_cross_split_at(l, x->phi[p].id, succ);
    if (sp && sp->store_at_def && dst != sp->spill_home) {
      air_cross_emit(l, (AirValue){.op = AIR_VSET, .type = d->type, .vec_bytes = d->bytes,
                                   .a = l->scratch[p], .imm = sp->spill_home - 1});
      l->region_stores++;
    }
  }
  if (l->nsplits) {
    for (unsigned k = 0; k < l->nsplits; k++) {
      const AirCrossRegionSplit *sp = &l->splits[k];
      if (sp->live_in[succ] && !sp->member[src_block] && sp->member[succ]) {
        const AirCrossValue *d = x->value + sp->id;
        unsigned val = air_cross_read_home(l, sp->id, sp->spill_home);
        air_cross_emit(l, (AirValue){.op = AIR_VSET, .type = d->type, .vec_bytes = d->bytes,
                                     .a = val, .imm = sp->reg_home - 1});
        l->region_reloads++;
      }
    }
  }
}

static inline void air_cross_emit_hoists(AirCrossLower *l, unsigned e, unsigned pre,
                                         unsigned line, int is_split) {
  AirCross *x = l->x;
  if (!x->hoist_ehead || !x->hoist_ehead[e]) return;
  const AirFunction *f = x->f;
  unsigned m = f->nv;
  for (unsigned hid = x->hoist_ehead[e]; hid; hid = x->hoist_next[hid]) {
    if (x->hoist_edge[hid] != e + 1u) continue;
    AirValue hv = f->v[hid - 1];
    hv.line = line;
    hv.debug_location = 0;
    int har = air_mode_arity(hv.op, hv.aux);
    unsigned hops[3] = {hv.a, hv.b, hv.c};
    unsigned mapped[3] = {0, 0, 0};
    for (int k = 0; k < har; k++) {
      unsigned r = x->value[hops[k] + 1].root;
      if (air_cross_literal(x, r))
        mapped[k] = air_cross_emit(l, f->v[r - 1]);
      else if (r <= m && x->hoist_edge[r] == e + 1u)
        mapped[k] = x->hoist_map[r] - 1u;
      else if (!is_split && !x->value[r].phi && x->value[r].block == pre)
        mapped[k] = l->map[r - 1];
      else
        mapped[k] = is_split ? air_cross_read(l, r) : air_cross_block_read(l, r, pre);
    }
    if (har >= 1) hv.a = mapped[0];
    if (har >= 2) hv.b = mapped[1];
    if (har == 3) hv.c = mapped[2];
    unsigned emitted = air_cross_emit(l, hv);
    x->hoist_map[hid] = emitted + 1u;
    unsigned hhome = x->value[hid].home;
    if (hhome) {
      AirCrossValue *hd = x->value + hid;
      air_cross_emit(l, (AirValue){.op = AIR_VSET, .type = hd->type, .vec_bytes = hd->bytes,
                                   .a = emitted, .imm = hhome - 1u});
    }
  }
}

static inline void air_cross_transfer(AirCrossLower *l, unsigned e, unsigned ordinal,
                                      unsigned block, unsigned target, int moves) {
  if (moves && l->direct_edge) {
    int accepted = l->direct_edge(l, e, ordinal, block, target, l->direct_edge_ctx);
    if (accepted) {
      if (accepted < 0) l->overflow = 1;
      return;
    }
  }
  air_cross_copies(l, e, ordinal);
}

static inline int air_cross_snapshot_enabled(const AirFunction *f) {
  return f->is_aot && air_function_feature_or_legacy(f,AIR_OPT_FEATURE_CROSS_SNAPSHOTS,
                                                    f->x64_opt_flags&AIR_OPT_CROSS_SNAPSHOTS);
}

static inline int air_cross_lower(AirCross *x, AirCrossLower *l) {
  const AirFunction *f = x->f;
  AirFlow *g = &x->graph;
  unsigned m = f->nv, n = g->n, edges = g->off[n], nb = n, ns = 0, nc = 0;
  unsigned bound = (f->ssa_mode ? 4 * m + f->ncall_args + 16 : 2 * m) + 4 * x->ni + 4 * x->nhoisted + (l->loan_id ? 2 : 0);
  /* Many aliases vanish. Only actual emitted size is an AIR limit. */
  if (bound > AIR_MAX_VALUES)
    bound = AIR_MAX_VALUES;
  l->x = x;
  if (l->reuse_snapshots && f->is_aot)
    /* On allocation failure retain the original adapter, not a second plan. */
    l->snapshots = calloc(x->max_id + 1, sizeof *l->snapshots);
  l->map = calloc(m + x->np + 1 + n + 3 * edges + f->nvars, sizeof *l->map);
  if (!l->map)
    return 0;
  l->scratch = l->map + m;
  unsigned *block = l->scratch + x->np + 1, *split = block + n, *ordinal = split + edges,
           *moves = ordinal + edges, *opaque = moves + edges;
  if (l->direct_edge) { l->block_map = block; l->split_map = split; l->opaque_map = opaque; }
  unsigned extra_transfers = 0;
  for (unsigned p = 1; p <= x->np; p++) {
    AirCrossPhi *phi = x->phi + p;
    for (unsigned j = 0; j < phi->count; j++) {
      AirCrossInput *in = x->input + phi->first + j;
      if (air_cross_move_at(l, phi, in)) {
        if(f->block[in->pred].exit==AIR_JMPI)return 0;
        moves[in->edge] = 1;
        if (l->regs)
          x->request->copies++;
      }
    }
  }
  if (x->hoist_ehead) {
    for (unsigned e = 0; e < edges; e++)
      if (x->hoist_ehead[e]) moves[e] = 1;
  }
  if (l->nsplits) {
    for (unsigned b = 0; b < n; b++) {
      if (!g->reachable[b]) continue;
      for (unsigned e = g->off[b]; e < g->off[b + 1]; e++) {
        unsigned s = g->to[e];
        for (unsigned k = 0; k < l->nsplits; k++) {
          const AirCrossRegionSplit *sp = &l->splits[k];
          if (!sp->live_in[s]) continue;
          int reload = !sp->member[b] && sp->member[s];
          int save = sp->def_in_region && !sp->store_at_def && sp->member[b] && !sp->member[s];
          if (reload || save) {
            moves[e] = 1;
            extra_transfers += (unsigned)(reload + save);
          }
        }
      }
    }
    if (2 * extra_transfers + 2 * l->nsplits > AIR_MAX_VALUES - bound)
      bound = AIR_MAX_VALUES;
    else
      bound += 2 * extra_transfers + 2 * l->nsplits;
  }
  for (unsigned b = 0; b < n; b++) {
    for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++)
      ordinal[x->edge[j]] = j - g->roff[b];
    if(f->block[b].exit==AIR_JMPI)
      for(unsigned e=g->off[b];e<g->off[b+1];e++)if(moves[e])return 0;
    if (f->block[b].exit == AIR_SWITCH) {
      ns++;
      nc += g->off[b + 1] - g->off[b] - 1;
    }
    if (g->reachable[b] && g->off[b + 1] - g->off[b] > 1)
      for (unsigned e = g->off[b]; e < g->off[b + 1]; e++)
        if (moves[e])
          nb++;
  }
  if (nb > AIR_MAX_BLOCKS)
    return 0;
  /* Only a split fallthrough must immediately follow its predecessor.
   * Keep all other edge blocks out of the original layout. */
  unsigned next = 0;
  for (unsigned b = 0; b < n; b++) {
    block[b] = next++;
    unsigned e = g->off[b];
    if (g->reachable[b] && f->block[b].exit == AIR_JNZ && moves[e])
      split[e] = next++;
  }
  unsigned extra = next;
  for (unsigned b = 0; b < n; b++)
    if (g->reachable[b] && g->off[b + 1] - g->off[b] > 1)
      for (unsigned e = g->off[b]; e < g->off[b + 1]; e++)
        if (!split[e] && moves[e])
          split[e] = extra++;
  if (l->borders) {
    /* A single successor installs the phi destinations in the predecessor.
     * A branch still carries the union of its sources to the edge blocks.
     * Each split, including duplicate switch targets, exits with the
     * successor entry state. No liveness depends on layout adjacency. */
    l->live_out = calloc(nb, sizeof *l->live_out);
    if (!l->live_out)
      return 0;
    for (unsigned b = 0; b < n; b++) {
      unsigned first = g->off[b], end = g->off[b + 1];
      l->live_out[block[b]] = !g->reachable[b] ? ~0u :
          end - first == 1 ? l->borders[g->to[first]] : l->borders[n + b];
      for (unsigned e = first; e < end; e++)
        if (split[e])
          l->live_out[split[e]] = l->borders[g->to[e]];
    }
  }
  AirFunction *o = &l->out;
  *o = *f;
  o->nv = o->nvars = o->nswitch_cases = o->nswitches = 0;
  o->nb = nb;
  o->vcap = bound;
  o->bcap = nb;
  o->varcap = m + x->np + f->nvars + l->nlocations;
  o->switchcap = ns;
  o->switch_casecap = nc;
  o->callcap = f->ncalls;
  o->call_argcap = f->ncall_args;
  if (nb != f->nb) {
    if (f->block_counts) {
      l->pgo_counts = calloc(nb, sizeof *l->pgo_counts);
      if (!l->pgo_counts) return 0;
      for (unsigned b = 0; b < n; b++) {
        uint32_t bc = f->block_counts[b];
        l->pgo_counts[block[b]] = bc;
        for (unsigned e = g->off[b]; e < g->off[b + 1]; e++) {
          if (!split[e]) continue;
          unsigned s = g->to[e];
          uint32_t sc = f->block_counts[s];
          if (!bc || !sc) {
            l->pgo_counts[split[e]] = 0;
          } else {
            float share = l->edge_share ? l->edge_share[e] : 0.5f;
            if (share < 0.0f) share = 0.0f;
            else if (share > 1.0f) share = 1.0f;
            double est = (double)bc * (double)share + 0.5;
            uint32_t c = est >= (double)UINT32_MAX ? UINT32_MAX : (uint32_t)est;
            if (!c && share > 0.0f) c = 1u;
            if (c > bc) c = bc;
            l->pgo_counts[split[e]] = c;
          }
        }
      }
      o->block_counts = l->pgo_counts;
    } else {
      o->block_counts = NULL;
    }
    if (f->branch_prob) {
      l->pgo_probs = calloc(nb, sizeof *l->pgo_probs);
      if (!l->pgo_probs) return 0;
      for (unsigned b = 0; b < nb; b++) l->pgo_probs[b] = 32768u;
      for (unsigned b = 0; b < n; b++) l->pgo_probs[block[b]] = f->branch_prob[b];
      o->branch_prob = l->pgo_probs;
    } else {
      o->branch_prob = NULL;
    }
  }
  o->v = malloc(bound * sizeof *o->v);
  o->block = calloc(nb, sizeof *o->block);
  o->vars = calloc(o->varcap, sizeof *o->vars);
  o->switches = calloc(ns, sizeof *o->switches);
  o->switch_cases = calloc(nc, sizeof *o->switch_cases);
  o->calls = malloc(f->ncalls * sizeof *o->calls);
  o->call_args = malloc(f->ncall_args * sizeof *o->call_args);
  o->ssa_mode = 0;
  o->edge_arg_off = NULL; o->edge_args = NULL; o->nedges = o->edge_cap = 0; o->nedge_args = o->edge_arg_cap = 0;
  o->block_lines = NULL; o->block_line_cap = 0;
  if (f->block_lines && nb) {
    o->block_lines = (int *)calloc(nb, sizeof(int));
    if (!o->block_lines) return 0;
    o->block_line_cap = nb;
    for (unsigned b = 0; b < n; b++)
      o->block_lines[block[b]] = air_block_line(f, b);
  }
  o->accesses = NULL; o->naccesses = o->access_cap = 0;
  if (!o->v || !o->block || !o->vars || (ns && !o->switches) || (nc && !o->switch_cases) ||
      (f->ncalls && !o->calls) || (f->ncall_args && !o->call_args))
    return 0;
  if (l->nlocations > o->varcap - f->nvars)
    return 0;
  for (unsigned i = 0; i < l->nlocations; i++)
    o->vars[o->nvars++] = l->locations[i];
  for (unsigned i = 0; i < m; i++)
    if (x->live[i + 1] && (f->v[i].op == AIR_VSET || f->v[i].op == AIR_VGET) &&
        (!g->reachable[g->block[i]] || !x->eligible[f->v[i].imm]))
      opaque[f->v[i].imm] = 1;
  for (unsigned a = 0; a < f->nvars; a++)
    if (opaque[a]) {
      opaque[a] = o->nvars;
      o->vars[o->nvars++] = (AirVar){.type = f->vars[a].type, .vec_bytes = f->vars[a].vec_bytes};
    }
  if (!l->regs) {
    for (unsigned p = 1; p <= x->np; p++)
      air_cross_home(l, x->phi[p].id);
    for (unsigned j = 0; j < x->ni; j++) {
      AirCrossInput *in = x->input + j;
      unsigned src[] = {in->lhs ? 0 : in->value, in->lhs, in->rhs};
      for (unsigned k = 0; k < 3; k++)
        if (src[k] && !air_cross_literal(x, src[k]) && !air_cross_local_input(x, in->pred, src[k]))
          air_cross_home(l, src[k]);
    }
    for (unsigned i = 0; i < m; i++) {
      unsigned id = x->value[i + 1].root;
      if (x->live[i + 1] && f->v[i].op != AIR_VSET && x->value[id].block != g->block[i] &&
          !air_cross_literal(x, id))
        air_cross_home(l, id);
    }
    if (f->ssa_mode) {
      for (unsigned b = 0; b < n; b++) {
        if (!g->reachable[b]) continue;
        const AirBlock *fb = f->block + b;
        for (unsigned i = fb->start; i < fb->end; i++) {
          const AirValue *v = f->v + i;
          if (v->op == AIR_NOP) continue;
          if (v->op == AIR_CALL && f->calls && (unsigned)v->aux < f->ncalls) {
            const AirCall *c = &f->calls[v->aux];
            if (!c->is_short && x->value[v->a + 1].block != b && !air_cross_literal(x, x->value[v->a + 1].root))
              air_cross_home(l, x->value[v->a + 1].root);
            for (unsigned j = 0; j < c->nargs; j++) {
              unsigned av = f->call_args[c->arg_start + j].val;
              unsigned r = x->value[av + 1].root;
              if ((x->value[r].block != b || x->value[r].phi) && !air_cross_literal(x, r))
                air_cross_home(l, r);
            }
            if (c->has_vargc_val) {
              unsigned r = x->value[c->vargc_val + 1].root;
              if ((x->value[r].block != b || x->value[r].phi) && !air_cross_literal(x, r))
                air_cross_home(l, r);
            }
            continue;
          }
          int ar = air_mode_arity(v->op, v->aux);
          unsigned ops[3] = {v->a, v->b, v->c};
          for (int j = 0; j < ar; j++) {
            unsigned r = x->value[ops[j] + 1].root;
            if ((x->value[r].block != b || x->value[r].phi) && !air_cross_literal(x, r))
              air_cross_home(l, r);
          }
        }
        if (air_exit_has_value(fb->exit)) {
          unsigned r = x->value[fb->result + 1].root;
          if ((x->value[r].block != b || x->value[r].phi) && !air_cross_literal(x, r))
            air_cross_home(l, r);
        }
      }
    }
  }
  if (f->ncalls) memcpy(o->calls, f->calls, (size_t)f->ncalls * sizeof *o->calls);
  if (f->ncall_args) memcpy(o->call_args, f->call_args, (size_t)f->ncall_args * sizeof *o->call_args);
  unsigned *map = l->map;
  for (unsigned b = 0; b < n; b++) {
    const AirBlock *old = f->block + b;
    AirBlock *bb = o->block + block[b];
    *bb = *old;
    bb->start = o->nv;
    bb->param_start = o->nv;
    bb->edge_first = UINT32_MAX;
    bb->flags &= (uint16_t)~(AIR_BLOCK_HAS_PARAMS | AIR_BLOCK_HAS_EDGES);
    for (unsigned i = old->start; i < old->end; i++) {
      AirValue v = f->v[i];
      unsigned id = x->value[i + 1].root;
      AirCrossValue *d = x->value + id;
      if (!x->live[i + 1] || (d->phi && !(x->live[i + 1] & AIR_CROSS_USE)))
        continue;
      if (x->hoist_edge && x->hoist_edge[i + 1]) {
        if (x->value[i + 1].home)
          map[i] = air_cross_block_read(l, i + 1, b);
        continue;
      }
      if (id != i + 1 || d->phi) {
        unsigned before=o->nv;
        if (l->loan_id == id && l->loan_members && l->loan_members[b])
          map[i] = air_cross_emit(l, (AirValue){.op = AIR_VGET, .type = d->type, .imm = l->loan_home - 1});
        else
          map[i] = d->block == b && !d->phi ? map[id - 1] : air_cross_block_read(l, id, b);
        /* A newly materialized snapshot/literal is this use, not the
           original definition in an unrelated source line. A reused
           snapshot emits no instruction and retains its earlier origin. */
        if(o->x64_debug&&o->nv>before&&map[i]>=before){
          o->v[map[i]].line=v.line;o->v[map[i]].debug_location=v.debug_location;
        }
        continue;
      }
      int ar = air_mode_arity(v.op, v.aux);
#define AIR_CROSS_OP_USE(op_id) ( \
  (f->ssa_mode && ((x->value[(op_id)+1].block != b) || x->value[(op_id)+1].phi)) \
    ? air_cross_block_read(l, x->value[(op_id)+1].root, b) : map[(op_id)])
      if (ar >= 1 || (v.op == AIR_CALL && !f->calls[v.aux].is_short))
        v.a = AIR_CROSS_OP_USE(v.a);
      if (ar >= 2)
        v.b = AIR_CROSS_OP_USE(v.b);
      if (ar == 3)
        v.c = AIR_CROSS_OP_USE(v.c);
      if (f->ssa_mode && v.op == AIR_CALL && f->calls && (unsigned)v.aux < f->ncalls) {
        AirCall *oc = &o->calls[v.aux];
        for (unsigned j = 0; j < oc->nargs; j++)
          o->call_args[oc->arg_start + j].val = AIR_CROSS_OP_USE(f->call_args[oc->arg_start + j].val);
        if (oc->has_vargc_val)
          oc->vargc_val = AIR_CROSS_OP_USE(f->calls[v.aux].vargc_val);
      }
      if(v.op==AIR_LADDR){
        if((unsigned)v.aux>=f->nb)return 0;
        v.aux=(int)block[(unsigned)v.aux];
      }
      if (v.op == AIR_VGET || v.op == AIR_VSET)
        v.imm = opaque[v.imm];
      map[i] = air_cross_emit(l, v);
      unsigned def_home = air_cross_home_at(l, id, b);
      if (def_home) {
        air_cross_emit(
            l, (AirValue){.op = AIR_VSET, .type = d->type, .vec_bytes = d->bytes, .a = map[i], .imm = def_home - 1});
        const AirCrossRegionSplit *sp = air_cross_split_at(l, id, b);
        if (sp && sp->store_at_def && def_home != sp->spill_home) {
          air_cross_emit(
              l, (AirValue){.op = AIR_VSET, .type = d->type, .vec_bytes = d->bytes, .a = map[i], .imm = sp->spill_home - 1});
          l->region_stores++;
        }
      }
    }
    if (air_exit_has_value(bb->exit))
      bb->result = AIR_CROSS_OP_USE(old->result);
#undef AIR_CROSS_OP_USE
    unsigned first = g->off[b], end = g->off[b + 1];
    if (l->loan_id && b == l->loan_pre) {
      AirCrossValue *d = x->value + l->loan_id;
      unsigned value = air_cross_read(l, l->loan_id);
      l->loan_read = value + 1;
      air_cross_emit(l, (AirValue){.op = AIR_VSET, .type = d->type, .a = value, .imm = l->loan_home - 1});
    }
    if (g->reachable[b] && end - first == 1) {
      air_cross_emit_hoists(l, first, b, air_block_line(f, b), 0);
      air_cross_transfer(l, first, ordinal[first], block[b], block[g->to[first]], moves[first]);
    }
    bb->end = o->nv;
    if (bb->exit == AIR_SWITCH) {
      AirSwitch sw = f->switches[old->target];
      unsigned start = sw.start;
      sw.start = o->nswitch_cases;
      sw.default_block = split[first] ? split[first] : block[g->to[first]];
      for (unsigned k = 0; k < sw.count; k++) {
        unsigned e = first + 1 + k;
        AirSwitchCase c = f->switch_cases[start + k];
        c.block = split[e] ? split[e] : block[g->to[e]];
        o->switch_cases[o->nswitch_cases++] = c;
      }
      bb->target = o->nswitches;
      o->switches[o->nswitches++] = sw;
    } else if (bb->exit == AIR_JMP) {
      unsigned e = end - 1;
      bb->target = split[e] ? split[e] : block[g->to[e]];
    } else if (bb->exit == AIR_JNZ) {
      unsigned e = end - 1;
      unsigned new_ft = split[first] ? split[first] : block[g->to[first]];
      bb->target = split[e] ? split[e] : block[g->to[e]];
      if ((old->flags & AIR_BLOCK_EXPLICIT_FALSE) || new_ft != block[b] + 1)
        air_block_set_jnz_false(bb, new_ft);
      else
        air_block_clear_jnz_false(bb);
    }
    if (bb->exit == AIR_JNZ && split[first]) {
      AirBlock *edge = o->block + split[first];
      edge->start = o->nv;
      air_cross_emit_hoists(l, first, b, air_block_line(f, b), 1);
      air_cross_transfer(l, first, ordinal[first], split[first], block[g->to[first]], moves[first]);
      edge->end = o->nv;
      edge->exit = AIR_JMP;
      edge->target = block[g->to[first]];
    }
  }
  for (unsigned e = 0; e < edges; e++)
    if (split[e] >= next) {
      AirBlock *edge = o->block + split[e];
      edge->start = o->nv;
      unsigned hpre = x->hoist_pre ? x->hoist_pre[e] : 0;
      air_cross_emit_hoists(l, e, hpre, hpre < n ? air_block_line(f, hpre) : 0, 1);
      air_cross_transfer(l, e, ordinal[e], split[e], block[g->to[e]], moves[e]);
      edge->end = o->nv;
      edge->exit = AIR_JMP;
      edge->target = block[g->to[e]];
    }
  if (!f->ssa_mode) {
    for (unsigned i = 0; i < f->ncalls; i++) {
      o->calls[i] = f->calls[i];
      if (o->calls[i].has_vargc_val)
        o->calls[i].vargc_val = map[f->calls[i].vargc_val];
    }
    for (unsigned i = 0; i < f->ncall_args; i++) {
      o->call_args[i] = f->call_args[i];
      if (f->call_args[i].val < m)
        o->call_args[i].val = map[f->call_args[i].val];
    }
  }
  if(l->project_hints&&f->source_hints){
    /* Source probability belongs to the validated source branch, not its
     * lexical block number. A taken edge may now land on a split block. */
    o->source_hints=NULL;
    for(unsigned b=0;b<n;b++){
      unsigned h=air_source_taken_hint_threaded(f,b);if(!h)continue;
      unsigned old=g->off[b],bb=block[b];
      if(g->off[b+1]-old!=2||g->to[old+1]!=f->block[b].target)return 0;
      unsigned next=split[old+1]?split[old+1]:block[g->to[old+1]];
      if(o->block[bb].exit!=AIR_JNZ||o->block[bb].target!=next||
         air_block_line(o,bb)!=air_block_line(f,b))continue;
      if(!l->hint_rows){l->hint_rows=calloc(nb,sizeof *l->hint_rows);if(!l->hint_rows)return 0;}
      l->hint_rows[bb]=(AirSourceEdge){next,air_block_line(o,bb),(uint16_t)h};
    }
    if(l->hint_rows){l->hints=(AirSourceHints){nb,l->hint_rows};o->source_hints=&l->hints;}
  }
  x->request->splits = nb - n;
  return !l->overflow && (o->skip_verify||air_valid(o))&&(!x->indirect_entry||!o->nasms||air_closed_elf_labels_after_valid(o,NULL));
}

/* Optional AirScev SSA adapter when block_loop_info.h is included alongside
 * block_cross_ssa.h. Exposes AirCross phis directly to AirScev without
 * introducing a circular header dependency. */
static inline unsigned air_cross_scev_root(const void *ctx, unsigned id) {
  const AirCross *x = (const AirCross *)ctx;
  return (x && id && id <= x->max_id) ? x->value[id].root : 0;
}
static inline AirBlockId air_cross_scev_block(const void *ctx, unsigned id) {
  const AirCross *x = (const AirCross *)ctx;
  return (x && id && id <= x->max_id) ? x->value[id].block : AIR_FLOW_NONE;
}
static inline unsigned air_cross_scev_phi_inputs(const void *ctx, unsigned id,
                                                 AirBlockId *preds,
                                                 unsigned *vals, unsigned cap) {
  const AirCross *x = (const AirCross *)ctx;
  if (!x || !id || id > x->max_id) return 0;
  unsigned p = x->value[id].phi;
  if (!p) return 0;
  const AirCrossPhi *phi = &x->phi[p];
  unsigned cnt = phi->count;
  unsigned n = cnt < cap ? cnt : cap;
  for (unsigned j = 0; j < n; ++j) {
    const AirCrossInput *in = &x->input[phi->first + j];
    preds[j] = in->pred;
    vals[j] = in->lhs ? 0u : in->value;
  }
  return cnt;
}
