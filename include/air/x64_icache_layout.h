/* I-cache-aware block layout planning for the x86-64 emitter.
 *
 * Opt-in with AIR_X64_OPT_ICACHE_LAYOUT. The planner only reads the AIR
 * function: it produces a physical block permutation, a per-block alignment
 * request and the estimated block weights it used. x64_layout.h applies the
 * plan while emitting. Without the flag nothing here runs and the emitted
 * bytes are unchanged.
 *
 * Weights come from PGO block counts when the caller attached them, otherwise
 * from a static estimate: entry weight is propagated along CFG edges with
 * branch heuristics (loop backedges are hot, branches into return/trap-only
 * blocks are cold), so natural loops gain the expected trip-factor weight.
 *
 * Ordering is the Pettis-Hansen bottom-up chain build: sort CFG edges by
 * estimated execution weight, merge the chains of each edge while both
 * endpoints are still free, then place chains by total weight. Hot successors
 * stay contiguous and fall through; zero-weight blocks (never executed under
 * a profile, unreachable otherwise) sink to the end of the function.
 *
 * Alignment requests mark hot loop headers. The emitter decides at emission
 * time whether the padding is acceptable. With a native C ELF entry contract,
 * it rejects a potentially executed fallthrough and checks all possible linked
 * phases. Padding is capped at half the selected alignment.
 */
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ir.h"
#include "closed_elf_labels.h"
#ifdef AIR_X64_SORT_IMPLEMENT
#include "sort.h"
#endif

/* Internal request tag, consumed only by header_pad(). Low bits retain
 * the original alignment exponent, so an unsuccessful selective request
 * falls back to the corrected conservative policy without another array. */
#define AIR_X64_ICACHE_SELECTIVE16_REQUEST 0x80u

typedef struct {
  unsigned *switch_end; /* emitter scratch for reordered explicit switches */
  unsigned *order;      /* nb entries: physical block order (malloc'd). */
  uint8_t *align_log2;   /* exponent plus optional SELECTIVE16_REQUEST tag. */
  uint8_t *loop_depth;  /* nb entries: number of enclosing natural loops. */
  unsigned *cold_entry_pred; /* optional nb entries, unique outside loop predecessor or UINT32_MAX */
  uint32_t *block_bytes;/* nb entries: estimated encoded size per block. */
  uint32_t *loop_bytes; /* nb entries: estimated size of the loop headed here. */
  double *weight;       /* nb entries: estimated entry frequency. */
  unsigned nb;
  unsigned hot_blocks, cold_blocks, loop_headers, aligned_headers;
  unsigned fallthroughs, fallthroughs_before;
  /* Model outputs, deterministic: weighted 64B line touches and hot branch
     target pairs landing in one 256B window. */
  double line_cost, line_cost_before;
  unsigned btb_conflicts, btb_conflicts_before, btb_moves;
} AirX64IcachePlan;

static inline void air_x64_icache_plan_dispose(AirX64IcachePlan *p) {
  if (!p) return;
  free(p->switch_end);
  free(p->order);
  free(p->align_log2);
  free(p->loop_depth);
  free(p->cold_entry_pred);
  free(p->block_bytes);
  free(p->loop_bytes);
  free(p->weight);
  memset(p, 0, sizeof *p);
}

/* Successors of a non-switch block in AIR's CFG. Returns the edge count. */
static inline unsigned air_x64_icache_succs(const AirFunction *f, unsigned k,
                                            unsigned out[2]) {
  if (k >= f->nb) return 0;
  const AirBlock *b = &f->block[k];
  switch (b->exit) {
  case AIR_JNZ: {
    unsigned n = 0;
    unsigned ft = air_jnz_false(b, k);
    if (ft < f->nb) out[n++] = ft;
    if (b->target < f->nb && (n == 0 || out[0] != b->target)) out[n++] = b->target;
    return n;
  }
  case AIR_JMP:
    if (b->target >= f->nb) return 0;
    out[0] = b->target;
    return 1;
  case AIR_NEXT:
    if (k + 1 >= f->nb) return 0;
    out[0] = k + 1;
    return 1;
  default:
    return 0;
  }
}

/* A switch-aware plan uses exact explicit CFG successors. Raw case targets
 * are retained (including empty label trampolines, whose outgoing edges
 * remain explicit); duplicates and default aliases count once. Never infer
 * indirect targets. The old two-successor planner remains allocation-free
 * for normal successor iteration. */
typedef struct {
  unsigned *off, *to;
  unsigned n;
} AirX64IcacheCFG;
static inline void air_x64_icache_cfg_dispose(AirX64IcacheCFG *g) {
  free(g->off);free(g->to);memset(g,0,sizeof *g);
}
static inline int air_x64_icache_cfg_build(const AirFunction *f, AirX64IcacheCFG *g) {
  enum { MAX_BLOCKS=65536, MAX_EDGES=262144 };
  memset(g,0,sizeof *g);
  if (!f || !f->nb || f->nb>MAX_BLOCKS || f->nasms) return 0;
  size_t cap=(size_t)2*f->nb;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if (b->exit==AIR_JMPI) return 0;
    if (b->exit==AIR_NEXT && k+1>=f->nb) return 0;
    if (b->exit==AIR_JNZ && air_jnz_false(b,k)>=f->nb) return 0;
    if ((b->exit==AIR_JMP || b->exit==AIR_JNZ) && b->target>=f->nb) return 0;
    if (b->exit!=AIR_SWITCH) {
      if(b->exit!=AIR_NEXT&&b->exit!=AIR_JMP&&b->exit!=AIR_JNZ&&
         b->exit!=AIR_RET&&b->exit!=AIR_TRAP)return 0;
      continue;
    }
    if (b->target>=f->nswitches || !f->switches) return 0;
    const AirSwitch *sw=&f->switches[b->target];
    if (sw->start>f->nswitch_cases || sw->count>f->nswitch_cases-sw->start ||
        (sw->count&&!f->switch_cases) || sw->default_block>=f->nb ||
        (size_t)sw->count+1>MAX_EDGES-cap) return 0;
    cap+=(size_t)sw->count+1;
  }
  g->off=(unsigned*)malloc(((size_t)f->nb+1)*sizeof *g->off);
  g->to=(unsigned*)malloc(cap*sizeof *g->to);
  unsigned *seen=(unsigned*)calloc(f->nb,sizeof *seen);
  if (!g->off || !g->to || !seen) {free(seen);air_x64_icache_cfg_dispose(g);return 0;}
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    g->off[k]=g->n;
    if(b->exit==AIR_SWITCH) {
      const AirSwitch *sw=&f->switches[b->target];
      /* Default first, then stable source-order distinct case targets. */
      unsigned d=sw->default_block;seen[d]=k+1;g->to[g->n++]=d;
      for(unsigned j=0;j<sw->count;j++) {
        unsigned t=f->switch_cases[sw->start+j].block;
        if(t>=f->nb) {free(seen);air_x64_icache_cfg_dispose(g);return 0;}
        if(seen[t]!=k+1){seen[t]=k+1;g->to[g->n++]=t;}
      }
    } else {
      unsigned s[2], n=air_x64_icache_succs(f,k,s);
      for(unsigned j=0;j<n;j++)g->to[g->n++]=s[j];
    }
  }
  g->off[f->nb]=g->n;
  free(seen);return 1;
}
static inline const unsigned *air_x64_icache_succ_view(const AirFunction *f,
    const AirX64IcacheCFG *g,unsigned k,unsigned tmp[2],unsigned *n) {
  if(g){*n=g->off[k+1]-g->off[k];return g->to+g->off[k];}
  *n=air_x64_icache_succs(f,k,tmp);return tmp;
}
/* Static Ball-Larus coldness classification: follow up to 3 empty forwarders
 * and classify direct exit/trap blocks (2) vs call / call-to-exit
 * slow paths like CPython deopt/error handlers (1) vs normal hot blocks (0).
 * Computed-goto indirect jumps (AIR_JMPI) are hot dispatch transitions, never
 * cold function exits. */
static inline unsigned air_x64_icache_block_coldness(const AirFunction *f, unsigned k) {
  for (unsigned hop = 0; hop < 3 && k < f->nb; hop++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_RET || b->exit == AIR_TRAP) {
      /* Check if block also executes a call before returning, or is pure exit. */
      return 2u;
    }
    int has_call = 0, has_real = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      AirOp op = f->v[i].op;
      if (op == AIR_NOP || op == AIR_IMM) continue;
      has_real = 1;
      if (op == AIR_CALL) { has_call = 1; break; }
    }
    if (has_call) return 1u;
    if (!has_real && (b->exit == AIR_JMP || b->exit == AIR_NEXT)) {
      unsigned nxt = b->exit == AIR_JMP ? b->target : k + 1u;
      if (nxt == k || nxt >= f->nb) break;
      k = nxt;
      continue;
    }
    /* One-hop error stub: e.g. `err = N; goto error;` where `error` calls/exits. */
    if (b->exit == AIR_JMP && b->target < f->nb && b->target != k &&
        b->end - b->start <= 6u) {
      const AirBlock *t = &f->block[b->target];
      if (t->exit == AIR_RET || t->exit == AIR_TRAP) return 1u;
      for (unsigned i = t->start; i < t->end; i++)
        if (f->v[i].op == AIR_CALL) return 1u;
    }
    break;
  }
  return 0u;
}

/* Taken-branch probability for JNZ k. Uses attached Q16 probabilities when
 * present, otherwise a conservative static guess. */
static inline double air_x64_icache_jnz_prob(const AirFunction *f, unsigned k,
                                             int target_is_backedge) {
  if (f->branch_prob) return (double)f->branch_prob[k] / 65536.0;
  unsigned source=air_source_taken_hint_threaded(f,k);
  if(!f->block_counts&&source)return (double)(source-1)/1000.0;
  const AirBlock *b = &f->block[k];
  if (target_is_backedge) return 0.9;
  const AirBlock *t = &f->block[b->target];
  /* A branch into a block that only leaves the function is usually an
   * unlikely error path; the fallthrough continues the hot code. */
  if (t->exit == AIR_RET || t->exit == AIR_TRAP)
    return 0.2;
  unsigned ft_idx = air_jnz_false(b, k);
  if (ft_idx < f->nb) {
    const AirBlock *ft = &f->block[ft_idx];
    if (ft->exit == AIR_RET || ft->exit == AIR_TRAP) return 0.8;
    unsigned tc = air_x64_icache_block_coldness(f, b->target);
    unsigned fc = air_x64_icache_block_coldness(f, ft_idx);
    if (tc && !fc) return 0.15;
    if (fc && !tc) return 0.85;
  }
  return 0.5;
}

/* True when edge from src_rpo to dst is a backedge directly or through a
 * single unconditional latch/edge-copy block (e.g., an SSA critical-edge split
 * on a loop backedge). */
static inline int air_x64_icache_is_backedge(const AirFunction *f,
                                             const unsigned *rpo_index,
                                             unsigned src_rpo, unsigned dst) {
  if (dst >= f->nb || src_rpo == UINT32_MAX) return 0;
  unsigned vi = rpo_index[dst];
  if (vi != UINT32_MAX && vi <= src_rpo) return 1;
  const AirBlock *d = &f->block[dst];
  if (d->exit == AIR_JMP && d->target < f->nb) {
    unsigned ti = rpo_index[d->target];
    if (ti != UINT32_MAX && ti <= src_rpo) return 1;
  } else if (d->exit == AIR_NEXT && dst + 1 < f->nb) {
    unsigned ti = rpo_index[dst + 1];
    if (ti != UINT32_MAX && ti <= src_rpo) return 1;
  }
  return 0;
}

static inline double air_x64_icache_jnz_prob_cfg(const AirFunction *f,
                                                 const unsigned *rpo_index,
                                                 unsigned src_rpo, unsigned k) {
  const AirBlock *b = &f->block[k];
  int taken_back = air_x64_icache_is_backedge(f, rpo_index, src_rpo, b->target);
  if (taken_back || f->branch_prob || (!f->block_counts && air_source_taken_hint_threaded(f, k)))
    return air_x64_icache_jnz_prob(f, k, taken_back);
  unsigned ft = air_jnz_false(b, k);
  if (ft < f->nb && air_x64_icache_is_backedge(f, rpo_index, src_rpo, ft))
    return 0.1;
  return air_x64_icache_jnz_prob(f, k, 0);
}

/* Estimated encoded bytes of one AIR value on x86-64. This is the explicit
 * cost model's size input: AIR keeps most values in registers, so each value is
 * one x86 instruction whose length is dominated by REX/ModRM/disp/imm. The
 * numbers are the common encodings of the emitter (4-7 bytes for ALU and
 * memory forms, 5 for a rel32 call, 10 for a full movabs immediate); exact
 * instruction selection is not repeated here. Agner's instruction tables give
 * latencies and uops, not x86 encoding lengths, so they do not change these
 * numbers; they only confirm that the estimated instruction mix is the usual
 * one-uop ALU/load/store population. */
static inline unsigned air_x64_icache_value_bytes(const AirFunction *f,
                                                  const AirValue *v) {
  switch (v->op) {
  case AIR_NOP: return 0;
  case AIR_IMM: return (v->imm > UINT32_MAX) ? 10 : 5;
  case AIR_ARG: return 0; /* homed by the prologue, not this block */
  case AIR_VGET: case AIR_VSET: case AIR_COPY: return 3;
  case AIR_CALL: {
    const AirCall *c = &f->calls[v->aux];
    return 5 + 3 * c->nargs;
  }
  case AIR_RAW_ASM: return (unsigned)f->asms[v->aux].len;
  case AIR_LOAD: case AIR_STORE: case AIR_SEG_LOAD: return 7;
  case AIR_ATOMIC_RMW: case AIR_ATOMIC_CAS: return 8;
  case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_MEMCMP_SMALL:
    return 6 + (v->imm > 16 ? 4 : 0);
  case AIR_MEMCHR: case AIR_STRLEN: case AIR_BYTE_XLAT: case AIR_BYTE_SCAN_LUT:
  case AIR_CUSE: case AIR_STRCPY: case AIR_BLIT_KEY8: return 6;
  case AIR_POPCNT: return 4;
  case AIR_GF2P8AFFINE: case AIR_CLMUL: return 16;
  case AIR_BOUNDS_CHECK: return 4;
  case AIR_FRAME_ADDR: case AIR_PIN_ADDR: return 7;
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR: return 5;
  case AIR_LADDR: return 5;
  case AIR_PIN_GET: case AIR_PIN_SET: return 3;
  case AIR_STACK_SAVE: case AIR_STACK_RESTORE: case AIR_STACK_ALLOC: return 4;
  case AIR_MUL: case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
    return 5;
  case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U: case AIR_FSQRT:
    return 6;
  case AIR_X64_ROR_IMM: case AIR_X64_CTZ: case AIR_X64_TZCNT: case AIR_X64_BSR32:
  case AIR_X64_BSR64: case AIR_X64_BMI:
    return 5;
  default: return 4;
  }
}

/* Estimated block size: values plus the terminator. A JNZ carries a TEST and
 * a Jcc; a JMP is one rel32; RET includes its epilogue share. */
static inline unsigned air_x64_icache_block_bytes(const AirFunction *f,
                                                   unsigned k) {
  const AirBlock *b = &f->block[k];
  unsigned bytes = 0;
  for (unsigned i = b->start; i < b->end; i++)
    bytes += air_x64_icache_value_bytes(f, &f->v[i]);
  switch (b->exit) {
  case AIR_RET: bytes += 10; break;
  case AIR_JMP: bytes += 5; break;
  case AIR_JNZ: bytes += 8; break;
  case AIR_JMPI: bytes += 3; break;
  case AIR_TRAP: bytes += 2; break;
  case AIR_SWITCH: bytes += 8; break;
  default: break; /* NEXT falls through */
  }
  return bytes ? bytes : 1;
}

/* Reverse post-order over the reachable blocks. rpo[] receives the order,
 * rpo_index[] the position of each block (UINT32_MAX when unreachable).
 * Returns the number of reachable blocks, or 0 on allocation failure. */
static inline unsigned air_x64_icache_rpo(const AirFunction *f, unsigned *rpo,
                                          unsigned *rpo_index,const AirX64IcacheCFG *cfg) {
  unsigned nb = f->nb;
  uint8_t *state = (uint8_t *)calloc(nb, 1);
  unsigned *pending = (unsigned *)calloc(nb, sizeof *pending);
  unsigned *stack = (unsigned *)malloc(nb * sizeof *stack);
  if (!state || !pending || !stack) {
    free(state);
    free(pending);
    free(stack);
    return 0;
  }
  for (unsigned k = 0; k < nb; k++) rpo_index[k] = UINT32_MAX;
  unsigned sp = 0, n = 0;
  state[0] = 1;
  stack[sp++] = 0;
  while (sp) {
    unsigned k = stack[sp - 1];
    unsigned tmp[2],ns;
    const unsigned *succ=air_x64_icache_succ_view(f,cfg,k,tmp,&ns);
    int pushed = 0;
    while (pending[k] < ns) {
      unsigned t = succ[pending[k]++];
      if (state[t]) continue;
      state[t] = 1;
      stack[sp++] = t;
      pushed = 1;
      break;
    }
    if (pushed) continue;
    state[k] = 2;
    sp--;
    rpo[n++] = k;
  }
  for (unsigned i = 0; i < n / 2; i++) {
    unsigned t = rpo[i];
    rpo[i] = rpo[n - 1 - i];
    rpo[n - 1 - i] = t;
  }
  for (unsigned i = 0; i < n; i++) rpo_index[rpo[i]] = i;
  free(state);
  free(pending);
  free(stack);
  return n;
}

/* Bit set helpers over uint64_t words. */
static inline void air_x64_icache_bset(uint64_t *set, unsigned bit) {
  set[bit >> 6] |= UINT64_C(1) << (bit & 63);
}
static inline int air_x64_icache_btest(const uint64_t *set, unsigned bit) {
  return (set[bit >> 6] >> (bit & 63)) & 1;
}

/* Cooper-Harvey-Kennedy immediate-dominator helpers (O(nb) space). */
static inline unsigned air_x64_icache_idom_intersect(const unsigned *idom,
                                                     const unsigned *rpo_index,
                                                     unsigned a, unsigned b) {
  while (a != b) {
    while (rpo_index[a] > rpo_index[b]) a = idom[a];
    while (rpo_index[b] > rpo_index[a]) b = idom[b];
  }
  return a;
}
static inline int air_x64_icache_doms(const unsigned *idom,
                                      const unsigned *rpo_index,
                                      unsigned u, unsigned v) {
  unsigned vi = rpo_index[v];
  if (vi == UINT32_MAX || rpo_index[u] == UINT32_MAX) return 0;
  while (rpo_index[u] > vi) {
    unsigned p = idom[u];
    if (p == UINT32_MAX || p == u) return 0;
    u = p;
  }
  return u == v;
}

/* Natural-loop headers and per-block loop depth from exact dominators.
 * Returns 1 on success. Memory is caller-owned; arrays have nb entries. */
static inline int air_x64_icache_loops(const AirFunction *f, const unsigned *rpo,
                                       unsigned nrpo, const unsigned *rpo_index,
                                       uint64_t *headers, unsigned *depth,
                                       const double *weight, double *header_weight,
                                       const uint32_t *block_bytes,
                                       uint32_t *loop_bytes, unsigned *entry_pred,const AirX64IcacheCFG *cfg) {
  unsigned nb = f->nb, words = (nb + 63) / 64;
  if (nb > 65536) return 0;
  unsigned *idom = (unsigned *)malloc((size_t)nb * sizeof *idom);
  unsigned *pred_off = (unsigned *)calloc(nb + 1, sizeof *pred_off);
  unsigned *pred = (unsigned *)malloc((cfg?(size_t)cfg->n:(size_t)nb*2) * sizeof *pred);
  unsigned *work = (unsigned *)malloc((size_t)nb * sizeof *work);
  uint8_t *queued = (uint8_t *)calloc(nb, 1);
  if (!idom || !pred_off || !pred || !work || !queued) {
    free(idom); free(pred_off); free(pred); free(work); free(queued);
    return 0;
  }
  /* Predecessor lists. */
  for (unsigned i = 0; i < nrpo; i++) {
    unsigned k = rpo[i],tmp[2],ns;
    const unsigned *succ=air_x64_icache_succ_view(f,cfg,k,tmp,&ns);
    for (unsigned j = 0; j < ns; j++) {
      if (rpo_index[succ[j]] == UINT32_MAX) continue;
      pred_off[succ[j] + 1]++;
    }
  }
  for (unsigned k = 0; k < nb; k++) pred_off[k + 1] += pred_off[k];
  unsigned *fill = (unsigned *)calloc(nb, sizeof *fill);
  if (!fill) {
    free(idom); free(pred_off); free(pred); free(work); free(queued);
    return 0;
  }
  for (unsigned i = 0; i < nrpo; i++) {
    unsigned k = rpo[i],tmp[2],ns;
    const unsigned *succ=air_x64_icache_succ_view(f,cfg,k,tmp,&ns);
    for (unsigned j = 0; j < ns; j++) {
      if (rpo_index[succ[j]] == UINT32_MAX) continue;
      pred[pred_off[succ[j]] + fill[succ[j]]++] = k;
    }
  }
  free(fill);

  for (unsigned k = 0; k < nb; k++) idom[k] = UINT32_MAX;
  idom[rpo[0]] = rpo[0];
  int changed = 1;
  for (unsigned iter = 0; changed && iter < 200; iter++) {
    changed = 0;
    for (unsigned i = 1; i < nrpo; i++) {
      unsigned k = rpo[i];
      unsigned new_idom = UINT32_MAX;
      for (unsigned p = pred_off[k]; p < pred_off[k + 1]; p++) {
        unsigned u = pred[p];
        if (idom[u] == UINT32_MAX) continue;
        new_idom = new_idom == UINT32_MAX
            ? u
            : air_x64_icache_idom_intersect(idom, rpo_index, new_idom, u);
      }
      if (new_idom != UINT32_MAX && idom[k] != new_idom) {
        idom[k] = new_idom;
        changed = 1;
      }
    }
  }

  if (cfg && changed) {free(idom);free(pred_off);free(pred);free(work);free(queued);return 0;}
  memset(headers, 0, (size_t)words * sizeof *headers);
  memset(depth, 0, (size_t)nb * sizeof *depth);
  memset(header_weight, 0, (size_t)nb * sizeof *header_weight);
  if (loop_bytes) memset(loop_bytes, 0, (size_t)nb * sizeof *loop_bytes);
  /* A back edge u->v has v dominating u. Collect the natural loop of each
   * header by walking predecessors from the latch back to the header. */
  for (unsigned i = 0; i < nrpo; i++) {
    unsigned u = rpo[i],tmp[2],ns;
    const unsigned *succ=air_x64_icache_succ_view(f,cfg,u,tmp,&ns);
    for (unsigned j = 0; j < ns; j++) {
      unsigned v = succ[j];
      unsigned vi = rpo_index[v];
      if (vi == UINT32_MAX) continue;
      if (!air_x64_icache_doms(idom, rpo_index, u, v)) continue;
      air_x64_icache_bset(headers, v);
      if (weight && weight[u] > header_weight[v]) header_weight[v] = weight[u];
      unsigned nq = 0;
      work[nq++] = u;
      queued[u] = 1;
      if (!queued[v]) { work[nq++] = v; queued[v] = 1; }
      for (unsigned q = 0; q < nq; q++) {
        unsigned x = work[q];
        depth[x]++;
        /* Never walk past the header: outside predecessors are not members. */
        if (x == v) continue;
        for (unsigned p = pred_off[x]; p < pred_off[x + 1]; p++) {
          unsigned y = pred[p];
          if (!queued[y]) { queued[y] = 1; work[nq++] = y; }
        }
      }
      if (block_bytes && loop_bytes) {
        uint32_t bytes = 0;
        for (unsigned q = 0; q < nq; q++) bytes += block_bytes[work[q]];
        if (bytes > loop_bytes[v]) loop_bytes[v] = bytes;
      }
      for (unsigned q = 0; q < nq; q++) queued[work[q]] = 0;
    }
  }
  /* A natural-loop member is dominated by its header. A reachable incoming
   * predecessor not dominated by the header is outside every natural loop
   * headed here. Only a unique unconditional such entry edge is admitted.
   * If dominance did not converge, do not claim this proof. */
  if (entry_pred && !changed) for (unsigned h=1; h<nb; h++) {
    if (!air_x64_icache_btest(headers,h)) continue;
    unsigned entry=UINT32_MAX, unique=1;
    for (unsigned p=pred_off[h];p<pred_off[h+1];p++) {
      unsigned u=pred[p],ui=rpo_index[u];
      if (ui==UINT32_MAX) {unique=0;break;}
      if (air_x64_icache_doms(idom, rpo_index, u, h)) continue;
      if (entry!=UINT32_MAX && entry!=u) {unique=0;break;}
      entry=u;
    }
    if (!unique || entry==UINT32_MAX) continue;
    const AirBlock *b=&f->block[entry];
    if ((b->exit==AIR_JMP && b->target==h) ||
        (b->exit==AIR_NEXT && entry+1==h)) entry_pred[h]=entry;
  }
  free(idom); free(pred_off); free(pred); free(work); free(queued);
  return 1;
}

typedef struct {
  unsigned from, to;
  double weight;
} AirX64IcacheEdge;

static inline int air_x64_icache_edge_cmp(const void *pa, const void *pb) {
  const AirX64IcacheEdge *a = (const AirX64IcacheEdge *)pa;
  const AirX64IcacheEdge *b = (const AirX64IcacheEdge *)pb;
  if (a->weight < b->weight) return 1;
  if (a->weight > b->weight) return -1;
  if (a->from != b->from) return a->from < b->from ? -1 : 1;
  if (a->to != b->to) return a->to < b->to ? -1 : 1;
  return 0;
}
/* Hot sort, instantiated once in src/x64_sysv.c. Same order as
 * air_x64_icache_edge_cmp; elements it calls equal are identical in every
 * field, so stability cannot change the result. */
#ifdef AIR_X64_SORT_IMPLEMENT
static inline int x64i_edge_less(AirX64IcacheEdge a, AirX64IcacheEdge b) {
  return air_x64_icache_edge_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(x64i_edge_sort_impl, AirX64IcacheEdge, x64i_edge_less)
void x64i_edge_sort(AirX64IcacheEdge *arr, size_t n) { x64i_edge_sort_impl(arr, n); }
#else
void x64i_edge_sort(AirX64IcacheEdge *arr, size_t n);
#endif

typedef struct {
  unsigned head;
  double weight;
} AirX64IcacheChain;

static inline int air_x64_icache_chain_cmp(const void *pa, const void *pb) {
  const AirX64IcacheChain *a = (const AirX64IcacheChain *)pa;
  const AirX64IcacheChain *b = (const AirX64IcacheChain *)pb;
  if (a->weight < b->weight) return 1;
  if (a->weight > b->weight) return -1;
  return a->head < b->head ? -1 : (a->head > b->head);
}
/* Hot sort, instantiated once in src/x64_sysv.c. Head is unique per chain,
 * so this is a total order. */
#ifdef AIR_X64_SORT_IMPLEMENT
static inline int x64i_chain_less(AirX64IcacheChain a, AirX64IcacheChain b) {
  return air_x64_icache_chain_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(x64i_chain_sort_impl, AirX64IcacheChain, x64i_chain_less)
void x64i_chain_sort(AirX64IcacheChain *arr, size_t n) { x64i_chain_sort_impl(arr, n); }
#else
void x64i_chain_sort(AirX64IcacheChain *arr, size_t n);
#endif

/* Would u and v be physically adjacent without an inserted jump? A JNZ can
 * reach either of its successors as the fallthrough (the condition is
 * inverted when the taken target is placed next). */
static inline int air_x64_icache_falls(const AirFunction *f, unsigned u,
                                       unsigned v) {
  if (u >= f->nb || v >= f->nb) return 0;
  const AirBlock *b = &f->block[u];
  if (b->exit == AIR_JMP) return b->target == v;
  if (b->exit == AIR_NEXT) return u + 1 == v;
  if (b->exit == AIR_JNZ) return air_jnz_false(b, u) == v || b->target == v;
  return 0;
}

static inline unsigned air_x64_icache_fallthroughs(const AirFunction *f,
                                                    const unsigned *order) {
  unsigned n = 0;
  for (unsigned i = 0; i + 1 < f->nb; i++)
    n += air_x64_icache_falls(f, order ? order[i] : i, order ? order[i + 1] : i + 1);
  return n;
}

/* Taken-branch destinations reached from blocks at least `threshold` hot. */
static inline void air_x64_icache_hot_targets(const AirFunction *f,
                                              const double *weight,
                                              double threshold, uint8_t *hot,const AirX64IcacheCFG *cfg) {
  memset(hot, 0, f->nb);
  for (unsigned k = 0; k < f->nb; k++) {
    if (weight[k] < threshold) continue;
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target < f->nb)
      hot[b->target] = 1;
    if (b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft < f->nb && ft != k + 1) hot[ft] = 1;
    }
    if(cfg && b->exit==AIR_SWITCH) {
      unsigned ns=cfg->off[k+1]-cfg->off[k];
      if(ns && weight[k]/(double)ns>=threshold)
        for(unsigned j=cfg->off[k];j<cfg->off[k+1];j++)hot[cfg->to[j]]=1;
    }
  }
}

/* Decide whether padding a loop buys a line without assuming that offset
 * zero is itself a cache-line boundary. A C entry with 16-byte alignment can
 * have phase 0,16,32,48; permit only a Pareto improvement over those phases.
 * For an attested entry there are at most four trials because requests below
 * 16 bytes are not useful here. Do not add NOPs to a potentially executed
 * fallthrough without a positive-entry profile proving its predecessor cold.
 * An absent producer bit deliberately preserves the older direct-AIR/JIT behavior. */
static inline unsigned air_x64_icache_header_pad_policy(const AirFunction *f,
    unsigned prev, unsigned k, unsigned off, unsigned log2, unsigned size,
    unsigned spent, int cold_entry) {
  unsigned select16 = log2 & AIR_X64_ICACHE_SELECTIVE16_REQUEST;
  log2 &= ~AIR_X64_ICACHE_SELECTIVE16_REQUEST;
  if (!size || !log2 || log2 >= 32) return 0;
  unsigned a = 1u << log2;
  unsigned step = 64;
  int falls = air_x64_icache_falls(f,prev,k);
  int proved_cold = cold_entry && select16 && falls &&
    (f->x64_opt_flags & AIR_X64_OPT_ICACHE_COLD16) &&
    (f->x64_opt_flags & AIR_X64_OPT_ICACHE_SELECTIVE16) &&
    (f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) &&
    f->x64_icache_entry_align==16 && size<=128;
  if (f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) {
    step = f->x64_icache_entry_align;
    if (step < 16 || step > 64 || (step & (step - 1))) return 0;
    if (a > step) a = step;
    if (falls && !proved_cold &&
        !(f->block_counts && f->block_counts[0] && !f->block_counts[prev]))
      return 0;
  }
  unsigned pad = (a - (off & (a - 1))) & (a - 1);
  int span16 = step==16 && a==16 && ((off&15u)+size+15u)/16u>(size+15u)/16u;
  if (proved_cold && !span16 &&
      !(f->block_counts && f->block_counts[0] && !f->block_counts[prev])) return 0;
  /* A proven hot natural-loop target at a 16B-aligned ELF entry may buy
   * one fewer 16B fetch quantum, even when it needs 9..15 bytes. These
   * NOPs must not execute on fallthrough; stronger entry alignments and
   * nonselected headers keep the old half-alignment limit. Every permitted
   * 64B phase still must not grow the estimated span below. */
  int widened = select16 && (f->x64_opt_flags & AIR_X64_OPT_ICACHE_SELECTIVE16) &&
      (f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) &&
      step == 16 && a == 16 && size <= 128 && pad > 8 && pad <= 15 &&
      (!falls || proved_cold) && span16;
  if (!pad || (pad > a / 2 && !widened)) return 0;
  /* Bound normal padding over the whole function to half a cache line. */
  if ((f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) &&
      (spent >= 32 || pad > 32 - spent)) return 0;
  unsigned improves = 0;
  for (unsigned phase = 0; phase < 64; phase += step) {
    uint64_t before = (((off + phase) & 63) + (uint64_t)size + 63) / 64;
    uint64_t after = (((off + phase + pad) & 63) + (uint64_t)size + 63) / 64;
    if (after > before) return 0;
    improves |= after < before;
  }
  return improves ? pad : 0;
}
static inline unsigned air_x64_icache_header_pad(const AirFunction *f,
    unsigned prev,unsigned k,unsigned off,unsigned log2,unsigned size,unsigned spent) {
  return air_x64_icache_header_pad_policy(f,prev,k,off,log2,size,spent,0);
}

/* Cost of one physical order under the model: weighted 64B line touches for
 * every block, plus a count of hot taken targets sharing a 256B window.
 * Alignment follows the emitter's rule (see x64_layout.h): pad only when it
 * reduces the estimated lines the loop touches. */
static inline double air_x64_icache_mul_nofma(double a, double b) {
  volatile double p = a * b;
  return p;
}

static inline double air_x64_icache_line_cost_policy(const AirFunction *f,
                                              const unsigned *order,
                                              const double *weight,
                                              const uint32_t *block_bytes,
                                              const uint8_t *align_log2,
                                              const uint32_t *loop_bytes,
                                              const uint8_t *hot_target,
                                              const unsigned *entry_pred,
                                              unsigned *lines_out,
                                              unsigned *conflicts_out) {
  double cost = 0;
  unsigned off = 0, lines = 0, conflicts = 0, spent = 0;
  uint8_t bucket[256] = {0};
  for (unsigned pos = 0; pos < f->nb; pos++) {
    unsigned k = order ? order[pos] : pos;
    if (align_log2 && align_log2[k] && loop_bytes && loop_bytes[k]) {
      unsigned prev=pos ? (order ? order[pos-1] : pos-1) : UINT32_MAX;
      int cold=entry_pred && pos && entry_pred[k]==prev;
      unsigned pad = air_x64_icache_header_pad_policy(f,prev,
                                                k,off,align_log2[k],loop_bytes[k],spent,cold);
      /* Charge executed rare preheader padding in addition to block span.
       * The frequency gate budgets up to two multi-byte NOPs per entry. */
      if (cold && pad) cost += air_x64_icache_mul_nofma(weight[prev], (double)(1u+(pad+7u)/8u));
      off += pad;
      if (f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) spent += pad;
    }
    unsigned span = ((off & 63) + block_bytes[k] + 63) / 64;
    cost += air_x64_icache_mul_nofma(weight[k], (double)span);
    lines += span;
    if (hot_target && hot_target[k]) {
      /* BTB set of this target: the 256B window (modulo the 256-entry
       * table). Targets in one window share a predictor index. */
      unsigned key = (off >> 8) & 255u;
      if (bucket[key]) conflicts++;
      bucket[key] = 1;
    }
    off += block_bytes[k];
  }
  if (lines_out) *lines_out = lines;
  if (conflicts_out) *conflicts_out = conflicts;
  return cost;
}
static inline double air_x64_icache_line_cost(const AirFunction *f,
    const unsigned *order,const double *weight,const uint32_t *block_bytes,
    const uint8_t *align_log2,const uint32_t *loop_bytes,const uint8_t *hot_target,
    unsigned *lines_out,unsigned *conflicts_out) {
  return air_x64_icache_line_cost_policy(f,order,weight,block_bytes,align_log2,
                                      loop_bytes,hot_target,NULL,lines_out,conflicts_out);
}

#include "x64_icache_btb.h"
#include "x64_phase.h"

/* Build the layout plan. max_align_log2 caps loop-header alignment
 * (4 = 16B, 5 = 32B, 6 = 64B; below 4 disables alignment). Returns 1 when a
 * plan was produced, 0 when the function should keep its index order. */
static inline int air_x64_icache_plan_build_impl(const AirFunction *f,
                                            unsigned max_align_log2,
                                            AirX64IcachePlan *out,const AirX64IcacheCFG *cfg, int report_model) {
  memset(out, 0, sizeof *out);
  if (!f || f->nb < 2 || (f->nswitches&&!cfg) || f->nasms) return 0;
  unsigned nb = f->nb;
  unsigned *rpo = (unsigned *)malloc(nb * sizeof *rpo);
  unsigned *rpo_index = (unsigned *)malloc(nb * sizeof *rpo_index);
  double *weight = (double *)calloc(nb, sizeof *weight);
  unsigned *succ = (unsigned *)malloc(nb * sizeof *succ);
  unsigned *pred = (unsigned *)malloc(nb * sizeof *pred);
  size_t edge_cap = cfg ? (size_t)cfg->n : (size_t)nb * 2u;
  if (edge_cap < nb) edge_cap = nb; /* Also holds per-block probabilities. */
  AirX64IcacheEdge *edges = (AirX64IcacheEdge *)malloc(edge_cap * sizeof *edges);
  uint8_t *align = (uint8_t *)calloc(nb, 1);
  if (!rpo || !rpo_index || !weight || !succ || !pred || !edges || !align) {
    free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
    free(edges); free(align);
    return 0;
  }
  unsigned nrpo = air_x64_icache_rpo(f, rpo, rpo_index,cfg);
  if (!nrpo) {
    free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
    free(edges); free(align);
    return 0;
  }

  /* ---- Estimated block sizes: the explicit cost model's size input ---- */
  uint32_t *block_bytes = (uint32_t *)malloc(nb * sizeof *block_bytes);
  if (!block_bytes) {
    free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
    free(edges); free(align);
    return 0;
  }
  int can_loop = 0;
  for (unsigned k = 0; k < nb; k++) {
    block_bytes[k] = air_x64_icache_block_bytes(f, k);
    if (!can_loop && rpo_index[k] != UINT32_MAX) {
      unsigned tmp[2], ns;
      const unsigned *sv = air_x64_icache_succ_view(f, cfg, k, tmp, &ns);
      for (unsigned j = 0; j < ns; j++) can_loop |= rpo_index[sv[j]] <= rpo_index[k];
    }
    /* Switch size estimate includes a conservative per-case dispatch
     * allowance (not an exact encoding or case-frequency model). */
    if(cfg && f->block[k].exit==AIR_SWITCH)
      block_bytes[k]+=16u+12u*f->switches[f->block[k].target].count;
  }

  /* ---- Block weights ---- */
  int have_counts = f->block_counts != NULL;
  if (have_counts) {
    double total = 0;
    for (unsigned k = 0; k < nb; k++) {
      weight[k] = (double)f->block_counts[k];
      total += weight[k];
    }
    if (total <= 0) have_counts = 0; /* empty profile: use static estimate */
    if (have_counts) weight[0] = weight[0] > 0 ? weight[0] : 1.0;
  }
  if (!have_counts) {
    double *next = (double *)calloc(nb, sizeof *next);
    if (!next) {
      free(block_bytes); free(rpo); free(rpo_index); free(weight);
      free(succ); free(pred); free(edges); free(align);
      return 0;
    }
    /* The branch probabilities are a property of the fixed CFG. Reuse
     * scratch from the edge array, before it contains weighted edges. */
    for (unsigned i = 0; i < nrpo; i++) {
      unsigned k = rpo[i];
      const AirBlock *b = &f->block[k];
      if (b->exit == AIR_JNZ && air_jnz_false(b, k) < nb && b->target < nb) {
        double p = air_x64_icache_jnz_prob_cfg(f, rpo_index, i, k);
        edges[k].weight = p < 0 ? 0 : p > 1 ? 1 : p;
      }
    }
    weight[0] = 1.0;
    for (unsigned iter = 0; iter < 64; iter++) {
      memset(next, 0, nb * sizeof *next);
      next[0] = 1.0;
      for (unsigned i = 0; i < nrpo; i++) {
        unsigned k = rpo[i];
        double wk = weight[k];
        if (wk <= 0) continue;
        const AirBlock *b = &f->block[k];
        if (b->exit == AIR_JNZ && air_jnz_false(b, k) < nb && b->target < nb) {
          unsigned ft = air_jnz_false(b, k);
          double p = edges[k].weight;
          next[ft] += air_x64_icache_mul_nofma(wk, 1.0 - p);
          next[b->target] += air_x64_icache_mul_nofma(wk, p);
        } else {
          unsigned tmp[2],ns;
          const unsigned *s=air_x64_icache_succ_view(f,cfg,k,tmp,&ns);
          /* No measured switch-edge counts exist. Split evenly by distinct
           * destination, not by duplicate labels or interval width. */
          double edge=(cfg&&b->exit==AIR_SWITCH&&ns)?wk/(double)ns:wk;
          for (unsigned j = 0; j < ns; j++) next[s[j]] += edge;
        }
      }
      for (unsigned k = 0; k < nb; k++)
        if (next[k] > 1e15) next[k] = 1e15;
      double delta = 0;
      for (unsigned k = 0; k < nb; k++) {
        double d = next[k] - weight[k];
        delta += d < 0 ? -d : d;
      }
      double *swap = weight;
      weight = next;
      next = swap;
      if (delta < 1e-9) break;
    }
    free(next);
  }

  double max_weight = 0;
  unsigned hot_blocks = 0, cold_blocks = 0;
  for (unsigned k = 0; k < nb; k++) {
    if (weight[k] > 0) hot_blocks++; else cold_blocks++;
    if (weight[k] > max_weight) max_weight = weight[k];
  }

  /* ---- Natural loops: depth, header weight and estimated loop size ---- */
  unsigned loop_headers = 0, aligned = 0;
  uint8_t *loop_depth = NULL;
  uint32_t *loop_bytes = NULL;
  uint64_t *headers = NULL;
  unsigned *entry_pred = NULL;
  if (f->x64_opt_flags & AIR_X64_OPT_ICACHE_COLD16) {
    int explicit_cfg=1;
    for (unsigned k=0;k<nb;k++)
      if (f->block[k].exit==AIR_JMPI) {explicit_cfg=0;break;}
    if (explicit_cfg) {
      entry_pred=(unsigned*)malloc(nb*sizeof *entry_pred);
      if (entry_pred) for(unsigned k=0;k<nb;k++)entry_pred[k]=UINT32_MAX;
    }
  }
  if (!can_loop) {
    /* A dominance backedge cannot point farther down reverse postorder.
     * Preserve the public zero loop rows without solving dominance on a DAG. */
    loop_depth = (uint8_t *)calloc(nb, 1);
    if (loop_depth) loop_bytes = (uint32_t *)calloc(nb, sizeof *loop_bytes);
  } else {
    unsigned words = (nb + 63) / 64;
    unsigned *depth = (unsigned *)calloc(nb, sizeof *depth);
    double *header_weight = (double *)calloc(nb, sizeof *header_weight);
    headers = (uint64_t *)calloc(words, sizeof *headers);
    loop_bytes = (uint32_t *)calloc(nb, sizeof *loop_bytes);
    if (depth && header_weight && headers && loop_bytes &&
        air_x64_icache_loops(f, rpo, nrpo, rpo_index, headers, depth,
                            weight, header_weight, block_bytes, loop_bytes,entry_pred,cfg)) {
      loop_depth = (uint8_t *)calloc(nb, 1);
      if (loop_depth)
        for (unsigned k = 0; k < nb; k++)
          loop_depth[k] = depth[k] > UINT8_MAX ? UINT8_MAX : (uint8_t)depth[k];
      /* One extra bounded hot-taken-target pass only in the pilot. Use
       * actual PGO block counts when nonempty, otherwise the existing static
       * natural-loop/backedge weights. No profile with entry count zero is
       * assumed to prove repetition. */
      uint8_t *select16 = NULL;
      if ((f->x64_opt_flags & AIR_X64_OPT_ICACHE_SELECTIVE16) &&
          (f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) &&
          f->x64_icache_entry_align == 16 && max_align_log2 >= 4 &&
          (!have_counts || f->block_counts[0])) {
        select16 = (uint8_t *)calloc(nb, 1);
        if (select16)
          air_x64_icache_hot_targets(f,weight,max_weight*0.10,select16,cfg);
      }
      for (unsigned h = 0; h < nb; h++) {
        if (!air_x64_icache_btest(headers, h)) continue;
        loop_headers++;
        /* Only hot, small loops get an alignment request; the emitter then
         * decides with the exact offset whether padding buys a line. Large
         * loops pay for padding on every entry without fitting anywhere. */
        if (header_weight[h] < max_weight * 0.01 || !loop_bytes[h] ||
            loop_bytes[h] > 256)
          continue;
        align[h] = (uint8_t)max_align_log2;
        if (select16 && h && select16[h] && loop_bytes[h] <= 128 &&
            header_weight[h] >= max_weight * 0.10 &&
            header_weight[h] >= weight[0] * 4.0 &&
            weight[h] >= weight[0] * 4.0)
          align[h] |= AIR_X64_ICACHE_SELECTIVE16_REQUEST;
        aligned++;
      }
      if (entry_pred) for(unsigned h=0;h<nb;h++) {
        unsigned u=entry_pred[h];
        if (u==UINT32_MAX) continue;
        /* Charge <=2 NOPs + one extra line per cold entry; require at
         * least 6× estimated latch frequency (10× for measured profile). */
        if (!(align[h]&AIR_X64_ICACHE_SELECTIVE16_REQUEST) ||
            !weight[u] || header_weight[h] < weight[u]*(have_counts?10.0:6.0) ||
            weight[h] < weight[u]*4.0)
          entry_pred[h]=UINT32_MAX;
      }
      free(select16);
    }
    free(depth);
    free(header_weight);
    if (!loop_depth && loop_bytes) {
      free(loop_bytes);
      loop_bytes = NULL;
    }
  }

  /* ---- Edge weights ---- */
  /* Compute block in-degrees when PGO counts and switches are present so
   * single-predecessor switch targets recover exact edge flow instead of
   * uniform division across all switch cases. */
  uint32_t *sw_indeg = NULL;
  if (have_counts && cfg && f->nswitches) {
    sw_indeg = (uint32_t *)calloc(nb, sizeof *sw_indeg);
    if (sw_indeg) {
      for (unsigned u = 0; u < nb; u++) {
        unsigned tmp[2], ns;
        const unsigned *sv = air_x64_icache_succ_view(f, cfg, u, tmp, &ns);
        for (unsigned j = 0; j < ns; j++)
          if (sv[j] < nb) sw_indeg[sv[j]]++;
      }
    }
  }
  unsigned nedges = 0;
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JNZ && air_jnz_false(b, k) < nb && b->target < nb) {
      unsigned ft = air_jnz_false(b, k);
      double p;
      if (have_counts && f->branch_prob)
        p = (double)f->branch_prob[k] / 65536.0;
      else if (have_counts) {
        double sum = weight[ft] + weight[b->target];
        p = sum > 0 ? weight[b->target] / sum : 0.5;
      } else {
        p = air_x64_icache_jnz_prob_cfg(f, rpo_index, rpo_index[k], k);
      }
      double fall = weight[k] * (1.0 - p), taken = weight[k] * p;
      if (b->target == ft) {
        /* Both JNZ edges reach the same block: one full-weight edge. */
        if (weight[k] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, ft, weight[k]};
      } else {
        if (weight[ft] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, ft, fall};
        if (weight[b->target] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, b->target, taken};
      }
    } else if (have_counts && cfg && b->exit == AIR_SWITCH && sw_indeg) {
      unsigned tmp[2], ns;
      const unsigned *s = air_x64_icache_succ_view(f, cfg, k, tmp, &ns);
      double exact_sum = 0.0, shared_sum = 0.0;
      for (unsigned j = 0; j < ns; j++) {
        unsigned t = s[j];
        if (t >= nb || weight[t] <= 0) continue;
        if (sw_indeg[t] == 1u) exact_sum += weight[t];
        else shared_sum += weight[t];
      }
      double rem_w = weight[k] > exact_sum ? weight[k] - exact_sum : 0.0;
      for (unsigned j = 0; j < ns; j++) {
        unsigned t = s[j];
        if (t >= nb || weight[t] <= 0) continue;
        double ew;
        if (sw_indeg[t] == 1u) {
          ew = weight[t] < weight[k] ? weight[t] : weight[k];
        } else if (shared_sum > 0.0 && rem_w > 0.0) {
          ew = rem_w * (weight[t] / shared_sum);
          if (ew > weight[t]) ew = weight[t];
        } else {
          ew = ns ? weight[k] / (double)ns : 0.0;
        }
        if (ew > 0.0) edges[nedges++] = (AirX64IcacheEdge){k, t, ew};
      }
    } else {
      unsigned tmp[2],ns;
      const unsigned *s=air_x64_icache_succ_view(f,cfg,k,tmp,&ns);
      double w=(cfg&&b->exit==AIR_SWITCH&&ns)?weight[k]/(double)ns:weight[k];
      for (unsigned j = 0; j < ns; j++)
        if (weight[s[j]] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, s[j], w};
    }
  }
  free(sw_indeg);
  x64i_edge_sort(edges, nedges);

  /* ---- Chain build (O(1) endpoint tracking) ---- */
  unsigned *chain_head = rpo, *chain_tail = rpo_index;
  for (unsigned k = 0; k < nb; k++) {
    succ[k] = UINT32_MAX; pred[k] = UINT32_MAX;
    chain_head[k] = k; chain_tail[k] = k;
  }
  for (unsigned e = 0; e < nedges; e++) {
    unsigned u = edges[e].from, v = edges[e].to;
    /* The entry block must stay first: never chain anything in front of it. */
    if (u == v || v == 0 || succ[u] != UINT32_MAX || pred[v] != UINT32_MAX) continue;
    /* Do not glue a cold non-entry unconditional trampoline (such as an SSA
     * critical-edge copy block) onto an alignable hot loop header: leaving the
     * header as a chain head lets the emitter align it without NOP fallthrough. */
    if (u != 0 && f->block[u].exit == AIR_JMP && align[v] && loop_depth &&
        loop_depth[u] < loop_depth[v] && edges[e].weight * 2.0 <= weight[v])
      continue;
    if (chain_head[u] == v) continue;
    succ[u] = v;
    pred[v] = u;
    unsigned h = chain_head[u], t = chain_tail[v];
    chain_tail[h] = t;
    chain_head[t] = h;
  }
  AirX64IcacheChain *chains = (AirX64IcacheChain *)malloc(nb * sizeof *chains);
  if (!chains) {
    free(block_bytes); free(headers); free(loop_bytes); free(loop_depth); free(entry_pred);
    free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
    free(edges); free(align);
    return 0;
  }
  unsigned nchains = 0;
  for (unsigned k = 0; k < nb; k++) {
    if (pred[k] != UINT32_MAX) continue;
    double w = 0;
    for (unsigned x = k; x != UINT32_MAX; x = succ[x]) w += weight[x];
    chains[nchains++] = (AirX64IcacheChain){k, w};
  }
  x64i_chain_sort(chains, nchains);
  /* Entry first even when its chain is not the heaviest. */
  for (unsigned c = 0; c < nchains; c++)
    if (chains[c].head == 0 && c) {
      AirX64IcacheChain t = chains[0];
      chains[0] = chains[c];
      chains[c] = t;
      break;
    }
  unsigned *order = (unsigned *)malloc(nb * sizeof *order);
  if (!order) {
    free(chains); free(block_bytes); free(headers); free(loop_bytes); free(entry_pred);
    free(loop_depth); free(rpo); free(rpo_index); free(weight); free(succ);
    free(pred); free(edges); free(align);
    return 0;
  }
  unsigned n = 0;
  for (unsigned c = 0; c < nchains; c++)
    for (unsigned x = chains[c].head; x != UINT32_MAX; x = succ[x]) order[n++] = x;
  if (n != nb) { /* defensive: malformed chain graph keeps index order */
    free(order); free(chains); free(block_bytes); free(headers);
    free(loop_bytes); free(loop_depth); free(entry_pred); free(rpo); free(rpo_index);
    free(weight); free(succ); free(pred); free(edges); free(align);
    return 0;
  }
  free(chains);

  /* ---- Branch-predictor aliasing ----
   * Two hot taken targets in the same 256-byte window share a predictor
   * index for the whole window, so try adjacent swaps that reduce such
   * pairs without losing a fallthrough edge. Best effort and bounded. */
  uint8_t *hot_target = (uint8_t *)calloc(nb, 1);
  unsigned btb_conflicts = 0, btb_conflicts_before = 0, btb_moves = 0;
  if (hot_target) {
    air_x64_icache_hot_targets(f, weight, max_weight * 0.05, hot_target,cfg);
    clock_t btb_start = air_x64_phase_begin();
    air_x64_icache_btb_swaps(f, order, weight, block_bytes, align, loop_bytes,
                            hot_target, entry_pred, &btb_conflicts, &btb_moves);
    air_x64_phase_end(btb_start, "icache-btb", NULL, nb, f->nv, aligned, btb_moves);
  }
  unsigned ft = 0, ft_before = 0;
  double line_cost = 0, line_cost_before = 0;
  if (report_model) {
    ft = air_x64_icache_fallthroughs(f, order);
    ft_before = air_x64_icache_fallthroughs(f, NULL);
    line_cost = air_x64_icache_line_cost_policy(f, order, weight, block_bytes,
                                               align, loop_bytes, NULL, entry_pred, NULL, NULL);
    line_cost_before = air_x64_icache_line_cost_policy(f, NULL, weight, block_bytes,
                              align, loop_bytes, hot_target, entry_pred, NULL, &btb_conflicts_before);
  }
  free(hot_target);

  out->order = order;
  out->align_log2 = align;
  out->loop_depth = loop_depth;
  out->cold_entry_pred = entry_pred;
  out->block_bytes = block_bytes;
  out->loop_bytes = loop_bytes;
  out->weight = weight;
  out->nb = nb;
  out->hot_blocks = hot_blocks;
  out->cold_blocks = cold_blocks;
  out->loop_headers = loop_headers;
  out->aligned_headers = aligned;
  out->fallthroughs = ft;
  out->fallthroughs_before = ft_before;
  out->line_cost = line_cost;
  out->line_cost_before = line_cost_before;
  out->btb_conflicts = btb_conflicts;
  out->btb_conflicts_before = btb_conflicts_before;
  out->btb_moves = btb_moves;
  free(headers);
  free(rpo); free(rpo_index); free(succ); free(pred); free(edges);
  return 1;
}

#include "x64_bucket_layout.h"

/* The extra CFG and switch-end scratch are paid only for explicitly opted-in
 * switched native ELF functions. A declined/oversized/opaque CFG keeps the
 * legacy layout; the ordinary no-switch path is exactly the same algorithm. */
static inline int air_x64_icache_plan_build_mode(const AirFunction *f,
    unsigned max_align_log2,AirX64IcachePlan *out,int report_model) {
  if(!f || !f->nswitches)
    return air_x64_icache_plan_build_impl(f,max_align_log2,out,NULL,report_model);
  memset(out,0,sizeof *out);
  if(!(f->x64_opt_flags & AIR_X64_OPT_ICACHE_SWITCH) ||
     !(f->x64_opt_flags & AIR_X64_OPT_ICACHE_ELF_ENTRY) ||
     f->x64_cfi || f->x64_debug) return 0;
  AirX64IcacheCFG cfg;
  if(!air_x64_icache_cfg_build(f,&cfg)) return 0;
  int ok=air_x64_icache_plan_build_impl(f,max_align_log2,out,&cfg,report_model);
  air_x64_icache_cfg_dispose(&cfg);
  if(ok) {
    out->switch_end=(unsigned*)calloc(f->nb,sizeof *out->switch_end);
    if(!out->switch_end){air_x64_icache_plan_dispose(out);return 0;}
  }
  return ok;
}

static inline int air_x64_icache_plan_build(const AirFunction *f,
    unsigned max_align_log2,AirX64IcachePlan *out) {
  return air_x64_icache_plan_build_mode(f,max_align_log2,out,1);
}

/* Fast O(nb log nb) hot-trace + cold-deopt layout for AOT functions without
 * loop-header alignment padding. Scales to giant switch and computed-goto
 * (closed ELF label) evaluators (up to 65536 blocks) so hot guard chains fall
 * through cleanly and cold deopt/error handlers sink out of line. */
static inline int air_x64_guard_layout_build(const AirFunction *f,
                                             const unsigned *label_dest,
                                             unsigned **order_out,
                                             unsigned **switch_end_out) {
  enum { MAX_BLOCKS = 65536, MAX_EDGES = 262144 };
  *order_out = NULL;
  if (switch_end_out) *switch_end_out = NULL;
  if (!f || f->nb < 3 || f->nb > MAX_BLOCKS) return 0;
  unsigned nb = f->nb;
  size_t sw_edges = 0;
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_NEXT && k + 1 >= nb) return 0;
    if (b->exit == AIR_JNZ && (air_jnz_false(b, k) >= nb || b->target >= nb)) return 0;
    if (b->exit == AIR_JMP && b->target >= nb) return 0;
    if (b->exit == AIR_SWITCH) {
      if (b->target >= f->nswitches || !f->switches) return 0;
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->start > f->nswitch_cases || sw->count > f->nswitch_cases - sw->start ||
          (sw->count && !f->switch_cases) || sw->default_block >= nb ||
          (size_t)sw->count + 1 > MAX_EDGES - sw_edges)
        return 0;
      sw_edges += (size_t)sw->count + 1;
    } else if (b->exit != AIR_NEXT && b->exit != AIR_JMP && b->exit != AIR_JNZ &&
               b->exit != AIR_RET && b->exit != AIR_TRAP && b->exit != AIR_JMPI) {
      return 0;
    }
  }
  uint8_t *is_root = (uint8_t *)calloc(nb, 1);
  uint8_t *state = (uint8_t *)calloc(nb, 1);
  unsigned *pending = (unsigned *)calloc(nb, sizeof *pending);
  unsigned *stack = (unsigned *)malloc(nb * sizeof *stack);
  unsigned *rpo = (unsigned *)malloc(nb * sizeof *rpo);
  unsigned *rpo_index = (unsigned *)malloc(nb * sizeof *rpo_index);
  double *weight = (double *)calloc(nb, sizeof *weight);
  double *next = (double *)calloc(nb, sizeof *next);
  double *jnz_p = (double *)calloc(nb, sizeof *jnz_p);
  unsigned *succ = (unsigned *)malloc(nb * sizeof *succ);
  unsigned *pred = (unsigned *)malloc(nb * sizeof *pred);
  AirX64IcacheEdge *edges = (AirX64IcacheEdge *)malloc((size_t)nb * 2u * sizeof *edges);
  AirX64IcacheChain *chains = (AirX64IcacheChain *)malloc(nb * sizeof *chains);
  unsigned *order = (unsigned *)malloc(nb * sizeof *order);
  unsigned *sw_off = f->nswitches ? (unsigned *)calloc(nb + 1u, sizeof *sw_off) : NULL;
  unsigned *sw_to = (f->nswitches && sw_edges) ? (unsigned *)malloc(sw_edges * sizeof *sw_to) : NULL;
  unsigned *sw_seen = f->nswitches ? (unsigned *)calloc(nb, sizeof *sw_seen) : NULL;
  int ok = 0;
  if (!is_root || !state || !pending || !stack || !rpo || !rpo_index ||
      !weight || !next || !jnz_p || !succ || !pred || !edges || !chains || !order ||
      (f->nswitches && (!sw_off || (sw_edges && !sw_to) || !sw_seen)))
    goto done;

  if (f->nswitches) {
    unsigned sn = 0;
    for (unsigned k = 0; k < nb; k++) {
      sw_off[k] = sn;
      if (f->block[k].exit != AIR_SWITCH) continue;
      const AirSwitch *sw = &f->switches[f->block[k].target];
      unsigned d = sw->default_block;
      sw_seen[d] = k + 1u;
      sw_to[sn++] = d;
      for (unsigned j = 0; j < sw->count; j++) {
        unsigned t = f->switch_cases[sw->start + j].block;
        if (t >= nb) goto done;
        if (sw_seen[t] != k + 1u) {
          sw_seen[t] = k + 1u;
          sw_to[sn++] = t;
        }
      }
    }
    sw_off[nb] = sn;
  }

  is_root[0] = 1;
  if (label_dest)
    for (unsigned k = 0; k < nb; k++)
      if (label_dest[k]) is_root[k] = 1;
  for (unsigned i = 0; i < f->nv; i++) {
    if (f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux < nb)
      is_root[(unsigned)f->v[i].aux] = 1;
  }

  for (unsigned k = 0; k < nb; k++) rpo_index[k] = UINT32_MAX;
  unsigned nrpo = 0;
  /* Visit non-entry roots first, then block 0 last, so reversing postorder
   * places block 0 at rpo[0] and keeps all computed-goto targets reachable. */
  for (unsigned pass = 0; pass < 2; pass++) {
    unsigned start = pass == 0 ? 1u : 0u;
    unsigned end = pass == 0 ? nb : 1u;
    for (unsigned root = start; root < end; root++) {
      if (!is_root[root] || state[root]) continue;
      unsigned sp = 0;
      state[root] = 1;
      stack[sp++] = root;
      while (sp) {
        unsigned k = stack[sp - 1];
        const AirBlock *b = &f->block[k];
        unsigned tmp[2], ns;
        const unsigned *sv;
        if (b->exit == AIR_SWITCH && sw_off) {
          ns = sw_off[k + 1] - sw_off[k];
          sv = sw_to + sw_off[k];
        } else {
          ns = air_x64_icache_succs(f, k, tmp);
          sv = tmp;
        }
        int pushed = 0;
        while (pending[k] < ns) {
          unsigned t = sv[pending[k]++];
          if (state[t]) continue;
          state[t] = 1;
          stack[sp++] = t;
          pushed = 1;
          break;
        }
        if (pushed) continue;
        state[k] = 2;
        sp--;
        rpo[nrpo++] = k;
      }
    }
  }
  if (!nrpo) goto done;
  for (unsigned i = 0; i < nrpo / 2; i++) {
    unsigned t = rpo[i];
    rpo[i] = rpo[nrpo - 1 - i];
    rpo[nrpo - 1 - i] = t;
  }
  for (unsigned i = 0; i < nrpo; i++) rpo_index[rpo[i]] = i;

  int have_counts = f->block_counts != NULL;
  if (have_counts) {
    double total = 0;
    for (unsigned k = 0; k < nb; k++) {
      weight[k] = (double)f->block_counts[k];
      total += weight[k];
    }
    if (total <= 0) have_counts = 0;
    else weight[0] = weight[0] > 0 ? weight[0] : 1.0;
  }
  if (!have_counts) {
    uint32_t *indeg = (uint32_t *)calloc(nb, sizeof *indeg);
    if (indeg) {
      for (unsigned i = 0; i < nrpo; i++) {
        unsigned k = rpo[i];
        const AirBlock *b = &f->block[k];
        if (b->exit == AIR_SWITCH && sw_off) {
          for (unsigned j = sw_off[k]; j < sw_off[k + 1]; j++) indeg[sw_to[j]]++;
        } else {
          unsigned tmp[2], ns = air_x64_icache_succs(f, k, tmp);
          for (unsigned j = 0; j < ns; j++) indeg[tmp[j]]++;
        }
      }
    }
    for (unsigned i = 0; i < nrpo; i++) {
      unsigned k = rpo[i];
      const AirBlock *b = &f->block[k];
      if (b->exit == AIR_JNZ && air_jnz_false(b, k) < nb && b->target < nb) {
        double p = air_x64_icache_jnz_prob_cfg(f, rpo_index, i, k);
        if (indeg && !f->branch_prob && !air_source_taken_hint_threaded(f, k) &&
            !air_x64_icache_is_backedge(f, rpo_index, i, b->target) &&
            !air_x64_icache_is_backedge(f, rpo_index, i, air_jnz_false(b, k))) {
          unsigned ft = air_jnz_false(b, k), tg = b->target;
          int tg_sink = !is_root[tg] && indeg[tg] >= 4u;
          int ft_sink = !is_root[ft] && indeg[ft] >= 4u;
          int ft_exit = f->block[ft].exit == AIR_RET || f->block[ft].exit == AIR_TRAP;
          int tg_exit = f->block[tg].exit == AIR_RET || f->block[tg].exit == AIR_TRAP;
          if (tg_sink && indeg[ft] == 1u && !ft_exit)
            p = (f->block[ft].exit == AIR_JMPI || indeg[tg] >= 8u) ? 0.15 : 0.35;
          else if (ft_sink && indeg[tg] == 1u && !tg_exit)
            p = (f->block[tg].exit == AIR_JMPI || indeg[ft] >= 8u) ? 0.85 : 0.65;
        }
        jnz_p[k] = p < 0 ? 0 : p > 1 ? 1 : p;
      }
    }
    free(indeg);
    for (unsigned k = 0; k < nb; k++)
      if (is_root[k]) weight[k] = 1.0;
    unsigned max_iter = nb > 4096 ? 8u : 32u;
    for (unsigned iter = 0; iter < max_iter; iter++) {
      memset(next, 0, nb * sizeof *next);
      for (unsigned k = 0; k < nb; k++)
        if (is_root[k]) next[k] = 1.0;
      if (iter > 0) {
        /* Seed backedges from previous iteration's weights. */
        for (unsigned i = 0; i < nrpo; i++) {
          unsigned k = rpo[i];
          double wk = weight[k];
          if (wk <= 0) continue;
          const AirBlock *b = &f->block[k];
          if (b->exit == AIR_JNZ && air_jnz_false(b, k) < nb && b->target < nb) {
            unsigned ft = air_jnz_false(b, k);
            double p = jnz_p[k];
            volatile double pf = wk * (1.0 - p);
            volatile double pt = wk * p;
            if (rpo_index[ft] <= i) next[ft] += pf;
            if (rpo_index[b->target] <= i) next[b->target] += pt;
          } else if (b->exit == AIR_SWITCH && sw_off) {
            unsigned ns = sw_off[k + 1] - sw_off[k];
            double ew = ns ? wk / (double)ns : 0.0;
            for (unsigned j = sw_off[k]; j < sw_off[k + 1]; j++)
              if (rpo_index[sw_to[j]] <= i) next[sw_to[j]] += ew;
          } else {
            unsigned tmp[2], ns = air_x64_icache_succs(f, k, tmp);
            for (unsigned j = 0; j < ns; j++)
              if (rpo_index[tmp[j]] <= i) next[tmp[j]] += wk;
          }
        }
      }
      /* Forward RPO sweep propagates weights across arbitrary chain depth in 1 pass. */
      for (unsigned i = 0; i < nrpo; i++) {
        unsigned k = rpo[i];
        double wk = next[k];
        if (wk <= 0) continue;
        const AirBlock *b = &f->block[k];
        if (b->exit == AIR_JNZ && air_jnz_false(b, k) < nb && b->target < nb) {
          unsigned ft = air_jnz_false(b, k);
          double p = jnz_p[k];
          double pf = air_x64_icache_mul_nofma(wk, 1.0 - p);
          double pt = air_x64_icache_mul_nofma(wk, p);
          if (rpo_index[ft] > i) next[ft] += pf;
          if (rpo_index[b->target] > i) next[b->target] += pt;
        } else if (b->exit == AIR_SWITCH && sw_off) {
          unsigned ns = sw_off[k + 1] - sw_off[k];
          double ew = ns ? wk / (double)ns : 0.0;
          for (unsigned j = sw_off[k]; j < sw_off[k + 1]; j++)
            if (rpo_index[sw_to[j]] > i) next[sw_to[j]] += ew;
        } else {
          unsigned tmp[2], ns = air_x64_icache_succs(f, k, tmp);
          for (unsigned j = 0; j < ns; j++)
            if (rpo_index[tmp[j]] > i) next[tmp[j]] += wk;
        }
      }
      double delta = 0;
      for (unsigned k = 0; k < nb; k++) {
        if (next[k] > 1e12) next[k] = 1e12;
        double d = next[k] - weight[k];
        delta += d < 0 ? -d : d;
      }
      double *swp = weight; weight = next; next = swp;
      if (delta < 1e-6) break;
    }
    for (unsigned i = 0; i < nrpo; i++)
      if (weight[rpo[i]] <= 0.0) weight[rpo[i]] = 1e-12;
  }

  unsigned nedges = 0;
  for (unsigned k = 0; k < nb; k++) {
    if (weight[k] <= 0) continue;
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JNZ && air_jnz_false(b, k) < nb && b->target < nb) {
      unsigned ft = air_jnz_false(b, k);
      double p;
      if (have_counts && f->branch_prob) p = (double)f->branch_prob[k] / 65536.0;
      else if (have_counts) {
        double sum = weight[ft] + weight[b->target];
        p = sum > 0 ? weight[b->target] / sum : 0.5;
      } else p = jnz_p[k];
      if (b->target == ft) {
        edges[nedges++] = (AirX64IcacheEdge){k, ft, weight[k]};
      } else {
        if (weight[ft] > 0) edges[nedges++] = (AirX64IcacheEdge){k, ft, weight[k] * (1.0 - p)};
        if (weight[b->target] > 0) edges[nedges++] = (AirX64IcacheEdge){k, b->target, weight[k] * p};
      }
    } else if (b->exit == AIR_JMP && b->target < nb && weight[b->target] > 0) {
      edges[nedges++] = (AirX64IcacheEdge){k, b->target, weight[k]};
    } else if (b->exit == AIR_NEXT && k + 1 < nb && weight[k + 1] > 0) {
      edges[nedges++] = (AirX64IcacheEdge){k, k + 1, weight[k]};
    }
  }
  x64i_edge_sort(edges, nedges);

  /* O(1) Pettis-Hansen chain build using rpo/rpo_index as head/tail arrays. */
  unsigned *chain_head = rpo, *chain_tail = rpo_index;
  for (unsigned k = 0; k < nb; k++) {
    succ[k] = UINT32_MAX; pred[k] = UINT32_MAX;
    chain_head[k] = k; chain_tail[k] = k;
  }
  for (unsigned e = 0; e < nedges; e++) {
    unsigned u = edges[e].from, v = edges[e].to;
    if (u == v || v == 0 || succ[u] != UINT32_MAX || pred[v] != UINT32_MAX) continue;
    if (chain_head[u] == v) continue;
    /* Do not glue a cold deopt/call chain onto the end of a hot guard chain
     * when the edge is cold (< 25% of source weight) and target is cold.
     * Cold sources (e.g. a deopt handler falling into its unique error stub)
     * may still chain freely to eliminate trailing jumps. */
    if (f->block[u].exit == AIR_JNZ && edges[e].weight < weight[u] * 0.25 &&
        air_x64_icache_block_coldness(f, v) && !air_x64_icache_block_coldness(f, u))
      continue;
    succ[u] = v;
    pred[v] = u;
    unsigned h = chain_head[u], t = chain_tail[v];
    chain_tail[h] = t;
    chain_head[t] = h;
  }
  /* Pass 2: if a JNZ block still has no fallthrough successor (because its
   * hotter target was already claimed by another predecessor), chain its
   * remaining free non-exit successor to eliminate the `jcc + jmp` pair. */
  for (unsigned e = 0; e < nedges; e++) {
    unsigned u = edges[e].from, v = edges[e].to;
    if (u == v || v == 0 || succ[u] != UINT32_MAX || pred[v] != UINT32_MAX) continue;
    if (f->block[u].exit != AIR_JNZ || chain_head[u] == v) continue;
    if (f->block[v].exit == AIR_TRAP || air_x64_icache_block_coldness(f, v) >= 2u) continue;
    succ[u] = v;
    pred[v] = u;
    unsigned h = chain_head[u], t = chain_tail[v];
    chain_tail[h] = t;
    chain_head[t] = h;
  }

  /* Sort chains by max block weight (so cold multi-block error/deopt tails
   * sink cleanly behind every hot handler chain, breaking ties by source order). */
  unsigned nchains = 0;
  for (unsigned k = 0; k < nb; k++) {
    if (pred[k] != UINT32_MAX) continue;
    double mw = 0;
    for (unsigned x = k; x != UINT32_MAX; x = succ[x]) {
      double wx = weight[x];
      if (wx > mw) mw = wx;
    }
    chains[nchains++] = (AirX64IcacheChain){k, mw};
  }
  x64i_chain_sort(chains, nchains);
  for (unsigned c = 0; c < nchains; c++) {
    if (chains[c].head == 0 && c) {
      AirX64IcacheChain t = chains[0];
      chains[0] = chains[c];
      chains[c] = t;
      break;
    }
  }
  unsigned n = 0;
  int moved = 0;
  for (unsigned c = 0; c < nchains; c++)
    for (unsigned x = chains[c].head; x != UINT32_MAX; x = succ[x]) {
      moved |= (x != n);
      order[n++] = x;
    }
  if (n != nb || order[0] != 0 || !moved) goto done;

  if (f->nswitches && switch_end_out) {
    unsigned *se = (unsigned *)calloc(nb, sizeof *se);
    if (!se) goto done;
    *switch_end_out = se;
  }
  *order_out = order;
  order = NULL;
  ok = 1;
done:
  free(is_root); free(state); free(pending); free(stack);
  free(rpo); free(rpo_index); free(weight); free(next); free(jnz_p);
  free(succ); free(pred); free(edges); free(chains); free(order);
  free(sw_off); free(sw_to); free(sw_seen);
  return ok;
}
