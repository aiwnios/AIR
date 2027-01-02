#include "e2k_sched.h"
#include "air/e2k.h"
#include "e2k_timings.inc"

#include <stdlib.h>
#include <string.h>

/* Post-allocation scheduling. A token has one defining instruction and
 * the readers since that definition. This gives linear-size RAW/WAR/WAW
 * chains without building the quadratic pairwise conflict graph. */
enum {
  PRED = 224, CTPR = PRED + 32, TRAP = CTPR + 3, MEM = TRAP + 1,
  MEM_BUCKETS = 256, VOL_ORDER = MEM + 1 + MEM_BUCKETS, TOKENS = VOL_ORDER + 1,
  MAX_READS = 8, LOOKAHEAD_BASE = 32, LOOKAHEAD_MAX = 64, CALENDAR = 32,
  PREP_CHANNEL = 6, PREP_MASK = 1u << PREP_CHANNEL,
  PLS_CHANNEL = 7, PLS_MASK = 1u << PLS_CHANNEL,
  AA0_CHANNEL = 8, AA_LEFT_MASK = 3u << AA0_CHANNEL, AA_RIGHT_MASK = 12u << AA0_CHANNEL,
  TOTAL_CHANNELS = 12
};
#define NONE AIR_E2K_NO_OP

typedef struct {
  unsigned to, next;
  uint8_t own, other;
} Edge;

typedef struct {
  unsigned head, pending, init_pending, height;
  unsigned earliest[2]; /* Earliest consumer in each cluster. */
  unsigned mask, options, next_ready;
  unsigned prefer[2];   /* Crossings to single-cluster consumers. */
  uint8_t want_cluster; /* Bitmask (1=c0, 2=c1) of clusters already feeding this node. */
} Node;

typedef struct {
  const AirE2kInsn *insn;
  unsigned iset, n, serial, has_volatile;
  Node *node;
  Edge *edges;
  unsigned nedge, capacity;
  unsigned last[TOKENS], readers[TOKENS], *next_read;
} Graph;

typedef struct {
  Graph g;
  unsigned *heap, size;
  unsigned calendar[CALENDAR];
  unsigned cycle, issued, div_busy;
  unsigned forbid[3];
  unsigned opt_flags, pass;
  AirE2kSchedule result;
  unsigned capacity;
} Scheduler;

static int load_op(AirE2kOpcode op) {
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (op == AIR_E2K_LDQP) return 1;
#endif
  return op >= AIR_E2K_LDB && op <= AIR_E2K_LDD;
}

static int store_op(AirE2kOpcode op) {
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (op == AIR_E2K_STQP) return 1;
#endif
  return op >= AIR_E2K_STB && op <= AIR_E2K_STD;
}

static int comparison(AirE2kOpcode op) {
  return (op >= AIR_E2K_CMPESB && op <= AIR_E2K_CMPANDEDB) ||
         (op >= AIR_E2K_FCMPEQSB && op <= AIR_E2K_FCMPUODDB);
}

static int unary(AirE2kOpcode op) {
  if (op >= AIR_E2K_QPPACKDL)
    return op == AIR_E2K_QPSWITCHD || op == AIR_E2K_QPSGN2MSKB;
  return op == AIR_E2K_FSQRTS || op == AIR_E2K_FSQRTID || op >= AIR_E2K_ISTOFS;
}

static int merge_op(AirE2kOpcode op) {
  return op == AIR_E2K_MERGES || op == AIR_E2K_MERGED;
}

static int divider(AirE2kOpcode op) {
  return (op >= AIR_E2K_UDIVS && op <= AIR_E2K_SDIVD) ||
         (op >= AIR_E2K_FDIVS && op <= AIR_E2K_FSQRTTD);
}

static int fp_pipe(AirE2kOpcode op) {
  return (op >= AIR_E2K_MULS && op <= AIR_E2K_SDIVD) ||
         (op >= AIR_E2K_FADDS && op <= AIR_E2K_FDTOFS);
}

static int is_qp_op(AirE2kOpcode op) {
#if AIR_EXPERIMENTAL_E2K_PACKED
  return op >= AIR_E2K_QPPACKDL && op <= AIR_E2K_QPSUBD;
#else
  return op >= AIR_E2K_QPPACKDL && op <= AIR_E2K_QPSGN2MSKB;
#endif
}

static int fp_or_packed_consumer(AirE2kOpcode op) {
  return is_qp_op(op) || fp_pipe(op);
}

static int bundle_has_dam_check(const AirE2kBundle *b) {
  if (!(b->flags & 128u)) return 0; /* WITH_MAS */
  if ((b->loads & 4u) && !(b->als[2] & 0x80000000u) &&
      (((b->cs1 >> 14) & 0x7fu) == AIR_E2K_MAS_DAM_CHECK))
    return 1;
  if ((b->loads & 32u) && !(b->als[5] & 0x80000000u) &&
      ((b->cs1 & 0x7fu) == AIR_E2K_MAS_DAM_CHECK))
    return 1;
  return 0;
}

static int transfer(const AirE2kInsn *i) {
  return i->control == AIR_E2K_CT || i->control == AIR_E2K_CT_LOOP ||
         i->control == AIR_E2K_IBRANCH || i->control == AIR_E2K_CMP_IBRANCH;
}

static int is_pls_op(AirE2kControl c) {
  return c == AIR_E2K_PLS_LANDP || c == AIR_E2K_PLS_LANDP3 || c == AIR_E2K_PLS_LANDP4;
}

static int conditional(const AirE2kInsn *i) {
  return i->condition && i->condition != AIR_E2K_ALWAYS;
}

/* Return the physical register token, not the (overlapping) 7-bit index
 * within a register class. Only src1 may have an embedded 5-bit constant. */
static unsigned reg_id(unsigned r) {
  if (r < 0x80) return 64 + r;
  if (r < 0xc0) return r - 0x80;
  if (r >= 0xe0 && r <= 0xff) return 192 + r - 0xe0;
  return NONE;
}

static int place(AirE2kBundle *b, const AirE2kInsn *i, unsigned ch) {
  unsigned cond = i->condition ? i->condition : AIR_E2K_ALWAYS;
  unsigned p = cond & 31, invert = (cond >> 5) & 1;
  switch (i->control) {
    case AIR_E2K_PREP_DISP:
      return air_e2k_disp(b, i->dst, (int64_t)i->src2.value) &&
             (!i->ipd || air_e2k_ipd(b, (unsigned)(i->ipd - 1)));
    case AIR_E2K_PREP_MOVTD:
      return air_e2k_movtd(b, i->dst, i->src2) &&
             (!i->ipd || air_e2k_ipd(b, (unsigned)(i->ipd - 1)));
    case AIR_E2K_PREP_RETURN:
      return air_e2k_return(b);
    case AIR_E2K_PLS_LANDP:
      return air_e2k_landp(b, i->dst, i->src1 & 31u, (i->src1 >> 5) & 1u,
                           (unsigned)i->src2.value & 31u, ((unsigned)i->src2.value >> 5) & 1u);
    case AIR_E2K_PLS_LANDP3: {
      unsigned c0 = i->src1 & 0xffu, c1 = (i->src1 >> 8) & 0xffu;
      unsigned c2 = (unsigned)i->src2.value & 0xffu;
      return air_e2k_landp3(b, i->dst, c0 & 31u, (c0 >> 5) & 1u,
                            c1 & 31u, (c1 >> 5) & 1u, c2 & 31u, (c2 >> 5) & 1u);
    }
    case AIR_E2K_PLS_LANDP4: {
      unsigned c0 = i->src1 & 0xffu, c1 = (i->src1 >> 8) & 0xffu;
      unsigned c2 = (unsigned)i->src2.value & 0xffu, c3 = ((unsigned)i->src2.value >> 8) & 0xffu;
      return air_e2k_landp4(b, i->dst, c0 & 31u, (c0 >> 5) & 1u,
                            c1 & 31u, (c1 >> 5) & 1u, c2 & 31u, (c2 >> 5) & 1u,
                            c3 & 31u, (c3 >> 5) & 1u);
    }
    case AIR_E2K_MOVA:
      if (ch < AA0_CHANNEL || ch >= AA0_CHANNEL + 4) return 0;
      return air_e2k_mova(b, ch - AA0_CHANNEL, (i->src1 >> 12) & 7u,
                          (i->src1 >> 6) & 31u, (i->src1 >> 1) & 31u,
                          i->src1 & 1u, i->dst);
    case AIR_E2K_CT:
      return air_e2k_ct(b, i->dst, cond);
    case AIR_E2K_CT_LOOP:
      return air_e2k_ct_loop_ex(b, i->dst, i->src1 & 1u);
    case AIR_E2K_IBRANCH:
      return air_e2k_ibranch(b, (int64_t)i->src2.value, cond);
    case AIR_E2K_CMP_IBRANCH: {
      unsigned cond9 = air_e2k_cmp_cond(ch, i->condition);
      return cond9 != AIR_E2K_INVALID &&
             air_e2k_add(b, ch, i->op, i->dst, i->src1, i->src2) &&
             air_e2k_ibranch(b, 0, cond9);
    }
    case AIR_E2K_ALS:
      /* Avoid co-issuing a store and a DAM check in the same wide instruction:
       * on E2K hardware, matching low 12 address bits trigger a 27-cycle false
       * DAM_BELL_STORE_CONFLICT even 4 KiB apart (relcc2 speculation.md). */
      if (store_op(i->op) && bundle_has_dam_check(b)) return 0;
      if (load_op(i->op) && i->mas == AIR_E2K_MAS_DAM_CHECK && b->stores) return 0;
      if (merge_op(i->op))
        return air_e2k_merge(b, ch, i->op, i->dst, i->src1, i->src2, p, invert) &&
               (!i->speculative || air_e2k_speculative(b, ch)) &&
               (!i->mas || air_e2k_mas(b, ch, i->mas));
      return air_e2k_add(b, ch, i->op, i->dst, i->src1, i->src2) &&
             (!conditional(i) || air_e2k_predicate(b, ch, p, invert)) &&
             (!i->speculative || air_e2k_speculative(b, ch)) &&
             (!i->mas || air_e2k_mas(b, ch, i->mas));
  }
  return 0;
}

static int add_edge(Graph *g, unsigned from, unsigned to, unsigned own, unsigned other) {
  if (from == NONE || from == to) return 1;
  if (g->nedge == g->capacity) {
    size_t cap = g->capacity ? 2 * (size_t)g->capacity : g->n;
    if (cap > SIZE_MAX / sizeof(Edge) || cap > UINT32_MAX) return 0;
    Edge *edges = realloc(g->edges, cap * sizeof(Edge));
    if (!edges) return 0;
    g->edges = edges;
    g->capacity = (unsigned)cap;
  }
  Node *a = &g->node[from], *b = &g->node[to];
  g->edges[g->nedge] = (Edge){to, a->head, (uint8_t)own, (uint8_t)other};
  a->head = g->nedge++;
  b->pending++;
  if (other > own) {
    if (!(b->mask & 0x38)) a->prefer[0] += other - own;
    if (!(b->mask & 0x07)) a->prefer[1] += other - own;
  }
  return 1;
}

/* Exact per-ISA timing table generated from OpenE2K/relcc2 YAML measurements
 * (spec/isa/{timing-e2s,timing-e8c2,timing-e2c3,reservations}.yaml). */
static unsigned timing_gen_index(unsigned iset) {
  return iset >= 6 ? 2u : (iset >= 5 ? 1u : 0u);
}

static int data_edge(Graph *g, unsigned from, unsigned to, unsigned token, int store_data) {
  if (from == NONE) return 1;
  const AirE2kInsn *a = &g->insn[from], *b = &g->insn[to];
  AirE2kOpcode op = a->op;
  unsigned gen = timing_gen_index(g->iset);
  unsigned own = 1, other = 1;
  if (token == VOL_ORDER) {
    /* Adjacent bundles at minimum; this token is not an ISA fence. */
  } else if (token >= MEM) {
    if (b->control == AIR_E2K_ALS && load_op(b->op)) own = other = 2;
  } else if (token == TRAP) {
    /* Order potentially trapping integer division against guest memory. */
  } else if (token >= CTPR) {
    own = other = a->control == AIR_E2K_PREP_DISP ? AIR_E2K_TIMING_PREP_DISP :
                  a->control == AIR_E2K_PREP_RETURN ? AIR_E2K_TIMING_PREP_RETURN :
                                                      AIR_E2K_TIMING_PREP_MOVTD;
  } else if (token >= PRED) {
    if (a->control == AIR_E2K_ALS && (unsigned)op < AIR_E2K_OPCODE_COUNT && comparison(op)) {
      const AirE2kOpTiming *t = &air_e2k_timings[op][gen];
      own = other = is_pls_op(b->control) ? t->own_fp :
                    transfer(b) ? t->store_own : t->own_int;
    } else if (is_pls_op(b->control)) {
      /* CLP -> CLP through %pred is 1 cycle on v3..v6 (relcc2 predicates.md:538). */
      own = other = 1u;
    } else {
      own = other = transfer(b) ? 3u : (g->iset >= 6 ? 1u : 2u);
    }
  } else if (a->control == AIR_E2K_MOVA) {
    /* APB movaX -> consumer is 5 cycles across any channel or cluster (apb.md). */
    own = other = AIR_E2K_TIMING_MOVA_LAT;
  } else if (a->control == AIR_E2K_ALS && load_op(op) &&
             a->mas == AIR_E2K_MAS_DAM_LOCK && a->speculative &&
             b->control == AIR_E2K_ALS && load_op(b->op) &&
             b->mas == AIR_E2K_MAS_DAM_CHECK && !b->speculative) {
    /* DAM check does not wait for its lock load's data (speculation.md:402-406). */
    own = other = 1;
  } else if (a->control == AIR_E2K_ALS && load_op(op) &&
             a->mas == AIR_E2K_MAS_DAM_CHECK && !a->speculative) {
    /* Delay consumer >= 2c after rbranch-less DAM check on E8C2 to avoid
     * relcc2 finding I11 (stale early value at check+1c; speculation.md:455). */
    own = 2;
    other = 2;
  } else if ((unsigned)op < AIR_E2K_OPCODE_COUNT) {
    const AirE2kOpTiming *t = &air_e2k_timings[op][gen];
    if (store_data) {
      own = t->store_own;
      other = t->store_other;
    } else if (b->control == AIR_E2K_ALS && g->iset == 5 && fp_pipe(op) && is_qp_op(b->op)) {
      /* timing-e8c2.yaml:1097-1112: 64-bit FP -> 128-bit QP* is 6c on E8C2. */
      own = other = 6;
    } else if (b->control == AIR_E2K_ALS && fp_or_packed_consumer(b->op)) {
      own = t->own_fp;
      other = t->other_fp;
    } else {
      own = t->own_int;
      other = t->other_int;
    }
  }
  return add_edge(g, from, to, own, other);
}

static int read_token(Graph *g, unsigned id, unsigned token, unsigned *k, int data) {
  if (token == NONE) return 1;
  if (*k == MAX_READS || !data_edge(g, g->last[token], id, token, data)) return 0;
  unsigned index = id * MAX_READS + (*k)++;
  g->next_read[index] = g->readers[token];
  g->readers[token] = index;
  return 1;
}

static int write_token(Graph *g, unsigned id, unsigned token) {
  if (!add_edge(g, g->last[token], id, 1, 1)) return 0;
  /* The packet reads the incoming GPR file. A later write may therefore
   * share a packet with the final read, never issue before it. This matters
   * when the allocator reuses a temporary at its last consumer. */
  unsigned war = token < PRED ? 0 : 1;
  for (unsigned r = g->readers[token]; r != NONE; r = g->next_read[r])
    if (!add_edge(g, r / MAX_READS, id, war, war)) return 0;
  g->readers[token] = NONE;
  g->last[token] = id;
  return 1;
}

static int build_node(Graph *g, unsigned id) {
  Node *node = &g->node[id];
  const AirE2kInsn *i = &g->insn[id];
  unsigned k = 0, dst = NONE;
  if (i->volatile_memory && (i->control != AIR_E2K_ALS || conditional(i) ||
      i->speculative || i->memory || (!load_op(i->op) && !store_op(i->op))))
    return 0;
#if AIR_EXPERIMENTAL_E2K_UNROLL
  if (i->ordered_memory && (i->memory || i->control != AIR_E2K_ALS ||
      (!load_op(i->op) && !store_op(i->op)))) return 0;
#endif
  if (i->control != AIR_E2K_CMP_IBRANCH && conditional(i) &&
      (i->condition < 0x40 || i->condition > 0x7f))
    return 0;
  if (i->control == AIR_E2K_PREP_MOVTD) {
    if (i->src1 || i->memory || conditional(i) || (i->channels && i->channels != 1)) return 0;
    node->mask = 1;
  } else if (i->control == AIR_E2K_PLS_LANDP) {
    if (i->channels || i->memory || conditional(i) ||
        i->src1 < 0x40 || i->src1 > 0x7f || i->src2.value < 0x40 || i->src2.value > 0x7f)
      return 0;
    node->mask = PLS_MASK;
  } else if (i->control == AIR_E2K_PLS_LANDP3 || i->control == AIR_E2K_PLS_LANDP4) {
    unsigned c0 = i->src1 & 0xffu, c1 = (i->src1 >> 8) & 0xffu;
    unsigned c2 = (unsigned)i->src2.value & 0xffu, c3 = ((unsigned)i->src2.value >> 8) & 0xffu;
    if (i->channels || i->memory || conditional(i) ||
        c0 < 0x40 || c0 > 0x7f || c1 < 0x40 || c1 > 0x7f || c2 < 0x40 || c2 > 0x7f ||
        (i->control == AIR_E2K_PLS_LANDP4 && (c3 < 0x40 || c3 > 0x7f)))
      return 0;
    node->mask = PLS_MASK;
  } else if (i->control == AIR_E2K_CMP_IBRANCH) {
    if (id + 1 != g->n || i->channels || i->memory || i->condition > 1 ||
        i->op < AIR_E2K_CMPESB || i->op > AIR_E2K_CMPANDEDB)
      return 0;
    node->mask = air_e2k_channels_iset(i->op, g->iset) & 0x1bu;
  } else if (i->control == AIR_E2K_MOVA) {
    if (i->channels || i->memory || conditional(i) || i->mas || i->speculative ||
        i->src2.value > 1)
      return 0;
    node->mask = i->src2.value ? AA_RIGHT_MASK : AA_LEFT_MASK;
  } else if (i->control != AIR_E2K_ALS) {
    if (i->channels || i->memory || (transfer(i) ? id + 1 != g->n : conditional(i)))
      return 0;
    node->mask = PREP_MASK;
  } else {
    node->mask = air_e2k_channels_iset(i->op, g->iset);
    if (i->mas == AIR_E2K_MAS_DAM_LOCK) {
      if (!load_op(i->op) || !i->speculative || conditional(i)) return 0;
      node->mask &= 0x09u; /* ALC0 | ALC3 */
    } else if (i->mas == AIR_E2K_MAS_DAM_CHECK) {
      if (!load_op(i->op) || i->speculative) return 0;
      node->mask &= 0x24u; /* ALC2 | ALC5 */
    }
    if (i->channels) node->mask &= i->channels;
    if (!node->mask || (i->channels & ~63u) ||
        (merge_op(i->op) && !conditional(i)) ||
        (i->memory && !load_op(i->op) && !store_op(i->op)) ||
        (i->mas && !load_op(i->op) && !store_op(i->op)) ||
        (i->op == AIR_E2K_GETSP && g->n != 1))
      return 0;
    if ((is_qp_op(i->op) || i->op == AIR_E2K_GETFZS || i->op == AIR_E2K_GETFZD) &&
        g->iset < 5) return 0;
    /* A quad value's high half aliases the same numbered scalar resource;
     * sharing its ordinary token conservatively covers all D/QP hazards. */
  }
  node->head = NONE;
  unsigned ch = 0;
  while (!(node->mask & (1u << ch))) ++ch;
  for (unsigned m = node->mask; m; m &= m - 1) node->options++;
  /* Validate operands using the encoder before indexing token tables.
   * In particular, malformed CTPRs and predicates cannot alias GPRs. */
  AirE2kBundle trial = {0};
  if (!place(&trial, i, ch)) return 0;
  if (i->control != AIR_E2K_CMP_IBRANCH && conditional(i) &&
      !read_token(g, id, PRED + (i->condition & 31), &k, 0))
    return 0;
  if (i->control == AIR_E2K_CMP_IBRANCH)
    return read_token(g, id, reg_id(i->src1), &k, 0) &&
           (i->src2.kind || read_token(g, id, reg_id((unsigned)i->src2.value), &k, 0)) &&
           write_token(g, id, PRED + i->dst);
  if (transfer(i))
    return (i->control != AIR_E2K_CT && i->control != AIR_E2K_CT_LOOP) ||
           read_token(g, id, CTPR + i->dst - 1, &k, 0);
  if (i->control == AIR_E2K_PREP_DISP || i->control == AIR_E2K_PREP_RETURN)
    return write_token(g, id, i->control == AIR_E2K_PREP_RETURN ? CTPR + 2 : CTPR + i->dst - 1);
  if (i->control == AIR_E2K_PLS_LANDP)
    return read_token(g, id, PRED + (i->src1 & 31u), &k, 0) &&
           read_token(g, id, PRED + ((unsigned)i->src2.value & 31u), &k, 0) &&
           write_token(g, id, PRED + i->dst);
  if (i->control == AIR_E2K_PLS_LANDP3)
    return read_token(g, id, PRED + (i->src1 & 31u), &k, 0) &&
           read_token(g, id, PRED + ((i->src1 >> 8) & 31u), &k, 0) &&
           read_token(g, id, PRED + ((unsigned)i->src2.value & 31u), &k, 0) &&
           write_token(g, id, PRED + i->dst);
  if (i->control == AIR_E2K_PLS_LANDP4)
    return read_token(g, id, PRED + (i->src1 & 31u), &k, 0) &&
           read_token(g, id, PRED + ((i->src1 >> 8) & 31u), &k, 0) &&
           read_token(g, id, PRED + ((unsigned)i->src2.value & 31u), &k, 0) &&
           read_token(g, id, PRED + (((unsigned)i->src2.value >> 8) & 31u), &k, 0) &&
           write_token(g, id, PRED + i->dst);
  if (i->control == AIR_E2K_MOVA) {
    dst = reg_id(i->dst);
    /* Preserve FIFO consumption order within the same APB half. */
    unsigned aa_tok = MEM + 1 + (MEM_BUCKETS - 2u + (unsigned)i->src2.value);
    if (!write_token(g, id, aa_tok)) return 0;
    if (g->serial && id > 0 && !add_edge(g, id - 1, id, 1, 1)) return 0;
    return write_token(g, id, dst);
  }
  if (i->control == AIR_E2K_PREP_MOVTD)
    return (i->src2.kind || read_token(g, id, reg_id((unsigned)i->src2.value), &k, 0)) &&
           write_token(g, id, CTPR + i->dst - 1);
  if (!unary(i->op) && !read_token(g, id, reg_id(i->src1), &k, 0)) return 0;
  if (!i->src2.kind && !read_token(g, id, reg_id((unsigned)i->src2.value), &k, 0))
    return 0;
  if (g->has_volatile && (load_op(i->op) || store_op(i->op) || divider(i->op) ||
      i->op == AIR_E2K_RWD)) {
    /* Every earlier memory/trap operation must emit before a volatile
     * access, and every later one after it. Pure arithmetic can still pack
     * alongside a volatile instruction. */
    if (i->volatile_memory) {
      if (!write_token(g, id, VOL_ORDER)) return 0;
    } else if (!read_token(g, id, VOL_ORDER, &k, 0)) {
      return 0;
    }
  }
  if (load_op(i->op) || store_op(i->op)) {
    /* Only backend-owned slots may use a private alias id. A collision
     * only serializes unrelated slots; it cannot conceal a dependency. */
    unsigned mem = i->memory ? MEM + 1 + (i->memory - 1) % (MEM_BUCKETS - 2u) : MEM;
    if (!i->memory && !read_token(g, id, TRAP, &k, 0)) return 0;
    if (store_op(i->op))
      return read_token(g, id, reg_id(i->dst), &k, 1) && write_token(g, id, mem);
    /* A DAM lock load (mas=0x4, ,sm) records an entry in the hardware DAM CAM
     * and hoists freely across preceding may-alias stores; its paired DAM check
     * load (mas=0x3) stays ordered after MEM stores and reads/writes dst. */
    if (i->mas != AIR_E2K_MAS_DAM_LOCK && !read_token(g, id, mem, &k, 0)) return 0;
    if (i->mas == AIR_E2K_MAS_DAM_CHECK && !read_token(g, id, reg_id(i->dst), &k, 0))
      return 0;
#if AIR_EXPERIMENTAL_E2K_UNROLL
    /* A cloned load cannot pass another guest access (even another load).
     * Keep the regular load-after-store latency as well. Unlike a full
     * region split, arithmetic from adjacent iterations can still coissue. */
    if (i->ordered_memory && !write_token(g, id, mem)) return 0;
#endif
  }
  if (i->op == AIR_E2K_RWD)
    return write_token(g, id, TRAP);
  if (i->op >= AIR_E2K_UDIVS && i->op <= AIR_E2K_SDIVD && !write_token(g, id, TRAP))
    return 0;
  if (comparison(i->op)) dst = PRED + i->dst;
  else if (load_op(i->op) && i->dst == AIR_E2K_EMPTY) dst = NONE;
  else dst = reg_id(i->dst);
  /* A false predicate retains the previous value. MERGE instead writes
   * one of its two inputs unconditionally. */
  if (dst != NONE && conditional(i) && !merge_op(i->op) && !read_token(g, id, dst, &k, 0)) return 0;
  /* Opaque barriers (inline asm or pinned physical regs) disallow cross-insn
   * reordering; serialize consecutive instructions in program order. */
  if (g->serial && id > 0 && !add_edge(g, id - 1, id, 1, 1)) return 0;
  return dst == NONE ? 1 : write_token(g, id, dst);
}

/* Ready-list priority. Pass 0: critical-path height first. Pass 1: boost
 * high-latency memory/FP/prepare ops to hide stalls. Pass 2: boost zero-
 * literal ops alongside height to keep 6-wide bundles densely packed. */
static unsigned node_priority(const Scheduler *s, unsigned id) {
  const Node *n = &s->g.node[id];
  const AirE2kInsn *i = &s->g.insn[id];
  unsigned h = n->height;
  if (s->pass == 1) {
    unsigned gen = timing_gen_index(s->g.iset);
    if (i->control == AIR_E2K_PREP_MOVTD) h += AIR_E2K_TIMING_PREP_MOVTD;
    else if (i->control == AIR_E2K_PREP_DISP) h += AIR_E2K_TIMING_PREP_DISP;
    else if (i->control == AIR_E2K_MOVA) h += AIR_E2K_TIMING_MOVA_LAT;
    else if (i->control == AIR_E2K_ALS && (unsigned)i->op < AIR_E2K_OPCODE_COUNT) {
      const AirE2kOpTiming *t = &air_e2k_timings[i->op][gen];
      unsigned lat = t->own_int > t->own_fp ? t->own_int : t->own_fp;
      if (lat > 1u) h += lat;
      if (t->div_mask) h += 6u;
    }
  } else if (s->pass == 2) {
    unsigned no_lit = !i->src2.kind || (i->src2.kind == 1 && i->src2.value < 16);
    h = h * 2 + no_lit;
  }
  return h;
}

static int better(const Scheduler *s, unsigned x, unsigned y) {
  unsigned px = node_priority(s, x), py = node_priority(s, y);
  if (px != py) return px > py;
  const Node *a = &s->g.node[x], *b = &s->g.node[y];
  if (a->options != b->options) return a->options < b->options;
  return x < y;
}

static void push(Scheduler *s, unsigned id) {
  unsigned k = s->size++;
  while (k && better(s, id, s->heap[(k - 1) / 2])) {
    s->heap[k] = s->heap[(k - 1) / 2];
    k = (k - 1) / 2;
  }
  s->heap[k] = id;
}

static unsigned pop(Scheduler *s) {
  unsigned first = s->heap[0], k = 0, last = s->heap[--s->size];
  while (2 * k + 1 < s->size) {
    unsigned child = 2 * k + 1;
    if (child + 1 < s->size && better(s, s->heap[child + 1], s->heap[child])) child++;
    if (!better(s, s->heap[child], last)) break;
    s->heap[k] = s->heap[child];
    k = child;
  }
  s->heap[k] = last;
  return first;
}

static void enqueue(Scheduler *s, unsigned id) {
  Node *n = &s->g.node[id];
  if (transfer(&s->g.insn[id])) return;
  unsigned first = (n->mask & (7u | PREP_MASK | PLS_MASK | AA_LEFT_MASK)) ? n->earliest[0] : NONE;
  if ((n->mask & (0x38u | AA_RIGHT_MASK)) && n->earliest[1] < first) first = n->earliest[1];
  if (first <= s->cycle) push(s, id);
  else {
    unsigned t = first % CALENDAR;
    n->next_ready = s->calendar[t];
    s->calendar[t] = id;
  }
}

static void issue(Scheduler *s, unsigned id, unsigned ch) {
  const Graph *g = &s->g;
  unsigned cluster = (ch >= 3 && ch < 6) || ch >= AA0_CHANNEL + 2;
  const AirE2kInsn *i = &g->insn[id];
  if (i->control == AIR_E2K_ALS) {
    if (divider(i->op)) {
      unsigned gen = timing_gen_index(g->iset);
      unsigned dmask = air_e2k_timings[i->op][gen].div_mask;
      s->div_busy |= (dmask ? dmask : 1u) << 1;
    }
    /* An integer result in the producer's ALC at +2 can push a 6-cycle
     * FP-to-integer/cross-cluster use out to 7 (timing.md:557-662). Same-cluster
     * FP and store consumers are unaffected; only reserve +2 when needed. */
    if ((i->op >= AIR_E2K_MULS && i->op <= AIR_E2K_SMULHD) ||
        (i->op >= AIR_E2K_FADDS && i->op <= AIR_E2K_FMULD) ||
        (i->op >= AIR_E2K_ISTOFS && i->op <= AIR_E2K_FDTOFS)) {
      int has_slow_use = 0;
      for (unsigned j = g->node[id].head; j != NONE; j = g->edges[j].next) {
        if (g->edges[j].own > 4u || g->edges[j].other > 4u) {
          has_slow_use = 1;
          break;
        }
      }
      if (has_slow_use) s->forbid[(s->cycle + 2) % 3] |= 1u << ch;
    }
  }
  s->issued++;
  for (unsigned j = g->node[id].head; j != NONE; j = g->edges[j].next) {
    const Edge *e = &g->edges[j];
    Node *next = &g->node[e->to];
    if (e->other > e->own && ch < 6)
      next->want_cluster |= (uint8_t)(1u << cluster);
    for (unsigned k = 0; k < 2; k++) {
      unsigned cycle = s->cycle + (cluster == k ? e->own : e->other);
      if (next->earliest[k] < cycle) next->earliest[k] = cycle;
    }
    if (!--next->pending) enqueue(s, e->to);
  }
}

static unsigned available(const Scheduler *s, unsigned id) {
  const Node *n = &s->g.node[id];
  const AirE2kInsn *i = &s->g.insn[id];
  unsigned mask = n->mask;
  if (s->cycle < n->earliest[0]) mask &= ~(7u | PREP_MASK | PLS_MASK | AA_LEFT_MASK);
  if (s->cycle < n->earliest[1]) mask &= ~(0x38u | AA_RIGHT_MASK);
  if (i->control == AIR_E2K_ALS) {
    if (divider(i->op) && (s->div_busy & 1u)) return 0;
    if (!fp_or_packed_consumer(i->op) && !store_op(i->op) && !comparison(i->op))
      mask &= ~s->forbid[s->cycle % 3];
  }
  return mask;
}

static unsigned choose(const Scheduler *s, const Node *n, const AirE2kInsn *i,
                       unsigned mask, const unsigned pressure[TOTAL_CHANNELS], unsigned used) {
  unsigned best = NONE, score = NONE;
  unsigned pref_w = (s->pass == 1) ? 8u : 4u;
  int l1 = !!(s->opt_flags & (AIR_E2K_OPT_SCHED_L1 | AIR_E2K_OPT_SCHED_L2));
  int is_load = i->control == AIR_E2K_ALS && load_op(i->op);
  unsigned c0_used = (unsigned)__builtin_popcount(used & 7u);
  unsigned c1_used = (unsigned)__builtin_popcount(used & 0x38u);
  /* Sibling-operand cluster co-location: if a consumer already has an operand
   * scheduled in one cluster (and not the other), prefer that same cluster to
   * avoid a 2-cycle cross-cluster forwarding penalty at the consumer. */
  unsigned sib_pref = 0;
  if (l1) {
    for (unsigned j = n->head; j != NONE; j = s->g.edges[j].next) {
      const Edge *e = &s->g.edges[j];
      if (e->other > e->own) {
        uint8_t wc = s->g.node[e->to].want_cluster;
        if (wc == 1u || wc == 2u) sib_pref |= wc;
      }
    }
  }
  for (unsigned ch = 0; ch < TOTAL_CHANNELS; ch++) {
    if (!(mask & (1u << ch))) continue;
    /* Leave scarce channels (especially ALC0 and ALC5) available for
     * constrained operations; break ties by successor cluster affinity. */
    int is_c0 = (ch < 3) || (ch >= AA0_CHANNEL && ch < AA0_CHANNEL + 2);
    unsigned cost = pressure[ch] + pref_w * n->prefer[is_c0];
    if (l1 && ch < 6) {
      /* Preserve producer cluster affinity weighted by exact cross-cluster cycle delta. */
      if (ch < 3 && n->earliest[1] < n->earliest[0]) {
        unsigned d = n->earliest[0] - n->earliest[1];
        cost += (d > 6u ? 6u : d) * 4u;
      }
      if (ch >= 3 && n->earliest[0] < n->earliest[1]) {
        unsigned d = n->earliest[1] - n->earliest[0];
        cost += (d > 6u ? 6u : d) * 4u;
      }
      /* Co-locate with already-issued sibling operands when consumer prefers one cluster. */
      if (sib_pref == 1u && ch >= 3) cost += 4;
      if (sib_pref == 2u && ch < 3) cost += 4;
      /* When neither cluster is strictly earlier, balance independent ops
       * across both clusters so cluster 1 isn't starved on wide FP/ALU chains. */
      if (n->earliest[0] == n->earliest[1] && sib_pref != 1u && sib_pref != 2u)
        cost += (ch < 3 ? c0_used : c1_used) * (s->pass == 2 ? 2u : 1u);
      /* Prefer ALC0/ALC3 for loads so ALC2/ALC5 remain open for stores. */
      if (is_load && (ch == 2 || ch == 5)) cost += 3;
    }
    if (cost < score) {
      best = ch;
      score = cost;
    }
  }
  return best;
}

static AirE2kPacket blank_packet(unsigned cycle) {
  AirE2kPacket p = {0};
  p.cycle = cycle;
  for (unsigned ch = 0; ch < 6; ch++) p.channel_to_op[ch] = NONE;
  p.prep = p.transfer = NONE;
  return p;
}

static int emit(Scheduler *s, const AirE2kPacket *p) {
  if (s->result.count == s->capacity) {
    size_t cap = s->capacity ? 2 * (size_t)s->capacity : 4;
    if (cap > SIZE_MAX / sizeof(*p) || cap > UINT32_MAX) return 0;
    AirE2kPacket *packets = realloc(s->result.packets, cap * sizeof(*p));
    if (!packets) return 0;
    s->result.packets = packets;
    s->capacity = (unsigned)cap;
  }
  AirE2kPacket pkt = *p;
  if (s->opt_flags & AIR_E2K_SCHED_LOOP_MODE)
    air_e2k_loop_mode(&pkt.bundle);
  s->result.packets[s->result.count++] = pkt;
  return 1;
}

static int idle(Scheduler *s, const AirE2kPacket *blank) {
  if (!s->result.count) return emit(s, blank);
  AirE2kBundle *prev = &s->result.packets[s->result.count - 1].bundle;
  /* MCST #123567 (E8C2/E12C/E16C): a following intersecting load needs
   * an intervening *wide instruction*, not HS.nop in the store packet.
   * Keep the fix for v3 output too, which also runs on those CPUs. */
  if (prev->stores || prev->nops == 7) return emit(s, blank);
  return air_e2k_nop(prev, prev->nops + 1);
}

static unsigned fill(Scheduler *s, AirE2kPacket *p, unsigned used) {
  unsigned ids[LOOKAHEAD_MAX], masks[LOOKAHEAD_MAX], pressure[TOTAL_CHANNELS] = {0};
  unsigned look = (s->opt_flags & (AIR_E2K_OPT_SCHED_L1 | AIR_E2K_OPT_SCHED_L2))
                  ? LOOKAHEAD_MAX : LOOKAHEAD_BASE;
  unsigned n = s->size < look ? s->size : look;
  for (unsigned j = 0; j < n; j++) {
    ids[j] = pop(s);
    masks[j] = available(s, ids[j]);
    for (unsigned ch = 0; ch < TOTAL_CHANNELS; ch++)
      if (masks[j] & (1u << ch)) pressure[ch] += 6 / s->g.node[ids[j]].options;
  }
  for (unsigned j = 0; j < n; j++) {
    unsigned id = ids[j], mask = masks[j] & ~used;
    const Node *node = &s->g.node[id];
    const AirE2kInsn *i = &s->g.insn[id];
    if (p->bundle.prepare && i->control == AIR_E2K_PREP_MOVTD) mask = 0;
    if (mask && s->g.iset == 5 && i->control == AIR_E2K_ALS) {
#if AIR_EXPERIMENTAL_E2K_PACKED
      /* On E8C2 (v5), LDQP bypasses L1 and caps at 1 per cycle (timing.md:1600). */
      if (i->op == AIR_E2K_LDQP) {
        for (unsigned ch = 0; ch < 6; ++ch) {
          unsigned pid = p->channel_to_op[ch];
          if (pid != NONE && s->g.insn[pid].control == AIR_E2K_ALS &&
              s->g.insn[pid].op == AIR_E2K_LDQP) { mask = 0; break; }
        }
      }
#endif
      /* E8C2 same-bundle 32B-line store+load conflict (1.8-2.0c) & 64B bank
       * conflict between two stores ((off1^off2)&0xc0 == 0, 2c; timing.md). */
      if (mask && i->src2.kind == 1 && (load_op(i->op) || store_op(i->op))) {
        for (unsigned ch = 0; ch < 6 && mask; ++ch) {
          unsigned pid = p->channel_to_op[ch];
          if (pid == NONE) continue;
          const AirE2kInsn *prev = &s->g.insn[pid];
          if (prev->control != AIR_E2K_ALS || prev->src2.kind != 1 ||
              prev->src1 != i->src1) continue;
          if (store_op(prev->op) && load_op(i->op) &&
              (prev->src2.value >> 5) == (i->src2.value >> 5))
            mask = 0;
          else if (load_op(prev->op) && store_op(i->op) &&
                   (prev->src2.value >> 5) == (i->src2.value >> 5))
            mask = 0;
          else if (store_op(prev->op) && store_op(i->op) &&
                   s->g.insn[s->g.n - 1].control != AIR_E2K_CT_LOOP &&
                   ((prev->src2.value ^ i->src2.value) & 0xc0u) == 0)
            mask = 0;
        }
      }
    }
    while (mask) {
      unsigned ch = choose(s, node, i, mask, pressure, used);
      AirE2kBundle trial = p->bundle;
      if (place(&trial, i, ch)) {
        p->bundle = trial;
        used |= 1u << ch;
        if (ch == PREP_CHANNEL) p->prep = id;
        else if (ch < 6) p->channel_to_op[ch] = id;
        issue(s, id, ch);
        break;
      }
      mask &= ~(1u << ch);
    }
    if (!mask) push(s, id);
    for (unsigned ch = 0; ch < TOTAL_CHANNELS; ch++)
      if (masks[j] & (1u << ch)) pressure[ch] -= 6 / node->options;
  }

  return used;
}

static int predicated(const AirE2kBundle *b) {
  for (unsigned ch = 0; ch < 6; ch++)
    if (b->conditions[ch]) return 1;
  return 0;
}

static int packet(Scheduler *s) {
  unsigned t = s->cycle % CALENDAR;
  for (unsigned i = s->calendar[t]; i != NONE; i = s->g.node[i].next_ready)
    push(s, i);
  s->calendar[t] = NONE;
  AirE2kPacket p = blank_packet(s->cycle);
  unsigned used = 0;
  while (s->size && (used & ((1u << TOTAL_CHANNELS) - 1u)) != ((1u << TOTAL_CHANNELS) - 1u)) {
    unsigned size = s->size, issued = s->issued;
    used = fill(s, &p, used);
    /* Only a zero-delay WAR edge can promote a new node into this packet.
     * Each successful iteration consumes at least one of the seven slots. */
    if (s->issued == issued || s->size + (s->issued - issued) == size) break;
  }

  /* An exit can share the last packet only once all preceding instructions
   * have issued and its predicate and CTPR are ready. Keep predicate readers off
   * native returns: the interlock can fail on older cores. With a live-in
   * CTPR3 the scheduler cannot tell native and guest returns apart. */
  /* On E8C2 (v5+), MCST #123567 was never reproduced and default user-space lcc
   * co-issues stores with ct/ct_loop; keep the conservative ban only on v3/v4. */
  const AirE2kInsn *last = &s->g.insn[s->g.n - 1];
  const Node *end = &s->g.node[s->g.n - 1];
  if (s->issued + 1 == s->g.n && transfer(last) && !end->pending &&
      (s->g.iset >= 5 || !p.bundle.stores)) {
    if (last->control == AIR_E2K_CMP_IBRANCH) {
      unsigned avail = end->mask & ~used;
      for (unsigned ch = 0; ch < 6; ++ch) {
        if (!(avail & (1u << ch)) || s->cycle < end->earliest[ch >= 3]) continue;
        AirE2kBundle trial = p.bundle;
        if (place(&trial, last, ch)) {
          p.bundle = trial;
          p.channel_to_op[ch] = s->g.n - 1;
          p.transfer = s->g.n - 1;
          s->issued++;
          break;
        }
      }
    } else if (s->cycle >= end->earliest[0] &&
               !(s->g.iset < 5 && last->control == AIR_E2K_CT && last->dst == 3 && predicated(&p.bundle)) &&
               place(&p.bundle, last, 0)) {
      p.transfer = s->g.n - 1;
      s->issued++;
    }
  }
  s->forbid[s->cycle % 3] = 0;
  s->div_busy >>= 1;
  if (used || p.transfer != NONE) return emit(s, &p);
  return idle(s, &p);
}

void air_e2k_schedule_dispose(AirE2kSchedule *s) {
  if (!s) return;
  free(s->packets);
  memset(s, 0, sizeof(*s));
}

static size_t schedule_bytes(const AirE2kSchedule *s) {
  size_t total = 0;
  for (unsigned i = 0; i < s->count; ++i)
    total += air_e2k_pack(&s->packets[i].bundle, NULL, 0);
  return total;
}

static int run_pass(Scheduler *s, unsigned pass) {
  Graph *g = &s->g;
  s->pass = pass;
  s->size = 0;
  s->cycle = 0;
  s->issued = 0;
  s->div_busy = 0;
  s->capacity = 0;
  s->result = (AirE2kSchedule){0};
  memset(s->forbid, 0, sizeof(s->forbid));
  memset(s->calendar, 0xff, sizeof(s->calendar));
  for (unsigned id = g->n; id-- > 0;) {
    Node *node = &g->node[id];
    node->pending = node->init_pending;
    node->earliest[0] = node->earliest[1] = 0;
    node->want_cluster = 0;
    node->next_ready = NONE;
    if (!node->pending) enqueue(s, id);
  }
  while (s->issued < g->n) {
    if (s->cycle >= 32 * g->n || !packet(s)) {
      air_e2k_schedule_dispose(&s->result);
      return 0;
    }
    s->cycle++;
  }
  /* On v3/v4, keep a blank separating packet after a trailing store (#123567);
   * E8C2 (v5+) does not need the extra empty packet (relcc2 hwbugs.md:31). */
  if (g->iset < 5 && s->result.packets[s->result.count - 1].bundle.stores) {
    AirE2kPacket pad = blank_packet(s->cycle++);
    if (!emit(s, &pad)) {
      air_e2k_schedule_dispose(&s->result);
      return 0;
    }
  }
  s->result.cycles = s->cycle;
  return 1;
}

/* Per-thread reusable scratch buffers to avoid ~100k calloc/free cycles
 * per bootstrap across small basic blocks. */
typedef struct {
  Node *node;
  unsigned *next_read;
  unsigned *heap;
  Edge *edges;
  unsigned node_cap;
  unsigned edge_cap;
} SchedScratch;

static _Thread_local SchedScratch sched_tls;

static int schedule_internal(const AirE2kInsn *insn, unsigned n, unsigned iset,
                             unsigned opt_flags, unsigned serial, AirE2kSchedule *out) {
  if (!out || out->packets || iset < 3 || iset > 6 || (n && !insn) || n > UINT32_MAX / 32)
    return 0;
  if (!n) {
    *out = (AirE2kSchedule){0};
    return 1;
  }
  Scheduler s;
  Graph *g = &s.g;
  g->insn = insn;
  g->iset = iset;
  g->n = n;
  g->serial = serial;
  g->has_volatile = 0;
  for (unsigned id = 0; id < n && !g->has_volatile; ++id)
    g->has_volatile |= insn[id].volatile_memory;
  g->nedge = 0;
  s.size = 0;
  s.cycle = 0;
  s.issued = 0;
  s.div_busy = 0;
  s.forbid[0] = s.forbid[1] = s.forbid[2] = 0;
  s.opt_flags = opt_flags;
  s.pass = 0;
  s.result = (AirE2kSchedule){0};
  s.capacity = 0;

  if (n > sched_tls.node_cap) {
    unsigned nc = sched_tls.node_cap ? sched_tls.node_cap * 2 : 64;
    while (nc < n) nc *= 2;
    Node *nn = (Node *)realloc(sched_tls.node, nc * sizeof(Node));
    unsigned *nr = (unsigned *)realloc(sched_tls.next_read, nc * MAX_READS * sizeof(unsigned));
    unsigned *hp = (unsigned *)realloc(sched_tls.heap, nc * sizeof(unsigned));
    if (!nn || !nr || !hp) {
      if (nn) sched_tls.node = nn;
      if (nr) sched_tls.next_read = nr;
      if (hp) sched_tls.heap = hp;
      return 0;
    }
    sched_tls.node = nn;
    sched_tls.next_read = nr;
    sched_tls.heap = hp;
    sched_tls.node_cap = nc;
  }
  g->node = sched_tls.node;
  g->next_read = sched_tls.next_read;
  s.heap = sched_tls.heap;
  g->edges = sched_tls.edges;
  g->capacity = sched_tls.edge_cap;

  memset(g->last, 0xff, sizeof(g->last));
  memset(g->readers, 0xff, sizeof(g->readers));
  memset(g->node, 0, n * sizeof(Node));
  for (unsigned id = 0; id < n; id++)
    if (!build_node(g, id)) goto fail;
  unsigned max_h = 0;
  for (unsigned id = n; id-- > 0;) {
    Node *node = &g->node[id];
    node->init_pending = node->pending;
    for (unsigned j = node->head; j != NONE; j = g->edges[j].next) {
      const Edge *edge = &g->edges[j];
      unsigned h = edge->own + g->node[edge->to].height;
      if (node->height < h) node->height = h;
    }
    if (node->height > max_h) max_h = node->height;
  }
  /* Multi-pass scheduling heuristic:
   * - Tiny regions (n < 6) run pass 0 only.
   * - After pass 0, early-exit if already at the theoretical critical-path
   *   lower bound (cycles <= max_h + 1 and tight packet count) or <= 2 packets.
   * - Compute encoded byte sizes lazily only on exact cycle+packet ties. */
  unsigned npasses = ((opt_flags & AIR_E2K_OPT_SCHED_L2) && n >= 10) ? 3u : 1u;
  unsigned lb_cycles = max_h + 1u;
  unsigned lb_pkts = (n + 5u) / 6u;
  AirE2kSchedule best = {0};
  size_t best_bytes = 0;
  for (unsigned pass = 0; pass < npasses; ++pass) {
    if (!run_pass(&s, pass)) {
      air_e2k_schedule_dispose(&best);
      goto fail;
    }
    if (pass == 0) {
      best = s.result;
      if (npasses > 1 &&
          (best.count <= 2u ||
           (best.cycles <= lb_cycles && best.count <= lb_pkts + 1u))) {
        s.result = (AirE2kSchedule){0};
        break;
      }
    } else {
      int wins = s.result.cycles < best.cycles ||
                 (s.result.cycles == best.cycles && s.result.count < best.count);
      size_t cand_bytes = 0;
      if (!wins && s.result.cycles == best.cycles && s.result.count == best.count) {
        if (!best_bytes) best_bytes = schedule_bytes(&best);
        cand_bytes = schedule_bytes(&s.result);
        wins = cand_bytes < best_bytes;
      }
      if (wins) {
        air_e2k_schedule_dispose(&best);
        best = s.result;
        best_bytes = cand_bytes;
      } else {
        air_e2k_schedule_dispose(&s.result);
      }
    }
    s.result = (AirE2kSchedule){0};
  }
  sched_tls.edges = g->edges;
  sched_tls.edge_cap = g->capacity;
  *out = best;
  return 1;

fail:
  sched_tls.edges = g->edges;
  sched_tls.edge_cap = g->capacity;
  air_e2k_schedule_dispose(&s.result);
  return 0;
}

int air_e2k_schedule_ex(const AirE2kInsn *insn, unsigned n, unsigned iset,
                        unsigned opt_flags, AirE2kSchedule *out) {
  return schedule_internal(insn, n, iset, opt_flags, 0, out);
}

int air_e2k_schedule_fn(const AirFunction *f, const AirE2kInsn *insn, unsigned n,
                        unsigned iset, unsigned opt_flags, AirE2kSchedule *out) {
  /* Respect inline-asm and pinned-register barriers via air_can_schedule(). */
  int can_sched = air_can_schedule(f);
  if (!can_sched)
    opt_flags &= ~(AIR_E2K_OPT_SCHED_L1 | AIR_E2K_OPT_SCHED_L2);
  return schedule_internal(insn, n, iset, opt_flags, !can_sched, out);
}

int air_e2k_schedule(const AirE2kInsn *insn, unsigned n, unsigned iset,
                     AirE2kSchedule *out) {
  return air_e2k_schedule_ex(insn, n, iset, 0, out);
}
