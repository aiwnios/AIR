/* Jump-only e2k64 guest ABI. See e2k_bridge.h for its boundary with lcc.
 * The frame, locals and live-across-call saves are all software-managed.
 * Only the external gateway may issue native call/return operations. */
#include "private.h"
#include "air/e2k.h"
#include "e2k_alloc.h"
#include "e2k_bridge.h"
#include "e2k_sched.h"
#if AIR_EXPERIMENTAL_E2K_SSA
#include "e2k_ssa.h"
#endif
#if AIR_EXPERIMENTAL_E2K_UNROLL
#include "e2k_unroll.h"
#endif

/* Bound the scheduling graph on giant source blocks. A split is an order
 * barrier, never a new guest block or an additional register window. */
enum { REGION_BASE = 192, REGION = 512, GPR_LIMIT = 100, NO_REG = AIR_E2K_INVALID };

typedef enum { FIX_BRANCH, FIX_LABEL } FixKind;
typedef struct { FixKind kind; unsigned site, base, target; } Fix;
typedef enum { REF_DATA, REF_LABEL, REF_LINK, REF_CALL_IP } RefKind;
typedef struct { RefKind kind; unsigned id, base; int64_t addend; } Reference;

typedef struct {
  AirFunction *f;
  AirAllocation a;
  AirE2kPlan plan;
  AirE2kStats stats; /* Published only after all fixups succeed. */

  /* Offsets from the new guest SP. The logical frame (addressable by
   * AIR_FRAME_ADDR) must not overlap the private linkage or spill slots. */
  unsigned spill, saves, vars, homes, logical, frame_size, incoming;
  unsigned first, high, limit, iset, region_cap;
  unsigned scratch_idx, pred_idx, active_guard, spill_greg_mask, promoted_vars;

  AirE2kInsn region[REGION];
  Reference refs[REGION];
  unsigned n, link_base, link_site, branch_site;
#if AIR_EXPERIMENTAL_E2K_UNROLL
  unsigned unroll_body, ordered_guest_memory;
#endif
#if AIR_EXPERIMENTAL_E2K_PACKED
  unsigned packed_banks, packed_cursor;
#endif
  uint8_t *code;
  unsigned length, capacity, *block;
  Fix *fix;
  unsigned nfix, fixcap;
  AirRelocs relocs;
  unsigned relcap;
  int relocatable;
  const char *reason;
  unsigned line;
} Emitter;

#define U air_e2k_u5
#define IMM air_e2k_imm
#define REG air_e2k_reg
#define P air_e2k_pred
#define SP air_e2k_r(AIR_E2K_SP)
#define FP air_e2k_r(AIR_E2K_FP)
#define LINK air_e2k_r(AIR_E2K_LINK)
#define TAIL air_e2k_r(AIR_E2K_TAIL)
#define R0 air_e2k_r(0)
#define X air_e2k_r(13)
#define Y air_e2k_r(14)
#define Z air_e2k_r(15)

#if AIR_E2K_LINK_BYPASS
/* Allocate the full pool once. Mirror only when it costs no extra spill
 * or save. This includes mutable leaf variables and the memcpy scratch run. */
static int mirror(const Emitter *e) {
  return e->high <= GPR_LIMIT - 2;
}
#endif

/* Keep allocation and per-call bitsets dense. Put r24/r25 last in the
 * allocation order, not outside the pool. Under pressure those registers
 * hold ordinary values and the caller must reseed on return. */
static unsigned gpr(unsigned n) {
#if AIR_E2K_LINK_BYPASS
  if (n >= GPR_LIMIT - 2) n = AIR_E2K_MIRROR_LR + (n - (GPR_LIMIT - 2));
  else if (n >= AIR_E2K_MIRROR_LR) n += 2;
#endif
  return n < 64 ? air_e2k_r(n) : air_e2k_b(n - 64);
}

static unsigned window_high(const Emitter *e) {
#if AIR_E2K_LINK_BYPASS
  if (!mirror(e)) return GPR_LIMIT;
  /* Small leaves preserve the mirror, so cannot shrink it out of WD. */
  return e->high < AIR_E2K_MIRROR_LR ? AIR_E2K_MIRROR_FP + 1 : e->high + 2;
#else
  return e->high;
#endif
}

static int reject(Emitter *e, const char *why) {
  if (!e->reason) e->reason = why;
  return 0;
}

static void *reserve(void *old, unsigned *cap, unsigned need, size_t item) {
  unsigned n = *cap ? *cap : 16;
  while (n < need) {
    if (n > UINT_MAX / 2) return NULL;
    n *= 2;
  }
  if (n > SIZE_MAX / item) return NULL;
  void *p = realloc(old, n * item);
  if (p) *cap = n;
  return p;
}

static int append(Emitter *e, const AirE2kBundle *packet) {
  if (e->reason) return 0;
  if (e->capacity - e->length < AIR_E2K_BUNDLE_MAX && e->capacity < AIR_MAX_BYTES) {
    uint8_t *code = reserve(e->code, &e->capacity, e->length + AIR_E2K_BUNDLE_MAX, 1);
    if (!code) return reject(e, "e2k code allocation failed");
    e->code = code;
  }
  size_t n = air_e2k_pack(packet, e->code + e->length, e->capacity - e->length);
  if (!n) return reject(e, "invalid e2k packet or code size limit exceeded");
  if (e->f->e2k_stats) {
    unsigned used = 0;
    for (unsigned j = 0; j < 6; ++j) {
      unsigned hit = (packet->channels >> j) & 1;
      used += hit;
      e->stats.channels[j] += hit;
      e->stats.memory.loads += (packet->loads >> j) & 1;
      e->stats.memory.stores += (packet->stores >> j) & 1;
    }
    ++e->stats.packet_count;
    ++e->stats.occupancy[used];
    e->stats.alu_slots += used;
    e->stats.nop_cycles += packet->nops;
  }
  e->length += (unsigned)n;
  return 1;
}

/* MCSTBug 146897 depends on the loaded address, not the section offset.
 * Fall through the shortest sequence of empty wide instructions. */
static int align_target(Emitter *e) {
  size_t n = air_e2k_target_padding(e->f->e2k_code_page_offset + e->length);
  if (!n) return 1;
  if (n > AIR_MAX_BYTES - e->length) return reject(e, "e2k target padding exceeds code limit");
  if (e->capacity - e->length < n) {
    uint8_t *p = reserve(e->code, &e->capacity, e->length + (unsigned)n, 1);
    if (!p) return reject(e, "e2k alignment allocation failed");
    e->code = p;
  }
  if (!air_e2k_pad(e->code + e->length, n)) return reject(e, "unaligned e2k label");
  if (e->f->e2k_stats) {
    unsigned packets = ((unsigned)n + AIR_E2K_BUNDLE_MAX - 1) / AIR_E2K_BUNDLE_MAX;
    e->stats.padding_packets += packets;
    e->stats.padding_bytes += (unsigned)n;
    e->stats.packet_count += packets;
    e->stats.occupancy[0] += packets;
  }
  e->length += (unsigned)n;
  return 1;
}

static int fixup(Emitter *e, FixKind kind, unsigned site, unsigned base, unsigned target) {
  if (e->nfix == e->fixcap) {
    Fix *p = reserve(e->fix, &e->fixcap, e->nfix + 1, sizeof(*p));
    if (!p) return reject(e, "e2k label allocation failed");
    e->fix = p;
  }
  e->fix[e->nfix++] = (Fix){kind, site, base, target};
  return 1;
}

static int literal_site(Emitter *e, const Reference *r, unsigned site) {
  if (r->kind == REF_LINK) {
    e->link_site = site;
    return 1;
  }
  if (r->kind == REF_LABEL) return fixup(e, FIX_LABEL, site, r->base, r->id);
  if (!e->relocatable) return reject(e, "e2k data reference needs relocation output");
  if (e->relocs.count == e->relcap) {
    AirReloc *p = reserve(e->relocs.items, &e->relcap, (unsigned)e->relocs.count + 1,
                          sizeof(*p));
    if (!p) return reject(e, "e2k relocation allocation failed");
    e->relocs.items = p;
  }
  e->relocs.items[e->relocs.count++] =
    (AirReloc){AIR_RELOC_E2K_LITERAL64, site, r->id, r->addend, 8};
  return 1;
}

/* The scheduler may put the reference in any legal channel and co-issue a
 * control transfer with other operations. Bind sites only AFTER packing. */
static int flush(Emitter *e) {
  if (e->reason || !e->n) return !e->reason;
  AirE2kSchedule s = {0};
  if (!air_e2k_schedule_ex(e->region, e->n, e->iset, e->f->e2k_opt_flags, &s))
    return reject(e, "invalid or unschedulable e2k operation");
  int ok = 1;
  for (unsigned i = 0; i < s.count && ok; ++i) {
    const AirE2kPacket *p = &s.packets[i];
    unsigned off = e->length;
#if AIR_EXPERIMENTAL_E2K_PACKED
    if (e->f->e2k_stats && e->packed_banks) {
      unsigned qp=0,loads=0,stores=0;
      for (unsigned k=0;k<6;++k) {
        unsigned id=p->channel_to_op[k];
        if (id==AIR_E2K_NO_OP) continue;
        AirE2kOpcode op=e->region[id].op;
        qp+=op>=AIR_E2K_QPADDB && op<=AIR_E2K_QPSUBD;
        loads+=op==AIR_E2K_LDQP;
        stores+=op==AIR_E2K_STQP;
      }
      e->stats.packed_dual+=qp==2;
      if (loads>e->stats.packed_peak_loads) e->stats.packed_peak_loads=loads;
      if (stores>e->stats.packed_peak_stores) e->stats.packed_peak_stores=stores;
    }
#endif
    if ((p->prep != AIR_E2K_NO_OP && e->region[p->prep].control == AIR_E2K_PREP_DISP) ||
        (p->transfer != AIR_E2K_NO_OP && e->region[p->transfer].control == AIR_E2K_IBRANCH))
      e->branch_site = off;
    unsigned alc0 = p->channel_to_op[0];
    if (alc0 != AIR_E2K_NO_OP && e->region[alc0].op == AIR_E2K_RRD_IP &&
        e->refs[alc0].kind == REF_CALL_IP)
      e->link_base = off;
    for (unsigned j = 0; p->bundle.reloc && j < 6; ++j) {
      unsigned id = p->channel_to_op[j];
      if (id == AIR_E2K_NO_OP || e->region[id].src2.kind != 2) continue;
      unsigned d = (unsigned)air_e2k_literal_offset(&p->bundle, j);
      if (!d || !literal_site(e, &e->refs[id], off + d)) {
        ok = reject(e, "e2k literal placement failed");
        break;
      }
    }
    if (ok) ok = append(e, &p->bundle);
  }
  air_e2k_schedule_dispose(&s);
  e->n = 0;
  e->scratch_idx = 0;
  if (!e->active_guard) e->pred_idx = 0;
  return ok;
}

static void issue(Emitter *e, AirE2kInsn i) {
  if (e->reason || (e->n == e->region_cap && !flush(e))) return;
  if (e->active_guard && i.control == AIR_E2K_ALS && !i.condition) {
    /* Inside an if-converted arm: pure integer ALU writing a block-local temp
     * (never a store, load, FP op, or AirVar) can run speculatively (,sm)
     * without waiting on predicate latency or consuming CDS slots. Stores,
     * loads, FP ops and AirVar writes remain strictly hardware-predicated. */
    int is_mem = (i.op >= AIR_E2K_LDB && i.op <= AIR_E2K_STD);
    int is_fp = (i.op >= AIR_E2K_FADDS && i.op <= AIR_E2K_FDTOFS);
    int is_pure_int = !is_mem && !is_fp &&
                      !(i.op >= AIR_E2K_UDIVS && i.op <= AIR_E2K_SDIVD) &&
                      !(i.op >= AIR_E2K_CMPESB && i.op <= AIR_E2K_CMPANDEDB) &&
                      i.op != AIR_E2K_MERGES && i.op != AIR_E2K_MERGED &&
                      i.op != AIR_E2K_RRD_IP && i.op != AIR_E2K_GETSP &&
                      i.op != AIR_E2K_MOVTD;
    int writes_var = 0;
    if (is_pure_int && e->f->nvars && e->a.var_reg) {
      for (unsigned v = 0; v < e->f->nvars; ++v) {
        if (e->a.var_reg[v] >= 0 && gpr((unsigned)e->a.var_reg[v]) == i.dst) {
          writes_var = 1;
          break;
        }
      }
    }
    if (is_pure_int && !writes_var) i.speculative = 1;
    else i.condition = e->active_guard;
  }
  if (i.op == AIR_E2K_RRD_IP) e->refs[e->n].kind = REF_DATA;
  e->region[e->n++] = i;
}

static void alu(Emitter *e, AirE2kOpcode op, unsigned dst, unsigned a, AirE2kOperand b) {
  issue(e, (AirE2kInsn){.op=op, .dst=dst, .src1=a, .src2=b});
}

static void move(Emitter *e, unsigned dst, AirE2kOperand src) {
  if (src.kind || src.value != dst) alu(e, AIR_E2K_ADDD, dst, U(0), src);
}

/* Rotate intra-region scratch across signal-safe local globals %g18..%g25
 * (Linux 6.1 saves/restores %g16..%g31 around signal handlers; guest code
 * never invokes syscalls directly). Avoids false WAW/WAR on r13..r15. */
static unsigned pick_tmp(Emitter *e, unsigned fallback) {
  if (!(e->f->e2k_opt_flags & AIR_E2K_OPT_GREG_SPILL)) return fallback;
  return air_e2k_g(18u + (e->scratch_idx++ & 7u));
}

/* Rotate comparison predicates across %pred6..%pred21 when IFCONV is enabled
 * so up to 4 independent comparisons can co-issue in one VLIW packet without
 * serializing on %pred0 (kept clear of %pred0..5 and %pred31 reseed). */
static unsigned pick_pred(Emitter *e) {
  if (!(e->f->e2k_opt_flags & AIR_E2K_OPT_IFCONV)) return 0;
  return 6u + (e->pred_idx++ & 15u);
}

static unsigned invert_cond(unsigned cond) {
  return cond ^ (1u << 5);
}

static void merge(Emitter *e, unsigned dst, unsigned on_false, AirE2kOperand on_true,
                  unsigned condition) {
  issue(e, (AirE2kInsn){.op=AIR_E2K_MERGED, .dst=dst, .src1=on_false,
                         .src2=on_true, .condition=condition});
}

static void control(Emitter *e, AirE2kControl kind, unsigned ctpr,
                    AirE2kOperand target, unsigned condition) {
  issue(e, (AirE2kInsn){.control=kind, .dst=ctpr, .src2=target, .condition=condition});
}

static void reference(Emitter *e, unsigned dst, unsigned a, Reference ref) {
  alu(e, AIR_E2K_ADDD, dst, a, air_e2k_literal64(0));
  if (!e->reason) e->refs[e->n-1] = ref;
}

static void count_access(AirE2kAccesses *group, int load) {
  if (load) ++group->loads;
  else ++group->stores;
}

static void slot(Emitter *e, AirE2kAccesses *group, int load, unsigned reg, unsigned offset) {
  if (e->f->e2k_stats) count_access(group, load);
  issue(e, (AirE2kInsn){.op=load ? AIR_E2K_LDD : AIR_E2K_STD, .dst=reg,
                         .src1=SP, .src2=IMM(offset), .memory=1 + offset/8});
}

static int window(Emitter *e, int entry) {
  AirE2kBundle packet = {0};
  unsigned pairs = (window_high(e) + 1) / 2;
#if AIR_EXPERIMENTAL_E2K_PACKED
  /* A physical depth-zero NFX probe lost QP upper words when a minor
   * fault landed inside the live span, even without SETBN. Owning packed
   * windows preserve full registers; scalar frames retain canonical NFX. */
  unsigned nfx = !e->packed_banks;
#else
  unsigned nfx = 1;
#endif
  if (!air_e2k_setwd(&packet, pairs, nfx, 1) ||
      (pairs > 32 && !air_e2k_setbn(&packet, 32, pairs - 33, 0)))
    return reject(e, "invalid e2k guest window");
#if AIR_E2K_LINK_BYPASS
  if (mirror(e) && entry && e->plan.ncalls) {
    /* Publish both words before changing FP. No signal or stack walker
     * needs to inspect the mirror. Prologue arithmetic follows this packet,
     * so no intersecting load can immediately follow the stores (#123567). */
    if (!air_e2k_add(&packet, 2, AIR_E2K_STD, FP, SP, IMM(-16)) ||
        !air_e2k_add(&packet, 5, AIR_E2K_STD, LINK, SP, IMM(-8)))
      return reject(e, "invalid e2k mirrored frame header");
    ++e->stats.caller_fp.stores;
    ++e->stats.return_pc.stores;
  } else if (mirror(e) && !entry) {
    /* Native CALL clamps WD to twelve pairs and can trash both slots.
     * A same-scope task resume can also arrive with an unrelated pair.
     * The gate requests a refill via pred31. Only generated continuations
     * perform it, and they own a real, canonical frame at FP. */
    if (!air_e2k_add(&packet, 2, AIR_E2K_LDD, air_e2k_r(AIR_E2K_MIRROR_LR), FP, IMM(8)) ||
        !air_e2k_predicate(&packet, 2, AIR_E2K_RESEED, 0) ||
        !air_e2k_add(&packet, 5, AIR_E2K_LDD, air_e2k_r(AIR_E2K_MIRROR_FP), FP, IMM(0)) ||
        !air_e2k_predicate(&packet, 5, AIR_E2K_RESEED, 0))
      return reject(e, "invalid e2k linkage refill");
    ++e->stats.caller_fp.loads;
    ++e->stats.return_pc.loads;
  }
#endif
  /* Plain CT preserves other CTPRs. A leaf has no foreign call, so prepare
   * its software return while setting WD. Never use native RETURN here. */
  if (entry && !e->plan.ncalls && !air_e2k_movtd(&packet, 3, REG(LINK)))
    return reject(e, "e2k leaf return preparation failed");
  return append(e, &packet);
}

static uint64_t align16(uint64_t n) { return (n + 15) & ~UINT64_C(15); }

static int plan_frame(Emitter *e) {
  AirFunction *f = e->f;
  if (f->frame_size < 0 || f->extra_frame < 0 || f->neg_span < 0)
    return reject(e, "negative e2k frame extent");
  e->first = AIR_E2K_FIRST_TEMP;
  unsigned max_args = 0, saved = 0, first_call = f->nv;
  int logical = 0, reentry = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    reentry |= ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && !b->target) ||
                b->exit == AIR_SWITCH || b->exit == AIR_JMPI;
  }
  /* Fold frame displacements directly into memory operands. A dead
   * FRAME_ADDR is then free and consumes neither a GPR nor a spill. */
  air_fold_frame_addresses(f, &e->a);
  for (unsigned i = 0; i < f->nv; ++i) {
    if (!e->a.last[i]) continue;
    const AirValue *v = &f->v[i];
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      if (c->nargs > max_args) max_args = c->nargs;
    }
    if (air_e2k_call_site(f, v) && i < first_call) first_call = i;
    if (v->op == AIR_FRAME_ADDR) {
      logical = 1;
      if (e->a.spill[i] == AIR_FRAME_FOLDED) e->a.last[i] = 0;
    }
    if (v->op == AIR_ARG && (reentry || i >= f->block[0].end || i > first_call))
      saved |= 1u << (v->imm < 8 ? (unsigned)v->imm : AIR_E2K_TAIL);
    if (v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS || v->op == AIR_BITOP ||
        v->op == AIR_V128_BIN_MEM || v->op == AIR_MEMCMP_SMALL)
      if (e->first < 20) e->first = 20;
    if (v->op == AIR_MEMCPY_SMALL) e->first = 34;
#if AIR_EXPERIMENTAL_E2K_PACKED
    if (v->op == AIR_V128_ARITH_MEM) {
      if (e->iset < 5
         ) return reject(e, "quad-packed AIR requires independent E8C2 codegen");
      unsigned banks = f->e2k_packed_banks ? f->e2k_packed_banks : 1;
      if (banks != 1 && banks != 2 && banks != 4)
        return reject(e, "invalid quad-packed scratch bank count");
      e->packed_banks = banks;
      if (e->first < 16+4*banks) e->first = 16+4*banks;
    }
#endif
  }
  e->limit = (f->e2k_opt_flags & AIR_E2K_OPT_ALLOC_RR) ? AIR_E2K_GPRS : GPR_LIMIT;
#if AIR_E2K_LINK_BYPASS
  /* Legacy r24/r25 bypass remaps relative to GPR_LIMIT. */
  if (e->limit > GPR_LIMIT) e->limit = GPR_LIMIT;
#endif
  if (!air_e2k_allocate_ex(f, &e->a, e->first, e->limit, f->e2k_opt_flags, &e->plan))
    return reject(e, "e2k register allocation failed");
  e->incoming = e->plan.ncalls ? saved : 0;
  e->high = e->plan.high;
  e->spill_greg_mask = 0;
  e->promoted_vars = 0;
  if ((f->e2k_opt_flags & AIR_E2K_OPT_GREG_SPILL) && e->a.slots) {
    /* Identify call-free SSA spill slots (0..5) and place them in %g26..%g31
     * instead of stack DRAM. Native/guest calls may clobber %g26..%g31, so
     * any slot whose interval crosses a call stays in stack memory. */
    unsigned eligible = e->a.slots < 6 ? ((1u << e->a.slots) - 1u) : 0x3fu;
    for (unsigned k = 0; k < f->nb && eligible; ++k) {
      const AirBlock *b = &f->block[k];
      for (unsigned i = b->start; i < b->end && eligible; ++i) {
        int s = e->a.spill[i];
        if (s < 0 || s >= 6 || !(eligible & (1u << s))) continue;
        unsigned end = e->a.last[i] ? e->a.last[i] - 1 : i;
        for (unsigned j = i + 1; j < end && j < b->end; ++j) {
          if (e->a.last[j] && air_e2k_call_site(f, &f->v[j])) {
            eligible &= ~(1u << s);
            break;
          }
        }
      }
    }
    e->spill_greg_mask = eligible;
  }
  if (f->nvars) {
    e->a.var_reg = malloc(f->nvars * sizeof(*e->a.var_reg));
    e->a.var_slot = malloc(f->nvars * sizeof(*e->a.var_slot));
    if (!e->a.var_reg || !e->a.var_slot) return reject(e, "e2k variable allocation failed");
    for (unsigned i = 0; i < f->nvars; ++i) {
      e->a.var_reg[i] = -1;
      e->a.var_slot[i] = -1;
    }
    if (!e->plan.ncalls) {
      /* A leaf can keep mutable state in the unused end of its own pool. */
      for (unsigned i = 0; i < f->nvars; ++i) {
        if (e->high < e->limit) e->a.var_reg[i] = (int)e->high++;
        else e->a.var_slot[i] = (int)e->a.var_slots++;
      }
    } else if (f->e2k_opt_flags & AIR_E2K_OPT_GREG_SPILL) {
      /* Promote hot AirVars in non-leaf functions to GPRs when weighted uses
       * (6x inside backward-edge loops) outweigh call-site save/reload cost. */
      unsigned *weight = calloc(f->nvars, sizeof *weight);
      uint8_t *in_loop = calloc(f->nb ? f->nb : 1, 1);
      if (weight && in_loop) {
        for (unsigned k = 0; k < f->nb; ++k) {
          const AirBlock *b = &f->block[k];
          if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k) {
            for (unsigned j = b->target; j <= k; ++j) in_loop[j] = 1;
          }
        }
        for (unsigned k = 0; k < f->nb; ++k) {
          const AirBlock *b = &f->block[k];
          unsigned w = in_loop[k] ? 6u : 1u;
          for (unsigned i = b->start; i < b->end; ++i) {
            if (!e->a.last[i]) continue;
            const AirValue *v = &f->v[i];
            if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < f->nvars)
              weight[v->imm] += w;
          }
        }
        unsigned threshold = 2u * e->plan.ncalls;
        unsigned budget = 16u;
        for (unsigned i = 0; i < f->nvars; ++i) {
          if (e->promoted_vars < budget && e->high < e->limit && weight[i] > threshold) {
            e->a.var_reg[i] = (int)e->high++;
            e->a.var_slot[i] = (int)e->a.var_slots++;
            ++e->promoted_vars;
          } else {
            e->a.var_slot[i] = (int)e->a.var_slots++;
          }
        }
      } else {
        for (unsigned i = 0; i < f->nvars; ++i) e->a.var_slot[i] = (int)e->a.var_slots++;
      }
      free(weight);
      free(in_loop);
    } else {
      /* Across a call variables have stable homes, separate from SSA spills. */
      for (unsigned i = 0; i < f->nvars; ++i) e->a.var_slot[i] = (int)e->a.var_slots++;
    }
  }
  uint64_t spill = max_args > 8 ? (uint64_t)(max_args - 8) * 8 : 0;
  uint64_t saves = spill + (uint64_t)e->a.slots * 8;
  uint64_t vars = saves + e->plan.call_slots * 8;
  uint64_t homes = vars + (uint64_t)e->a.var_slots * 8;
  uint64_t size = align16(homes + (e->incoming ? 80 : 0));
  uint64_t base = size;
  if (logical) {
    base += align16((unsigned)f->frame_size);
    size = base + align16((unsigned)f->neg_span + 16) + align16((unsigned)f->extra_frame);
  }
  if (e->plan.ncalls) size += 16;
  if (size > INT_MAX) return reject(e, "e2k guest frame too large");
  e->spill = (unsigned)spill;
  e->saves = (unsigned)saves;
  e->vars = (unsigned)vars;
  e->homes = (unsigned)homes;
  e->logical = (unsigned)base;
  e->frame_size = (unsigned)size;
  return 1;
}

static int prologue(Emitter *e) {
  if (!window(e, 1)) return 0;
#if AIR_E2K_LINK_BYPASS
  if (mirror(e) && e->plan.ncalls) {
    move(e, air_e2k_r(AIR_E2K_MIRROR_LR), REG(LINK));
    move(e, air_e2k_r(AIR_E2K_MIRROR_FP), REG(FP));
    alu(e, AIR_E2K_SUBD, FP, SP, IMM(16));
    alu(e, AIR_E2K_SUBD, SP, SP, IMM(e->frame_size));
  } else
#endif
  {
    if (e->frame_size) alu(e, AIR_E2K_SUBD, SP, SP, IMM(e->frame_size));
    if (e->plan.ncalls) {
      slot(e, &e->stats.caller_fp, 0, FP, e->frame_size - 16);
      slot(e, &e->stats.return_pc, 0, LINK, e->frame_size - 8);
      alu(e, AIR_E2K_ADDD, FP, SP, IMM(e->frame_size - 16));
    }
  }
  for (unsigned i = 0; i <= AIR_E2K_TAIL; ++i)
    if (e->incoming & (1u << i)) slot(e, &e->stats.argument_homes, 0, gpr(i), e->homes + i*8);
  if (e->promoted_vars) {
    /* Clear promoted non-leaf AirVar GPRs so any early call-save stores
     * a tag-0 word (required for QEMU-e2k and clean on E8C2). */
    for (unsigned i = 0; i < e->f->nvars; ++i)
      if (e->a.var_reg[i] >= 0) move(e, gpr((unsigned)e->a.var_reg[i]), IMM(0));
  }
  return flush(e);
}

static AirE2kOperand read_value(Emitter *e, unsigned id, unsigned tmp) {
  const AirValue *v = &e->f->v[id];
  if (v->op == AIR_IMM) return IMM(v->imm);
  if (e->a.reg[id] >= 0) return REG(gpr((unsigned)e->a.reg[id]));
  if (e->a.spill[id] < 0) {
    reject(e, "missing e2k value location");
    return REG(tmp);
  }
  unsigned s = (unsigned)e->a.spill[id];
  if (s < 6 && (e->spill_greg_mask & (1u << s)))
    return REG(air_e2k_g(26u + s));
  slot(e, &e->stats.spills, 1, tmp, e->spill + s * 8);
  return REG(tmp);
}

static unsigned force(Emitter *e, AirE2kOperand x, unsigned tmp) {
  if (!x.kind) return (unsigned)x.value;
  move(e, tmp, x);
  return tmp;
}

static unsigned left(Emitter *e, AirE2kOperand x, unsigned tmp) {
  if (x.kind == 1 && x.value < 32) return U((unsigned)x.value);
  return force(e, x, tmp);
}

static void save(Emitter *e, unsigned id, unsigned result) {
  if (e->a.reg[id] >= 0) move(e, gpr((unsigned)e->a.reg[id]), REG(result));
  else if (e->a.spill[id] >= 0) {
    unsigned s = (unsigned)e->a.spill[id];
    if (s < 6 && (e->spill_greg_mask & (1u << s)))
      move(e, air_e2k_g(26u + s), REG(result));
    else
      slot(e, &e->stats.spills, 0, result, e->spill + s * 8);
  }
}

static unsigned ip(Emitter *e, unsigned dst) {
  if (!flush(e)) return 0;
  unsigned base = e->length;
  alu(e, AIR_E2K_RRD_IP, dst, 0, IMM(0));
  flush(e);
  return base;
}

/* Conservative estimate of minimum issue cycles in the current region
 * (accounting for 6-wide VLIW packing and multi-cycle load/FP/mul ops).
 * Prevents emitting DISP+CT (5-cycle prepare latency) on 1-cycle wide
 * regions where IBRANCH avoids idle nop stalls and speculative I-fetch. */
static unsigned estimate_region_cycles(const Emitter *e) {
  unsigned cycles = (e->n + 5u) / 6u;
  unsigned lat_bonus = 0;
  for (unsigned i = 0; i < e->n; ++i) {
    AirE2kOpcode op = e->region[i].op;
    if (e->region[i].control != AIR_E2K_ALS) continue;
    if (op >= AIR_E2K_LDB && op <= AIR_E2K_LDD) {
      if (lat_bonus < 3) lat_bonus = 3;
    } else if ((op >= AIR_E2K_MULS && op <= AIR_E2K_SDIVD) ||
               (op >= AIR_E2K_FADDS && op <= AIR_E2K_FDTOFS)) {
      if (lat_bonus < 4) lat_bonus = 4;
    }
  }
  return cycles + lat_bonus;
}

static int end_branch(Emitter *e, unsigned target, unsigned condition) {
  /* Give the hardware a prefetch lead when there is useful work to
   * overlap. A short region is smaller with the instant transfer. */
  e->branch_site = UINT_MAX;
  int ipd_opt = !!(e->f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY);
  int use_disp = ipd_opt
      ? (e->n >= 5 && e->n <= e->region_cap - 2 && estimate_region_cycles(e) >= 5)
      : (e->n >= 5 && e->n <= e->region_cap - 2);
  if (use_disp) {
    /* On conditional branches with IPD_POLICY, cap prefetch depth to ipd=1
     * (1x256B L1I line) instead of implicit ipd=3 (768B) to avoid L1I pollution. */
    uint8_t ipd = (ipd_opt && condition != AIR_E2K_ALWAYS) ? 2u /* ipd=1 */ : 0u;
    issue(e, (AirE2kInsn){.control=AIR_E2K_PREP_DISP, .dst=2, .src2=IMM(0), .ipd=ipd});
    control(e, AIR_E2K_CT, 2, IMM(0), condition);
  } else {
    control(e, AIR_E2K_IBRANCH, 0, IMM(0), condition);
  }
  return flush(e) && e->branch_site != UINT_MAX &&
         fixup(e, FIX_BRANCH, e->branch_site, e->branch_site, target);
}

static int finish(Emitter *e) {
  for (unsigned i = 0; i < e->nfix; ++i) {
    const Fix *f = &e->fix[i];
    int64_t delta = (int64_t)e->block[f->target] - f->base;
    if (f->kind == FIX_LABEL) air_e2k_write_literal64(e->code + f->site, (uint64_t)delta);
    else if (!air_e2k_patch_disp(e->code + f->site, e->length - f->site, delta))
      return reject(e, "e2k branch relocation failed");
  }
  return 1;
}

static int width_code(unsigned width) {
  switch (width) {
  case 1: return 0;
  case 2: return 1;
  case 4: return 2;
  case 8: return 3;
  default: return -1;
  }
}

static AirE2kOpcode memory_op(unsigned width, int store) {
  return (AirE2kOpcode)((store ? AIR_E2K_STB : AIR_E2K_LDB) + width_code(width));
}

static int extend(Emitter *e, unsigned dst, AirE2kOperand value, unsigned width, int sign) {
  int mode = width_code(width);
  if (mode < 0 || mode == 3) return reject(e, "invalid e2k extension width");
  if (value.kind == 1) value.value = (uint32_t)value.value;
  alu(e, AIR_E2K_SXT, dst, U((unsigned)mode + (sign ? 0 : 4)), value);
  return !e->reason;
}

static int memory(Emitter *e, const AirValue *v, unsigned d) {
  unsigned width = (unsigned)v->aux & 15;
  int store = v->op == AIR_STORE;
  if (width_code(width) < 0 || ((unsigned)v->aux & ~63u))
    return reject(e, "invalid e2k memory access width");
  unsigned base;
  AirE2kOperand displacement;
  if (e->f->v[v->a].op == AIR_FRAME_ADDR) {
    base = SP;
    if (e->f->e2k_stats) count_access(&e->stats.direct_frame, !store);
    displacement = IMM(e->logical + e->f->v[v->a].imm);
  } else {
    unsigned ta = pick_tmp(e, X);
    AirE2kOperand addr = read_value(e, v->a, ta);
    base = addr.kind ? U(0) : (unsigned)addr.value;
    displacement = addr.kind ? addr : IMM(0);
  }
  if (store) {
    unsigned tb = pick_tmp(e, Y);
    d = force(e, read_value(e, v->b, tb), tb);
  }
  /* Addressable frame storage is NOT a disjoint scheduler slot: any guest
   * pointer could be the same address. */
#if AIR_EXPERIMENTAL_E2K_UNROLL
  if (e->ordered_guest_memory)
    issue(e, (AirE2kInsn){.op=memory_op(width, store), .dst=d, .src1=base,
        .src2=displacement, .ordered_memory=1});
  else
#endif
    alu(e, memory_op(width, store), d, base, displacement);
  if (!store && width < 8 && (v->aux & 16)) return extend(e, d, REG(d), width, 1);
  return !e->reason;
}

static int data_address(Emitter *e, unsigned d, int index, int64_t addend, int load) {
  if (index < 0 || !e->relocatable)
    return reject(e, "e2k data reference needs valid id and relocation output");
  reference(e, d, U(0), (Reference){REF_DATA, (unsigned)index, 0, addend});
  if (load) alu(e, AIR_E2K_LDD, d, d, IMM(0));
  return !e->reason;
}

static int argument(Emitter *e, unsigned d, unsigned index) {
  unsigned r = index < 8 ? index : AIR_E2K_TAIL;
  unsigned src = gpr(r);
  if (e->incoming & (1u << r)) {
    slot(e, &e->stats.argument_homes, 1, d, e->homes + 8*r);
    src = d;
  }
  if (index < 8) move(e, d, REG(src));
  else alu(e, AIR_E2K_LDD, d, src, IMM((uint64_t)(index-8)*8));
  return !e->reason;
}

static void live_set(Emitter *e, const AirE2kCallLive *live, int load) {
  unsigned off = e->saves;
  for (unsigned r = e->first; r < e->high; ++r) {
    if (!(live->regs[r/64] & (UINT64_C(1) << (r%64)))) continue;
    slot(e, &e->stats.caller_saves, load, gpr(r), off);
    off += 8;
  }
  if (e->promoted_vars) {
    for (unsigned i = 0; i < e->f->nvars; ++i) {
      if (e->a.var_reg[i] < 0) continue;
      slot(e, &e->stats.variables, load, gpr((unsigned)e->a.var_reg[i]),
           e->vars + (unsigned)e->a.var_slot[i] * 8);
    }
  }
}

static int guest_call(Emitter *e, unsigned id, unsigned d, unsigned checked_address) {
  const AirValue *v = &e->f->v[id];
  const AirCall *call = v->op == AIR_CALL ? &e->f->calls[v->aux] : NULL;
  const AirE2kCallLive *live = air_e2k_call_live(&e->plan, id);
  if (!live) return reject(e, "e2k call has no allocation record");
  /* Get IP may co-issue with independent work. Its base and the private
   * literal's site are both bound AFTER packet formation; neither is an
   * offset in the unscheduled IR. One call consumes both before another
   * can be emitted in this region. */
  e->link_base = e->link_site = UINT_MAX;
  alu(e, AIR_E2K_RRD_IP, LINK, 0, IMM(0));
  if (e->reason) return 0;
  e->refs[e->n-1].kind = REF_CALL_IP;
  reference(e, LINK, LINK, (Reference){.kind=REF_LINK});
  AirE2kOperand target;
  if (!call) target = IMM(e->f->bc_fail_fn);
  else if (call->is_short) {
    if (!data_address(e, X, call->short_data_idx, 0, 1)) return 0;
    target = REG(X);
  } else target = read_value(e, v->a, X);
  uint8_t call_ipd = (!call && (e->f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY)) ? 1u /* ipd=0 */ : 0u;
  issue(e, (AirE2kInsn){.control=AIR_E2K_PREP_MOVTD, .dst=1, .src2=target, .ipd=call_ipd});
#if AIR_E2K_LINK_BYPASS
  /* A guest call preserves the pair unless the callee says otherwise. */
  if (mirror(e)) alu(e, AIR_E2K_CMPEDB, AIR_E2K_RESEED, U(0), IMM(1));
#endif
  live_set(e, live, 0);
  if (!call) {
    move(e, R0, REG(checked_address));
    move(e, gpr(1), IMM((unsigned)v->aux));
  } else {
    for (unsigned j = 0; j < call->nargs; ++j) {
      unsigned src = e->f->call_args[call->arg_start + j].val;
      AirE2kOperand value = read_value(e, src, Y);
      if (j < 8) move(e, gpr(j), value);
      else slot(e, &e->stats.outgoing_args, 0, force(e, value, Y), (j-8)*8);
    }
    if (call->nargs > 8) move(e, TAIL, REG(SP));
  }
  control(e, AIR_E2K_CT, 1, IMM(0), 0);
  if (!flush(e) || !align_target(e)) return 0;
  if (e->link_site == UINT_MAX || e->link_base == UINT_MAX)
    return reject(e, "missing e2k call continuation");
  air_e2k_write_literal64(e->code + e->link_site, e->length - e->link_base);
  if (!window(e, 0)) return 0;
  live_set(e, live, 1);
  if (call && e->a.last[id] > id + 1) move(e, d, REG(R0));
  return !e->reason;
}

static int local_branch(Emitter *e, unsigned condition, unsigned *site) {
  e->branch_site = UINT_MAX;
  control(e, AIR_E2K_IBRANCH, 0, IMM(0), condition);
  if (!flush(e) || e->branch_site == UINT_MAX) return 0;
  *site = e->branch_site;
  return 1;
}

static int patch_to_here(Emitter *e, unsigned site) {
  unsigned delta = e->length - site;
  return air_e2k_patch_disp(e->code + site, delta, delta) ||
         reject(e, "e2k local branch relocation failed");
}

static int bounds_check(Emitter *e, unsigned id) {
  const AirFunction *f = e->f;
  const AirValue *v = &f->v[id];
  if (!f->bc_fail_fn) return 1;
  if (v->aux <= 0 || !f->bc_span || !f->bc_shadow || (f->bc_fail_fn & 7) ||
      air_e2k_target_padding(f->bc_fail_fn))
    return reject(e, "invalid e2k bounds configuration");

  /* Unsigned subtraction covers both sides of the arena. End the packet
   * region here so no shadow access can issue on the outside path. */
  unsigned outside, within;
  unsigned addr = force(e, read_value(e, v->a, X), X);
  alu(e, AIR_E2K_SUBD, Y, addr, IMM(f->bc_base));
  alu(e, AIR_E2K_CMPBDB, 0, Y, IMM(f->bc_span));
  if (!local_branch(e, P(0, 1), &outside)) return 0;

  /* One signed shadow byte per granule: 0..8 valid bytes, negative for
   * poison. A straddling access needs exact verification by the reporter,
   * which can return normally. Save live values only on that cold path. */
  alu(e, AIR_E2K_SHRD, Z, Y, IMM(3));
  alu(e, AIR_E2K_ANDD, Y, Y, IMM(7));
  alu(e, AIR_E2K_LDB, Z, Z, IMM(f->bc_shadow));
  alu(e, AIR_E2K_ADDD, Y, Y, IMM((unsigned)v->aux));
  if (!extend(e, Z, REG(Z), 1, 1)) return 0;
  alu(e, AIR_E2K_CMPLEDB, 0, Y, REG(Z));
  return local_branch(e, P(0, 0), &within) &&
         guest_call(e, id, NO_REG, addr) && flush(e) && align_target(e) &&
         patch_to_here(e, outside) && patch_to_here(e, within);
}

/* Return a condition usable directly by CT, IBRANCH and MERGED. Predicates
 * are local to the current expression and never live across calls. */
static unsigned compare(Emitter *e, const AirValue *v) {
  unsigned pr = pick_pred(e);
  if (v->op == AIR_ZERO) {
    unsigned tx = pick_tmp(e, X);
    alu(e, AIR_E2K_CMPEDB, pr, U(0), read_value(e, v->a, tx));
    return P(pr, 0);
  }
  AirCc cc = (AirCc)v->aux;
  unsigned a = v->a, b = v->b;
  int fp = v->op == AIR_FCMP;
  int single = e->f->v[a].type == AIR_F32;
  int swap = cc == AIR_CC_SGT || cc == AIR_CC_SGE || cc == AIR_CC_UGT || cc == AIR_CC_UGE;
  if ((cc == AIR_CC_EQ || cc == AIR_CC_NE) && e->f->v[a].op == AIR_IMM) swap = 1;
  if (swap) { unsigned t = a; a = b; b = t; }
  unsigned tx = pick_tmp(e, X), ty = pick_tmp(e, Y);
  unsigned lhs = left(e, read_value(e, a, tx), tx);
  AirE2kOperand rhs = read_value(e, b, ty);
  AirE2kOpcode op;
  if (fp) {
    /* Swapping > and >=, rather than inverting <= and <, preserves
     * unordered comparisons. NEQ is true for NaNs. */
    switch (cc) {
    case AIR_CC_EQ: op = single ? AIR_E2K_FCMPEQSB : AIR_E2K_FCMPEQDB; break;
    case AIR_CC_NE: op = single ? AIR_E2K_FCMPNEQSB : AIR_E2K_FCMPNEQDB; break;
    case AIR_CC_SLT: case AIR_CC_SGT:
      op = single ? AIR_E2K_FCMPLTSB : AIR_E2K_FCMPLTDB; break;
    default: op = single ? AIR_E2K_FCMPLESB : AIR_E2K_FCMPLEDB; break;
    }
  } else {
    switch (cc) {
    case AIR_CC_EQ: case AIR_CC_NE: op = AIR_E2K_CMPEDB; break;
    case AIR_CC_SLT: case AIR_CC_SGT: op = AIR_E2K_CMPLDB; break;
    case AIR_CC_SLE: case AIR_CC_SGE: op = AIR_E2K_CMPLEDB; break;
    case AIR_CC_ULT: case AIR_CC_UGT: op = AIR_E2K_CMPBDB; break;
    default: op = AIR_E2K_CMPBEDB; break;
    }
  }
  alu(e, op, pr, lhs, rhs);
  return P(pr, !fp && cc == AIR_CC_NE);
}

static int binary(Emitter *e, const AirValue *v, unsigned d) {
  int single = v->type == AIR_F32;
  AirE2kOpcode op;
  switch (v->op) {
  case AIR_ADD: op = AIR_E2K_ADDD; break;
  case AIR_SUB: op = AIR_E2K_SUBD; break;
  case AIR_MUL: op = AIR_E2K_MULD; break;
  case AIR_UMULHI: op = AIR_E2K_UMULHD; break;
  case AIR_SDIV: case AIR_SMOD: op = AIR_E2K_SDIVD; break;
  case AIR_UDIV: case AIR_UMOD: op = AIR_E2K_UDIVD; break;
  case AIR_AND: op = AIR_E2K_ANDD; break;
  case AIR_OR: op = AIR_E2K_ORD; break;
  case AIR_XOR: op = AIR_E2K_XORD; break;
  case AIR_SHL: op = AIR_E2K_SHLD; break;
  case AIR_SHR: op = AIR_E2K_SHRD; break;
  case AIR_SAR: op = AIR_E2K_SARD; break;
  case AIR_FADD: op = single ? AIR_E2K_FADDS : AIR_E2K_FADDD; break;
  case AIR_FSUB: op = single ? AIR_E2K_FSUBS : AIR_E2K_FSUBD; break;
  case AIR_FMUL: op = single ? AIR_E2K_FMULS : AIR_E2K_FMULD; break;
  case AIR_FDIV: op = single ? AIR_E2K_FDIVS : AIR_E2K_FDIVD; break;
  default: return reject(e, "unsupported e2k binary operation");
  }
  unsigned a = v->a, b = v->b;
  if (e->f->v[a].op == AIR_IMM && e->f->v[a].imm >= 32 &&
      (v->op == AIR_ADD || v->op == AIR_MUL || v->op == AIR_UMULHI ||
       v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR)) {
    a = v->b; b = v->a;
  }
  unsigned tx = pick_tmp(e, X), ty = pick_tmp(e, Y);
  unsigned lhs = left(e, read_value(e, a, tx), tx);
  AirE2kOperand rhs = read_value(e, b, ty);
  if (v->op == AIR_SMOD || v->op == AIR_UMOD) {
    /* SMODX and UMODX are 64-by-32, not general 64-bit remainder. */
    unsigned tz = pick_tmp(e, Z);
    alu(e, op, tz, lhs, rhs);
    alu(e, AIR_E2K_MULD, tz, tz, rhs);
    alu(e, AIR_E2K_SUBD, d, lhs, REG(tz));
  } else alu(e, op, d, lhs, rhs);
  return !e->reason;
}

static int floating(Emitter *e, const AirValue *v, unsigned d) {
  AirE2kOperand value = read_value(e, v->a, X);
  int single = v->type == AIR_F32;
  switch (v->op) {
  case AIR_FNEG: case AIR_FABS: {
    uint64_t sign = UINT64_C(1) << (single ? 31 : 63);
    unsigned a = left(e, value, X);
    if (v->op == AIR_FNEG) alu(e, AIR_E2K_XORD, d, a, IMM(sign));
    else alu(e, AIR_E2K_ANDD, d, a, IMM(sign-1));
    break;
  }
  case AIR_FSQRT:
    if (single) alu(e, AIR_E2K_FSQRTS, d, 0, value);
    else {
      unsigned src = force(e, value, X);
      alu(e, AIR_E2K_FSQRTID, Y, 0, REG(src));
      alu(e, AIR_E2K_FSQRTTD, d, src, REG(Y));
    }
    break;
  case AIR_FCONVERT:
    alu(e, single ? AIR_E2K_FDTOFS : AIR_E2K_FSTOFD, d, 0, value);
    break;
  case AIR_I2F:
    alu(e, single ? AIR_E2K_IDTOFS : AIR_E2K_IDTOFD, d, 0, value);
    break;
  case AIR_U2F: {
    /* For the unsigned upper half, halve with a sticky low bit and
     * double after conversion. No double rounding through f64 for f32. */
    unsigned src = force(e, value, X);
    alu(e, AIR_E2K_CMPLDB, 1, src, IMM(0));
    alu(e, AIR_E2K_SHRD, Y, src, IMM(1));
    alu(e, AIR_E2K_ANDD, Z, src, IMM(1));
    alu(e, AIR_E2K_ORD, Y, Y, REG(Z));
    merge(e, Y, src, REG(Y), P(1, 0));
    alu(e, single ? AIR_E2K_IDTOFS : AIR_E2K_IDTOFD, d, 0, REG(Y));
    issue(e, (AirE2kInsn){.op=single ? AIR_E2K_FADDS : AIR_E2K_FADDD,
                           .dst=d, .src1=d, .src2=REG(d), .condition=P(1, 0)});
    break;
  }
  case AIR_F2I: case AIR_F2U: {
    /* Truncating conversion returns INT64_MIN for invalid inputs.
     * AIR requires saturation and zero for NaNs, including negative NaNs. */
    single = e->f->v[v->a].type == AIR_F32;
    unsigned src = force(e, value, X);
    AirE2kOpcode lt = single ? AIR_E2K_FCMPLTSB : AIR_E2K_FCMPLTDB;
    AirE2kOpcode cvt = single ? AIR_E2K_FSTOIDTR : AIR_E2K_FDTOIDTR;
    uint64_t two63 = single ? UINT64_C(0x5f000000) : UINT64_C(0x43e0000000000000);
    uint64_t two64 = single ? UINT64_C(0x5f800000) : UINT64_C(0x43f0000000000000);
    alu(e, lt, 2, src, IMM(two63));
    if (v->op == AIR_F2I) {
      alu(e, single ? AIR_E2K_FCMPUODSB : AIR_E2K_FCMPUODDB, 1, src, REG(src));
      alu(e, cvt, d, 0, REG(src));
      merge(e, d, d, IMM(INT64_MAX), P(2, 1));
      merge(e, d, d, IMM(0), P(1, 0));
    } else {
      alu(e, lt, 1, U(0), REG(src));
      alu(e, lt, 3, src, IMM(two64));
      alu(e, single ? AIR_E2K_FSUBS : AIR_E2K_FSUBD, Y, src, IMM(two63));
      merge(e, Y, Y, REG(src), P(2, 0));
      alu(e, cvt, d, 0, REG(Y));
      issue(e, (AirE2kInsn){.op=AIR_E2K_XORD, .dst=d, .src1=d,
                             .src2=IMM(UINT64_C(1)<<63), .condition=P(2, 1)});
      merge(e, d, d, IMM(UINT64_MAX), P(3, 1));
      merge(e, d, d, IMM(0), P(1, 1));
    }
    break;
  }
  default: return reject(e, "unsupported e2k floating operation");
  }
  return !e->reason;
}

/* Lock-wait and wait-unlock are indivisible scheduling regions. An
 * intervening spill, unrelated load, or abandoned lock is incorrect.
 * Use the lcc v3 timings plus glibc's real nop at the retry head
 * (relcc2 spec/abi/atomics.md, MCSTBug 163716). */
static int locked(Emitter *e, unsigned width, unsigned addr, unsigned rhs,
                  AirE2kOpcode op, unsigned replacement) {
  unsigned old = gpr(16), updated = gpr(17);
  int cas = replacement != NO_REG;
  AirE2kBundle packet = {0};
  if (!flush(e) || !align_target(e)) return 0;
  unsigned retry = e->length;
  if (!air_e2k_nop(&packet, 1) || !append(e, &packet)) return 0;
  packet = (AirE2kBundle){0};
  if (!air_e2k_lock(&packet, memory_op(width, 0), old, addr, cas ? 2 : 4) ||
      !append(e, &packet)) return reject(e, "e2k lock packet failed");
  packet = (AirE2kBundle){0};
  if (cas) {
    if (!air_e2k_add(&packet, 0, AIR_E2K_CMPEDB, 5, old, REG(rhs)) ||
        !air_e2k_nop(&packet, 1) || !append(e, &packet)) return 0;
    packet = (AirE2kBundle){0};
    /* End the lock even on mismatch by storing back the old value. */
    if (!air_e2k_merge(&packet, 0, AIR_E2K_MERGED, updated, old, REG(replacement), 5, 0))
      return reject(e, "e2k compare-exchange merge failed");
  } else if (!air_e2k_add(&packet, 0, op, updated, old, REG(rhs)))
    return reject(e, "e2k locked operation failed");
  if (!append(e, &packet)) return 0;
  packet = (AirE2kBundle){0};
  if (!air_e2k_unlock(&packet, memory_op(width, 1), updated, addr,
                      (int64_t)retry - e->length) || !append(e, &packet))
    return reject(e, "e2k unlock packet failed");
  /* Keep a real instruction between the store and any subsequent load. */
  return append(e, &(AirE2kBundle){0});
}

static int atomic_value(Emitter *e, const AirValue *v, unsigned d) {
  static const AirE2kOpcode rmw[] = {
    AIR_E2K_ADDD, AIR_E2K_SUBD, AIR_E2K_ANDD, AIR_E2K_ORD, AIR_E2K_XORD
  };
  unsigned width = (unsigned)v->aux & 15, k = ((unsigned)v->aux >> 4) & 15;
  if (width_code(width) < 0 || k >= AIR_ARRAY_COUNT(rmw) || ((unsigned)v->aux >> 9))
    return reject(e, "invalid e2k atomic descriptor");
  unsigned addr = force(e, read_value(e, v->a, X), X);
  unsigned rhs = force(e, read_value(e, v->b, Y), Y), replacement = NO_REG;
  if (v->op == AIR_ATOMIC_CAS) {
    replacement = force(e, read_value(e, v->c, Z), Z);
    if (width < 8) {
      if (!extend(e, Y, REG(rhs), width, 0)) return 0;
      rhs = Y;
    }
  }
  if (!locked(e, width, addr, rhs, rmw[k], replacement)) return 0;
  if (width < 8 && (v->aux & 256)) return extend(e, d, REG(gpr(16)), width, 1);
  move(e, d, REG(gpr(16)));
  return !e->reason;
}

static int bitop(Emitter *e, const AirValue *v, unsigned d) {
  static const AirE2kOpcode kinds[] = {
    AIR_E2K_ANDD, AIR_E2K_ORD, AIR_E2K_ANDND, AIR_E2K_XORD
  };
  if ((unsigned)v->aux > 7) return reject(e, "invalid e2k bit operation");
  unsigned op = (unsigned)v->aux >> 1;
  unsigned addr = force(e, read_value(e, v->a, X), X);
  unsigned bit = force(e, read_value(e, v->b, Y), Y);
  unsigned old = gpr(16), updated = gpr(17), mask = gpr(18);
  /* Byte addressing makes both negative offsets and narrow objects safe. */
  alu(e, AIR_E2K_SARD, Z, bit, IMM(3));
  alu(e, AIR_E2K_ADDD, X, addr, REG(Z));
  alu(e, AIR_E2K_ANDD, Y, bit, IMM(7));
  alu(e, AIR_E2K_SHLD, mask, U(1), REG(Y));
  if (op && (v->aux & 1)) {
    if (!locked(e, 1, X, mask, kinds[op], NO_REG)) return 0;
  } else {
    alu(e, AIR_E2K_LDB, old, X, IMM(0));
    if (op) {
      alu(e, kinds[op], updated, old, REG(mask));
      alu(e, AIR_E2K_STB, updated, X, IMM(0));
    }
  }
  alu(e, AIR_E2K_CMPANDEDB, 0, old, REG(mask));
  merge(e, d, U(0), IMM(1), P(0, 1));
  return !e->reason;
}

static unsigned chunk(unsigned n) {
  return n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 1;
}

/* Snapshot every byte before the first write, even on overlapping
 * memcpy_small or v128_bin_mem operands. The largest copy needs 18
 * registers (15 doublewords and a 4/2/1 tail), not 128 byte loads. */
static int small_memory(Emitter *e, const AirValue *v, unsigned d) {
  int vector = v->op == AIR_V128_BIN_MEM;
  if (!vector && (!v->imm || v->imm > 128))
    return reject(e, "invalid e2k small memory length");
  unsigned n = vector ? 16 : (unsigned)v->imm;
  unsigned a = force(e, read_value(e, v->a, X), X);
  unsigned b = NO_REG;
  if (v->op != AIR_MEMSET_SMALL) b = force(e, read_value(e, v->b, Y), Y);
  if (vector) {
    static const AirE2kOpcode ops[] = {AIR_E2K_ANDD, AIR_E2K_ORD, AIR_E2K_XORD};
    unsigned c = force(e, read_value(e, v->c, Z), Z);
    for (unsigned i = 0; i < 2; ++i) {
      alu(e, AIR_E2K_LDD, gpr(16+i), b, IMM(i*8));
      alu(e, AIR_E2K_LDD, gpr(18+i), c, IMM(i*8));
      alu(e, ops[v->aux], gpr(16+i), gpr(16+i), REG(gpr(18+i)));
    }
  } else if (v->op == AIR_MEMSET_SMALL) {
    if ((unsigned)v->aux > 255) return reject(e, "invalid e2k fill byte");
    move(e, Y, IMM((unsigned)v->aux * UINT64_C(0x0101010101010101)));
  } else {
    unsigned src = 16;
    for (unsigned i = 0; i < n;) {
      unsigned width = chunk(n - i);
      alu(e, memory_op(width, 0), gpr(src), b, IMM(i));
      if (v->op == AIR_MEMCMP_SMALL) {
        alu(e, memory_op(width, 0), gpr(17), a, IMM(i));
        alu(e, AIR_E2K_XORD, gpr(18), gpr(16), REG(gpr(17)));
        alu(e, AIR_E2K_ORD, gpr(19), i ? gpr(19) : U(0), REG(gpr(18)));
      } else ++src;
      i += width;
    }
    if (v->op == AIR_MEMCMP_SMALL) {
      alu(e, AIR_E2K_CMPEDB, 0, gpr(19), IMM(0));
      merge(e, d, U(0), IMM(1), P(0, 1));
      return !e->reason;
    }
  }
  unsigned src = 16;
  for (unsigned i = 0; i < n;) {
    unsigned width = chunk(n - i);
    alu(e, memory_op(width, 1), v->op == AIR_MEMSET_SMALL ? Y : gpr(src++), a, IMM(i));
    i += width;
  }
  move(e, d, REG(a));
  return !e->reason;
}

#if AIR_EXPERIMENTAL_E2K_PACKED
/* Only the implementation owns 128-bit words. Both input snapshots are
 * complete before the first output write, so exact, partial and cross-pack
 * overlap has the same order as the AIR operation. No upper value lives
 * across an AIR result, call, return, safepoint or scheduler region. */
static int packed_memory(Emitter *e, const AirValue *v, unsigned d) {
  static const AirE2kOpcode op[] = {
    AIR_E2K_QPADDB,AIR_E2K_QPADDH,AIR_E2K_QPADDW,AIR_E2K_QPADDD,
    AIR_E2K_QPSUBB,AIR_E2K_QPSUBH,AIR_E2K_QPSUBW,AIR_E2K_QPSUBD
  };
  if (air_e2k_qp_burst(v->imm)) {
    /* Groups are admitted only from a proved local frame. Start and end a
     * private scheduling region: arbitrary memory, bounds/exception
     * machinery and opaque effects must not bypass these smaller domains.
     * Within one group both input loads feed its store; across groups the
     * writable slices are disjoint, including the exact-in-place case. */
    if (!e->f->e2k_packed_private || !flush(e))
      return reject(e, "unproved independent quad-packed frame");
    unsigned a=force(e,read_value(e,v->a,X),X);
    unsigned b=force(e,read_value(e,v->b,Y),Y);
    unsigned c=force(e,read_value(e,v->c,Z),Z);
    unsigned count=(unsigned)v->imm/16;
    for (unsigned j=0;j<count;++j) {
      unsigned bank=16+4*(j&(e->packed_banks-1));
      unsigned q0=gpr(bank),q1=gpr(bank+1);
      unsigned id=64+j; /* Same slice for its two inputs and output. */
      issue(e,(AirE2kInsn){.op=AIR_E2K_LDQP,.dst=q0,.src1=b,.src2=IMM(j*16),.memory=id});
      issue(e,(AirE2kInsn){.op=AIR_E2K_LDQP,.dst=q1,.src1=c,.src2=IMM(j*16),.memory=id});
      alu(e,op[v->aux],q0,q0,REG(q1));
      issue(e,(AirE2kInsn){.op=AIR_E2K_STQP,.dst=q0,.src1=a,.src2=IMM(j*16),.memory=id});
    }
    e->stats.packed_alu+=count;
    if (count>e->stats.packed_bulk) e->stats.packed_bulk=count;
    e->stats.packed_quad_loads+=2*count;
    e->stats.packed_quad_stores+=count;
    move(e,d,REG(a));
    return flush(e);
  }
  /* At most three reloads and three immediate moves, ten operations and
   * one scalar move. Keep all QP dependencies in one scheduling graph. */
  if (e->n > e->region_cap-17 && !flush(e)) return 0;
  unsigned a = force(e,read_value(e,v->a,X),X);
  unsigned b = force(e,read_value(e,v->b,Y),Y);
  unsigned c = force(e,read_value(e,v->c,Z),Z);
  unsigned bank = 16 + 4*(e->packed_cursor++ & (e->packed_banks-1));
  unsigned q0=gpr(bank), q1=gpr(bank+1);
  if (v->imm == 16) {
    /* Aligned whole-vector accesses can use the ISA's native LSU code. */
    alu(e,AIR_E2K_LDQP,q0,b,IMM(0));
    alu(e,AIR_E2K_LDQP,q1,c,IMM(0));
    alu(e,op[v->aux],q0,q0,REG(q1));
    alu(e,AIR_E2K_STQP,q0,a,IMM(0));
    e->stats.packed_quad_loads += 2;
    e->stats.packed_quad_stores += 1;
  } else {
    /* Use the same unaligned ordinary doubleword accesses as the AIR
     * v128 bitwise lowering. qppackdl(low = src2, high = src1). */
    unsigned hi0=gpr(bank+2), hi1=gpr(bank+3);
    alu(e,AIR_E2K_LDD,q0,b,IMM(0));
    alu(e,AIR_E2K_LDD,hi0,b,IMM(8));
    alu(e,AIR_E2K_LDD,q1,c,IMM(0));
    alu(e,AIR_E2K_LDD,hi1,c,IMM(8));
    alu(e,AIR_E2K_QPPACKDL,q0,hi0,REG(q0));
    alu(e,AIR_E2K_QPPACKDL,q1,hi1,REG(q1));
    alu(e,op[v->aux],q0,q0,REG(q1));
    alu(e,AIR_E2K_QPSWITCHD,q1,0,REG(q0));
    alu(e,AIR_E2K_STD,q0,a,IMM(0));
    alu(e,AIR_E2K_STD,q1,a,IMM(8));
  }
  ++e->stats.packed_alu;
  move(e,d,REG(a));
  return !e->reason;
}
#endif

static int value(Emitter *e, unsigned id, unsigned block_end, unsigned *condition, int fuse) {
  const AirValue *v = &e->f->v[id];
  unsigned d = e->a.reg[id] < 0 ? pick_tmp(e, Z) : gpr((unsigned)e->a.reg[id]);
  AirE2kOperand a;
  switch (v->op) {
  case AIR_NOP: case AIR_IMM: return 1;
  case AIR_ARG:
    if (!e->plan.ncalls && v->imm < 8 && v->type != AIR_F32) {
      /* No instruction clobbers the argument bank until the final move
       * to r0. Aliasing a read-only argument needs no actual GPR copy. */
      e->a.reg[id] = (int)v->imm;
      return 1;
    }
    if (!argument(e, d, (unsigned)v->imm)) return 0;
    break;
  case AIR_COPY: case AIR_BITCAST_F2I: case AIR_BITCAST_I2F:
    move(e, d, read_value(e, v->a, pick_tmp(e, X)));
    break;
  case AIR_VGET:
    if (e->a.var_reg[v->imm] >= 0) {
      if ((e->f->e2k_opt_flags & AIR_E2K_OPT_GREG_SPILL) &&
          e->a.reg[id] >= 0 && v->type != AIR_F32) {
        /* Zero-copy alias when the AirVar is not overwritten and no call
         * intervenes before this VGET's last use in the block. */
        unsigned end = e->a.last[id] < block_end ? e->a.last[id] : block_end;
        int stable = 1;
        for (unsigned j = id + 1; j < end; ++j) {
          if (!e->a.last[j]) continue;
          const AirValue *u = &e->f->v[j];
          if ((u->op == AIR_VSET && u->imm == v->imm) || air_e2k_call_site(e->f, u)) {
            stable = 0;
            break;
          }
        }
        if (stable) {
          e->a.reg[id] = e->a.var_reg[v->imm];
          return 1;
        }
      }
      move(e, d, REG(gpr((unsigned)e->a.var_reg[v->imm])));
    } else slot(e, &e->stats.variables, 1, d, e->vars + (unsigned)e->a.var_slot[v->imm]*8);
    break;
  case AIR_VSET:
    a = read_value(e, v->a, pick_tmp(e, X));
    if (e->a.var_reg[v->imm] >= 0)
      move(e, gpr((unsigned)e->a.var_reg[v->imm]), a);
    else {
      unsigned tx = pick_tmp(e, X);
      slot(e, &e->stats.variables, 0, force(e, a, tx), e->vars + (unsigned)e->a.var_slot[v->imm]*8);
    }
    if (e->a.last[id] > id + 1) move(e, d, a);
    break;
  case AIR_FRAME_ADDR:
    alu(e, AIR_E2K_ADDD, d, SP, IMM(e->logical + v->imm));
    break;
  case AIR_DATA_ADDR: case AIR_SHORT_ADDR:
    if (!data_address(e, d, v->aux, (int64_t)v->imm, v->op == AIR_SHORT_ADDR)) return 0;
    break;
  case AIR_LADDR: {
    unsigned base = ip(e, d);
    reference(e, d, d, (Reference){REF_LABEL, (unsigned)v->aux, base, 0});
    break;
  }
  case AIR_SEG_LOAD:
    if (v->imm == AIR_E2K_T_FS) move(e, d, REG(air_e2k_g(AIR_E2K_FS)));
    else if (v->imm == AIR_E2K_T_GS) move(e, d, REG(air_e2k_g(AIR_E2K_GS)));
    else return reject(e, "e2k only exposes HolyC Fs/Gs TLS slots");
    break;
  case AIR_LOAD: case AIR_STORE:
    if (!memory(e, v, d)) return 0;
    if (v->op == AIR_STORE) return 1;
    break;
  case AIR_ATOMIC_RMW: case AIR_ATOMIC_CAS:
    if (!atomic_value(e, v, d)) return 0;
    break;
  case AIR_BITOP:
    if (!bitop(e, v, d)) return 0;
    break;
  case AIR_MEMSET_SMALL: case AIR_MEMCPY_SMALL: case AIR_MEMCMP_SMALL: case AIR_V128_BIN_MEM:
    if (!small_memory(e, v, d)) return 0;
    break;
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
    if (!packed_memory(e,v,d)) return 0;
    break;
#endif
  case AIR_CALL:
    if (!guest_call(e, id, d, NO_REG)) return 0;
    break;
  case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    if (!binary(e, v, d)) return 0;
    break;
  case AIR_SEXT: case AIR_ZEXT:
    if (!extend(e, d, read_value(e, v->a, X), (unsigned)v->aux, v->op == AIR_SEXT)) return 0;
    break;
  case AIR_NEG: case AIR_BNOT:
    alu(e, v->op == AIR_NEG ? AIR_E2K_SUBD : AIR_E2K_ORND,
        d, U(0), read_value(e, v->a, X));
    break;
  case AIR_ZERO: case AIR_ICMP: case AIR_FCMP: {
    unsigned p = compare(e, v);
    if (fuse) {
      *condition = p;
      return !e->reason;
    }
    merge(e, d, U(0), IMM(1), p);
    break;
  }
  case AIR_SELECT: {
    unsigned p = *condition;
    *condition = 0;
    if (!p) {
      unsigned pr = pick_pred(e);
      alu(e, AIR_E2K_CMPEDB, pr, U(0), read_value(e, v->a, pick_tmp(e, X)));
      p = P(pr, 1);
    }
    unsigned tx = pick_tmp(e, X), ty = pick_tmp(e, Y);
    unsigned on_false = left(e, read_value(e, v->c, tx), tx);
    merge(e, d, on_false, read_value(e, v->b, ty), p);
    break;
  }
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCONVERT:
  case AIR_I2F: case AIR_U2F: case AIR_F2I: case AIR_F2U:
    if (!floating(e, v, d)) return 0;
    break;
  case AIR_BOUNDS_CHECK:
    return bounds_check(e, id);
  default: return reject(e, "unsupported AIR operation on e2k");
  }
  /* The FP unit preserves the upper half even with WD.dbl=1. Keep AIR
   * word carriers canonical for bitcasts, memory, and ABI crossings. */
  if (v->type == AIR_F32 && !extend(e, d, REG(d), 4, 0)) return 0;
  save(e, id, d);
  return !e->reason;
}

/* Intervals are disjoint in signed-key order. Split larger lists at the
 * median and test each interval via unsigned subtraction; neither long
 * ranges nor sparse switches require a giant jump table. */
static int switch_tree(Emitter *e, unsigned selector, unsigned start,
                       unsigned count, unsigned otherwise) {
  const AirSwitchCase *cases = e->f->switch_cases;
  if (count > 4) {
    unsigned mid = count / 2;
    alu(e, AIR_E2K_CMPLDB, 0, selector, IMM(cases[start + mid].key));
    unsigned split;
    if (!local_branch(e, P(0, 0), &split) ||
        !switch_tree(e, selector, start + mid, count - mid, otherwise) ||
        !align_target(e) || !patch_to_here(e, split)) return 0;
    return switch_tree(e, selector, start, mid, otherwise);
  }
  for (unsigned j = 0; j < count; ++j) {
    const AirSwitchCase *c = &cases[start + j];
    if (c->span) {
      alu(e, AIR_E2K_SUBD, Y, selector, IMM(c->key));
      alu(e, AIR_E2K_CMPBEDB, 0, Y, IMM(c->span));
    } else alu(e, AIR_E2K_CMPEDB, 0, selector, IMM(c->key));
    if (!end_branch(e, c->block, P(0, 0))) return 0;
  }
  return end_branch(e, otherwise, AIR_E2K_ALWAYS);
}

static int exit_block(Emitter *e, const AirBlock *b, unsigned condition, int prepared) {
  switch (b->exit) {
  case AIR_NEXT: return flush(e);
  case AIR_RET:
    ++e->stats.return_sites;
    if (e->plan.ncalls) {
#if AIR_E2K_LINK_BYPASS
      if (mirror(e)) {
        /* Source the branch from a GPR before fetching the NEXT frame.
         * The entry FP is allowed to be null or a foreign profiling token.
         * At that boundary select this activation's readable sentinel first;
         * never speculatively dereference the external value. */
        unsigned lr = air_e2k_r(AIR_E2K_MIRROR_LR), fp = air_e2k_r(AIR_E2K_MIRROR_FP);
        unsigned entry = air_e2k_r(AIR_E2K_ENTRY);
        control(e, AIR_E2K_PREP_MOVTD, 3, REG(lr), 0);
        move(e, LINK, REG(lr));
        move(e, FP, REG(fp));
        alu(e, AIR_E2K_LDD, X, entry, IMM(AIR_E2K_E_LEAVE));
        alu(e, AIR_E2K_CMPEDB, 4, lr, REG(X));
        alu(e, AIR_E2K_ADDD, Y, entry, IMM(AIR_E2K_E_SENTINEL));
        merge(e, Y, fp, REG(Y), P(4, 0));
        alu(e, AIR_E2K_LDD, lr, Y, IMM(8));
        alu(e, AIR_E2K_LDD, fp, Y, IMM(0));
        alu(e, AIR_E2K_CMPEDB, AIR_E2K_RESEED, U(0), IMM(1));
        ++e->stats.caller_fp.loads;
        ++e->stats.return_pc.loads;
      } else
#endif
      {
        slot(e, &e->stats.return_pc, 1, LINK, e->frame_size - 8);
        control(e, AIR_E2K_PREP_MOVTD, 3, REG(LINK), 0);
        slot(e, &e->stats.caller_fp, 1, FP, e->frame_size - 16);
      }
    }
#if AIR_E2K_LINK_BYPASS
    /* Even a high-pressure leaf may have overwritten the caller's pair. */
    if (!mirror(e)) alu(e, AIR_E2K_CMPEDB, AIR_E2K_RESEED, U(0), IMM(0));
#endif
    move(e, R0, read_value(e, b->result, X));
    if (e->frame_size) alu(e, AIR_E2K_ADDD, SP, SP, IMM(e->frame_size));
    control(e, AIR_E2K_CT, 3, IMM(0), 0);
    return flush(e);
  case AIR_JMP: return end_branch(e, b->target, AIR_E2K_ALWAYS);
  case AIR_JNZ:
    if (!condition) {
      unsigned pr = pick_pred(e);
      alu(e, AIR_E2K_CMPEDB, pr, U(0), read_value(e, b->result, pick_tmp(e, X)));
      condition = P(pr, 1);
    }
    if (!prepared) return end_branch(e, b->target, condition);
    control(e, AIR_E2K_CT, 2, IMM(0), condition);
    return flush(e);
  case AIR_JMPI:
    control(e, AIR_E2K_PREP_MOVTD, 1, read_value(e, b->result, X), 0);
    control(e, AIR_E2K_CT, 1, IMM(0), 0);
    return flush(e);
  case AIR_SWITCH: {
    const AirSwitch *sw = &e->f->switches[b->target];
    unsigned selector = force(e, read_value(e, b->result, X), X);
    return switch_tree(e, selector, sw->start, sw->count, sw->default_block);
  }
  case AIR_TRAP:
    /* Non-speculative divide by zero synchronously traps on every v3+
     * CPU. No invented illegal encoding or kernel ABI dependency. */
    alu(e, AIR_E2K_UDIVD, X, U(0), IMM(0));
    return flush(e);
  default: return reject(e, "unsupported AIR exit on e2k");
  }
}

/* All normal entries to this block (including an escaped label or a
 * switch case) execute the prelude. Only its own certified back edge
 * uses the body-only address captured in CTPR2. Calls, bounds reporters
 * and atomics' local retry transfers are outside this first fast path. */
static int self_loop(const Emitter *e, unsigned k) {
  const AirFunction *f = e->f;
  const AirBlock *b = f->block + k;
  if (b->exit != AIR_JNZ || b->target != k) return 0;
  for (unsigned j = b->start; j < b->end; ++j) {
    if (!e->a.last[j]) continue;
    const AirValue *v = f->v + j;
    if (air_e2k_call_site(f, v) || v->op == AIR_ATOMIC_RMW ||
        v->op == AIR_ATOMIC_CAS || v->op == AIR_BITOP)
      return 0;
  }
  return 1;
}

static int loop_entry(Emitter *e) {
  e->branch_site = UINT_MAX;
  /* Cap loop-body prefetch to ipd=1 (256B) under IPD_POLICY instead of
   * implicit ipd=3 (768B), avoiding L1I pollution past short loop bodies. */
  uint8_t ipd = (e->f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY) ? 2u /* ipd=1 */ : 0u;
  issue(e, (AirE2kInsn){.control=AIR_E2K_PREP_DISP, .dst=2, .src2=IMM(0), .ipd=ipd});
  return flush(e) && e->branch_site != UINT_MAX && align_target(e) &&
         patch_to_here(e, e->branch_site);
}

static int ifconv_arm_ok(const Emitter *e, unsigned k) {
  const AirFunction *f = e->f;
  const AirBlock *b = &f->block[k];
  unsigned live = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    if (!e->a.last[i]) continue;
    if (++live > 10) return 0;
    switch (f->v[i].op) {
    case AIR_NOP: case AIR_IMM: case AIR_COPY: case AIR_BITCAST_F2I: case AIR_BITCAST_I2F:
    case AIR_VGET: case AIR_VSET: case AIR_FRAME_ADDR: case AIR_LOAD: case AIR_STORE:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
    case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    case AIR_SEXT: case AIR_ZEXT: case AIR_NEG: case AIR_BNOT:
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FNEG: case AIR_FABS:
    case AIR_FCONVERT: case AIR_I2F:
      break;
    default:
      return 0;
    }
  }
  return 1;
}

static int ifconv_emit_arm(Emitter *e, unsigned k, unsigned guard) {
  const AirBlock *b = &e->f->block[k];
  e->active_guard = guard;
  unsigned cond = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    if (!e->a.last[i]) continue;
    e->line = (unsigned)e->f->v[i].line;
    if (!value(e, i, b->end, &cond, 0)) {
      e->active_guard = 0;
      return 0;
    }
  }
  e->active_guard = 0;
  return 1;
}

static int generate(Emitter *e) {
  AirFunction *f = e->f;
  if (f->e2k_code_page_offset >= 4096 || (f->e2k_code_page_offset & 7) ||
      air_e2k_target_padding(f->e2k_code_page_offset))
    return reject(e, "unsafe e2k entry address: align entry and avoid MCSTBug 146897 banks");
  if (f->npins || f->nasms)
    return reject(e, "e2k does not support physical register variables or inline assembly");
  if (f->nvars > AIR_MAX_VALUES || !air_optimize(f, &e->a))
    return reject(e, "e2k AIR optimization failed");
  e->block = malloc(f->nb * sizeof(*e->block));
  if (!e->block) return reject(e, "e2k label allocation failed");
  uint8_t *in_deg = NULL;
  if ((f->e2k_opt_flags & (AIR_E2K_OPT_IFCONV | AIR_E2K_OPT_IPD_POLICY)) &&
      !f->e2k_blocks && f->nb >= 2) {
    in_deg = calloc(f->nb, 1);
    if (in_deg) {
      for (unsigned k = 0; k < f->nb; ++k) {
        const AirBlock *bk = &f->block[k];
        for (unsigned i = bk->start; i < bk->end; ++i)
          if (e->a.last[i] && f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux < f->nb)
            if (in_deg[f->v[i].aux] < 255) ++in_deg[f->v[i].aux];
        if ((bk->exit == AIR_JMP || bk->exit == AIR_JNZ) && bk->target < f->nb)
          if (in_deg[bk->target] < 255) ++in_deg[bk->target];
        if (bk->exit == AIR_SWITCH) {
          const AirSwitch *sw = f->switches + bk->target;
          if (sw->default_block < f->nb && in_deg[sw->default_block] < 255) ++in_deg[sw->default_block];
          for (unsigned j = 0; j < sw->count; ++j) {
            unsigned tb = f->switch_cases[sw->start + j].block;
            if (tb < f->nb && in_deg[tb] < 255) ++in_deg[tb];
          }
        }
      }
    }
  }
  if (!plan_frame(e) || !prologue(e)) { free(in_deg); return 0; }
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
#if AIR_EXPERIMENTAL_E2K_PACKED
    e->packed_cursor = 0;
#endif
    int prepared = self_loop(e, k);
    if (prepared && !flush(e)) { free(in_deg); return 0; }
    if (!e->n && !align_target(e)) { free(in_deg); return 0; }
    e->block[k] = e->length;
    if (prepared && !loop_entry(e)) { free(in_deg); return 0; }
#if AIR_EXPERIMENTAL_E2K_UNROLL
    e->ordered_guest_memory = e->unroll_body && k == e->unroll_body;
    unsigned packets = e->stats.packet_count, slots = e->stats.alu_slots;
    unsigned nops = e->stats.nop_cycles;
#endif
    unsigned condition = 0;
    for (unsigned i = b->start; i < b->end; ++i) {
      if (!e->a.last[i]) continue;
      e->line = (unsigned)f->v[i].line;
      /* Adjacent compare + select/branch: the product stays a predicate,
       * not a 0/1 word which would immediately be compared to zero. */
      int fuse = i + 1 == b->end && b->exit == AIR_JNZ && b->result == i;
      if (i + 1 < b->end && e->a.last[i] == i + 2 && e->a.last[i+1]) {
        const AirValue *next = &f->v[i+1];
        fuse = next->op == AIR_SELECT && next->a == i && next->b != i && next->c != i;
      }
      if (!value(e, i, b->end, &condition, fuse)) { free(in_deg); return 0; }
    }
    e->line = (unsigned)b->line;
    /* Predicated if-conversion: fold single-arm skips (if (c) { body }) and
     * 2-arm diamonds (if (c) { A } else { B }) into the same VLIW region,
     * eliminating ibranch (+6c) and letting both paths co-issue. */
    if (in_deg && (f->e2k_opt_flags & AIR_E2K_OPT_IFCONV) && !prepared &&
        b->exit == AIR_JNZ && k + 2 < f->nb &&
        b->target == k + 2 && in_deg[k + 1] == 0 && e->n + 48 < e->region_cap) {
      const AirBlock *b1 = &f->block[k + 1];
      int single_arm = (b1->exit == AIR_NEXT || (b1->exit == AIR_JMP && b1->target == k + 2)) &&
                       ifconv_arm_ok(e, k + 1);
      int two_arm = !single_arm && k + 3 < f->nb &&
                    b1->exit == AIR_JMP && b1->target == k + 3 &&
                    in_deg[k + 2] == 1 &&
                    (f->block[k + 2].exit == AIR_NEXT ||
                     (f->block[k + 2].exit == AIR_JMP && f->block[k + 2].target == k + 3)) &&
                    ifconv_arm_ok(e, k + 1) && ifconv_arm_ok(e, k + 2);
      if (single_arm || two_arm) {
        if (!condition) {
          unsigned pr = pick_pred(e);
          alu(e, AIR_E2K_CMPEDB, pr, U(0), read_value(e, b->result, pick_tmp(e, X)));
          condition = P(pr, 1);
        }
        e->block[k + 1] = e->length;
        if (!ifconv_emit_arm(e, k + 1, invert_cond(condition))) { free(in_deg); return 0; }
        if (two_arm) {
          e->block[k + 2] = e->length;
          if (!ifconv_emit_arm(e, k + 2, condition)) { free(in_deg); return 0; }
          k += 2;
        } else {
          k += 1;
        }
        if (!flush(e)) { free(in_deg); return 0; }
        continue;
      }
    }
    /* Avoid flushing between consecutive fallthrough blocks when the next
     * block has no other incoming edges, letting both pack into one region. */
    if (in_deg && (f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY) &&
        b->exit == AIR_NEXT && k + 1 < f->nb && in_deg[k + 1] == 0 &&
        !self_loop(e, k + 1) && e->n + 32 < e->region_cap) {
      continue;
    }
    if (!exit_block(e, b, condition, prepared)) { free(in_deg); return 0; }
#if AIR_EXPERIMENTAL_E2K_UNROLL
    if (e->ordered_guest_memory) {
      e->stats.unroll_body_packets = e->stats.packet_count - packets;
      e->stats.unroll_body_alu_slots = e->stats.alu_slots - slots;
      e->stats.unroll_body_nop_cycles = e->stats.nop_cycles - nops;
    }
#endif
  }
  free(in_deg);
  return finish(e);
}

/* Legalization expands values, but preserves block order. The optimizer
 * also keeps block IDs even when it threads jumps or consumes a diamond.
 * Follow the final graph, not the pre-fold edges; otherwise a dead label
 * can be printed over the first packet of an unrelated successor. */
static void mark_entry(const Emitter *e, unsigned k, unsigned *queue, unsigned *count) {
  uint32_t *offsets = e->f->e2k_blocks->offsets;
  if (offsets[k] != UINT32_MAX) return;
  offsets[k] = e->block[k];
  queue[(*count)++] = k;
}

static int publish_blocks(Emitter *e) {
  const AirFunction *f = e->f;
  unsigned *queue = malloc(f->nb * sizeof(*queue));
  if (!queue) return reject(e, "e2k debug block traversal allocation failed");
  /* No fallible work after the first write. Each block enters the bounded
   * worklist at most once, even for nested cycles or duplicate switch arms. */
  uint32_t *offsets = f->e2k_blocks->offsets;
  for (unsigned k = 0; k < f->nb; ++k) offsets[k] = UINT32_MAX;
  unsigned count = 0;
  mark_entry(e, 0, queue, &count);
  for (unsigned h = 0; h < count; ++h) {
    unsigned k = queue[h];
    const AirBlock *b = f->block + k;
    for (unsigned i = b->start; i < b->end; ++i)
      if (e->a.last[i] && f->v[i].op == AIR_LADDR)
        mark_entry(e, (unsigned)f->v[i].aux, queue, &count);
    if (b->exit == AIR_JMP || b->exit == AIR_JNZ)
      mark_entry(e, b->target, queue, &count);
    if (b->exit == AIR_NEXT || b->exit == AIR_JNZ)
      mark_entry(e, k + 1, queue, &count);
    if (b->exit == AIR_SWITCH) {
      const AirSwitch *sw = f->switches + b->target;
      mark_entry(e, sw->default_block, queue, &count);
      for (unsigned i = 0; i < sw->count; ++i)
        mark_entry(e, f->switch_cases[sw->start + i].block, queue, &count);
    }
  }
  /* Consume empty fallthroughs only after traversal: their successors can
   * be real blocks, but sharing that address would invent a source label. */
  for (unsigned k = 0; k < f->nb; ++k)
    if (e->block[k] == (k + 1 < f->nb ? e->block[k + 1] : e->length))
      offsets[k] = UINT32_MAX;
  free(queue);
  return 1;
}

#if AIR_EXPERIMENTAL_E2K_UNROLL
static int compile_e2k(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                        AirCompileError *error, unsigned unroll_body, unsigned exact) {
#else
int air_compile_e2k(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                    AirCompileError *error) {
#endif
  Emitter e = {.f=f, .iset=(f->e2k_opt_flags & AIR_E2K_OPT_V5_PIPES) ? 5u : 3u,
               .region_cap=(f->e2k_opt_flags & AIR_E2K_OPT_SCHED_L2) ? REGION : REGION_BASE,
               .relocatable=relocs != NULL};
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (f->target_features & AIR_FEATURE_E2K_QP) e.iset = 5;
#endif
  if (f->e2k_blocks && (!f->e2k_blocks->offsets || f->e2k_blocks->capacity < f->nb))
    return air_compile_fail(error, "invalid e2k block map capacity", 0);
#if AIR_EXPERIMENTAL_E2K_SSA
  E2kSsaCopy *ssa = NULL;
  if (f->is_aot && (f->e2k_ssa_flags & AIR_E2K_SSA_FRAME))
    ssa = e2k_ssa_copy(f);
  if (ssa) {
    e.f = &ssa->f;
    e.stats.ssa_slots = ssa->slots;
    e.stats.ssa_merge_live_ins = ssa->merge_live_ins;
    e.stats.ssa_loads = ssa->loads;
    e.stats.ssa_stores = ssa->stores;
    e.stats.ssa_dead_stores = ssa->dead_stores;
  }
#endif
#if AIR_EXPERIMENTAL_E2K_UNROLL
  e.unroll_body = unroll_body;
#endif
  int ok = generate(&e);
  if (ok && f->e2k_blocks) ok = publish_blocks(&e);
  if (ok && f->e2k_stats) {
    e.stats.code_bytes = e.length;
    e.stats.is_leaf = !e.plan.ncalls;
    e.stats.call_sites = e.plan.ncalls;
    e.stats.frame_bytes = e.frame_size;
    e.stats.gpr_high_water = window_high(&e);
    e.stats.window_gprs = (e.stats.gpr_high_water + 1) & ~1u;
    e.stats.spill_slots = e.a.slots;
    e.stats.save_slots = e.plan.call_slots;
#if AIR_EXPERIMENTAL_E2K_PACKED
    e.stats.packed_banks = e.packed_banks;
#endif
#if AIR_EXPERIMENTAL_E2K_UNROLL
    unsigned policy = f->e2k_unroll_factor;
#if AIR_EXPERIMENTAL_E2K_PACKED
    if (policy==AIR_E2K_UNROLL_JIT_SMALL) policy=AIR_E2K_UNROLL_EXACT2;
    policy &= ~AIR_E2K_UNROLL_HARD;
#endif
    e.stats.unroll_factor = !unroll_body ? 0u : (policy == AIR_E2K_UNROLL_EXACT2 ? 2u :
                            policy == AIR_E2K_UNROLL_EXACT4 ? 4u : policy);
    e.stats.unroll_exact_iterations = exact;
#endif
    *f->e2k_stats = e.stats;
  }
  air_release_allocation(&e.a);
  air_e2k_plan_dispose(&e.plan);
  free(e.block);
  free(e.fix);
#if AIR_EXPERIMENTAL_E2K_SSA
  free(ssa);
#endif
  if (!ok) {
    free(e.code);
    free(e.relocs.items);
    return air_compile_fail(error, e.reason ? e.reason : "e2k code generation failed", e.line);
  }
  *out = (AirMachineCode){e.code, e.length};
  if (relocs) *relocs = e.relocs;
  return 1;
}

#if AIR_EXPERIMENTAL_E2K_UNROLL
int air_compile_e2k(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                    AirCompileError *error) {
  if (f->e2k_blocks && (!f->e2k_blocks->offsets || f->e2k_blocks->capacity < f->nb))
    return air_compile_fail(error, "invalid e2k block map capacity", 0);
  unsigned factor = f->e2k_unroll_factor;
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (factor==AIR_E2K_UNROLL_JIT_SMALL) {
    /* No global profiling, no clone attempt for a big/opaque function.
     * The same exact-trip, no-ordinary-memory lane as exact2 does the
     * remaining semantic proof before allocation; never dynamic unroll. */
    factor=(!f->is_aot && f->nv<=48 && f->nb<=8 && !f->ncalls && !f->nswitches &&
            !f->nasms && !f->npins && !f->bc_fail_fn && !f->is_vararg)
           ?AIR_E2K_UNROLL_EXACT2:0;
  }
#endif
#if AIR_EXPERIMENTAL_E2K_PACKED
  int hard = !!(factor & AIR_E2K_UNROLL_HARD);
  factor &= ~AIR_E2K_UNROLL_HARD;
#endif
  int lean = factor == AIR_E2K_UNROLL_EXACT2 || factor == AIR_E2K_UNROLL_EXACT4;
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (hard && lean) factor = lean = 0; /* Exact controls remain disjoint. */
#endif
  if (lean) factor = factor == AIR_E2K_UNROLL_EXACT2 ? 2 : 4;
  E2kLoop loop;
  AirFunction wider;
  /* No heap traffic until a bounded, fully proven shape is found. Failed
   * cloning/codegen leaves input IR, relocation and offset sinks intact. */
  if (factor && e2k_find_loop(f, &loop, factor, lean
#if AIR_EXPERIMENTAL_E2K_PACKED
                             , hard
#endif
                            )) {
    uint64_t first;
    unsigned exact = e2k_loop_exact_trip(f, &loop, factor, &first);
    if (lean && (exact != factor || !e2k_loop_lean(f, &loop)))
      return compile_e2k(f, out, relocs, error, 0, 0);
    int copied = exact ? e2k_loop_copy_exact(f, &loop, exact, first, &wider) :
                         e2k_loop_copy(f, &loop, factor, &wider
#if AIR_EXPERIMENTAL_E2K_PACKED
                                       , hard
#endif
                                      );
    if (copied) {
      uint32_t offsets[E2K_UNROLL_MAX_BLOCKS + E2K_UNROLL_EXTRA_BLOCKS];
      AirE2kBlockMap map = {offsets, wider.nb};
      if (f->e2k_blocks) wider.e2k_blocks = &map;
      int ok = compile_e2k(&wider, out, relocs, error, exact ? loop.body : f->nb+2, exact);
      e2k_loop_dispose(&wider);
      if (ok) {
        if (f->e2k_blocks) memcpy(f->e2k_blocks->offsets, offsets, f->nb*sizeof *offsets);
        return 1;
      }
      if (error) *error = (AirCompileError){0};
    }
  }
  return compile_e2k(f, out, relocs, error, 0, 0);
}
#endif
