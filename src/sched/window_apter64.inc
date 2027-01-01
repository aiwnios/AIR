/* ---- Apter-64 Columnar Bitmask Fast Path (N <= 64, L1d-resident) ---- */
/* Per-edge latency matches CSR identically: SSA RAW uses lat[u], AirVar/Mem
 * RAW/WAW and trap ordering edges use 1, and WAR anti-dependences use 0. */
static inline unsigned edge_lat_apter64(unsigned u, unsigned v,
                                        const uint64_t *operands,
                                        const uint64_t *lat1_succs,
                                        const uint8_t *lat) {
  unsigned l = (operands[v] &(UINT64_C(1) << u)) ? lat[u] : 0;
  if ((lat1_succs[u] & (UINT64_C(1) << v)) && l < 1) l = 1;
  return l;
}

static void eval_order_apter64(const uint64_t *operands, const uint64_t *succs,
                               const uint64_t *lat1_succs,
                               const uint8_t *rc, const uint8_t *unit,
                               const uint8_t *lat, const uint8_t *uops,
                               const unsigned *init_rem, const unsigned *order,
                               unsigned n, const AirSchedTarget *t,
                               unsigned *peak_gpr_out, unsigned *peak_fpr_out,
                               unsigned *cycles_out) {
  unsigned rem[SCHED_APTER_MAX];
  unsigned ready_cyc[SCHED_APTER_MAX];
  for (unsigned i = 0; i < n; i++) {
    rem[i] = init_rem[i];
    ready_cyc[i] = 0;
  }
  int gpr = 0, fpr = 0;
  unsigned peak_g = 0, peak_f = 0;
  SchedIssueState iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);
  for (unsigned p = 0; p < n; p++) {
    unsigned u = order[p];
    sched_issue_advance_uops(&iss, ready_cyc[u], unit[u], uops[u], &im);
    if (rc[u] == RC_GPR && rem[u] > 0) gpr++;
    else if (rc[u] == RC_FPR && rem[u] > 0) fpr++;
    if (gpr > (int)peak_g) peak_g = (unsigned)gpr;
    if (fpr > (int)peak_f) peak_f = (unsigned)fpr;

    uint64_t inputs = operands[u];
    while (inputs) {
      unsigned op = (unsigned)__builtin_ctzll(inputs);
      inputs &= inputs - 1;
      if (rem[op] > 0 && --rem[op] == 0) {
        if (rc[op] == RC_GPR && gpr > 0) gpr--;
        else if (rc[op] == RC_FPR && fpr > 0) fpr--;
      }
    }
    uint64_t s = succs[u];
    while (s) {
      unsigned v = (unsigned)__builtin_ctzll(s);
      s &= s - 1;
      unsigned arr = iss.cyc + edge_lat_apter64(u, v, operands, lat1_succs, lat);
      if (arr > ready_cyc[v]) ready_cyc[v] = arr;
    }
  }
  *peak_gpr_out = peak_g;
  *peak_fpr_out = peak_f;
  *cycles_out = iss.cyc + 1;
}

/* Reusable per-function scratch for AirVar dependency tracking across
 * scheduling windows (eliminates per-window malloc/calloc/free cycles). */
typedef struct {
  unsigned *var_last;
  uint64_t *var_readers;
  unsigned *var_reader_head;
  unsigned cap;
  unsigned var_last_buf[64];
  uint64_t var_readers_buf[64];
  unsigned var_reader_head_buf[64];
} SchedVarScratch;

static void sched_var_scratch_init(SchedVarScratch *s) {
  s->var_last = s->var_last_buf;
  s->var_readers = s->var_readers_buf;
  s->var_reader_head = s->var_reader_head_buf;
  s->cap = 64;
}

static int sched_var_scratch_ensure(SchedVarScratch *s, unsigned nvars) {
  if (nvars <= s->cap) return 1;
  unsigned *nl = (unsigned *)malloc(nvars * sizeof *nl);
  uint64_t *nr = (uint64_t *)malloc(nvars * sizeof *nr);
  unsigned *nh = (unsigned *)malloc(nvars * sizeof *nh);
  if (!nl || !nr || !nh) {
    free(nl);
    free(nr);
    free(nh);
    return 0;
  }
  if (s->var_last != s->var_last_buf) free(s->var_last);
  if (s->var_readers != s->var_readers_buf) free(s->var_readers);
  if (s->var_reader_head != s->var_reader_head_buf) free(s->var_reader_head);
  s->var_last = nl;
  s->var_readers = nr;
  s->var_reader_head = nh;
  s->cap = nvars;
  return 1;
}

static void sched_var_scratch_free(SchedVarScratch *s) {
  if (s->var_last != s->var_last_buf) free(s->var_last);
  if (s->var_readers != s->var_readers_buf) free(s->var_readers);
  if (s->var_reader_head != s->var_reader_head_buf) free(s->var_reader_head);
}

static int schedule_window_apter64(const AirFunction *f,
                                   const AirAllocation *alloc,
                                   const AirAaFacts *aa,
                                   unsigned block_idx, unsigned win_lo,
                                   unsigned win_hi, const AirSchedTarget *t,
                                   const AirSchedCostModel *costs,
                                   const unsigned *block_last_use,
                                   int bidirectional, int boost_exit,
                                   SchedVarScratch *vs,
                                   unsigned *order_out, AirSchedStats *stats,
                                   unsigned *cycles_out) {
  unsigned n = win_hi - win_lo;
  /* Only [0,n) is used; clearing that prefix instead of the whole
   * SCHED_APTER_MAX arrays matters because most windows are small. */
  uint64_t preds[SCHED_APTER_MAX];
  uint64_t succs[SCHED_APTER_MAX];
  uint64_t lat1_succs[SCHED_APTER_MAX];
  uint64_t operands[SCHED_APTER_MAX];
  uint16_t depth[SCHED_APTER_MAX];
  uint16_t height[SCHED_APTER_MAX];
  uint16_t slack[SCHED_APTER_MAX];
  unsigned top_ready_cyc[SCHED_APTER_MAX];
  unsigned bot_ready_cyc[SCHED_APTER_MAX];
  unsigned init_rem[SCHED_APTER_MAX];
  uint8_t rc[SCHED_APTER_MAX];
  uint8_t uops[SCHED_APTER_MAX];
  uint8_t unit[SCHED_APTER_MAX];
  uint8_t lat[SCHED_APTER_MAX];
  uint8_t live_out[SCHED_APTER_MAX];
  const AirBlock *b = &f->block[block_idx];
  unsigned win_blk_off = win_lo - b->start;
  /* Optional shared-CIR certificate for this block: memory pairs it proves
   * independent skip the conservative alias edge below. */
  const AirCirHazardCertificate *cert =
      (t->hazard_certs && block_idx < t->nhazard_certs)
      ? &t->hazard_certs[block_idx] : NULL;

  unsigned min_v = f->nvars, max_v = 0;
  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    preds[i] = succs[i] = lat1_succs[i] = 0;
    depth[i] = height[i] = slack[i] = 0;
    top_ready_cyc[i] = bot_ready_cyc[i] = 0;
    init_rem[i] = 0;
    live_out[i] = 0;
    if ((v->op == AIR_VGET || v->op == AIR_VSET) && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      if (vid < min_v) min_v = vid;
      if (vid >= max_v) max_v = vid + 1u;
    }
    int live = !alloc || !alloc->last || alloc->last[gid] != 0;
    rc[i] = value_reg_class(v, live);
    AirSchedOpCost cost=air_sched_value_cost(costs,v);
    unit[i] = (uint8_t)op_unit(v, cost);
    lat[i] = (uint8_t)op_latency(v, t, cost);
    uops[i] = (uint8_t)op_uops(cost);
    if (block_last_use[win_blk_off + i] > win_hi) {
      live_out[i] = 1;
      init_rem[i] = 1;
    }
  }

  unsigned *var_last = NULL;
  uint64_t *var_readers = NULL;
  if (min_v < max_v) {
    if (!sched_var_scratch_ensure(vs, f->nvars)) return 0;
    var_last = vs->var_last;
    var_readers = vs->var_readers;
    memset(var_readers + min_v, 0, (max_v - min_v) * sizeof *var_readers);
    for (unsigned v = min_v; v < max_v; v++) var_last[v] = SCHED_NONE;
  }

  SchedOpBuf op_buf;
  op_buf_init(&op_buf);

  MemAccess loads[SCHED_APTER_MAX];
  MemAccess stores[SCHED_APTER_MAX];
  unsigned nloads = 0, nstores = 0;
  unsigned last_trap = SCHED_NONE, last_arg = SCHED_NONE;

#define APTER_ADD_EDGE(from_, to_, is_lat1_, is_war_) do { \
    unsigned f__ = (from_), t__ = (to_); \
    if (f__ != SCHED_NONE && f__ != t__) { \
      preds[t__] |= (UINT64_C(1) << f__); \
      succs[f__] |= (UINT64_C(1) << t__); \
      if (is_lat1_) lat1_succs[f__] |= (UINT64_C(1) << t__); \
      (void)(is_war_); \
    } \
  } while (0)

  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];

    if (!collect_window_ops(f, gid, win_lo, win_hi, &op_buf)) {
      op_buf_free(&op_buf);
      if (f->nvars > 64) {
        free(var_last);
        free(var_readers);
      }
      return 0;
    }
    for (unsigned j = 0; j < op_buf.n; j++) {
      unsigned op = op_buf.data[j];
      init_rem[op]++;
      APTER_ADD_EDGE(op, i, 0, 0);
    }
    /* Only SSA edges consume registers. Snapshot them before adding
     * variable, memory, trap, and ABI-arg ordering constraints to this row. */
    operands[i] = preds[i];

    /* Incoming AIR_ARG reads live ABI parameter registers before any later
     * fixed-register clobbers (div/shift/alloc); never sink AIR_ARG below them. */
    if (last_arg != SCHED_NONE) APTER_ADD_EDGE(last_arg, i, 0, 0);
    if (v->op == AIR_ARG) last_arg = i;

    if (v->op == AIR_VGET && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      APTER_ADD_EDGE(var_last[vid], i, 1, 0);
      var_readers[vid] |= (UINT64_C(1) << i);
    } else if (v->op == AIR_VSET && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      APTER_ADD_EDGE(var_last[vid], i, 1, 0);
      uint64_t rm = var_readers[vid];
      while (rm) {
        unsigned r = (unsigned)__builtin_ctzll(rm);
        rm &= rm - 1;
        APTER_ADD_EDGE(r, i, 0, 1);
      }
      var_readers[vid] = 0;
      var_last[vid] = i;
    }

    AirOpMemClass mk = classify_mem(f, v);
    if (mk == AIR_OP_MEM_LOAD) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      /* Arbitrary pointer loads may fault and must stay ordered after prior
       * traps; direct frame-slot loads are guaranteed non-faulting. */
      if (!ma.is_frame) APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++)
      if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
      APTER_ADD_EDGE(stores[s].node, i,
                         (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0, 0);
      if (nloads < SCHED_APTER_MAX) loads[nloads++] = ma;
    } else if (mk == AIR_OP_MEM_STORE) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++)
      if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
      APTER_ADD_EDGE(stores[s].node, i,
                         (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0, 0);
      for (unsigned l = 0; l < nloads; l++)
      if (mem_may_alias_counted(aa, &ma, &loads[l], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + loads[l].node, win_lo + i, stats))
      APTER_ADD_EDGE(loads[l].node, i, 0, 1);
      /* Transitive collapse is only sound when this store cannot be proven
       * disjoint from ANY prior or future access:
       *  - !cert && !ma.is_frame
       *  - no AirAaFacts, or (!aa->frame_no_escape && !aa->obj_frame_private &&
       *    !ma.acc.frame.known && !ma.acc.root && !ma.acc.type_tag && !ma.tbaa_tag).
       * When aa->frame_no_escape or aa->obj_frame_private is set, an opaque
       * non-frame store is disjoint from private-frame entries and must not
       * evict them (otherwise a later store to that same private slot loses
       * its WAR/WAW edge). */
      if (!cert && !ma.is_frame &&
          (!aa || (!aa->frame_no_escape && !aa->obj_frame_private &&
                   !ma.acc.frame.known && !ma.acc.root &&
                   !ma.acc.type_tag && !ma.tbaa_tag))) {
        nloads = 0;
        nstores = 0;
        stores[nstores++] = ma;
      } else {
        /* Same exact frame range overwrites the prior store's transitive edge. */
        int replaced = 0;
        if (ma.is_frame && !cert) {
          for (unsigned s = 0; s < nstores; s++) {
            if (stores[s].is_frame && stores[s].off == ma.off &&
                stores[s].width == ma.width) {
              stores[s] = ma;
              replaced = 1;
              break;
            }
          }
        }
        if (!replaced && nstores < SCHED_APTER_MAX) stores[nstores++] = ma;
      }
    } else if (mk == AIR_OP_MEM_RMW) {
      AirAaAccess wrds[3], wwr = {0};
      unsigned wnrd = 0;
      int whw = 0;
      int wide_ok = aa &&
      air_aa_wide_op_accesses(aa, f, win_lo + i, wrds, &wnrd, &wwr, &whw) &&
      nstores +(unsigned)whw <= SCHED_APTER_MAX &&
      nloads + wnrd <= SCHED_APTER_MAX;
      if (wide_ok) {
        APTER_ADD_EDGE(last_trap, i, 1, 0);
        for (unsigned s = 0; s < nstores; s++) {
          int may = (whw && !air_aa_access_disjoint(&stores[s].acc, &wwr));
          for (unsigned r = 0; !may && r < wnrd; r++)
          if (!air_aa_access_disjoint(&stores[s].acc, &wrds[r])) may = 1;
          if (may) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
          else if (stats) stats->aa_edges_skipped++;
        }
        if (whw) {
          for (unsigned l = 0; l < nloads; l++) {
            if (!air_aa_access_disjoint(&loads[l].acc, &wwr))
            APTER_ADD_EDGE(loads[l].node, i, 0, 1);
            else if (stats)
            stats->aa_edges_skipped++;
          }
          MemAccess wma = {
            .node = i, .is_frame = (uint8_t)wwr.frame.known,
            .width = (uint8_t)wwr.width,
            .off = wwr.frame.offset, .acc = wwr
          };
          stores[nstores++] = wma;
        }
        for (unsigned r = 0; r < wnrd; r++) {
          MemAccess rma = {
            .node = i, .is_frame = (uint8_t)wrds[r].frame.known,
            .width = (uint8_t)wrds[r].width,
            .off = wrds[r].frame.offset, .acc = wrds[r]
          };
          loads[nloads++] = rma;
        }
      } else {
        MemAccess ma = {0};
        ma.node = i;
        APTER_ADD_EDGE(last_trap, i, 1, 0);
        for (unsigned s = 0; s < nstores; s++) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
        for (unsigned l = 0; l < nloads; l++) APTER_ADD_EDGE(loads[l].node, i, 0, 1);
        nloads = 0;
        nstores = 0;
        stores[nstores++] = ma;
      }
    } else if (mk == AIR_OP_MEM_TRAP) {
      APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
      for (unsigned l = 0; l < nloads; l++)
      if (!loads[l].is_frame) APTER_ADD_EDGE(loads[l].node, i, 1, 0);
      last_trap = i;
    }
  }
#undef APTER_ADD_EDGE

  op_buf_free(&op_buf);

  unsigned max_path = 0;
  for (unsigned i = 0; i < n; i++) {
    uint16_t dep = 0;
    uint64_t pm = preds[i];
    while (pm) {
      unsigned p = (unsigned)__builtin_ctzll(pm);
      pm &= pm - 1;
      uint16_t c = (uint16_t)(depth[p] + edge_lat_apter64(p, i, operands, lat1_succs, lat));
      if (c > dep) dep = c;
    }
    depth[i] = dep;
  }
  for (unsigned idx = n; idx > 0; idx--) {
    unsigned i = idx - 1;
    uint16_t h = lat[i];
    if (boost_exit && air_exit_has_value(b->exit) && b->result == win_lo + i)
    h = (uint16_t)(h + 4);
    uint64_t sm = succs[i];
    while (sm) {
      unsigned v = (unsigned)__builtin_ctzll(sm);
      sm &= sm - 1;
      uint16_t c = (uint16_t)(height[v] + edge_lat_apter64(i, v, operands, lat1_succs, lat));
      if (c > h) h = c;
    }
    height[i] = h;
    if ((unsigned)depth[i] + h > max_path) max_path = (unsigned)depth[i] + h;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned tot = (unsigned)depth[i] + height[i];
    slack[i] = (uint16_t)(max_path > tot ? max_path - tot : 0);
  }

  uint64_t top_done = 0, bot_done = 0, sched_mask = 0;
  uint64_t top_ready = 0, bot_ready = 0;
  /* Shape is already a 64-bit Apter mask. Track just the live pressure
   * transitions: top inputs consumed for the last time and bottom inputs
   * not already live. Constants/effect-only defs are never registers.
   * Keep the original iteration order, candidate comparator and DAG. */
  uint64_t single_use = 0, bot_live_mask = 0, gpr_mask = 0, fpr_mask = 0;
  unsigned rem_top[SCHED_APTER_MAX];
  uint8_t live_bot[SCHED_APTER_MAX];
  int top_gpr = 0, top_fpr = 0, top_max_g = 0, top_max_f = 0;
  int bot_gpr = 0, bot_fpr = 0, bot_max_g = 0, bot_max_f = 0;

  for (unsigned i = 0; i < n; i++) {
    rem_top[i] = init_rem[i];
    uint64_t bit = UINT64_C(1) << i;
    if (rc[i]==RC_GPR)gpr_mask |= bit;
    else if (rc[i]==RC_FPR)fpr_mask |= bit;
    if (rem_top[i]==1)single_use |= bit;
    if (preds[i] == 0) top_ready |= (UINT64_C(1) << i);
    /* The bottom frontier is only read by the bidirectional fold. */
    if (!bidirectional) continue;
    live_bot[i] = live_out[i];
    if (live_bot[i]) {
      bot_live_mask |= bit;
      if (rc[i] == RC_GPR) bot_gpr++;
      else if (rc[i] == RC_FPR) bot_fpr++;
    }
    if (succs[i] == 0) bot_ready |= (UINT64_C(1) << i);
  }
  bot_max_g = bot_gpr;
  bot_max_f = bot_fpr;

  unsigned top_pos = 0, bot_pos = n;
  SchedIssueState top_iss = {0, 0, {0, 0, 0}};
  SchedIssueState bot_iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);
  /* Top candidates are always compared first with other top candidates.
   * Their in-boundary ordering is lexicographic. A bottom pick leaves all
   * top scores and the top frontier unchanged except for removing itself.
   * Cache only the winner, recomputing when that winner is consumed. Do
   * not reduce or reorder the bottom fold: its first comparison may be
   * against a top candidate and uses different cross-boundary priorities. */
  SchedCand top_best = {.valid = 0}, bot_cache[SCHED_APTER_MAX];
  int bot_dirty = 1;

  while (top_pos < bot_pos) {
    uint64_t tr0 = top_ready &~sched_mask;
    if (!bidirectional && tr0 && !(tr0 & (tr0 - 1))) {
      top_best = (SchedCand){
        .valid = 1, .at_top = 1, .node = (unsigned)__builtin_ctzll(tr0)
      };
    } else if (!top_best.valid || (sched_mask & (UINT64_C(1) << top_best.node))) {
      top_best.valid = 0;
      SchedStepPressure top_step = sched_step_pressure(top_gpr, top_fpr, t);
      uint64_t tr = tr0;
      while (tr) {
        unsigned u = (unsigned)__builtin_ctzll(tr);
        tr &= tr - 1;
        int dg = 0, df = 0;
        if (rc[u] == RC_GPR && rem_top[u] > 0) dg++;
        else if (rc[u] == RC_FPR && rem_top[u] > 0) df++;
        uint64_t dying = operands[u] & single_use;
        if (dying) {
          dg -= __builtin_popcountll(dying & gpr_mask);
          df -= __builtin_popcountll(dying & fpr_mask);
        }
        SchedCand c = make_sched_cand(u, 1, &top_step,
                            top_gpr + dg, top_fpr + df,
                            top_max_g, top_max_f, top_ready_cyc[u], top_iss.cyc,
                            top_iss.unit[unit[u]], im.cap[unit[u]],
                            height[u], slack[u], t);
        /* Target-specific x86-64 addressing/mem-operand folding preservation:
         * defer hoisting a single-use foldable load/addr while its sole
         * consumer still has other unscheduled operands, keeping it adjacent. */
        if (costs->x64_fold_pairs && (single_use & (UINT64_C(1) << u))) {
          uint64_t sm = succs[u];
          if (sm && !(sm & (sm - 1))) {
            unsigned sv = (unsigned)__builtin_ctzll(sm);
            if ((operands[sv] & (UINT64_C(1) << u)) &&
                ((operands[sv] & ~sched_mask) != (UINT64_C(1) << u)) &&
                x64_foldable_mem_pair(&f->v[win_lo + u], &f->v[win_lo + sv]))
            c.fold_defer = 1;
          }
        }
        if (cand_better(&c, &top_best)) top_best = c;
      }
    }
    SchedCand best = top_best;

    if (bidirectional) {
      SchedStepPressure bot_step = sched_step_pressure(bot_gpr, bot_fpr, t);
      uint64_t br = bot_ready &~sched_mask;
      while (br) {
        unsigned u = (unsigned)__builtin_ctzll(br);
        br &= br - 1;
        SchedCand c;
        if (bot_dirty) {
          int dg = 0, df = 0;
          if (live_bot[u]) {
            if (rc[u] == RC_GPR) dg--;
            else if (rc[u] == RC_FPR) df--;
          }
          uint64_t born = operands[u] &~bot_live_mask;
          if (born) {
            dg += __builtin_popcountll(born & gpr_mask);
            df += __builtin_popcountll(born & fpr_mask);
          }
          c = make_sched_cand(u, 0, &bot_step,
                              bot_gpr + dg, bot_fpr + df,
                              bot_max_g, bot_max_f, bot_ready_cyc[u], bot_iss.cyc,
                              bot_iss.unit[unit[u]], im.cap[unit[u]],
                              depth[u], slack[u], t);
          bot_cache[u] = c;
        } else {
          c = bot_cache[u];
        }
        if (cand_better(&c, &best)) best = c;
      }
      bot_dirty = 0;
    }

    if (!best.valid) {
      for (unsigned i = 0; i < n; i++) order_out[i] = i;
      return 1;
    }

    unsigned u = best.node;
    uint64_t ubit = UINT64_C(1) << u;
    sched_mask |= ubit;

    if (best.at_top) {
      order_out[top_pos++] = u;
      top_best.valid = 0;
      top_done |= ubit;
      sched_issue_advance_uops(&top_iss, top_ready_cyc[u], unit[u], uops[u], &im);
      if (rc[u] == RC_GPR && rem_top[u] > 0) top_gpr++;
      else if (rc[u] == RC_FPR && rem_top[u] > 0) top_fpr++;
      if (top_gpr > top_max_g) top_max_g = top_gpr;
      if (top_fpr > top_max_f) top_max_f = top_fpr;
      uint64_t inputs = operands[u];
      while (inputs) {
        unsigned op = (unsigned)__builtin_ctzll(inputs);
        inputs &= inputs - 1;
        if (rem_top[op] > 0) {
          uint64_t bit = UINT64_C(1) << op;
          if (--rem_top[op] == 0) {
            single_use &= ~bit;
            if (rc[op] == RC_GPR && top_gpr > 0) top_gpr--;
            else if (rc[op] == RC_FPR && top_fpr > 0) top_fpr--;
          } else if (rem_top[op]==1)single_use |= bit;
        }
      }
      uint64_t sm = succs[u] &~sched_mask;
      while (sm) {
        unsigned v = (unsigned)__builtin_ctzll(sm);
        sm &= sm - 1;
        unsigned arr = top_iss.cyc + edge_lat_apter64(u, v, operands, lat1_succs, lat);
        if (arr > top_ready_cyc[v]) top_ready_cyc[v] = arr;
        if ((preds[v] & ~top_done) == 0) top_ready |= (UINT64_C(1) << v);
      }
    } else {
      order_out[--bot_pos] = u;
      bot_dirty = 1;
      bot_done |= ubit;
      sched_issue_advance_uops(&bot_iss, bot_ready_cyc[u], unit[u], uops[u], &im);
      if (live_bot[u]) {
        live_bot[u] = 0;
        bot_live_mask &= ~ubit;
        if (rc[u] == RC_GPR && bot_gpr > 0) bot_gpr--;
        else if (rc[u] == RC_FPR && bot_fpr > 0) bot_fpr--;
      }
      uint64_t inputs = operands[u];
      while (inputs) {
        unsigned op = (unsigned)__builtin_ctzll(inputs);
        inputs &= inputs - 1;
        if (!live_bot[op]) {
          live_bot[op] = 1;
          bot_live_mask |= UINT64_C(1) << op;
          if (rc[op] == RC_GPR) bot_gpr++;
          else if (rc[op] == RC_FPR) bot_fpr++;
        }
      }
      if (bot_gpr > bot_max_g) bot_max_g = bot_gpr;
      if (bot_fpr > bot_max_f) bot_max_f = bot_fpr;
      uint64_t pm = preds[u] &~sched_mask;
      while (pm) {
        unsigned p = (unsigned)__builtin_ctzll(pm);
        pm &= pm - 1;
        unsigned arr = bot_iss.cyc + edge_lat_apter64(p, u, operands, lat1_succs, lat);
        if (arr > bot_ready_cyc[p]) bot_ready_cyc[p] = arr;
        if ((succs[p] & ~bot_done) == 0) bot_ready |= (UINT64_C(1) << p);
      }
    }
  }

  int identity = 1;
  for (unsigned i = 0; i < n; i++)
  if (order_out[i] != i) {
    identity = 0;
    break;
  }
  /* Skip both eval_order_apter64 replays when nothing moved and caller
   * neither requests stats nor needs a cycle count for cert comparison. */
  if (identity && !stats && !cycles_out) return 1;
  unsigned orig_order[SCHED_APTER_MAX];
  for (unsigned i = 0; i < n; i++) orig_order[i] = i;
  unsigned before_gpr = 0, before_fpr = 0, before_cyc = 0;
  eval_order_apter64(operands, succs, lat1_succs, rc, unit, lat, uops, init_rem,
                     orig_order, n, t, &before_gpr, &before_fpr, &before_cyc);
  unsigned after_gpr = before_gpr, after_fpr = before_fpr,
      after_cyc = before_cyc;
  if (!identity)
  eval_order_apter64(operands, succs, lat1_succs, rc, unit, lat, uops, init_rem,
                       order_out, n, t, &after_gpr, &after_fpr, &after_cyc);
  unsigned final_cyc = sched_accept_or_revert(
      order_out, n, before_gpr, before_fpr, before_cyc,
      after_gpr, after_fpr, after_cyc, t, 1, stats);
  if (cycles_out) *cycles_out = final_cyc;
  return 1;
}
