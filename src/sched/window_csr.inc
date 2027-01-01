/* ---- CSR Fallback for Large Regions (64 < N <= 256) ---- */
typedef struct {
  unsigned to, next;
  uint8_t lat;
} SchedEdge;
typedef struct {
  unsigned out_head, in_head, preds_left, succs_left;
  unsigned depth, height, slack, top_ready_cyc, bot_ready_cyc, rem_uses;
  uint8_t rc, unit, lat, live_out, scheduled;
} SchedNode;
typedef struct {
  unsigned n;
  SchedNode *nodes;
  SchedEdge *out_edges, *in_edges;
  unsigned nedge, ecap;
} SchedDag;

static int dag_add_edge(SchedDag *d, unsigned from, unsigned to, unsigned lat) {
  if (from == SCHED_NONE || from == to) return 1;
  for (unsigned e = d->nodes[from].out_head; e != SCHED_NONE; e = d->out_edges[e].next) {
    if (d->out_edges[e].to == to) {
      if (lat > d->out_edges[e].lat) {
        d->out_edges[e].lat = (uint8_t)lat;
        for (unsigned r = d->nodes[to].in_head; r != SCHED_NONE; r = d->in_edges[r].next) {
          if (d->in_edges[r].to == from) {
            d->in_edges[r].lat = (uint8_t)lat;
            break;
          }
        }
      }
      return 1;
    }
  }
  if (d->nedge == d->ecap) {
    size_t cap = d->ecap ? (size_t)d->ecap * 2 : (size_t)d->n * 4 + 16;
    if (cap > UINT32_MAX / 2) return 0;
    SchedEdge *oe = (SchedEdge *)realloc(d->out_edges, cap * sizeof *oe);
    if (!oe) return 0;
    d->out_edges = oe;
    SchedEdge *ie = (SchedEdge *)realloc(d->in_edges, cap * sizeof *ie);
    if (!ie) return 0;
    d->in_edges = ie;
    d->ecap = (unsigned)cap;
  }
  unsigned idx = d->nedge++;
  uint8_t l8 = lat > 255 ? 255 : (uint8_t)lat;
  d->out_edges[idx] = (SchedEdge){to, d->nodes[from].out_head, l8};
  d->nodes[from].out_head = idx;
  d->in_edges[idx] = (SchedEdge){from, d->nodes[to].in_head, l8};
  d->nodes[to].in_head = idx;
  d->nodes[to].preds_left++;
  d->nodes[from].succs_left++;
  return 1;
}

/* Memory and variable ordering edges are also in the DAG, so they cannot
   stand in for the SSA operand list when tracking register pressure. Keep
   each instruction's unique in-window operand list once per window without
   capping per-instruction operand counts. */
_Static_assert (SCHED_WINDOW_FULL <= UINT8_MAX + 1,
               "CSR window operands must fit in a byte");

/* Keep insertion order, but walk only live entries.  Candidate tie-breaking
 * can compare across the two ends of the window, so do not sort by node ID
 * or swap with the last entry when a node is selected. */
typedef struct {
  uint64_t active[(SCHED_WINDOW_FULL + 63) / 64];
  unsigned groups, count;
  uint8_t node[SCHED_WINDOW_FULL];
  uint16_t pos[SCHED_WINDOW_FULL];
} SchedReady;
static inline void ready_push(SchedReady *q, unsigned node) {
  unsigned i = q->count++;
  q->node[i] = (uint8_t)node;
  q->pos[node] = (uint16_t)i;
  q->active[i / 64] |= UINT64_C(1) << (i % 64);
  q->groups |= 1u << (i / 64);
}
static inline void ready_remove(SchedReady *q, unsigned node) {
  unsigned i = q->pos[node];
  if (i == SCHED_WINDOW_FULL) return;
  unsigned group = i / 64;
  q->active[group] &= ~(UINT64_C(1) << (i % 64));
  if (!q->active[group]) q->groups &= ~(1u << group);
}

typedef struct {
  uint8_t stack[512];
  uint8_t *data;
  unsigned n;
  unsigned cap;
  unsigned off[SCHED_WINDOW_FULL];
  unsigned cnt[SCHED_WINDOW_FULL];
} SchedWinOps;

static void win_ops_init(SchedWinOps *w) {
  w->data = w->stack;
  w->n = 0;
  w->cap = (unsigned)(sizeof w->stack);
}

static void win_ops_free(SchedWinOps *w) {
  if (w->data != w->stack) free(w->data);
  w->data = w->stack;
  w->n = 0;
  w->cap = (unsigned)(sizeof w->stack);
}

static int win_ops_record(SchedWinOps *w, unsigned node, const SchedOpBuf *buf) {
  w->off[node] = w->n;
  w->cnt[node] = buf->n;
  if (!buf->n) return 1;
  if (buf->n > UINT32_MAX - w->n) return 0;
  unsigned need = w->n + buf->n;
  if (need > w->cap) {
    unsigned ncap = w->cap;
    while (ncap < need) {
      if (ncap > UINT32_MAX / 2) return 0;
      ncap *= 2;
    }
    uint8_t *nd;
    if (w->data == w->stack) {
      nd = (uint8_t *)malloc(ncap);
      if (!nd) return 0;
      memcpy(nd, w->stack, w->n);
    } else {
      nd = (uint8_t *)realloc(w->data, ncap);
      if (!nd) return 0;
    }
    w->data = nd;
    w->cap = ncap;
  }
  for (unsigned j = 0; j < buf->n; j++) w->data[w->n++] = (uint8_t)buf->data[j];
  return 1;
}

static void eval_order_csr(const SchedDag *d, const SchedWinOps *win_ops,
                           const unsigned *order, unsigned n,
                           const AirSchedTarget *t,
                           unsigned *peak_gpr_out, unsigned *peak_fpr_out,
                           unsigned *cycles_out) {
  unsigned rem[SCHED_WINDOW_FULL], ready_cyc[SCHED_WINDOW_FULL];
  for (unsigned i = 0; i < n; i++) {
    rem[i] = d->nodes[i].rem_uses;
    ready_cyc[i] = 0;
  }
  int gpr = 0, fpr = 0;
  unsigned peak_g = 0, peak_f = 0;
  SchedIssueState iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);
  for (unsigned p = 0; p < n; p++) {
    unsigned u = order[p];
    sched_issue_advance(&iss, ready_cyc[u], d->nodes[u].unit, &im);
    if (d->nodes[u].rc == RC_GPR && rem[u] > 0) gpr++;
    else if (d->nodes[u].rc == RC_FPR && rem[u] > 0) fpr++;
    if (gpr > (int)peak_g) peak_g = (unsigned)gpr;
    if (fpr > (int)peak_f) peak_f = (unsigned)fpr;
    const uint8_t *ops = win_ops->data + win_ops->off[u];
    unsigned nops = win_ops->cnt[u];
    for (unsigned j = 0; j < nops; j++) {
      unsigned op = ops[j];
      if (rem[op] > 0 && --rem[op] == 0) {
        if (d->nodes[op].rc == RC_GPR && gpr > 0) gpr--;
        else if (d->nodes[op].rc == RC_FPR && fpr > 0) fpr--;
      }
    }
    for (unsigned e = d->nodes[u].out_head; e != SCHED_NONE; e = d->out_edges[e].next) {
      unsigned v = d->out_edges[e].to;
      unsigned arr = iss.cyc + d->out_edges[e].lat;
      if (arr > ready_cyc[v]) ready_cyc[v] = arr;
    }
  }
  *peak_gpr_out = peak_g;
  *peak_fpr_out = peak_f;
  *cycles_out = iss.cyc + 1;
}

typedef struct {
  SchedNode nodes[SCHED_WINDOW_FULL];
  unsigned var_reader_next[SCHED_WINDOW_FULL];
  MemAccess loads[SCHED_MEM_TRACK_MAX];
  MemAccess stores[SCHED_MEM_TRACK_MAX];
  unsigned orig_order[SCHED_WINDOW_FULL];
  SchedReady top_ready;
  SchedReady bot_ready;
  unsigned rem_top[SCHED_WINDOW_FULL];
  uint8_t live_bot[SCHED_WINDOW_FULL];
} SchedCsrWorkspace;

static int schedule_window_csr(const AirFunction *f, const AirAllocation *alloc,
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
  SchedCsrWorkspace *ws = (SchedCsrWorkspace *)calloc(1, sizeof *ws);
  if (!ws) return 0;
  SchedNode *nodes = ws->nodes;
  SchedDag d = {n, nodes, NULL, NULL, 0, 0};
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
    if ((v->op == AIR_VGET || v->op == AIR_VSET) && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      if (vid < min_v) min_v = vid;
      if (vid >= max_v) max_v = vid + 1u;
    }
    int live = !alloc || !alloc->last || alloc->last[gid] != 0;
    uint8_t lo = block_last_use[win_blk_off + i] > win_hi;
    AirSchedOpCost cost=air_sched_value_cost(costs,v);
    nodes[i] = (SchedNode){
      .out_head = SCHED_NONE, .in_head = SCHED_NONE,
      .rem_uses = lo ? 1u : 0u,
      .rc = value_reg_class(v, live), .unit = (uint8_t)op_unit(v, cost),
      .lat = (uint8_t)op_latency(v, t, cost), .live_out = lo
    };
  }

  unsigned *var_reader_next = ws->var_reader_next;
  unsigned *var_last_set = NULL, *var_reader_head = NULL;
  if (min_v < max_v) {
    if (!sched_var_scratch_ensure(vs, f->nvars)) {
      free(ws);
      return 0;
    }
    var_last_set = vs->var_last;
    var_reader_head = vs->var_reader_head;
    for (unsigned v = min_v; v < max_v; v++) {
      var_last_set[v] = SCHED_NONE;
      var_reader_head[v] = SCHED_NONE;
    }
    for (unsigned i = 0; i < n; i++) var_reader_next[i] = SCHED_NONE;
  }

  SchedOpBuf op_buf;
  op_buf_init(&op_buf);
  SchedWinOps win_ops;
  win_ops_init(&win_ops);

  MemAccess *loads = ws->loads, *stores = ws->stores;
  unsigned nloads = 0, nstores = 0, last_trap = SCHED_NONE,
      last_arg = SCHED_NONE;
  int ok = 1;

  for (unsigned i = 0; i < n && ok; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    if (!collect_window_ops(f, gid, win_lo, win_hi, &op_buf) ||
        !win_ops_record(&win_ops, i, &op_buf)) {
      ok = 0;
      break;
    }
    for (unsigned j = 0; j < op_buf.n && ok; j++) {
      unsigned op = op_buf.data[j];
      nodes[op].rem_uses++;
      ok = dag_add_edge(&d, op, i, nodes[op].lat);
    }
    if (ok && last_arg != SCHED_NONE) ok = dag_add_edge(&d, last_arg, i, 0);
    if (v->op == AIR_ARG) last_arg = i;
    if (v->op == AIR_VGET && var_last_set) {
      unsigned vid = (unsigned)v->imm;
      if (var_last_set[vid] != SCHED_NONE) ok = dag_add_edge(&d, var_last_set[vid], i, 1);
      var_reader_next[i] = var_reader_head[vid];
      var_reader_head[vid] = i;
    } else if (v->op == AIR_VSET && var_last_set) {
      unsigned vid = (unsigned)v->imm;
      if (var_last_set[vid] != SCHED_NONE) ok = dag_add_edge(&d, var_last_set[vid], i, 1);
      for (unsigned r = var_reader_head[vid]; r != SCHED_NONE && ok; r = var_reader_next[r])
      ok = dag_add_edge(&d, r, i, 0);
      var_reader_head[vid] = SCHED_NONE;
      var_last_set[vid] = i;
    }
    AirOpMemClass mk = classify_mem(f, v);
    if (mk == AIR_OP_MEM_LOAD) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      if (!ma.is_frame && last_trap != SCHED_NONE)
      ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++)
      if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
      ok = dag_add_edge(&d, stores[s].node, i,
                            (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0);
      if (nloads < SCHED_MEM_TRACK_MAX) loads[nloads++] = ma;
    } else if (mk == AIR_OP_MEM_STORE) {
      MemAccess ma = make_mem_access(f, aa, gid, i);
      if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++)
      if (mem_may_alias_counted(aa, &ma, &stores[s], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + stores[s].node, win_lo + i, stats))
      ok = dag_add_edge(&d, stores[s].node, i,
                            (t->prefer_latency || mem_must_alias(aa, &ma, &stores[s])) ? 1 : 0);
      for (unsigned l = 0; l < nloads && ok; l++)
      if (mem_may_alias_counted(aa, &ma, &loads[l], stats) &&
            sched_keep_alias_edge(cert, f, win_lo + loads[l].node, win_lo + i, stats))
      ok = dag_add_edge(&d, loads[l].node, i, 0);
      /* Transitive collapse is only sound when this store cannot be proven
       * disjoint from ANY prior or future access (see Apter-64 comment). */
      if (!cert && !ma.is_frame &&
          (!aa || (!aa->frame_no_escape && !aa->obj_frame_private &&
                   !ma.acc.frame.known && !ma.acc.root &&
                   !ma.acc.type_tag && !ma.tbaa_tag))) {
        nloads = 0;
        nstores = 0;
        stores[nstores++] = ma;
      } else {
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
        if (!replaced && nstores < SCHED_MEM_TRACK_MAX) stores[nstores++] = ma;
      }
    } else if (mk == AIR_OP_MEM_RMW) {
      AirAaAccess wrds[3], wwr = {0};
      unsigned wnrd = 0;
      int whw = 0;
      int wide_ok = aa &&
      air_aa_wide_op_accesses(aa, f, win_lo + i, wrds, &wnrd, &wwr, &whw) &&
      nstores +(unsigned)whw <= SCHED_MEM_TRACK_MAX &&
      nloads + wnrd <= SCHED_MEM_TRACK_MAX;
      if (wide_ok) {
        if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
        for (unsigned s = 0; s < nstores && ok; s++) {
          int may = (whw && !air_aa_access_disjoint(&stores[s].acc, &wwr));
          for (unsigned r = 0; !may && r < wnrd; r++)
          if (!air_aa_access_disjoint(&stores[s].acc, &wrds[r])) may = 1;
          if (may) ok = dag_add_edge(&d, stores[s].node, i, 1);
          else if (stats) stats->aa_edges_skipped++;
        }
        if (whw) {
          for (unsigned l = 0; l < nloads && ok; l++) {
            if (!air_aa_access_disjoint(&loads[l].acc, &wwr))
            ok = dag_add_edge(&d, loads[l].node, i, 0);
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
        if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
        for (unsigned s = 0; s < nstores && ok; s++) ok = dag_add_edge(&d, stores[s].node, i, 1);
        for (unsigned l = 0; l < nloads && ok; l++) ok = dag_add_edge(&d, loads[l].node, i, 0);
        nloads = 0;
        nstores = 0;
        stores[nstores++] = ma;
      }
    } else if (mk == AIR_OP_MEM_TRAP) {
      if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++) ok = dag_add_edge(&d, stores[s].node, i, 1);
      for (unsigned l = 0; l < nloads && ok; l++)
      if (!loads[l].is_frame) ok = dag_add_edge(&d, loads[l].node, i, 1);
      last_trap = i;
    }
  }
  op_buf_free(&op_buf);
  if (!ok) {
    win_ops_free(&win_ops);
    free(d.out_edges);
    free(d.in_edges);
    free(ws);
    return 0;
  }

  unsigned max_path = 0;
  for (unsigned i = 0; i < n; i++) {
    unsigned dep = 0;
    for (unsigned e = nodes[i].in_head; e != SCHED_NONE; e = d.in_edges[e].next) {
      unsigned c = nodes[d.in_edges[e].to].depth + d.in_edges[e].lat;
      if (c > dep) dep = c;
    }
    nodes[i].depth = dep;
  }
  for (unsigned idx = n; idx > 0; idx--) {
    unsigned i = idx - 1;
    unsigned h = nodes[i].lat;
    if (boost_exit && air_exit_has_value(b->exit) && b->result == win_lo + i) h += 4;
    for (unsigned e = nodes[i].out_head; e != SCHED_NONE; e = d.out_edges[e].next) {
      unsigned c = nodes[d.out_edges[e].to].height + d.out_edges[e].lat;
      if (c > h) h = c;
    }
    nodes[i].height = h;
    if (nodes[i].depth + h > max_path) max_path = nodes[i].depth + h;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned tot = nodes[i].depth + nodes[i].height;
    nodes[i].slack = max_path > tot ? max_path - tot : 0;
  }

  unsigned *orig_order = ws->orig_order;
  for (unsigned i = 0; i < n; i++) orig_order[i] = i;
  unsigned before_gpr = 0, before_fpr = 0, before_cyc = 0;
  eval_order_csr(&d, &win_ops, orig_order, n, t,
                 &before_gpr, &before_fpr, &before_cyc);

  SchedReady *top_ready = &ws->top_ready;
  SchedReady *bot_ready = &ws->bot_ready;
  unsigned *rem_top = ws->rem_top;
  uint8_t *live_bot = ws->live_bot;
  int top_gpr = 0, top_fpr = 0, top_max_g = 0, top_max_f = 0;
  int bot_gpr = 0, bot_fpr = 0, bot_max_g = 0, bot_max_f = 0;
  for (unsigned i = 0; i < n; i++) {
    rem_top[i] = nodes[i].rem_uses;
    live_bot[i] = nodes[i].live_out;
    if (live_bot[i]) {
      if (nodes[i].rc == RC_GPR) bot_gpr++;
      else if (nodes[i].rc == RC_FPR) bot_fpr++;
    }
    top_ready->pos[i] = bot_ready->pos[i] = SCHED_WINDOW_FULL;
    if (nodes[i].preds_left == 0) ready_push(top_ready, i);
    if (nodes[i].succs_left == 0) ready_push(bot_ready, i);
  }
  bot_max_g = bot_gpr;
  bot_max_f = bot_fpr;
  unsigned top_pos = 0, bot_pos = n;
  SchedIssueState top_iss = {0, 0, {0, 0, 0}};
  SchedIssueState bot_iss = {0, 0, {0, 0, 0}};
  SchedIssueModel im = sched_issue_model(t);

  while (top_pos < bot_pos) {
    SchedCand best = {.valid = 0};
    SchedStepPressure top_step = sched_step_pressure(top_gpr, top_fpr, t);
    for (unsigned groups = top_ready->groups; groups; groups &= groups - 1) {
      unsigned group = (unsigned)__builtin_ctz(groups);
      for (uint64_t active = top_ready->active[group]; active; active &= active - 1) {
        unsigned r = group * 64 +(unsigned)__builtin_ctzll(active);
        unsigned u = top_ready->node[r];
        int dg = 0, df = 0;
        if (nodes[u].rc == RC_GPR && rem_top[u] > 0) dg++;
        else if (nodes[u].rc == RC_FPR && rem_top[u] > 0) df++;
        const uint8_t *ops = win_ops.data + win_ops.off[u];
        unsigned nops = win_ops.cnt[u];
        for (unsigned j = 0; j < nops; j++) {
          unsigned op = ops[j];
          if (rem_top[op] == 1) {
            if (nodes[op].rc == RC_GPR) dg--;
            else if (nodes[op].rc == RC_FPR) df--;
          }
        }
        SchedCand c = make_sched_cand(u, 1, &top_step,
                                      top_gpr + dg, top_fpr + df,
                                      top_max_g, top_max_f, nodes[u].top_ready_cyc, top_iss.cyc,
                                      top_iss.unit[nodes[u].unit], im.cap[nodes[u].unit],
                                      nodes[u].height, nodes[u].slack, t);
        if (cand_better(&c, &best)) best = c;
      }
    }
    if (bidirectional) {
      SchedStepPressure bot_step = sched_step_pressure(bot_gpr, bot_fpr, t);
      for (unsigned groups = bot_ready->groups; groups; groups &= groups - 1) {
        unsigned group = (unsigned)__builtin_ctz(groups);
        for (uint64_t active = bot_ready->active[group]; active; active &= active - 1) {
          unsigned r = group * 64 +(unsigned)__builtin_ctzll(active);
          unsigned u = bot_ready->node[r];
          int dg = 0, df = 0;
          if (live_bot[u]) {
            if (nodes[u].rc == RC_GPR) dg--;
            else if (nodes[u].rc == RC_FPR) df--;
          }
          const uint8_t *ops = win_ops.data + win_ops.off[u];
          unsigned nops = win_ops.cnt[u];
          for (unsigned j = 0; j < nops; j++) {
            unsigned op = ops[j];
            if (!live_bot[op]) {
              if (nodes[op].rc == RC_GPR) dg++;
              else if (nodes[op].rc == RC_FPR) df++;
            }
          }
          SchedCand c = make_sched_cand(u, 0, &bot_step,
                                        bot_gpr + dg, bot_fpr + df,
                                        bot_max_g, bot_max_f, nodes[u].bot_ready_cyc, bot_iss.cyc,
                                        bot_iss.unit[nodes[u].unit], im.cap[nodes[u].unit],
                                        nodes[u].depth, nodes[u].slack, t);
          if (cand_better(&c, &best)) best = c;
        }
      }
    }
    if (!best.valid) {
      for (unsigned i = 0; i < n; i++) order_out[i] = i;
      win_ops_free(&win_ops);
      free(d.out_edges);
      free(d.in_edges);
      free(ws);
      return 1;
    }
    unsigned u = best.node;
    nodes[u].scheduled = 1;
    ready_remove(top_ready, u);
    ready_remove(bot_ready, u);
    if (best.at_top) {
      order_out[top_pos++] = u;
      sched_issue_advance(&top_iss, nodes[u].top_ready_cyc, nodes[u].unit, &im);
      if (nodes[u].rc == RC_GPR && rem_top[u] > 0) top_gpr++;
      else if (nodes[u].rc == RC_FPR && rem_top[u] > 0) top_fpr++;
      if (top_gpr > top_max_g) top_max_g = top_gpr;
      if (top_fpr > top_max_f) top_max_f = top_fpr;
      const uint8_t *ops = win_ops.data + win_ops.off[u];
      unsigned nops = win_ops.cnt[u];
      for (unsigned j = 0; j < nops; j++) {
        unsigned op = ops[j];
        if (rem_top[op] > 0 && --rem_top[op] == 0) {
          if (nodes[op].rc == RC_GPR && top_gpr > 0) top_gpr--;
          else if (nodes[op].rc == RC_FPR && top_fpr > 0) top_fpr--;
        }
      }
      for (unsigned e = nodes[u].out_head; e != SCHED_NONE; e = d.out_edges[e].next) {
        unsigned v = d.out_edges[e].to;
        unsigned arr = top_iss.cyc + d.out_edges[e].lat;
        if (arr > nodes[v].top_ready_cyc) nodes[v].top_ready_cyc = arr;
        if (nodes[v].preds_left > 0 && --nodes[v].preds_left == 0 && !nodes[v].scheduled)
        ready_push(top_ready, v);
      }
    } else {
      order_out[--bot_pos] = u;
      sched_issue_advance(&bot_iss, nodes[u].bot_ready_cyc, nodes[u].unit, &im);
      if (live_bot[u]) {
        live_bot[u] = 0;
        if (nodes[u].rc == RC_GPR && bot_gpr > 0) bot_gpr--;
        else if (nodes[u].rc == RC_FPR && bot_fpr > 0) bot_fpr--;
      }
      const uint8_t *ops = win_ops.data + win_ops.off[u];
      unsigned nops = win_ops.cnt[u];
      for (unsigned j = 0; j < nops; j++) {
        unsigned op = ops[j];
        if (!live_bot[op]) {
          live_bot[op] = 1;
          if (nodes[op].rc == RC_GPR) bot_gpr++;
          else if (nodes[op].rc == RC_FPR) bot_fpr++;
        }
      }
      if (bot_gpr > bot_max_g) bot_max_g = bot_gpr;
      if (bot_fpr > bot_max_f) bot_max_f = bot_fpr;
      for (unsigned e = nodes[u].in_head; e != SCHED_NONE; e = d.in_edges[e].next) {
        unsigned p = d.in_edges[e].to;
        unsigned arr = bot_iss.cyc + d.in_edges[e].lat;
        if (arr > nodes[p].bot_ready_cyc) nodes[p].bot_ready_cyc = arr;
        if (nodes[p].succs_left > 0 && --nodes[p].succs_left == 0 && !nodes[p].scheduled)
        ready_push(bot_ready, p);
      }
    }
  }

  unsigned after_gpr = before_gpr, after_fpr = before_fpr,
      after_cyc = before_cyc;
  int identity = 1;
  for (unsigned i = 0; i < n; i++)
  if (order_out[i] != i) {
    identity = 0;
    break;
  }
  if (!identity)
  eval_order_csr(&d, &win_ops, order_out, n, t,
                   &after_gpr, &after_fpr, &after_cyc);
  unsigned final_cyc = sched_accept_or_revert(
      order_out, n, before_gpr, before_fpr, before_cyc,
      after_gpr, after_fpr, after_cyc, t, 0, stats);
  if (cycles_out) *cycles_out = final_cyc;
  win_ops_free(&win_ops);
  free(d.out_edges);
  free(d.in_edges);
  free(ws);
  return 1;
}
