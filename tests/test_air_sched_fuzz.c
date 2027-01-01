/* Bounded-time differential fuzzer for the AIR pre-RA scheduler & e-graph.
 *
 * Generates random valid multi-block AirFunctions covering:
 *   - pure 64-bit integer arithmetic & LHS/RHS constants,
 *   - aux != 0 (AIR_ADD_FIELD_HINT) & AIR_I32-in-AIR_I64 width guards,
 *   - AirVars (AIR_VGET/AIR_VSET, both <= 64 and > 64 vars),
 *   - frame-slot and non-frame-pointer loads/stores (including ADD(FRAME, c)),
 *   - MEM_TRAP (SDIV/UDIV/SMOD/UMOD) vs non-frame load ordering,
 *   - AIR_CALL with 0..40 args (including >32 args) and has_vargc_val,
 *   - scheduling windows straddling the 64/65-node Apter-64 vs CSR boundary.
 *
 * Verifies air_valid(), full structural invariants, alloc->last parity,
 * trap<->load ordering, exact AIR interpreter equivalence, and (on Linux x86-64)
 * live compiled native execution parity across OFF / FAST / FULL / EGRAPH.
 *
 * Environment controls:
 *   AIR_SCHED_FUZZ_MS    wall-clock budget in milliseconds (default: 2000)
 *   AIR_SCHED_FUZZ_ITERS hard iteration cap if > 0 (default: 0 = time-bounded)
 *   AIR_SCHED_FUZZ_SEED  64-bit PRNG seed override */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/block_sched.h"
#include "air/x64_layout.h"

#if defined(__linux__) && defined(__x86_64__)
#  include <sys/mman.h>
#endif

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static uint64_t rng_next(uint64_t *s) {
  uint64_t x = *s;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  *s = x;
  return x;
}

static int64_t fuzz_vararg_cb(int64_t count, ...) {
  va_list ap;
  va_start(ap, count);
  uint64_t acc = 0x517cc1b727220a95ULL ^ (uint64_t)count;
  for (int64_t i = 0; i < count; i++) {
    uint64_t v = (uint64_t)va_arg(ap, int64_t);
    acc = (acc * 0x9e3779b97f4a7c15ULL) ^ (v + (uint64_t)(i + 1) * 1315423911ULL);
  }
  va_end(ap);
  return (int64_t)acc;
}

/* ---- Exact AIR Interpreter Oracle (platform-independent) ---- */
static int is_trap_op(AirOp op) {
  return op == AIR_SDIV || op == AIR_UDIV || op == AIR_SMOD || op == AIR_UMOD;
}

static int is_barrier_op(AirOp op) {
  return op == AIR_CALL || op == AIR_ATOMIC_RMW || op == AIR_ATOMIC_CAS ||
         op == AIR_BITOP || op == AIR_BOUNDS_CHECK || op == AIR_SEG_LOAD ||
         op == AIR_RAW_ASM || op == AIR_SYSV_VA_START ||
         op == AIR_STACK_ALLOC || op == AIR_STACK_SAVE ||
         op == AIR_STACK_RESTORE || op == AIR_PIN_GET || op == AIR_PIN_SET ||
         op == AIR_WASM_TRY || op == AIR_WASM_LONGJMP || op == AIR_WASM_AOT_YIELD;
}

static int is_nonframe_load(const AirFunction *f, const AirValue *v) {
  if (air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_DIFFERENT)) return 1;
  if (v->op != AIR_LOAD) return 0;
  unsigned w = (unsigned)(v->aux & 15);
  if (w != 1 && w != 2 && w != 4 && w != 8) return 1;
  if (v->a < f->nv && f->v[v->a].op == AIR_FRAME_ADDR) return 0;
  return 1;
}

static uint64_t mask_width(uint64_t v, unsigned w, int is_signed) {
  if (w == 1) {
    uint64_t x = v & 0xffULL;
    return is_signed && (x & 0x80ULL) ? (x | ~0xffULL) : x;
  }
  if (w == 2) {
    uint64_t x = v & 0xffffULL;
    return is_signed && (x & 0x8000ULL) ? (x | ~0xffffULL) : x;
  }
  if (w == 4) {
    uint64_t x = v & 0xffffffffULL;
    return is_signed && (x & 0x80000000ULL) ? (x | ~0xffffffffULL) : x;
  }
  return v;
}

static int64_t interp_air(const AirFunction *f, const int64_t *args,
                          uint8_t *ext_mem, size_t ext_mem_sz) {
  enum { FRAME_CAP = 512, MAX_STEPS = 4096 };
  uint8_t frame[FRAME_CAP];
  memset(frame, 0, sizeof frame);
  uint64_t *vars = f->nvars ? (uint64_t *)calloc(f->nvars, sizeof *vars) : NULL;
  uint64_t *vals = (uint64_t *)calloc(f->nv ? f->nv : 1, sizeof *vals);
  assert((!f->nvars || vars) && vals);

  /* Map logical frame offsets [-frame_size, 0) into frame[0..frame_size). */
  unsigned blk = 0;
  unsigned steps = 0;
  int64_t ret_val = 0;
  int done = 0;

  while (!done) {
    assert(blk < f->nb && steps++ < MAX_STEPS);
    const AirBlock *b = &f->block[blk];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      uint64_t a = v->a < i ? vals[v->a] : 0;
      uint64_t bv = v->b < i ? vals[v->b] : 0;
      uint64_t c = v->c < i ? vals[v->c] : 0;
      uint64_t res = 0;
      switch (v->op) {
      case AIR_ARG: res = (uint64_t)args[v->imm]; break;
      case AIR_IMM: res = v->imm; break;
      case AIR_COPY: res = a; break;
      case AIR_NEG: res = 0ULL - a; break;
      case AIR_BNOT: res = ~a; break;
      case AIR_ZEXT: res = mask_width(a, (unsigned)v->aux, 0); break;
      case AIR_SEXT: res = mask_width(a, (unsigned)v->aux, 1); break;
      case AIR_ZERO: res = (a == 0) ? 1ULL : 0ULL; break;
      case AIR_ADD: res = a + bv; break;
      case AIR_SUB: res = a - bv; break;
      case AIR_MUL: res = a * bv; break;
      case AIR_AND: res = a & bv; break;
      case AIR_OR:  res = a | bv; break;
      case AIR_XOR: res = a ^ bv; break;
      case AIR_SHL: res = a << (bv & 63u); break;
      case AIR_SHR: res = a >> (bv & 63u); break;
      case AIR_SAR: {
        unsigned s = (unsigned)(bv & 63u);
        if (s == 0u) res = a;
        else {
          res = a >> s;
          if (a >= 0x8000000000000000ULL) res |= (~0ULL) << (64u - s);
        }
        break;
      }
      case AIR_SDIV: res = (uint64_t)((int64_t)a / (int64_t)bv); break;
      case AIR_UDIV: res = a / bv; break;
      case AIR_SMOD: res = (uint64_t)((int64_t)a % (int64_t)bv); break;
      case AIR_UMOD: res = a % bv; break;
      case AIR_ICMP:
        res = air_fold_icmp((AirCc)v->aux, a, bv);
        break;
      case AIR_SELECT:
        res = (a != 0) ? bv : c;
        break;
      case AIR_VGET:
        res = vars[v->imm];
        break;
      case AIR_VSET:
        vars[v->imm] = a;
        res = a;
        break;
      case AIR_FRAME_ADDR: {
        int64_t off = (int64_t)v->imm;
        int64_t idx = (int64_t)f->frame_size + off;
        assert(idx >= 0 && idx + 8 <= FRAME_CAP);
        res = (uint64_t)(uintptr_t)(frame + idx);
        break;
      }
      case AIR_LOAD: {
        unsigned w = (unsigned)(v->aux & 15);
        int is_signed = (v->aux >> 4) & 1;
        const void *ptr = (const void *)(uintptr_t)a;
        uint64_t raw = 0;
        memcpy(&raw, ptr, w);
        res = mask_width(raw, w, is_signed);
        break;
      }
      case AIR_STORE: {
        unsigned w = (unsigned)(v->aux & 15);
        void *ptr = (void *)(uintptr_t)a;
        memcpy(ptr, &bv, w);
        break;
      }
      case AIR_ATOMIC_CAS: {
        unsigned w = (unsigned)v->aux;
        void *ptr = (void *)(uintptr_t)a;
        uint64_t cur = 0;
        memcpy(&cur, ptr, w);
        if (cur == mask_width(bv, w, 0)) {
          memcpy(ptr, &c, w);
        }
        res = cur;
        break;
      }
      case AIR_CALL: {
        const AirCall *call = &f->calls[v->aux];
        assert(!call->is_short);
        assert((uintptr_t)a == (uintptr_t)&fuzz_vararg_cb);
        int64_t cnt = (int64_t)vals[f->call_args[call->arg_start].val];
        uint64_t acc = 0x517cc1b727220a95ULL ^ (uint64_t)cnt;
        for (int64_t j = 0; j < cnt; j++) {
          uint64_t av = vals[f->call_args[call->arg_start + 1 + (unsigned)j].val];
          acc = (acc * 0x9e3779b97f4a7c15ULL) ^ (av + (uint64_t)(j + 1) * 1315423911ULL);
        }
        res = acc;
        break;
      }
      default:
        assert(0 && "unexpected op in interp_air");
      }
      vals[i] = res;
      (void)ext_mem;
      (void)ext_mem_sz;
    }

    if (b->exit == AIR_RET) {
      ret_val = (int64_t)vals[b->result];
      done = 1;
    } else if (b->exit == AIR_NEXT) {
      blk++;
    } else if (b->exit == AIR_JMP) {
      blk = b->target;
    } else if (b->exit == AIR_JNZ) {
      blk = vals[b->result] ? b->target : (blk + 1);
    } else {
      assert(0);
    }
  }
  free(vars);
  free(vals);
  return ret_val;
}

/* ---- Structural Invariant & Trap<->Load Order Verification ---- */
typedef struct {
  int line_id;
  int is_trap;
} TrapLoadEvent;

typedef struct {
  TrapLoadEvent items[512];
  unsigned count;
} TrapLoadSeq;

static void collect_trap_load_seq(const AirFunction *f, TrapLoadSeq *seq) {
  seq->count = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (is_barrier_op(v->op)) {
        seq->items[seq->count++] = (TrapLoadEvent){.line_id = -1, .is_trap = -1};
      } else if (is_trap_op(v->op)) {
        seq->items[seq->count++] = (TrapLoadEvent){.line_id = v->line, .is_trap = 1};
      } else if (is_nonframe_load(f, v)) {
        seq->items[seq->count++] = (TrapLoadEvent){.line_id = v->line, .is_trap = 0};
      }
      assert(seq->count < 512);
    }
    seq->items[seq->count++] = (TrapLoadEvent){.line_id = -2, .is_trap = -2};
    assert(seq->count < 512);
  }
}

static void verify_trap_load_order(const TrapLoadSeq *before, const TrapLoadSeq *after) {
  /* Split into barrier-delimited segments (which match 1-to-1). */
  unsigned bi = 0, ai = 0;
  while (bi < before->count && ai < after->count) {
    unsigned b_start = bi, a_start = ai;
    while (bi < before->count && before->items[bi].line_id >= 0) bi++;
    while (ai < after->count && after->items[ai].line_id >= 0) ai++;
    unsigned bn = bi - b_start;
    unsigned an = ai - a_start;
    assert(an <= bn);
    for (unsigned x = 0; x < bn; x++) {
      for (unsigned y = x + 1; y < bn; y++) {
        TrapLoadEvent e1 = before->items[b_start + x];
        TrapLoadEvent e2 = before->items[b_start + y];
        /* Whenever one is trap and the other is non-frame load (or both traps),
         * their relative order MUST be preserved after scheduling (unless e-graph
         * proved a non-frame load's address is a direct AIR_FRAME_ADDR). */
        if (e1.is_trap != e2.is_trap || e1.is_trap == 1) {
          unsigned p1 = an, p2 = an;
          for (unsigned z = 0; z < an; z++) {
            if (after->items[a_start + z].line_id == e1.line_id) p1 = z;
            if (after->items[a_start + z].line_id == e2.line_id) p2 = z;
          }
          if (e1.is_trap == 1) assert(p1 < an);
          if (e2.is_trap == 1) assert(p2 < an);
          if (p1 < an && p2 < an) assert(p1 < p2);
        }
      }
    }
    if (bi < before->count) bi++;
    if (ai < after->count) ai++;
  }
  assert(bi == before->count && ai == after->count);
}

static void verify_structural_invariants(const AirFunction *f,
                                         const AirAllocation *alloc,
                                         unsigned orig_nv,
                                         unsigned orig_hints) {
  assert(air_valid(f));
  assert(f->nv <= orig_nv);
  unsigned cur_hints = 0;
  unsigned prev_end = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    assert(b->start == prev_end);
    assert(b->end >= b->start && b->end <= f->nv);
    prev_end = b->end;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      assert(v->op != AIR_NOP);
      if (v->op == AIR_ADD && v->aux == AIR_ADD_FIELD_HINT) cur_hints++;
    }
  }
  assert(prev_end == f->nv);
  assert(cur_hints == orig_hints);

  /* Verify alloc->last matches fresh air_liveness_block across ALL blocks. */
  if (alloc && alloc->last) {
    unsigned *exp_last = (unsigned *)calloc(orig_nv ? orig_nv : 1, sizeof *exp_last);
    assert(exp_last);
    uint16_t *uses=calloc(orig_nv?orig_nv:1,sizeof *uses), *flags=calloc(f->nb,sizeof *flags);
    assert(uses && flags);
    AirAllocation exp_alloc = {.last=exp_last,.uses=uses,.block_flags=flags,.bcap=f->nb};
    for (unsigned k = 0; k < f->nb; k++)
      air_liveness_block(f, &exp_alloc, &f->block[k]);
    for (unsigned i = 0; i < f->nv; i++) {
      assert(alloc->last[i] == exp_last[i]);
      if(alloc->uses)assert(alloc->uses[i]==uses[i]);
    }
    if(alloc->block_flags)for(unsigned k=0;k<f->nb;k++)assert(alloc->block_flags[k]==flags[k]);
    free(uses);free(flags);
    free(exp_last);
  }
}

/* ---- Random Multi-Block AirFunction Generator ---- */
typedef struct {
  AirValue v[640];
  AirBlock blks[4];
  AirVar vars[80];
  AirCall calls[4];
  AirCallArg cargs[160];
  uint8_t pf64[4];
  uint32_t counts[4];
  uint16_t prob[4];
  AirFunction f;
} FuzzFuncBuf;

static void clone_fuzz_func(const FuzzFuncBuf *src, FuzzFuncBuf *dst) {
  *dst = *src;
  dst->f.v = dst->v;
  dst->f.block = dst->blks;
  dst->f.vars = dst->f.nvars ? dst->vars : NULL;
  dst->f.calls = dst->f.ncalls ? dst->calls : NULL;
  dst->f.call_args = dst->f.ncall_args ? dst->cargs : NULL;
  dst->f.param_f64 = dst->pf64;
  dst->f.block_counts = dst->counts;
  dst->f.branch_prob = dst->prob;
}

static void generate_fuzz_func(uint64_t *rng, unsigned iter, FuzzFuncBuf *buf) {
  memset(buf, 0, sizeof *buf);
  static const AirOp pure_bin[] = {
    AIR_ADD, AIR_SUB, AIR_MUL, AIR_AND, AIR_OR, AIR_XOR, AIR_SHL, AIR_SHR, AIR_SAR
  };
  static const AirOp pure_un[] = { AIR_NEG, AIR_BNOT, AIR_COPY };
  static const uint64_t imms[] = {
    0, 1, 2, 3, 4, 8, 16, 32, 63, 64, 0xffULL, UINT64_MAX, 0x0123456789abcdefULL
  };

  unsigned nb = 1u + (unsigned)(rng_next(rng) % 3u); /* 1..3 blocks */
  if ((iter % 5u) == 0) nb = 1; /* single-block stress for 64/65 boundary */

  /* Alternate nvars <= 64 and > 64 to exercise both stack and heap var tracking. */
  unsigned nvars = (iter % 7u == 0) ? 72u : (5u + (unsigned)(rng_next(rng) % 6u));
  for (unsigned vi = 0; vi < nvars; vi++) buf->vars[vi].type = AIR_I64;

  unsigned nv = 0, ncalls = 0, ncargs = 0;
  /* Mode selector to systematically cover 64/65 boundary and >32-arg calls. */
  unsigned target_b0_ops = 16u + (unsigned)(rng_next(rng) % 60u);
  if (iter % 4u == 1) target_b0_ops = 63u + (unsigned)(rng_next(rng) % 4u); /* 63..66 */
  else if (iter % 4u == 2) target_b0_ops = 70u + (unsigned)(rng_next(rng) % 40u);

  uint8_t var_inited_b0[80] = {0};
  uint8_t var_inited[80] = {0};
  /* Initialize var 0 at entry so block exit VGET(0) is always defined. */

  for (unsigned k = 0; k < nb; k++) {
    AirBlock *b = &buf->blks[k];
    b->start = nv;
    if (k > 0) memcpy(var_inited, var_inited_b0, nvars);
    unsigned i64_vals[640], ni64 = 0;
    unsigned i32_vals[32], ni32 = 0;
    unsigned frame_vals[32], nframe = 0;

    /* Block entry args: AIR_ARG only in entry block 0; k > 0 reads AirVars. */
    unsigned a0, ptr_arg, cb_arg;
    if (k == 0) {
      a0 = nv;
      i64_vals[ni64++] = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
      unsigned a1 = nv;
      i64_vals[ni64++] = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
      ptr_arg = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 2};
      cb_arg = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 3};
      i32_vals[ni32++] = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I32, .imm = 0};
      /* Persist entry inputs into AirVars 0..3 for successor blocks. */
      buf->v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 0};
      buf->v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 1};
      buf->v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = ptr_arg, .imm = 2};
      buf->v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = cb_arg, .imm = 3};
      var_inited[0] = var_inited[1] = var_inited[2] = var_inited[3] = 1;
    } else {
      a0 = nv;
      i64_vals[ni64++] = nv;
      buf->v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
      i64_vals[ni64++] = nv;
      buf->v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
      ptr_arg = nv;
      buf->v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2};
      cb_arg = nv;
      buf->v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 3};
    }

    /* Frame slot addresses at -8, -16, -24, deterministically zero-initialized */
    unsigned zero_k = nv;
    i64_vals[ni64++] = nv;
    buf->v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
    for (int foff = -8; foff >= -24; foff -= 8) {
      unsigned fa = nv;
      frame_vals[nframe++] = fa;
      buf->v[nv++] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)foff};
      buf->v[nv++] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = fa, .b = zero_k, .aux = 8};
    }

    /* Seed initial constants on LHS before variables/ops */
    for (int c = 0; c < 3; c++) {
      i64_vals[ni64++] = nv;
      buf->v[nv++] = (AirValue){
        .op = AIR_IMM, .type = AIR_I64,
        .imm = imms[rng_next(rng) % (sizeof imms / sizeof imms[0])]
      };
    }

    unsigned blk_budget = (k == 0) ? target_b0_ops : (12u + (unsigned)(rng_next(rng) % 28u));
    unsigned call_inserted = 0;
    while ((nv - b->start) < blk_budget && nv + 64 < 600) {
      unsigned r = (unsigned)(rng_next(rng) % 100u);
      if (r < 12) {
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){
          .op = AIR_IMM, .type = AIR_I64,
          .imm = imms[rng_next(rng) % (sizeof imms / sizeof imms[0])]
        };
      } else if (r < 20) {
        AirOp op = pure_un[rng_next(rng) % 3u];
        unsigned oa = i64_vals[rng_next(rng) % ni64];
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){.op = op, .type = AIR_I64, .a = oa};
      } else if (r < 62) {
        AirOp op = pure_bin[rng_next(rng) % (sizeof pure_bin / sizeof pure_bin[0])];
        unsigned oa = i64_vals[rng_next(rng) % ni64];
        unsigned ob = i64_vals[rng_next(rng) % ni64];
        if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
          unsigned sk = nv;
          i64_vals[ni64++] = nv;
          buf->v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = rng_next(rng) % 64u};
          ob = sk;
        }
        int aux = (op == AIR_ADD && (rng_next(rng) % 10u) == 0) ? AIR_ADD_FIELD_HINT : 0;
        /* Occasionally feed an AIR_I32 child to an AIR_I64 op (aux==0) */
        if (aux == 0 && ni32 > 0 && (op == AIR_ADD || op == AIR_MUL) && (rng_next(rng) % 16u) == 0) {
          oa = i32_vals[rng_next(rng) % ni32];
        }
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){.op = op, .type = AIR_I64, .a = oa, .b = ob, .aux = aux};
      } else if (r < 70) {
        /* AirVar RAW/WAR/WAW (keep vars 1..3 intact for ptr/cb; use vars 0,4..nvars-1) */
        unsigned vid = (nvars > 4) ? (4u + (unsigned)(rng_next(rng) % (nvars - 4u))) : 0u;
        if (!var_inited[vid] || (rng_next(rng) & 1u)) {
          unsigned val = i64_vals[rng_next(rng) % ni64];
          buf->v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = val, .imm = vid};
          var_inited[vid] = 1;
        } else {
          i64_vals[ni64++] = nv;
          buf->v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = vid};
        }
      } else if (r < 80) {
        /* Frame load or store (widths 1, 2, 4, 8) */
        static const unsigned widths[4] = {1, 2, 4, 8};
        unsigned w = widths[rng_next(rng) % 4u];
        unsigned fa = frame_vals[rng_next(rng) % nframe];
        if (rng_next(rng) & 1u) {
          unsigned val = i64_vals[rng_next(rng) % ni64];
          buf->v[nv++] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = fa, .b = val, .aux = (int)w};
        } else {
          i64_vals[ni64++] = nv;
          buf->v[nv++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = fa, .aux = (int)w};
        }
      } else if (r < 88) {
        /* Non-frame load or store: either ptr_arg or ADD(FRAME_ADDR, 0) */
        unsigned addr = ptr_arg;
        if (rng_next(rng) & 1u) {
          unsigned z = nv;
          i64_vals[ni64++] = nv;
          buf->v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0};
          addr = nv;
          buf->v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = frame_vals[0], .b = z};
        }
        if ((rng_next(rng) % 3u) == 0 && addr == ptr_arg) {
          unsigned val = i64_vals[rng_next(rng) % ni64];
          buf->v[nv++] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = addr, .b = val, .aux = 8};
        } else {
          i64_vals[ni64++] = nv;
          buf->v[nv++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = addr, .aux = 8};
        }
      } else if (r < 95) {
        /* MEM_TRAP: div/mod with non-zero safe divisor (1..17) so no SIGFPE */
        unsigned oa = i64_vals[rng_next(rng) % ni64];
        unsigned dk = nv;
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1u + (rng_next(rng) % 17u)};
        static const AirOp traps[4] = {AIR_SDIV, AIR_UDIV, AIR_SMOD, AIR_UMOD};
        AirOp top = traps[rng_next(rng) % 4u];
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){.op = top, .type = AIR_I64, .a = oa, .b = dk};
      } else if (!call_inserted && ncalls < 4 && ncargs + 42 <= 160) {
        /* AIR_CALL: vary arity 1..40 (exercising >32 args!), vararg, vargc_val */
        call_inserted = 1;
        unsigned extra = (iter % 3u == 0 && k == 0) ? (33u + (unsigned)(rng_next(rng) % 7u))
                                                  : (unsigned)(rng_next(rng) % 8u);
        unsigned cnt_imm = nv;
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = extra};
        buf->cargs[ncargs] = (AirCallArg){.val = cnt_imm, .is_f64 = 0};
        for (unsigned j = 0; j < extra; j++) {
          buf->cargs[ncargs + 1u + j] = (AirCallArg){
            .val = i64_vals[rng_next(rng) % ni64], .is_f64 = 0
          };
        }
        unsigned vargc_id = nv;
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
        int has_vc = (int)(rng_next(rng) & 1u);
        buf->calls[ncalls] = (AirCall){
          .arg_start = ncargs,
          .nargs = 1u + extra,
          .ret_f64 = 0,
          .is_vararg = 1,
          .is_short = 0,
          .has_vargc_val = (uint8_t)has_vc,
          .vargc_val = has_vc ? vargc_id : 0,
          .vararg_fixed = 1
        };
        ncargs += 1u + extra;
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){
          .op = AIR_CALL, .type = AIR_I64, .a = cb_arg, .aux = (int)ncalls
        };
        ncalls++;
      } else {
        /* AIR_SELECT (3-operand) */
        unsigned oa = i64_vals[rng_next(rng) % ni64];
        unsigned ob = i64_vals[rng_next(rng) % ni64];
        unsigned oc = i64_vals[rng_next(rng) % ni64];
        unsigned cmp = nv;
        buf->v[nv++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = oa, .b = ob, .aux = AIR_CC_SLT};
        i64_vals[ni64++] = nv;
        buf->v[nv++] = (AirValue){.op = AIR_SELECT, .type = AIR_I64, .a = cmp, .b = ob, .c = oc};
      }
      if (ni64 >= 300) break;
    }

    /* Fold all live-ish values into a block summary result or branch condition. */
    unsigned acc = i64_vals[ni64 - 1];
    unsigned snap_ni64 = ni64;
    unsigned stride = snap_ni64 > 8 ? snap_ni64 / 8 : 1;
    for (unsigned j = 0; j < snap_ni64; j += stride) {
      unsigned nxt = nv;
      i64_vals[ni64++] = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = i64_vals[j]};
      acc = nxt;
    }
    /* Occasionally test AIR_ATOMIC_CAS on ptr_arg using an i64 value (must stay 64-bit!) */
    if ((rng_next(rng) % 4u) == 0) {
      unsigned expected_v = i64_vals[rng_next(rng) % ni64];
      unsigned desired_v = i64_vals[rng_next(rng) % ni64];
      unsigned cas = nv;
      buf->v[nv++] = (AirValue){
        .op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = ptr_arg, .b = expected_v, .c = desired_v, .aux = 8
      };
      unsigned combined = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = cas};
      acc = combined;
    }

    if (k + 1 < nb) {
      unsigned z = nv;
      buf->v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
      unsigned masked = nv;
      buf->v[nv++] = (AirValue){.op = AIR_AND, .type = AIR_I64, .a = a0, .b = z};
      unsigned cmp = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = masked, .b = z, .aux = AIR_CC_EQ};
      unsigned vres = (nb > 1 && nvars > 4) ? 4u : 0u;
      buf->v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = acc, .imm = vres};
      var_inited[vres] = 1;
      if (k == 0) memcpy(var_inited_b0, var_inited, nvars);
      b->exit = AIR_JNZ;
      b->target = nb - 1;
      b->result = cmp;
    } else {
      unsigned vres = (nb > 1 && nvars > 4) ? 4u : 0u;
      unsigned gv = nv;
      buf->v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = vres};
      unsigned ret = nv;
      buf->v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = gv};
      b->exit = AIR_RET;
      b->result = ret;
    }
    b->end = nv;
    buf->counts[k] = 100;
    buf->prob[k] = 32768u;
  }

  /* Assign unique positive line IDs to track trap<->non-frame-load ordering. */
  for (unsigned i = 0; i < nv; i++) buf->v[i].line = (int)(i + 1);

  buf->f = (AirFunction){
    .v = buf->v, .nv = nv, .vcap = 640,
    .block = buf->blks, .nb = nb, .bcap = 4,
    .vars = buf->vars, .nvars = nvars, .varcap = 80,
    .calls = buf->calls, .ncalls = ncalls, .callcap = 4,
    .call_args = buf->cargs, .ncall_args = ncargs, .call_argcap = 160,
    .param_f64 = buf->pf64, .argc = 4, .is_aot = 1,
    .frame_size = 32,
    .block_counts = buf->counts,
    .branch_prob = buf->prob
  };
  assert(air_valid(&buf->f));
}

#if defined(__linux__) && defined(__x86_64__)
typedef int64_t (*JitFn4)(int64_t, int64_t, int64_t *, int64_t (*)(int64_t, ...));

static void *compile_x64_jit(const AirFunction *f, size_t *sz_out, int cached) {
  AirFunction w = *f;
  w.v = (AirValue *)malloc(f->nv * sizeof *f->v);
  w.block = (AirBlock *)malloc(f->nb * sizeof *f->block);
  assert(w.v && w.block);
  memcpy(w.v, f->v, f->nv * sizeof *f->v);
  memcpy(w.block, f->block, f->nb * sizeof *f->block);
  if (f->nvars) {
    w.vars = (AirVar *)malloc(f->nvars * sizeof *f->vars);
    assert(w.vars);
    memcpy(w.vars, f->vars, f->nvars * sizeof *f->vars);
  }
  if (f->ncalls) {
    w.calls = (AirCall *)malloc(f->ncalls * sizeof *f->calls);
    assert(w.calls);
    memcpy(w.calls, f->calls, f->ncalls * sizeof *f->calls);
  }
  if (f->ncall_args) {
    w.call_args = (AirCallArg *)malloc(f->ncall_args * sizeof *f->call_args);
    assert(w.call_args);
    memcpy(w.call_args, f->call_args, f->ncall_args * sizeof *f->call_args);
  }

  AirAllocation a = {0};
  X64Layout layout = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  /* Compute liveness without mutating IR so we test the ALREADY-scheduled IR. */
  if (cached) {
    assert(air_reserve_values(&w,&a));
  } else {
    a.cap = w.nv;
    a.last = (unsigned *)calloc(w.nv, sizeof *a.last);
    a.reg = (int *)calloc(w.nv, sizeof *a.reg);
    a.spill = (int *)calloc(w.nv, sizeof *a.spill);
    assert(a.last && a.reg && a.spill);
  }
  for (unsigned k = 0; k < w.nb; k++) air_liveness_block(&w, &a, &w.block[k]);
  for (unsigned i = 0; i < w.nv; i++)
    if (w.v[i].op == AIR_CALL) a.has_calls = 1;

  assert(x64_allocate(&w, &a, &layout));
  assert(x64_generate_mode(&w, &a, &layout, &off, &code, 0));

  void *mem = mmap(NULL, code.len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, code.bytes, code.len);
  assert(mprotect(mem, code.len, PROT_READ | PROT_EXEC) == 0);
  *sz_out = code.len;

  free(code.bytes);
  x64_layout_free_plans(&layout);
  air_allocation_segments_dispose(&a);
  free(layout.arg_is_reg);
  free(layout.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  free(w.v); free(w.block);
  if (f->nvars) free(w.vars);
  if (f->ncalls) free(w.calls);
  if (f->ncall_args) free(w.call_args);
  return mem;
}
#endif

/* Address-mode formation must not absorb a scaled value whose second use
 * is an ICMP fused into SELECT (the compare's standalone last[] is zero). */
static void test_fused_select_address_use_regression(void) {
#if defined(__linux__) && defined(__x86_64__)
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64,.imm=0},
    {.op=AIR_IMM,.type=AIR_I64,.imm=8},
    {.op=AIR_MUL,.type=AIR_I64,.a=0,.b=1},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=2,.b=0,.aux=AIR_CC_SLT},
    {.op=AIR_IMM,.type=AIR_I64,.imm=0},
    {.op=AIR_SELECT,.type=AIR_I64,.a=3,.b=0,.c=4},
    {.op=AIR_IMM,.type=AIR_I64,.imm=31},
    {.op=AIR_ADD,.type=AIR_I64,.a=5,.b=6},
    {.op=AIR_ADD,.type=AIR_I64,.a=7,.b=2},
  };
  AirBlock b = {.start=0,.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=8};
  uint8_t pf64[1] = {0};
  AirFunction f = {.v=v,.nv=AIR_ARRAY_COUNT(v),.vcap=AIR_ARRAY_COUNT(v),
    .block=&b,.nb=1,.bcap=1,.argc=1,.param_f64=pf64,.is_aot=1};
  assert(air_valid(&f));
  for (int cached=0;cached<2;cached++) {
    size_t sz = 0;
    JitFn4 j = (JitFn4)compile_x64_jit(&f, &sz, cached);
    int64_t cell = 0;
    for (int64_t x = -8; x <= 8; ++x) {
      int64_t expected = 31 + x * 8 + (x < 0 ? x : 0);
      assert(j(x, 0, &cell, fuzz_vararg_cb) == expected);
    }
    assert(munmap((void *)j, sz) == 0);
  }
#endif
}

static void test_i32_child_width_regression(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I32, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 2},
    {.op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 2},
    {.op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = 1, .b = 5, .c = 3, .aux = 8},
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 6};
  uint8_t pf64[2] = {0, 0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 2, .is_aot = 1, .block_counts = counts
  };
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, NULL));
  assert(air_valid(&f));
}

static unsigned parse_env_u(const char *name, unsigned def) {
  const char *s = getenv(name);
  if (!s || !*s) return def;
  char *end = NULL;
  unsigned long v = strtoul(s, &end, 10);
  if (end == s) return def;
  return v > UINT32_MAX ? UINT32_MAX : (unsigned)v;
}

int main(void) {
  test_i32_child_width_regression();
  test_fused_select_address_use_regression();

  uint64_t budget_ms = parse_env_u("AIR_SCHED_FUZZ_MS", 2000u);
  unsigned max_iters = parse_env_u("AIR_SCHED_FUZZ_ITERS", 0u);
  uint64_t seed = 0x243f6a8885a308d3ULL;
  const char *seed_env = getenv("AIR_SCHED_FUZZ_SEED");
  if (seed_env && *seed_env) seed = strtoull(seed_env, NULL, 0);

  uint64_t start_ms = now_ms();
  unsigned min_iters = max_iters ? 0u : 24u;
  unsigned iter = 0;

  FuzzFuncBuf *base = (FuzzFuncBuf *)malloc(sizeof *base);
  FuzzFuncBuf *work = (FuzzFuncBuf *)malloc(sizeof *work);
  assert(base && work);

  static const AirSchedMode modes[4] = {
    AIR_SCHED_MODE_OFF, AIR_SCHED_MODE_FAST, AIR_SCHED_MODE_FULL, AIR_SCHED_MODE_EGRAPH
  };

  while (1) {
    if (max_iters > 0 && iter >= max_iters) break;
    if (iter >= min_iters && (now_ms() - start_ms) >= budget_ms) break;

    generate_fuzz_func(&seed, iter, base);
    unsigned orig_nv = base->f.nv;
    unsigned orig_hints = 0;
    for (unsigned i = 0; i < orig_nv; i++) {
      if (base->v[i].op == AIR_ADD && base->v[i].aux == AIR_ADD_FIELD_HINT) orig_hints++;
    }
    TrapLoadSeq seq_before;
    collect_trap_load_seq(&base->f, &seq_before);

    /* Probe two distinct inputs (exercising both sides of JNZ). */
    int64_t ref_out[2] = {0, 0};
    int64_t ref_mem[2] = {0, 0};

    for (int mi = 0; mi < 4; mi++) {
      clone_fuzz_func(base, work);
      AirAllocation alloc = {0};
      assert(air_reserve_values(&work->f,&alloc));
      for (unsigned k = 0; k < work->f.nb; k++)
        air_liveness_block(&work->f, &alloc, &work->f.block[k]);

      assert(air_schedule(&work->f, &alloc, AIR_TARGET_X64_SYSV, modes[mi], NULL));
      verify_structural_invariants(&work->f, &alloc, orig_nv, orig_hints);

      TrapLoadSeq seq_after;
      collect_trap_load_seq(&work->f, &seq_after);
      verify_trap_load_order(&seq_before, &seq_after);

      free(alloc.last);
      free(alloc.reg);
      free(alloc.spill);

      /* Differential evaluation: exact interpreter oracle + native x86-64 JIT. */
#if defined(__linux__) && defined(__x86_64__)
      size_t jit_sz = 0;
      JitFn4 jit_fn = (JitFn4)compile_x64_jit(&work->f, &jit_sz, (iter+mi)&1);
#endif
      for (int t = 0; t < 2; t++) {
        int64_t cell_interp = (int64_t)(0x1122334455667788ULL ^ (uint64_t)t ^ ((uint64_t)iter << 8));
        int64_t args_interp[4] = {
          (int64_t)(1000 + t + (int)iter),
          (int64_t)(-777 + t * 19),
          (int64_t)(uintptr_t)&cell_interp,
          (int64_t)(uintptr_t)&fuzz_vararg_cb
        };
        int64_t iv = interp_air(&work->f, args_interp, (uint8_t *)&cell_interp, sizeof cell_interp);
        if (mi == 0) {
          ref_out[t] = iv;
          ref_mem[t] = cell_interp;
        } else {
          if (iv != ref_out[t] || cell_interp != ref_mem[t]) {
            fprintf(stderr, "INTERP MISMATCH iter=%u mode=%d t=%d iv=%" PRId64 " ref=%" PRId64 "\n",
                    iter, (int)modes[mi], t, iv, ref_out[t]);
          }
          assert(iv == ref_out[t]);
          assert(cell_interp == ref_mem[t]);
        }

#if defined(__linux__) && defined(__x86_64__)
        int64_t cell_jit = (int64_t)(0x1122334455667788ULL ^ (uint64_t)t ^ ((uint64_t)iter << 8));
        int64_t jv = jit_fn(args_interp[0], args_interp[1], &cell_jit, fuzz_vararg_cb);
        if (jv != ref_out[t] || cell_jit != ref_mem[t]) {
          fprintf(stderr, "JIT MISMATCH iter=%u mode=%d t=%d jv=%" PRId64 " ref=%" PRId64 " cell_jit=%" PRId64 " ref_mem=%" PRId64 "\n",
                  iter, (int)modes[mi], t, jv, ref_out[t], cell_jit, ref_mem[t]);
        }
        assert(jv == ref_out[t]);
        assert(cell_jit == ref_mem[t]);
#endif
      }
#if defined(__linux__) && defined(__x86_64__)
      assert(munmap((void *)jit_fn, jit_sz) == 0);
#endif
    }
    iter++;
  }

  free(base);
  free(work);
  printf("test_air_sched_fuzz: PASSED %u multi-block differential iterations in %llu ms\n",
         iter, (unsigned long long)(now_ms() - start_ms));
  return 0;
}
