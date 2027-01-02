/* Jump-only e2k64 guest ABI. See e2k_bridge.h for its boundary with lcc.
 * The frame, locals and live-across-call saves are all software-managed.
 * Only the external gateway may issue native call/return operations. */
#include "private.h"
#include "air/block_aa.h"
#include "air/block_licm.h"
#include "air/block_loop_info.h"
#include "air/block_sched.h"
#include "air/block_ssa.h"
#include "air/e2k.h"
#include <air/rules/rewrite_target.h>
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
enum { REGION_BASE = 192, REGION = 512, GPR_LIMIT = 100, NO_REG = AIR_E2K_INVALID,
       AIR_E2K_CSAVE_FIRST = AIR_E2K_GPRS, AIR_E2K_CSAVE_COUNT = 6 };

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
  unsigned spill, saves, vars, homes, csaves, logical, frame_size, incoming;
  unsigned first, high, limit, iset, region_cap;
  unsigned scratch_idx, pred_idx, active_guard, spill_greg_mask, promoted_vars, csave_mask;
  unsigned pred_val_id[16], pred_val_n;
  uint8_t pred_val_cond[16];
  uint8_t pred_val_nleaves[16];
  uint8_t pred_val_inv[16];
  uint8_t pred_val_leaves[16][4];
  uint8_t *blk_prior_call;
  unsigned *blk_first_call;
  AirFlow loop_flow;
  AirLoopInfo loop_info;
  int has_loop_info;
  uint8_t cur_loop_depth;
  int64_t frame_reg_off[8];
  int frame_reg_id[8];
  unsigned nframe_regs;
  const AirBlock *cur_block;
  int private_frame;
  int prologue_fused;
  int used_dam;
  int loop_mode_active;
  unsigned aau_nstreams;
  struct {
    unsigned load_id;
    unsigned base_reg;
    unsigned iv_scale;
    int64_t byte_off;
    unsigned incr_elems;
    unsigned width;
  } aau_streams[2];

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
  return e->high <= AIR_E2K_GPRS - 2;
}
#endif

/* Keep allocation and per-call bitsets dense. Put r24/r25 last in the
 * allocation order, not outside the pool. Under pressure those registers
 * hold ordinary values and the caller must reseed on return. */
static unsigned gpr(unsigned n) {
  if (n >= AIR_E2K_CSAVE_FIRST)
    return air_e2k_g(26u + (n - AIR_E2K_CSAVE_FIRST));
#if AIR_E2K_LINK_BYPASS
  if (n >= AIR_E2K_GPRS - 2) n = AIR_E2K_MIRROR_LR + (n - (AIR_E2K_GPRS - 2));
  else if (n >= AIR_E2K_MIRROR_LR) n += 2;
#endif
  return n < 64 ? air_e2k_r(n) : air_e2k_b(n - 64);
}

static unsigned window_high(const Emitter *e) {
#if AIR_E2K_LINK_BYPASS
  if (!mirror(e)) return AIR_E2K_GPRS;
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

/* Automatic E2K-v5 DAM (Dynamic Access Disambiguation Memory) load hoisting:
 * splits an ordinary load `L` across preceding may-alias ordinary stores into
 * a hoisted control+data-speculative lock load (`ld*,sm mas=0x4` in ALC0/3)
 * and an in-place post-store check load (`ld* mas=0x3` in ALC2/5). */
static unsigned dam_reg_id(unsigned r) {
  if (r < 0x80) return 64u + r;
  if (r < 0xc0) return r - 0x80u;
  if (r >= 0xe0 && r <= 0xff) return 192u + r - 0xe0u;
  return UINT_MAX;
}

static int dam_is_load(AirE2kOpcode op) {
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (op == AIR_E2K_LDQP) return 1;
#endif
  return op >= AIR_E2K_LDB && op <= AIR_E2K_LDD;
}

static int dam_is_store(AirE2kOpcode op) {
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (op == AIR_E2K_STQP) return 1;
#endif
  return op >= AIR_E2K_STB && op <= AIR_E2K_STD;
}

static int dam_is_unary(AirE2kOpcode op) {
  if (op >= AIR_E2K_QPPACKDL)
    return op == AIR_E2K_QPSWITCHD || op == AIR_E2K_QPSGN2MSKB;
  return op == AIR_E2K_FSQRTS || op == AIR_E2K_FSQRTID || op >= AIR_E2K_ISTOFS;
}

static int dam_is_cmp(AirE2kOpcode op) {
  return (op >= AIR_E2K_CMPESB && op <= AIR_E2K_CMPANDEDB) ||
         (op >= AIR_E2K_FCMPEQSB && op <= AIR_E2K_FCMPUODDB);
}

static int dam_insn_writes_reg(const AirE2kInsn *in, unsigned rid) {
  if (rid == UINT_MAX) return 0;
  if (in->control == AIR_E2K_MOVA) return dam_reg_id(in->dst) == rid;
  if (in->control != AIR_E2K_ALS) return 0;
  if (dam_is_store(in->op) || dam_is_cmp(in->op) || in->op == AIR_E2K_RWD)
    return 0;
  return dam_reg_id(in->dst) == rid;
}

static int dam_insn_reads_reg(const AirE2kInsn *in, unsigned rid) {
  if (rid == UINT_MAX) return 0;
  if (in->control == AIR_E2K_PREP_MOVTD)
    return !in->src2.kind && dam_reg_id((unsigned)in->src2.value) == rid;
  if (in->control != AIR_E2K_ALS) return 0;
  if (!dam_is_unary(in->op) && dam_reg_id(in->src1) == rid) return 1;
  if (!in->src2.kind && dam_reg_id((unsigned)in->src2.value) == rid) return 1;
  if (dam_is_store(in->op) && dam_reg_id(in->dst) == rid) return 1;
  if (in->condition && in->condition != AIR_E2K_ALWAYS &&
      in->op != AIR_E2K_MERGES && in->op != AIR_E2K_MERGED &&
      !dam_is_cmp(in->op) && dam_reg_id(in->dst) == rid)
    return 1;
  return 0;
}

static void dam_hoist_region(Emitter *e) {
  if (!(e->f->e2k_opt_flags & AIR_E2K_OPT_DAM) || e->iset < 5 ||
      e->loop_mode_active || !air_can_schedule(e->f) || e->n < 2)
    return;
#if AIR_EXPERIMENTAL_E2K_UNROLL
  if (e->ordered_guest_memory) return;
#endif
  for (unsigned i = 0; i < e->n; ++i)
    if (e->region[i].volatile_memory) return;

  unsigned hoisted = 0;
  for (unsigned id = 1; id < e->n && hoisted < 16 && e->n < REGION; ++id) {
    const AirE2kInsn L = e->region[id];
    if (L.control != AIR_E2K_ALS || !dam_is_load(L.op) || L.memory != 0 ||
        L.mas != 0 || (L.condition && L.condition != AIR_E2K_ALWAYS) ||
        L.src2.kind == 2)
      continue;
    unsigned rd = dam_reg_id(L.dst);
    unsigned rs1 = dam_reg_id(L.src1);
    unsigned rs2 = L.src2.kind ? UINT_MAX : dam_reg_id((unsigned)L.src2.value);
    if (rd == UINT_MAX || rd == rs1 || rd == rs2) continue;

    unsigned j = id, stores = 0;
    while (j > 0) {
      const AirE2kInsn *p = &e->region[j - 1];
      if (p->control != AIR_E2K_ALS && p->control != AIR_E2K_PREP_DISP &&
          p->control != AIR_E2K_PLS_LANDP && p->control != AIR_E2K_PLS_LANDP3 &&
          p->control != AIR_E2K_PLS_LANDP4)
        break;
      if (p->control == AIR_E2K_ALS &&
          (p->op == AIR_E2K_RWD || p->op == AIR_E2K_GETSP ||
           p->op == AIR_E2K_RRD_IP ||
           (p->op >= AIR_E2K_UDIVS && p->op <= AIR_E2K_SDIVD)))
        break;
      if (dam_insn_writes_reg(p, rd) || dam_insn_reads_reg(p, rd) ||
          dam_insn_writes_reg(p, rs1) || dam_insn_writes_reg(p, rs2))
        break;
      if (p->control == AIR_E2K_ALS && dam_is_store(p->op) && p->memory == 0) {
        /* Do not speculate across a statically identical address. */
        if (p->src1 == L.src1 && p->src2.kind == L.src2.kind &&
            p->src2.value == L.src2.value)
          break;
        ++stores;
      }
      --j;
    }
    if (!stores) continue;

    memmove(&e->region[j + 1], &e->region[j], (e->n - j) * sizeof(e->region[0]));
    memmove(&e->refs[j + 1], &e->refs[j], (e->n - j) * sizeof(e->refs[0]));
    AirE2kInsn lock = L;
    lock.speculative = 1;
    lock.mas = AIR_E2K_MAS_DAM_LOCK;
    lock.channels = 0x09u;
    e->region[j] = lock;
    e->refs[j] = (Reference){0};

    AirE2kInsn *chk = &e->region[id + 1];
    chk->speculative = 0;
    chk->mas = AIR_E2K_MAS_DAM_CHECK;
    chk->channels = 0x24u;

    ++e->n;
    ++id;
    ++hoisted;
    e->used_dam = 1;
    ++e->stats.dam_spec_loads;
  }
}

/* The scheduler may put the reference in any legal channel and co-issue a
 * control transfer with other operations. Bind sites only AFTER packing. */
static int flush(Emitter *e) {
  if (e->reason || !e->n) return !e->reason;
  dam_hoist_region(e);
  AirE2kSchedule s = {0};
  unsigned sched_flags = e->f->e2k_opt_flags;
  if (e->cur_loop_depth > 0 && (sched_flags & AIR_E2K_OPT_SCHED_L1))
    sched_flags |= AIR_E2K_OPT_SCHED_L2;
  if (e->loop_mode_active)
    sched_flags |= AIR_E2K_SCHED_LOOP_MODE;
  if (!air_e2k_schedule_fn(e->f, e->region, e->n, e->iset, sched_flags, &s))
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
        (p->transfer != AIR_E2K_NO_OP &&
         (e->region[p->transfer].control == AIR_E2K_IBRANCH ||
          e->region[p->transfer].control == AIR_E2K_CMP_IBRANCH)))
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
    /* Inside an if-converted arm: pure integer ALU and scalar loads writing a
     * block-local SSA temp (never a store, FP op, or AirVar) can run in E2K
     * speculative mode (,sm) without waiting on predicate latency or consuming
     * CDS slots. If a speculative load faults (e.g. NULL/OOB on the untaken
     * arm), E2K tags the result diagnostic without trapping, and predicated
     * consumers under a false predicate ignore diagnostic operands without
     * trapping (verified on E8C2; identical to MCST LCC's ldw,sm + ?%pred). */
    int is_load = (i.op >= AIR_E2K_LDB && i.op <= AIR_E2K_LDD);
    int is_store = (i.op >= AIR_E2K_STB && i.op <= AIR_E2K_STD);
    int is_fp = (i.op >= AIR_E2K_FADDS && i.op <= AIR_E2K_FDTOFS);
    /* Linux initializes all %pfpfr sticky flags (0x1fbf, relcc2 speculation.md:277),
     * so pure FP arithmetic/int->FP conversions can run in speculative mode (,sm)
     * inside if-converted arms just like MCST LCC (eliminates predicate stalls). */
    int is_spec_fp = (i.op >= AIR_E2K_FADDS && i.op <= AIR_E2K_FMULD) ||
                     (i.op >= AIR_E2K_ISTOFS && i.op <= AIR_E2K_IDTOFD) ||
                     i.op == AIR_E2K_FSTOFD || i.op == AIR_E2K_FDTOFS;
    int is_pure_int = !is_load && !is_store && !is_fp &&
                      !(i.op >= AIR_E2K_UDIVS && i.op <= AIR_E2K_SDIVD) &&
                      !(i.op >= AIR_E2K_CMPESB && i.op <= AIR_E2K_CMPANDEDB) &&
                      i.op != AIR_E2K_MERGES && i.op != AIR_E2K_MERGED &&
                      i.op != AIR_E2K_RRD_IP && i.op != AIR_E2K_GETSP &&
                      i.op != AIR_E2K_MOVTD;
    int can_spec = is_pure_int || is_load || is_spec_fp;
    int writes_var = 0;
    if (can_spec) {
      if (e->f->nvars && e->a.var_reg) {
        for (unsigned v = 0; v < e->f->nvars; ++v) {
          if (e->a.var_reg[v] >= 0 && gpr((unsigned)e->a.var_reg[v]) == i.dst) {
            writes_var = 1;
            break;
          }
        }
      }
      /* Promoted frame-slot registers live in leaf window GPRs or %g26..%g31
       * even when f->nvars == 0 (the common case for HolyC functions), so
       * writes to them inside an if-converted arm must always be predicated. */
      for (unsigned r = 0; !writes_var && r < e->nframe_regs; ++r) {
        if (gpr((unsigned)e->frame_reg_id[r]) == i.dst) {
          writes_var = 1;
          break;
        }
      }
    }
    if (can_spec && !writes_var) i.speculative = 1;
    else i.condition = e->active_guard;
  } else if (e->active_guard && i.control == AIR_E2K_ALS &&
             (i.op == AIR_E2K_MERGES || i.op == AIR_E2K_MERGED)) {
    /* MERGES/MERGED uses its CDS slot for MRGC (selector), so it runs even
     * when active_guard is false; mark speculative (,sm) so diagnostic operands
     * or predicates from untaken speculative loads propagate tags without
     * trapping (relcc2 spec/isa/speculation.md, verified on E8C2). */
    i.speculative = 1;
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

/* Rotate comparison predicates across %pred6..%pred21 when IFCONV or PLS_PRED
 * is enabled so independent comparisons and selects co-issue in one VLIW
 * packet without serializing or clobbering %pred0. */
static unsigned pick_pred(Emitter *e) {
  if (!(e->f->e2k_opt_flags & (AIR_E2K_OPT_IFCONV | AIR_E2K_OPT_PLS_PRED))) return 0;
  return 6u + (e->pred_idx++ & 15u);
}

static int e2k_is_i32(AirType t) {
  return t == AIR_I32 || t == AIR_U32;
}

static AirE2kOperand narrow_imm(AirE2kOperand x) {
  if (x.kind == 1) x.value = (uint32_t)x.value;
  return x;
}

static unsigned e2k_loop_weight(const Emitter *e, unsigned k) {
  if (e->f->block_counts) return e->f->block_counts[k];
  uint8_t d = e->has_loop_info ? air_loop_depth_of(&e->loop_info, k) : 0;
  if (d == 0) return 1u;
  if (d == 1) return 12u;
  if (d == 2) return 64u;
  return 256u;
}

static void e2k_init_loop_info(Emitter *e) {
  const AirFunction *f = e->f;
  e->has_loop_info = 0;
  if (!f || f->nb < 1 || f->nb > AIR_MAX_BLOCKS) return;
  for (unsigned k = 0; k < f->nb; ++k)
    if (f->block[k].exit == AIR_JMPI) return;
  if (air_flow_build(f, &e->loop_flow, NULL, 0) &&
      air_flow_index(&e->loop_flow) &&
      air_loop_info_build(f, &e->loop_flow, &e->loop_info)) {
    e->has_loop_info = 1;
  } else {
    air_loop_info_free(&e->loop_info);
    air_flow_free(&e->loop_flow);
  }
}

static unsigned invert_cond(unsigned cond) {
  return cond ^ (1u << 5);
}

static void merge(Emitter *e, unsigned dst, unsigned on_false, AirE2kOperand on_true,
                  unsigned condition) {
  issue(e, (AirE2kInsn){.op=AIR_E2K_MERGED, .dst=dst, .src1=on_false,
                         .src2=on_true, .condition=condition});
}

static void merge32(Emitter *e, unsigned dst, unsigned on_false, AirE2kOperand on_true,
                    unsigned condition) {
  issue(e, (AirE2kInsn){.op=AIR_E2K_MERGES, .dst=dst, .src1=on_false,
                         .src2=on_true, .condition=condition});
}

static void pls_landp(Emitter *e, unsigned dst_pred, unsigned p0, unsigned p1) {
  issue(e, (AirE2kInsn){.dst=dst_pred, .src1=p0, .src2=IMM(p1),
                        .control=AIR_E2K_PLS_LANDP});
}

static void pls_landp3(Emitter *e, unsigned dst_pred, unsigned p0, unsigned p1, unsigned p2) {
  issue(e, (AirE2kInsn){.dst=dst_pred, .src1=(p0 & 0xffu) | ((p1 & 0xffu) << 8),
                        .src2=IMM(p2 & 0xffu), .control=AIR_E2K_PLS_LANDP3});
}

static void pls_landp4(Emitter *e, unsigned dst_pred, unsigned p0, unsigned p1,
                       unsigned p2, unsigned p3) {
  issue(e, (AirE2kInsn){.dst=dst_pred, .src1=(p0 & 0xffu) | ((p1 & 0xffu) << 8),
                        .src2=IMM((p2 & 0xffu) | ((p3 & 0xffu) << 8)),
                        .control=AIR_E2K_PLS_LANDP4});
}

static int pred_val_idx(const Emitter *e, unsigned id) {
  for (unsigned k = 0; k < e->pred_val_n; ++k)
    if (e->pred_val_id[k] == id) return (int)k;
  return -1;
}

static unsigned pred_val_find(const Emitter *e, unsigned id) {
  int k = pred_val_idx(e, id);
  return k >= 0 ? e->pred_val_cond[k] : 0;
}

static void pred_val_put_tree(Emitter *e, unsigned id, unsigned cond,
                              unsigned nleaves, unsigned inv, const uint8_t *leaves) {
  if (e->pred_val_n < 16) {
    unsigned k = e->pred_val_n++;
    e->pred_val_id[k] = id;
    e->pred_val_cond[k] = (uint8_t)cond;
    e->pred_val_nleaves[k] = (uint8_t)nleaves;
    e->pred_val_inv[k] = (uint8_t)inv;
    for (unsigned j = 0; j < nleaves && j < 4; ++j)
      e->pred_val_leaves[k][j] = leaves[j];
  }
}

static void pred_val_put(Emitter *e, unsigned id, unsigned cond) {
  uint8_t leaf = (uint8_t)cond;
  pred_val_put_tree(e, id, cond, 1u, 0u, &leaf);
}

static int is_cmp_op(AirOp op) {
  return op == AIR_ZERO || op == AIR_ICMP || op == AIR_FCMP;
}

/* Upper bound on rotating %pred6..%pred21 allocations for `v`, or >= 16 if `v`
 * flushes the scheduling region / clobbers fixed predicates. */
static unsigned e2k_op_pred_cost(const AirFunction *f, const AirValue *v) {
  if (air_e2k_call_site(f, v) || v->op == AIR_ATOMIC_RMW ||
      v->op == AIR_ATOMIC_CAS || v->op == AIR_BITOP ||
      v->op == AIR_BOUNDS_CHECK || v->op == AIR_BLIT_KEY8)
    return 16u;
#if AIR_EXPERIMENTAL_E2K_PACKED
  if (v->op == AIR_V128_ARITH_MEM && air_e2k_qp_burst(v->imm)) return 16u;
#endif
  switch (v->op) {
  case AIR_ZERO: case AIR_ICMP: case AIR_FCMP:
  case AIR_SELECT: case AIR_AND: case AIR_OR:
    return (f->e2k_opt_flags & (AIR_E2K_OPT_IFCONV | AIR_E2K_OPT_PLS_PRED)) ? 2u : 16u;
  case AIR_U2F: case AIR_F2I: case AIR_F2U:
    return ((f->e2k_opt_flags & AIR_E2K_OPT_FP_OPT) &&
            (f->e2k_opt_flags & (AIR_E2K_OPT_IFCONV | AIR_E2K_OPT_PLS_PRED))) ? 3u : 16u;
  default:
    return 0u;
  }
}

/* True iff value `id` in block `b` is consumed exclusively by `user` without
 * flushing the region or wrapping the 16-entry rotating predicate ring. */
static int is_pred_sole_use(const Emitter *e, const AirBlock *b, unsigned id, unsigned user) {
  const AirFunction *f = e->f;
  if (!b || id < b->start || user >= b->end || user <= id || user - id > 48) return 0;
  if (e->n + (user - id) * 4u >= e->region_cap) return 0;
  if (e->a.last[id] != user + 1) return 0;
  if ((b->exit == AIR_JNZ || b->exit == AIR_RET || b->exit == AIR_SWITCH ||
       b->exit == AIR_JMPI) && b->result == id)
    return 0;
  unsigned pred_uses = 0;
  for (unsigned j = id + 1; j < user; ++j) {
    if (!e->a.last[j]) continue;
    const AirValue *v = &f->v[j];
    pred_uses += e2k_op_pred_cost(f, v);
    if (pred_uses > 12u) return 0;
    if (v->a == id || v->b == id || v->c == id) return 0;
  }
  return 1;
}

/* True iff value `id` in block `b` is a single-use 64-bit AIR_AND whose sole
 * consumer is an AIR_ZERO or AIR_ICMP(..., 0, EQ/NE), allowing E2K cmpandedb. */
static int is_zero_imm(const AirFunction *f, unsigned id) {
  return f->v[id].op == AIR_IMM && !air_is_float_type(f->v[id].type) && f->v[id].imm == 0;
}

/* True iff predicate-producing value `id` feeds a same-block AIR_ZERO,
 * AIR_SELECT, AIR_ICMP(id, 0, EQ/NE), or AIR_AND/AIR_OR (PLS0), avoiding 0/1
 * GPR materialization across chained selects and boolean trees. */
static int feeds_pls_logic(const Emitter *e, const AirBlock *b, unsigned id) {
  const AirFunction *f = e->f;
  if (!(f->e2k_opt_flags & (AIR_E2K_OPT_PLS_PRED | AIR_E2K_OPT_IFCONV)) || !b || e->pred_val_n >= 16)
    return 0;
  if (e->a.last[id] <= id + 1) return 0;
  unsigned u = e->a.last[id] - 1;
  if (u >= b->end || !is_pred_sole_use(e, b, id, u)) return 0;
  const AirValue *uv = &f->v[u];
  if (uv->op == AIR_ZERO && uv->a == id) return 1;
  if (uv->op == AIR_SELECT && uv->a == id && uv->b != id && uv->c != id) return 1;
  if (uv->op == AIR_ICMP && ((AirCc)uv->aux == AIR_CC_EQ || (AirCc)uv->aux == AIR_CC_NE) &&
      ((uv->a == id && is_zero_imm(f, uv->b)) || (uv->b == id && is_zero_imm(f, uv->a))))
    return 1;
  if (!(f->e2k_opt_flags & AIR_E2K_OPT_PLS_PRED)) return 0;
  if ((uv->op != AIR_AND && uv->op != AIR_OR) || uv->a == uv->b) return 0;
  if (uv->a != id && uv->b != id) return 0;
  unsigned other = (uv->a == id) ? uv->b : uv->a;
  if (other < b->start || other >= u) return 0;
  if (pred_val_find(e, other)) return 1;
  return is_cmp_op(f->v[other].op) && is_pred_sole_use(e, b, other, u);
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
  /* Fuse frame setup + caller FP/LINK save directly into Packet 0 alongside
   * setwd (on E2K VLIW all inputs are read before any output is written, so
   * subd SP/FP and std [SP-16]/[SP-8] execute in parallel in 1 single cycle,
   * collapsing 3-4 prologue packets down to 1). */
  if (entry && e->frame_size
#if AIR_E2K_LINK_BYPASS
      && !(mirror(e) && e->plan.ncalls)
#endif
     ) {
    AirE2kBundle trial = packet;
    if (e->plan.ncalls) {
      if (air_e2k_add(&trial, 0, AIR_E2K_SUBD, SP, SP, IMM(e->frame_size)) &&
          air_e2k_add(&trial, 1, AIR_E2K_SUBD, FP, SP, IMM(16)) &&
          air_e2k_add(&trial, 2, AIR_E2K_STD, FP, SP, IMM((uint64_t)-16)) &&
          air_e2k_add(&trial, 5, AIR_E2K_STD, LINK, SP, IMM((uint64_t)-8))) {
        packet = trial;
        e->prologue_fused = 1;
        ++e->stats.caller_fp.stores;
        ++e->stats.return_pc.stores;
      }
    } else {
      if (air_e2k_add(&trial, 1, AIR_E2K_SUBD, SP, SP, IMM(e->frame_size))) {
        packet = trial;
        e->prologue_fused = 1;
      }
    }
  }
  return append(e, &packet);
}

static uint64_t align16(uint64_t n) { return (n + 15) & ~UINT64_C(15); }

enum { AIR_ADDR_FOLDED = -3 };

/* Match 64-bit [base +/- imm] (returns 1) or [base + idx] (returns 2) address
 * expressions so E2K loads and stores encode the displacement/index directly
 * in src2 instead of emitting a separate addd/subd + 1-cycle critical-path hop. */
static int e2k_fold_addr(const AirFunction *f, unsigned addr_id,
                         unsigned *base_out, unsigned *idx_out, uint64_t *off_out) {
  const AirValue *a = &f->v[addr_id];
  if (air_int_width(a->type) != 64) return 0;
  *idx_out = UINT_MAX;
  *off_out = 0;
  if (a->op == AIR_ADD) {
    if (f->v[a->b].op == AIR_IMM && !air_is_float_type(f->v[a->b].type) &&
        f->v[a->a].op != AIR_IMM && air_int_width(f->v[a->a].type) == 64) {
      *base_out = a->a;
      *off_out = f->v[a->b].imm;
      return 1;
    }
    if (f->v[a->a].op == AIR_IMM && !air_is_float_type(f->v[a->a].type) &&
        f->v[a->b].op != AIR_IMM && air_int_width(f->v[a->b].type) == 64) {
      *base_out = a->b;
      *off_out = f->v[a->a].imm;
      return 1;
    }
    if (f->v[a->a].op != AIR_IMM && f->v[a->b].op != AIR_IMM &&
        f->v[a->a].op != AIR_FRAME_ADDR && f->v[a->b].op != AIR_FRAME_ADDR &&
        air_int_width(f->v[a->a].type) == 64 && air_int_width(f->v[a->b].type) == 64) {
      *base_out = a->a;
      *idx_out = a->b;
      return 2;
    }
  } else if (a->op == AIR_SUB) {
    if (f->v[a->b].op == AIR_IMM && !air_is_float_type(f->v[a->b].type) &&
        f->v[a->a].op != AIR_IMM && air_int_width(f->v[a->a].type) == 64) {
      *base_out = a->a;
      *off_out = (uint64_t)(-(int64_t)f->v[a->b].imm);
      return 1;
    }
  }
  return 0;
}

static int plan_frame(Emitter *e) {
  AirFunction *f = e->f;
  if (f->frame_size < 0 || f->extra_frame < 0 || f->neg_span < 0)
    return reject(e, "negative e2k frame extent");
  e->first = AIR_E2K_FIRST_TEMP;
  unsigned max_args = 0, saved = 0, first_call = f->nv;
  int logical = 0, reentry = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    reentry |= air_block_targets_entry(b, k) ||
                b->exit == AIR_SWITCH || b->exit == AIR_JMPI;
  }
  e->blk_prior_call = f->nb ? calloc(f->nb, 1) : NULL;
  e->blk_first_call = f->nb ? malloc(f->nb * sizeof *e->blk_first_call) : NULL;
  if (f->nb && (!e->blk_prior_call || !e->blk_first_call))
    return reject(e, "e2k call-reachability allocation failed");
  e2k_init_loop_info(e);
  /* Fold frame displacements directly into memory operands. A dead
   * FRAME_ADDR is then free and consumes neither a GPR nor a spill. */
  air_fold_frame_addresses(f, &e->a);
  if (f->e2k_opt_flags & AIR_E2K_OPT_ADDR_FOLD) {
    /* Mark candidate [base +/- imm] and [base + idx] address ops, clear any
     * that have non-mem uses, and extend base/idx liveness to the load/store. */
    for (unsigned i = 0; i < f->nv; ++i) {
      if (!e->a.last[i]) continue;
      unsigned base_id = 0, idx_id = 0; uint64_t off = 0;
      if (e2k_fold_addr(f, i, &base_id, &idx_id, &off)) e->a.spill[i] = AIR_ADDR_FOLDED;
    }
    for (unsigned i = 0; i < f->nv; ++i) {
      if (!e->a.last[i]) continue;
      const AirValue *v = &f->v[i];
      int n = air_mode_arity(v->op, v->aux);
      if (v->op == AIR_LOAD || v->op == AIR_STORE) {
        unsigned base_id = 0, idx_id = 0; uint64_t off = 0;
        int fk = e2k_fold_addr(f, v->a, &base_id, &idx_id, &off);
        if (fk) {
          if (e->a.spill[base_id] == AIR_ADDR_FOLDED) e->a.spill[base_id] = -1;
          if (e->a.last[base_id] < i + 1) e->a.last[base_id] = i + 1;
          if (fk == 2) {
            if (e->a.spill[idx_id] == AIR_ADDR_FOLDED) e->a.spill[idx_id] = -1;
            if (e->a.last[idx_id] < i + 1) e->a.last[idx_id] = i + 1;
          }
        }
      } else if (n >= 1 && e->a.spill[v->a] == AIR_ADDR_FOLDED) {
        e->a.spill[v->a] = -1;
      }
      if (n >= 2 && e->a.spill[v->b] == AIR_ADDR_FOLDED) e->a.spill[v->b] = -1;
      if (n == 3 && e->a.spill[v->c] == AIR_ADDR_FOLDED) e->a.spill[v->c] = -1;
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        if (!c->is_short && e->a.spill[v->a] == AIR_ADDR_FOLDED) e->a.spill[v->a] = -1;
        if (c->has_vargc_val && e->a.spill[c->vargc_val] == AIR_ADDR_FOLDED)
          e->a.spill[c->vargc_val] = -1;
        for (unsigned j = 0; j < c->nargs; ++j) {
          unsigned av = f->call_args[c->arg_start + j].val;
          if (e->a.spill[av] == AIR_ADDR_FOLDED) e->a.spill[av] = -1;
        }
      }
    }
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *b = &f->block[k];
      if (air_exit_has_value(b->exit) && e->a.spill[b->result] == AIR_ADDR_FOLDED)
        e->a.spill[b->result] = -1;
    }
  }
  e->private_frame = !!(f->e2k_opt_flags & AIR_E2K_OPT_ADDR_FOLD) &&
                     !f->nasms && !f->npins && !f->bc_fail_fn;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    e->blk_first_call[k] = b->end;
    for (unsigned i = b->start; i < b->end; ++i) {
      if (e->a.last[i] && air_e2k_call_site(f, &f->v[i])) {
        e->blk_first_call[k] = i;
        break;
      }
    }
  }
  if (f->nb) {
    uint8_t *reach = calloc(f->nb, 1);
    if (!reach) return reject(e, "e2k reachability allocation failed");
    reach[0] = 1;
    int chg = 1;
    while (chg) {
      chg = 0;
      for (unsigned k = 0; k < f->nb; ++k) {
        if (!reach[k]) continue;
        const AirBlock *b = &f->block[k];
        uint8_t out_call = e->blk_prior_call[k] | (e->blk_first_call[k] < b->end);
        unsigned succs[4], ns = 0;
        if (b->exit == AIR_NEXT) {
          if (k + 1 < f->nb) succs[ns++] = k + 1;
        } else if (b->exit == AIR_JNZ) {
          unsigned ft = air_jnz_false(b, k);
          if (ft < f->nb) succs[ns++] = ft;
        }
        if (b->exit == AIR_JMP || b->exit == AIR_JNZ)
          if (b->target < f->nb) succs[ns++] = b->target;
        for (unsigned s = 0; s < ns; ++s) {
          unsigned dst = succs[s];
          if (!reach[dst]) { reach[dst] = 1; chg = 1; }
          if (out_call && !e->blk_prior_call[dst]) { e->blk_prior_call[dst] = 1; chg = 1; }
        }
        if (b->exit == AIR_SWITCH) {
          const AirSwitch *sw = &f->switches[b->target];
          unsigned db = sw->default_block;
          if (db < f->nb) {
            if (!reach[db]) { reach[db] = 1; chg = 1; }
            if (out_call && !e->blk_prior_call[db]) { e->blk_prior_call[db] = 1; chg = 1; }
          }
          for (unsigned j = 0; j < sw->count; ++j) {
            unsigned cb = f->switch_cases[sw->start + j].block;
            if (cb < f->nb) {
              if (!reach[cb]) { reach[cb] = 1; chg = 1; }
              if (out_call && !e->blk_prior_call[cb]) { e->blk_prior_call[cb] = 1; chg = 1; }
            }
          }
        }
        if (b->exit == AIR_JMPI && f->ncalls) {
          /* Indirect jump targets via AIR_LADDR conservatively inherit call state. */
          for (unsigned i = 0; i < f->nv; ++i) {
            if (e->a.last[i] && f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux < f->nb) {
              unsigned lb = (unsigned)f->v[i].aux;
              if (!reach[lb]) { reach[lb] = 1; chg = 1; }
              if (out_call && !e->blk_prior_call[lb]) { e->blk_prior_call[lb] = 1; chg = 1; }
            }
          }
        }
      }
    }
    free(reach);
  }
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; ++i) {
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
        else e->private_frame = 0;
      }
      if (e->a.spill[i] == AIR_ADDR_FOLDED) {
        e->a.last[i] = 0;
        e->a.spill[i] = -1;
        continue;
      }
      if (e->private_frame && (v->op == AIR_LOAD || v->op == AIR_STORE) &&
          f->v[v->a].op == AIR_FRAME_ADDR) {
        unsigned w = (unsigned)v->aux & 15u;
        int64_t off = (int64_t)f->v[v->a].imm;
        if (w != 8 || (off & 7) != 0) e->private_frame = 0;
      }
      if (v->op == AIR_ARG && (e->blk_prior_call[k] || i > e->blk_first_call[k]))
        saved |= 1u << (v->imm < 8 ? (unsigned)v->imm : AIR_E2K_TAIL);
      if (v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS || v->op == AIR_BITOP ||
          v->op == AIR_V128_BIN_MEM || air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_DIFFERENT))
        if (e->first < 20) e->first = 20;
      if (v->op == AIR_BLIT_KEY8 && e->first < 32) e->first = 32;
      if (air_memory_is(v->op, v->aux, AIR_MEM_COPY_SNAPSHOT)) e->first = 34;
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
  }
  (void)reentry; (void)first_call;
  e->limit = (f->e2k_opt_flags & AIR_E2K_OPT_ALLOC_RR) ? AIR_E2K_GPRS : GPR_LIMIT;
  if (!air_e2k_allocate_ex(f, &e->a, e->first, e->limit, f->e2k_opt_flags, &e->plan))
    return reject(e, "e2k register allocation failed");
  e->incoming = e->plan.ncalls ? saved : 0;
  e->high = e->plan.high;
  e->spill_greg_mask = 0;
  e->promoted_vars = 0;
  e->csave_mask = 0;
  if ((f->e2k_opt_flags & AIR_E2K_OPT_GREG_SPILL) &&
      !(f->e2k_opt_flags & AIR_E2K_OPT_CALLEE_SAVED) && e->a.slots) {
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
    } else if (f->e2k_opt_flags & (AIR_E2K_OPT_GREG_SPILL | AIR_E2K_OPT_CALLEE_SAVED)) {
      /* Promote hot AirVars in non-leaf functions using AirLoopInfo loop-depth
       * weights. With CALLEE_SAVED, assign the top 6 hottest AirVars to %g26..%g31. */
      unsigned *weight = calloc(f->nvars, sizeof *weight);
      if (weight) {
        for (unsigned k = 0; k < f->nb; ++k) {
          const AirBlock *b = &f->block[k];
          unsigned w = e2k_loop_weight(e, k);
          for (unsigned i = b->start; i < b->end; ++i) {
            if (!e->a.last[i]) continue;
            const AirValue *v = &f->v[i];
            if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < f->nvars)
              weight[v->imm] = air_pgo_add_sat(weight[v->imm], w);
          }
        }
        if ((f->e2k_opt_flags & AIR_E2K_OPT_CALLEE_SAVED) && !f->has_setjmp) {
          unsigned cslot = 0;
          while (cslot < AIR_E2K_CSAVE_COUNT) {
            unsigned best = f->nvars, best_w = 3u;
            for (unsigned i = 0; i < f->nvars; ++i) {
              if (e->a.var_reg[i] < 0 && weight[i] > best_w) {
                best = i;
                best_w = weight[i];
              }
            }
            if (best == f->nvars) break;
            e->a.var_reg[best] = (int)(AIR_E2K_CSAVE_FIRST + cslot);
            e->csave_mask |= 1u << cslot;
            ++cslot;
          }
        }
        unsigned threshold = 2u * e->plan.ncalls;
        unsigned budget = 32u;
        if (f->e2k_opt_flags & AIR_E2K_OPT_GREG_SPILL) {
          while (e->promoted_vars < budget && e->high < e->limit) {
            unsigned best = f->nvars, best_w = threshold;
            for (unsigned i = 0; i < f->nvars; ++i) {
              if (e->a.var_reg[i] < 0 && weight[i] > best_w) {
                best = i;
                best_w = weight[i];
              }
            }
            if (best == f->nvars) break;
            e->a.var_reg[best] = (int)e->high++;
            e->a.var_slot[best] = (int)e->a.var_slots++;
            ++e->promoted_vars;
          }
        }
        for (unsigned i = 0; i < f->nvars; ++i) {
          if (e->a.var_reg[i] < 0)
            e->a.var_slot[i] = (int)e->a.var_slots++;
        }
      } else {
        for (unsigned i = 0; i < f->nvars; ++i) e->a.var_slot[i] = (int)e->a.var_slots++;
      }
      free(weight);
    } else {
      /* Across a call variables have stable homes, separate from SSA spills. */
      for (unsigned i = 0; i < f->nvars; ++i) e->a.var_slot[i] = (int)e->a.var_slots++;
    }
  }
  /* Promote cross-call block-local SSA values into remaining callee-saved
   * %g26..%g31 slots using AirLoopInfo nesting depths. */
  if (e->plan.ncalls && (f->e2k_opt_flags & AIR_E2K_OPT_CALLEE_SAVED) &&
      !f->has_setjmp && e->csave_mask != 0x3fu) {
    unsigned var_csave_mask = e->csave_mask;
    unsigned n_rets = 0;
    for (unsigned k = 0; k < f->nb; ++k)
      if (f->block[k].exit == AIR_RET) ++n_rets;
    for (unsigned k = 0; k < f->nb; ++k) {
      const AirBlock *b = &f->block[k];
      if (e->blk_first_call[k] >= b->end) continue;
      uint8_t ldepth = e->has_loop_info ? air_loop_depth_of(&e->loop_info, k) : 0;
      unsigned g_until[AIR_E2K_CSAVE_COUNT] = {0};
      for (;;) {
        unsigned best = f->nv, best_score = 0, best_cslot = AIR_E2K_CSAVE_COUNT;
        for (unsigned i = b->start; i < b->end; ++i) {
          if (!e->a.last[i] || e->a.last[i] <= i + 1 ||
              f->v[i].op == AIR_IMM || f->v[i].type == AIR_F32 ||
              e->a.reg[i] >= (int)AIR_E2K_CSAVE_FIRST) continue;
          unsigned end_lim = e->a.last[i] - 1;
          unsigned crossed = 0;
          for (unsigned j = i + 1; j < end_lim && j < b->end; ++j)
            if (e->a.last[j] && air_e2k_call_site(f, &f->v[j])) ++crossed;
          if (!crossed) continue;
          unsigned uses = 0;
          unsigned ulim = e->a.last[i] < b->end ? e->a.last[i] : b->end;
          for (unsigned j = i + 1; j < ulim; ++j) {
            if (!e->a.last[j]) continue;
            const AirValue *uv = &f->v[j];
            int n = air_mode_arity(uv->op, uv->aux);
            if ((n >= 1 && uv->a == i) || (n >= 2 && uv->b == i) || (n >= 3 && uv->c == i)) ++uses;
            if (uv->op == AIR_CALL) {
              const AirCall *c = &f->calls[uv->aux];
              if (!c->is_short && uv->a == i) ++uses;
              for (unsigned a = 0; a < c->nargs; ++a)
                if (f->call_args[c->arg_start + a].val == i) ++uses;
              if (c->has_vargc_val && c->vargc_val == i) ++uses;
            }
          }
          if (air_exit_has_value(b->exit) && b->result == i) ++uses;
          unsigned body_mem = e->a.reg[i] >= 0 ? (2u * crossed) : (1u + uses);
          if (body_mem < 2u) continue;
          unsigned cand_cslot = AIR_E2K_CSAVE_COUNT;
          for (unsigned c = 0; c < AIR_E2K_CSAVE_COUNT; ++c) {
            if (var_csave_mask & (1u << c)) continue;
            if (g_until[c] > i + 1) continue;
            if ((e->csave_mask & (1u << c)) || cand_cslot == AIR_E2K_CSAVE_COUNT) {
              cand_cslot = c;
              if (e->csave_mask & (1u << c)) break;
            }
          }
          if (cand_cslot == AIR_E2K_CSAVE_COUNT) continue;
          int already_saved = !!(e->csave_mask & (1u << cand_cslot));
          unsigned weight = ldepth == 0 ? 1u : (ldepth == 1 ? 8u : 32u);
          unsigned save_cost = already_saved ? 0u : (1u + (n_rets ? n_rets : 1u));
          if (body_mem * weight <= save_cost) continue;
          if (!already_saved && e->a.reg[i] >= 0 && crossed == 1 && !ldepth && n_rets > 1)
            continue;
          unsigned score = body_mem * weight;
          if (score > best_score) {
            best_score = score;
            best = i;
            best_cslot = cand_cslot;
          }
        }
        if (best == f->nv) break;
        if (e->a.reg[best] >= 0) {
          unsigned old_r = (unsigned)e->a.reg[best];
          for (unsigned ci = 0; ci < e->plan.ncalls; ++ci) {
            AirE2kCallLive *lv = &e->plan.calls[ci];
            if (lv->at > best && lv->at + 1 < e->a.last[best] &&
                (lv->regs[old_r / 64] & (UINT64_C(1) << (old_r % 64)))) {
              lv->regs[old_r / 64] &= ~(UINT64_C(1) << (old_r % 64));
              if (lv->count) --lv->count;
            }
          }
        }
        e->a.reg[best] = (int)(AIR_E2K_CSAVE_FIRST + best_cslot);
        e->a.spill[best] = -1;
        g_until[best_cslot] = e->a.last[best];
        e->csave_mask |= 1u << best_cslot;
      }
    }
  }
  /* Promote unescaped 8-byte private scalar frame slots (-8, -16, ...) into
   * unused leaf window GPRs (%dr) or remaining non-leaf %g26..%g31 slots. */
  e->nframe_regs = 0;
  int exp_skip = 0;
#if AIR_EXPERIMENTAL_E2K_UNROLL
  if (f->e2k_unroll_factor) exp_skip = 1;
#endif
#if AIR_EXPERIMENTAL_E2K_SSA
  if (f->e2k_ssa_flags) exp_skip = 1;
#endif
  if (e->private_frame && logical && !exp_skip && !f->has_setjmp) {
    AirScalarFrameSlot fslots[8];
    unsigned cnt = air_collect_scalar_frame_slots(f, &e->a, fslots, 8, 0);
    if (cnt > 0 && (!e->plan.ncalls || (f->e2k_opt_flags & AIR_E2K_OPT_CALLEE_SAVED))) {
      unsigned fweight[8] = {0}, fuses[8] = {0};
      for (unsigned k = 0; k < f->nb; ++k) {
        const AirBlock *b = &f->block[k];
        unsigned bw = e2k_loop_weight(e, k);
        for (unsigned i = b->start; i < b->end; ++i) {
          if (!e->a.last[i]) continue;
          const AirValue *v = &f->v[i];
          if ((v->op == AIR_LOAD || v->op == AIR_STORE) &&
              f->v[v->a].op == AIR_FRAME_ADDR) {
            int64_t off = (int64_t)f->v[v->a].imm;
            for (unsigned s = 0; s < cnt; ++s) {
              if (fslots[s].offset == off) {
                fweight[s] = air_pgo_add_sat(fweight[s], bw);
                ++fuses[s];
                break;
              }
            }
          }
        }
      }
      {
        uint32_t picked = 0;
        for (unsigned step = 0; step < cnt; ++step) {
          unsigned best = cnt, best_w = 0;
          for (unsigned s = 0; s < cnt; ++s) {
            if (picked & (1u << s)) continue;
            if (!e->plan.ncalls) {
              if (fuses[s] < 2u) continue;
            } else {
              /* Non-leaf %g26..%g31 promotion adds prologue/epilogue save/restore
               * traffic on every call; only promote loop-hot or heavily reused slots. */
              if (fuses[s] < 5u && fweight[s] < 12u) continue;
            }
            if (fweight[s] > best_w) { best_w = fweight[s]; best = s; }
          }
          if (best == cnt) break;
          picked |= 1u << best;
          if (!e->plan.ncalls) {
            unsigned lim = e->limit;
#if AIR_E2K_LINK_BYPASS
            if (mirror(e) && e->high < GPR_LIMIT - 2) lim = GPR_LIMIT - 2;
#endif
            if (e->high >= lim) break;
            e->frame_reg_off[e->nframe_regs] = fslots[best].offset;
            e->frame_reg_id[e->nframe_regs] = (int)e->high++;
            ++e->nframe_regs;
          } else {
            unsigned cslot = 0;
            while (cslot < AIR_E2K_CSAVE_COUNT && (e->csave_mask & (1u << cslot))) ++cslot;
            if (cslot >= AIR_E2K_CSAVE_COUNT) break;
            e->frame_reg_off[e->nframe_regs] = fslots[best].offset;
            e->frame_reg_id[e->nframe_regs] = (int)(AIR_E2K_CSAVE_FIRST + cslot);
            e->csave_mask |= 1u << cslot;
            ++e->nframe_regs;
          }
        }
        if (e->nframe_regs == cnt) logical = 0;
      }
    }
  }
  unsigned csave_cnt = 0;
  for (unsigned m = e->csave_mask; m; m &= m - 1u) ++csave_cnt;
  uint64_t spill = max_args > 8 ? (uint64_t)(max_args - 8) * 8 : 0;
  uint64_t saves = spill + (uint64_t)e->a.slots * 8;
  uint64_t vars = saves + e->plan.call_slots * 8;
  uint64_t homes = vars + (uint64_t)e->a.var_slots * 8;
  uint64_t csaves = homes + (e->incoming ? 80 : 0);
  uint64_t size = align16(csaves + (uint64_t)csave_cnt * 8);
  uint64_t base = size;
  /* Negative-offset locals occupy [logical - frame_size, logical) and
   * positive-offset caller-home slots occupy [logical, logical + neg_span + 16). */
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
  e->csaves = (unsigned)csaves;
  e->logical = (unsigned)base;
  e->frame_size = (unsigned)size;
  return 1;
}

static int prologue(Emitter *e, int keep_open) {
  e->prologue_fused = 0;
  if (!window(e, 1)) return 0;
#if AIR_E2K_LINK_BYPASS
  if (mirror(e) && e->plan.ncalls) {
    move(e, air_e2k_r(AIR_E2K_MIRROR_LR), REG(LINK));
    move(e, air_e2k_r(AIR_E2K_MIRROR_FP), REG(FP));
    alu(e, AIR_E2K_SUBD, FP, SP, IMM(16));
    alu(e, AIR_E2K_SUBD, SP, SP, IMM(e->frame_size));
  } else
#endif
  if (!e->prologue_fused) {
    if (e->frame_size) alu(e, AIR_E2K_SUBD, SP, SP, IMM(e->frame_size));
    if (e->plan.ncalls) {
      slot(e, &e->stats.caller_fp, 0, FP, e->frame_size - 16);
      slot(e, &e->stats.return_pc, 0, LINK, e->frame_size - 8);
      alu(e, AIR_E2K_ADDD, FP, SP, IMM(e->frame_size - 16));
    }
  }
  for (unsigned i = 0; i <= AIR_E2K_TAIL; ++i)
    if (e->incoming & (1u << i)) slot(e, &e->stats.argument_homes, 0, gpr(i), e->homes + i*8);
  if (e->csave_mask) {
    unsigned coff = e->csaves;
    for (unsigned k = 0; k < AIR_E2K_CSAVE_COUNT; ++k) {
      if (!(e->csave_mask & (1u << k))) continue;
      slot(e, &e->stats.caller_saves, 0, air_e2k_g(26u + k), coff);
      coff += 8;
    }
  }
  if (e->promoted_vars && e->plan.ncalls) {
    /* Clear promoted non-leaf caller-saved AirVar GPRs so any early call-save
     * stores a tag-0 word (required for QEMU-e2k and clean on E8C2). Leaf
     * functions never call-save, so skip dead zero-inits there. */
    for (unsigned i = 0; i < e->f->nvars; ++i)
      if (e->a.var_reg[i] >= 0 && e->a.var_reg[i] < (int)AIR_E2K_CSAVE_FIRST)
        move(e, gpr((unsigned)e->a.var_reg[i]), IMM(0));
  }
  if (keep_open && e->n + 32 < e->region_cap) return !e->reason;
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

/* Thread through empty unconditional jump/fallthrough trampoline blocks so
 * branches jump directly to the real destination instead of paying +6c per
 * intermediate ibranch hop (common in GrHLine/GrVLine nested if/else tails). */
static unsigned thread_target(const Emitter *e, unsigned target) {
  if (!(e->f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY) || e->f->e2k_blocks)
    return target;
  for (unsigned hops = 0; hops < 8 && target < e->f->nb; ++hops) {
    const AirBlock *tb = &e->f->block[target];
    int empty = 1;
    for (unsigned i = tb->start; i < tb->end; ++i) {
      if (e->a.last[i]) { empty = 0; break; }
    }
    if (!empty) break;
    if (tb->exit == AIR_JMP && tb->target != target) target = tb->target;
    else if (tb->exit == AIR_NEXT && target + 1 < e->f->nb) target = target + 1;
    else break;
  }
  return target;
}

static int end_branch(Emitter *e, unsigned cur_block, unsigned target, unsigned condition) {
  /* Give the hardware a prefetch lead when there is useful work to overlap,
   * or on backward loop edges where DISP+CT (5c max) always beats ibranch
   * (6-7c penalty per iteration). */
  target = thread_target(e, target);
  int is_backedge = target <= cur_block;
  e->branch_site = UINT_MAX;
  int ipd_opt = !!(e->f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY);
  /* For 100%-taken unconditional jumps (AIR_JMP) and backward loop edges,
   * DISP+CT costs max(R, 5) cycles whereas IBRANCH costs R + 6 cycles, so
   * DISP+CT strictly dominates IBRANCH for every region length R >= 1. */
  int always_disp = is_backedge || (ipd_opt && condition == AIR_E2K_ALWAYS);
  /* A not-taken conditional ct only waits 2 cycles after disp (control-transfer.md:196),
   * so disp+ct strictly beats ibranch (+6c taken) on >= 2-cycle conditional blocks. */
  int use_disp = always_disp
      ? (e->n >= 1 && e->n <= e->region_cap - 2)
      : (ipd_opt
          ? (e->n >= 2 && e->n <= e->region_cap - 2 && estimate_region_cycles(e) >= 2)
          : (e->n >= 5 && e->n <= e->region_cap - 2));
  if (use_disp) {
    /* Omit SS.ipd (implicit ipd=3) on v4/v5 matching MCST LCC: ipd=1 adds a
     * 4-8B SS syllable per disp, saves 0c on L1I hits, and loses +8..144c on
     * cold L2/DRAM targets (relcc2 control-transfer.md:54-69, 344-368). */
    issue(e, (AirE2kInsn){.control=AIR_E2K_PREP_DISP, .dst=2, .src2=IMM(0), .ipd=0});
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
  int ordered = air_mem_is_volatile(v);
  if (width_code(width) < 0 || air_mem_has_unknown_mode(v))
    return reject(e, "invalid e2k memory access width");
  unsigned base, mem_bucket = 0;
  AirE2kOperand displacement;
  unsigned fold_base = 0, fold_idx = UINT_MAX;
  uint64_t fold_off = 0;
  int fk = 0;
  if (e->f->v[v->a].op == AIR_FRAME_ADDR) {
    base = SP;
    if (e->f->e2k_stats) count_access(&e->stats.direct_frame, !store);
    uint64_t sp_off = (uint64_t)((int64_t)e->logical + (int64_t)e->f->v[v->a].imm);
    displacement = IMM(sp_off);
    if (e->private_frame) mem_bucket = 1u + (unsigned)(sp_off / 8u);
  } else if ((e->f->e2k_opt_flags & AIR_E2K_OPT_ADDR_FOLD) &&
             !e->a.last[v->a] &&
             (fk = e2k_fold_addr(e->f, v->a, &fold_base, &fold_idx, &fold_off))) {
    if (fk == 2) {
      unsigned ta = pick_tmp(e, X), tb = pick_tmp(e, Y);
      base = force(e, read_value(e, fold_base, ta), ta);
      displacement = read_value(e, fold_idx, tb);
    } else if (e->f->v[fold_base].op == AIR_FRAME_ADDR) {
      base = SP;
      displacement = IMM((uint64_t)((int64_t)e->logical + (int64_t)e->f->v[fold_base].imm + (int64_t)fold_off));
    } else {
      unsigned ta = pick_tmp(e, X);
      base = force(e, read_value(e, fold_base, ta), ta);
      displacement = IMM(fold_off);
    }
  } else {
    unsigned ta = pick_tmp(e, X);
    AirE2kOperand addr = read_value(e, v->a, ta);
    base = addr.kind ? U(0) : (unsigned)addr.value;
    displacement = addr.kind ? addr : IMM(0);
  }
  if (store) {
    unsigned tb = pick_tmp(e, Z);
    d = force(e, read_value(e, v->b, tb), tb);
  }
  /* Addressable frame storage is NOT a disjoint scheduler slot unless
   * private_frame proved no frame address escapes and all accesses are
   * aligned 8-byte words. */
#if AIR_EXPERIMENTAL_E2K_UNROLL
  if (e->ordered_guest_memory && !ordered)
    issue(e, (AirE2kInsn){.op=memory_op(width, store), .dst=d, .src1=base,
        .src2=displacement, .ordered_memory=1});
  else
#endif
    issue(e, (AirE2kInsn){.op=memory_op(width, store), .dst=d, .src1=base,
        .src2=displacement, .memory=ordered ? 0u : mem_bucket,
        .volatile_memory=(uint8_t)ordered});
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
      if (e->a.var_reg[i] < 0 || e->a.var_reg[i] >= (int)AIR_E2K_CSAVE_FIRST) continue;
      slot(e, &e->stats.variables, load, gpr((unsigned)e->a.var_reg[i]),
           e->vars + (unsigned)e->a.var_slot[i] * 8);
    }
  }
}

static int tail_call(Emitter *e, unsigned id) {
  const AirValue *v = &e->f->v[id];
  const AirCall *call = &e->f->calls[v->aux];
  /* Tail-call in our jump-only guest ABI: prepare callee in %ctpr1, load
   * register args while callee-saved %g26..%g31 are still live, then restore
   * %g26..%g31, caller FP, caller LINK (%dr8), pop frame, and jump via ct %ctpr1.
   * Callee's ct %ctpr3 returns directly to our caller with zero continuation
   * overhead and O(1) stack space. */
  AirE2kOperand target;
  if (call->is_short) {
    if (!data_address(e, X, call->short_data_idx, 0, 1)) return 0;
    target = REG(X);
  } else target = read_value(e, v->a, X);
  issue(e, (AirE2kInsn){.control=AIR_E2K_PREP_MOVTD, .dst=1, .src2=target});
  for (unsigned j = 0; j < call->nargs; ++j) {
    unsigned src = e->f->call_args[call->arg_start + j].val;
    AirE2kOperand val = read_value(e, src, pick_tmp(e, Y));
    move(e, gpr(j), val);
  }
  if (e->csave_mask) {
    unsigned coff = e->csaves;
    for (unsigned k = 0; k < AIR_E2K_CSAVE_COUNT; ++k) {
      if (!(e->csave_mask & (1u << k))) continue;
      slot(e, &e->stats.caller_saves, 1, air_e2k_g(26u + k), coff);
      coff += 8;
    }
  }
  slot(e, &e->stats.return_pc, 1, LINK, e->frame_size - 8);
  slot(e, &e->stats.caller_fp, 1, FP, e->frame_size - 16);
  if (e->frame_size) alu(e, AIR_E2K_ADDD, SP, SP, IMM(e->frame_size));
  control(e, AIR_E2K_CT, 1, IMM(0), 0);
  ++e->stats.return_sites;
  return flush(e);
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

static int local_cmp_branch(Emitter *e, AirE2kOpcode cmp_op, unsigned lhs,
                            AirE2kOperand rhs, unsigned invert, unsigned *site) {
  if (!(e->f->e2k_opt_flags & AIR_E2K_OPT_T9_BRANCH)) {
    alu(e, cmp_op, 0, lhs, rhs);
    return local_branch(e, P(0, invert), site);
  }
  e->branch_site = UINT_MAX;
  issue(e, (AirE2kInsn){.op = cmp_op, .dst = 0, .src1 = lhs, .src2 = rhs,
                        .condition = invert, .control = AIR_E2K_CMP_IBRANCH});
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

  /* Unsigned subtraction covers both sides of the arena. Type-9 ctcond
   * (%MLOCK || ~%cmpN) checks in-bounds with 0-cycle wait on the hot path. */
  unsigned outside, within;
  unsigned addr = force(e, read_value(e, v->a, X), X);
  alu(e, AIR_E2K_SUBD, Y, addr, IMM(f->bc_base));
  if (!local_cmp_branch(e, AIR_E2K_CMPBDB, Y, IMM(f->bc_span), 1, &outside)) return 0;

  /* One signed shadow byte per granule: 0..8 valid bytes, negative for
   * poison. A straddling access needs exact verification by the reporter,
   * which can return normally. Save live values only on that cold path. */
  alu(e, AIR_E2K_SHRD, Z, Y, IMM(3));
  alu(e, AIR_E2K_ANDD, Y, Y, IMM(7));
  alu(e, AIR_E2K_LDB, Z, Z, IMM(f->bc_shadow));
  alu(e, AIR_E2K_ADDD, Y, Y, IMM((unsigned)v->aux));
  if (!extend(e, Z, REG(Z), 1, 1)) return 0;
  return local_cmp_branch(e, AIR_E2K_CMPLEDB, Y, REG(Z), 0, &within) &&
         guest_call(e, id, NO_REG, addr) && flush(e) && align_target(e) &&
         patch_to_here(e, outside) && patch_to_here(e, within);
}

/* Return a condition usable directly by CT, IBRANCH and MERGED. Predicates
 * are local to the current expression and never live across calls. */
static unsigned compare(Emitter *e, const AirValue *v) {
  unsigned pr = pick_pred(e);
  if (v->op == AIR_ZERO) {
    unsigned tx = pick_tmp(e, X);
    int is32 = e2k_is_i32(e->f->v[v->a].type);
    AirE2kOperand av = read_value(e, v->a, tx);
    alu(e, is32 ? AIR_E2K_CMPESB : AIR_E2K_CMPEDB, pr, U(0), is32 ? narrow_imm(av) : av);
    return P(pr, 0);
  }
  AirCc cc = (AirCc)v->aux;
  unsigned a = v->a, b = v->b;
  int fp = v->op == AIR_FCMP;
  int single = e->f->v[a].type == AIR_F32;
  int is32 = !fp && e2k_is_i32(e->f->v[a].type) && e2k_is_i32(e->f->v[b].type);
  int swap = cc == AIR_CC_SGT || cc == AIR_CC_SGE || cc == AIR_CC_UGT || cc == AIR_CC_UGE;
  int invert = !fp && cc == AIR_CC_NE;
  if ((cc == AIR_CC_EQ || cc == AIR_CC_NE) && e->f->v[a].op == AIR_IMM) swap = 1;
  /* For integer >/>= against an immediate > 31, invert the compare instead of
   * swapping the immediate onto src1 (which only holds 5-bit constants and
   * would otherwise force an extra addd + 2-cycle stall on every loop test). */
  if (!fp && swap && (e->f->e2k_opt_flags & AIR_E2K_OPT_FP_OPT) &&
      e->f->v[b].op == AIR_IMM && e->f->v[a].op != AIR_IMM &&
      air_e2k_target_e2k_invert_compare(is32 ? (uint32_t)e->f->v[b].imm : e->f->v[b].imm)) {
    swap = 0;
    invert = 1;
    switch (cc) {
    case AIR_CC_SGT: cc = AIR_CC_SLE; break;
    case AIR_CC_SGE: cc = AIR_CC_SLT; break;
    case AIR_CC_UGT: cc = AIR_CC_ULE; break;
    case AIR_CC_UGE: cc = AIR_CC_ULT; break;
    default: break;
    }
  }
  if (swap) { unsigned t = a; a = b; b = t; }
  unsigned tx = pick_tmp(e, X), ty = pick_tmp(e, Y);
  AirE2kOperand la = read_value(e, a, tx);
  unsigned lhs = left(e, is32 ? narrow_imm(la) : la, tx);
  AirE2kOperand rhs = read_value(e, b, ty);
  if (is32) rhs = narrow_imm(rhs);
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
  } else if (is32) {
    switch (cc) {
    case AIR_CC_EQ: case AIR_CC_NE: op = AIR_E2K_CMPESB; break;
    case AIR_CC_SLT: case AIR_CC_SGT: op = AIR_E2K_CMPLSB; break;
    case AIR_CC_SLE: case AIR_CC_SGE: op = AIR_E2K_CMPLESB; break;
    case AIR_CC_ULT: case AIR_CC_UGT: op = AIR_E2K_CMPBSB; break;
    default: op = AIR_E2K_CMPBESB; break;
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
  return P(pr, invert);
}

static int binary(Emitter *e, const AirValue *v, unsigned d) {
  int single = v->type == AIR_F32;
  int is32 = e2k_is_i32(v->type);
  AirE2kOpcode op;
  switch (v->op) {
  case AIR_ADD: op = is32 ? AIR_E2K_ADDS : AIR_E2K_ADDD; break;
  case AIR_SUB: op = is32 ? AIR_E2K_SUBS : AIR_E2K_SUBD; break;
  case AIR_MUL: op = is32 ? AIR_E2K_MULS : AIR_E2K_MULD; break;
  case AIR_UMULHI: op = AIR_E2K_UMULHD; is32 = 0; break;
  case AIR_SDIV: case AIR_SMOD: op = is32 ? AIR_E2K_SDIVS : AIR_E2K_SDIVD; break;
  case AIR_UDIV: case AIR_UMOD: op = is32 ? AIR_E2K_UDIVS : AIR_E2K_UDIVD; break;
  case AIR_AND: op = is32 ? AIR_E2K_ANDS : AIR_E2K_ANDD; break;
  case AIR_OR: op = is32 ? AIR_E2K_ORS : AIR_E2K_ORD; break;
  case AIR_XOR: op = is32 ? AIR_E2K_XORS : AIR_E2K_XORD; break;
  case AIR_SHL: op = is32 ? AIR_E2K_SHLS : AIR_E2K_SHLD; break;
  case AIR_SHR: op = is32 ? AIR_E2K_SHRS : AIR_E2K_SHRD; break;
  case AIR_SAR: op = is32 ? AIR_E2K_SARS : AIR_E2K_SARD; break;
  case AIR_FADD: op = single ? AIR_E2K_FADDS : AIR_E2K_FADDD; is32 = 0; break;
  case AIR_FSUB: op = single ? AIR_E2K_FSUBS : AIR_E2K_FSUBD; is32 = 0; break;
  case AIR_FMUL: op = single ? AIR_E2K_FMULS : AIR_E2K_FMULD; is32 = 0; break;
  case AIR_FDIV: op = single ? AIR_E2K_FDIVS : AIR_E2K_FDIVD; is32 = 0; break;
  default: return reject(e, "unsupported e2k binary operation");
  }
  unsigned a = v->a, b = v->b;
  if (e->f->v[a].op == AIR_IMM &&
      air_e2k_target_e2k_commute_immediate(is32 ? (uint32_t)e->f->v[a].imm : e->f->v[a].imm) &&
      (v->op == AIR_ADD || v->op == AIR_MUL || v->op == AIR_UMULHI ||
       v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR)) {
    a = v->b; b = v->a;
  }
  if ((e->f->e2k_opt_flags & AIR_E2K_OPT_FP_OPT) && e->f->v[b].op == AIR_IMM) {
    uint64_t imm = is32 ? (uint32_t)e->f->v[b].imm : e->f->v[b].imm;
    if (v->op == AIR_FDIV) {
      /* Exact IEEE-754 power-of-2 reciprocal: x / (+/-2^k) == x * (+/-2^-k)
       * bit-for-bit across all normal, subnormal, zero, Inf and NaN inputs
       * when both C and 1/C are normal. Replaces 14c 1-pipe fdiv with 4c 6-pipe fmul. */
      uint64_t inv_bits = 0;
      int ok = 0;
      if (!single) {
        uint64_t sign = imm >> 63, exp = (imm >> 52) & 0x7ffu;
        uint64_t mant = imm & ((UINT64_C(1) << 52) - 1u);
        if (!mant && exp >= 2u && exp <= 2045u) {
          inv_bits = (sign << 63) | ((2046u - exp) << 52);
          ok = 1;
        }
      } else {
        uint32_t u = (uint32_t)imm;
        uint32_t sign = u >> 31, exp = (u >> 23) & 0xffu, mant = u & 0x7fffffu;
        if (!mant && exp >= 2u && exp <= 253u) {
          inv_bits = (uint64_t)((sign << 31) | ((254u - exp) << 23));
          ok = 1;
        }
      }
      if (ok) {
        unsigned tx = pick_tmp(e, X);
        unsigned lhs = left(e, read_value(e, a, tx), tx);
        alu(e, single ? AIR_E2K_FMULS : AIR_E2K_FMULD, d, lhs, IMM(inv_bits));
        return !e->reason;
      }
    } else if (air_e2k_target_e2k_strength_reduce_power(imm) &&
               (v->op == AIR_MUL || v->op == AIR_UDIV || v->op == AIR_UMOD)) {
      unsigned shift = 0;
      for (uint64_t t = imm; t > 1u; t >>= 1) ++shift;
      unsigned tx = pick_tmp(e, X);
      AirE2kOperand la = read_value(e, a, tx);
      unsigned lhs = left(e, is32 ? narrow_imm(la) : la, tx);
      if (v->op == AIR_MUL)
        alu(e, is32 ? AIR_E2K_SHLS : AIR_E2K_SHLD, d, lhs, IMM(shift));
      else if (v->op == AIR_UDIV)
        alu(e, is32 ? AIR_E2K_SHRS : AIR_E2K_SHRD, d, lhs, IMM(shift));
      else
        alu(e, is32 ? AIR_E2K_ANDS : AIR_E2K_ANDD, d, lhs, IMM(imm - 1u));
      return !e->reason;
    }
  }
  unsigned tx = pick_tmp(e, X), ty = pick_tmp(e, Y);
  AirE2kOperand la = read_value(e, a, tx);
  unsigned lhs = left(e, is32 ? narrow_imm(la) : la, tx);
  AirE2kOperand rhs = read_value(e, b, ty);
  if (is32) rhs = narrow_imm(rhs);
  if (v->op == AIR_SMOD || v->op == AIR_UMOD) {
    /* SMODX and UMODX are 64-by-32, not general 64-bit remainder. */
    unsigned tz = pick_tmp(e, Z);
    alu(e, op, tz, lhs, rhs);
    alu(e, is32 ? AIR_E2K_MULS : AIR_E2K_MULD, tz, tz, rhs);
    alu(e, is32 ? AIR_E2K_SUBS : AIR_E2K_SUBD, d, lhs, REG(tz));
  } else alu(e, op, d, lhs, rhs);
  return !e->reason;
}

static int floating(Emitter *e, const AirValue *v, unsigned d) {
  int fp_opt = !!(e->f->e2k_opt_flags & AIR_E2K_OPT_FP_OPT);
  unsigned tx = fp_opt ? pick_tmp(e, X) : X;
  AirE2kOperand value = read_value(e, v->a, tx);
  int single = v->type == AIR_F32;
  switch (v->op) {
  case AIR_FMA: {
    /* Scalar FMA (a * b + c). E2K v3-v5 has no single-packet 3-operand FMA
     * encoding in ALF1; keep the hook clean for future v6 FMA/SIMD (`iset>=6`)
     * and lower cleanly to fmul + fadd on v3-v5. */
    unsigned ty = fp_opt ? pick_tmp(e, Y) : Y;
    unsigned tz = fp_opt ? pick_tmp(e, Z) : Z;
    unsigned lhs = left(e, value, tx);
    AirE2kOperand rhs = read_value(e, v->b, ty);
    AirE2kOperand add = read_value(e, v->c, tz);
    alu(e, single ? AIR_E2K_FMULS : AIR_E2K_FMULD, tx, lhs, rhs);
    alu(e, single ? AIR_E2K_FADDS : AIR_E2K_FADDD, d, tx, add);
    break;
  }
  case AIR_FNEG: case AIR_FABS: {
    uint64_t sign = UINT64_C(1) << (single ? 31 : 63);
    unsigned a = left(e, value, tx);
    if (v->op == AIR_FNEG) alu(e, AIR_E2K_XORD, d, a, IMM(sign));
    else alu(e, AIR_E2K_ANDD, d, a, IMM(sign-1));
    break;
  }
  case AIR_FSQRT:
    if (single) alu(e, AIR_E2K_FSQRTS, d, 0, value);
    else {
      unsigned ty = fp_opt ? pick_tmp(e, Y) : Y;
      unsigned src = force(e, value, tx);
      alu(e, AIR_E2K_FSQRTID, ty, 0, REG(src));
      alu(e, AIR_E2K_FSQRTTD, d, src, REG(ty));
    }
    break;
  case AIR_FCONVERT:
    alu(e, single ? AIR_E2K_FDTOFS : AIR_E2K_FSTOFD, d, 0, value);
    break;
  case AIR_I2F:
    if (e->f->v[v->a].type == AIR_I32)
      alu(e, single ? AIR_E2K_ISTOFS : AIR_E2K_ISTOFD, d, 0, narrow_imm(value));
    else
      alu(e, single ? AIR_E2K_IDTOFS : AIR_E2K_IDTOFD, d, 0, value);
    break;
  case AIR_U2F: {
    if (e->f->v[v->a].type == AIR_U32) {
      /* Unsigned 32-bit values fit losslessly in signed 64-bit [0..2^32-1]. */
      if (!extend(e, tx, value, 4, 0)) return 0;
      alu(e, single ? AIR_E2K_IDTOFS : AIR_E2K_IDTOFD, d, 0, REG(tx));
      break;
    }
    /* For the unsigned upper half, halve with a sticky low bit and
     * double after conversion. No double rounding through f64 for f32. */
    unsigned ty = fp_opt ? pick_tmp(e, Y) : Y;
    unsigned tz = fp_opt ? pick_tmp(e, Z) : Z;
    unsigned p1 = fp_opt ? pick_pred(e) : 1u;
    unsigned src = force(e, value, tx);
    alu(e, AIR_E2K_CMPLDB, p1, src, IMM(0));
    alu(e, AIR_E2K_SHRD, ty, src, IMM(1));
    alu(e, AIR_E2K_ANDD, tz, src, IMM(1));
    alu(e, AIR_E2K_ORD, ty, ty, REG(tz));
    merge(e, ty, src, REG(ty), P(p1, 0));
    alu(e, single ? AIR_E2K_IDTOFS : AIR_E2K_IDTOFD, d, 0, REG(ty));
    issue(e, (AirE2kInsn){.op=single ? AIR_E2K_FADDS : AIR_E2K_FADDD,
                           .dst=d, .src1=d, .src2=REG(d), .condition=P(p1, 0)});
    break;
  }
  case AIR_F2I: case AIR_F2U: {
    /* Truncating conversion returns INT64_MIN for invalid inputs.
     * AIR requires saturation and zero for NaNs, including negative NaNs. */
    single = e->f->v[v->a].type == AIR_F32;
    unsigned src = force(e, value, tx);
    AirE2kOpcode lt = single ? AIR_E2K_FCMPLTSB : AIR_E2K_FCMPLTDB;
    AirE2kOpcode cvt = single ? AIR_E2K_FSTOIDTR : AIR_E2K_FDTOIDTR;
    uint64_t two63 = single ? UINT64_C(0x5f000000) : UINT64_C(0x43e0000000000000);
    uint64_t two64 = single ? UINT64_C(0x5f800000) : UINT64_C(0x43f0000000000000);
    unsigned p1 = fp_opt ? pick_pred(e) : 1u;
    unsigned p2 = fp_opt ? pick_pred(e) : 2u;
    alu(e, lt, p2, src, IMM(two63));
    if (v->op == AIR_F2I) {
      alu(e, single ? AIR_E2K_FCMPUODSB : AIR_E2K_FCMPUODDB, p1, src, REG(src));
      alu(e, cvt, d, 0, REG(src));
      merge(e, d, d, IMM(INT64_MAX), P(p2, 1));
      merge(e, d, d, IMM(0), P(p1, 0));
    } else {
      unsigned p3 = fp_opt ? pick_pred(e) : 3u;
      unsigned ty = fp_opt ? pick_tmp(e, Y) : Y;
      alu(e, lt, p1, U(0), REG(src));
      alu(e, lt, p3, src, IMM(two64));
      alu(e, single ? AIR_E2K_FSUBS : AIR_E2K_FSUBD, ty, src, IMM(two63));
      merge(e, ty, ty, REG(src), P(p2, 0));
      alu(e, cvt, d, 0, REG(ty));
      issue(e, (AirE2kInsn){.op=AIR_E2K_XORD, .dst=d, .src1=d,
                             .src2=IMM(UINT64_C(1)<<63), .condition=P(p2, 1)});
      merge(e, d, d, IMM(UINT64_MAX), P(p3, 1));
      merge(e, d, d, IMM(0), P(p1, 1));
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
  AirMemoryKind memkind=air_memory_kind(v->op, v->aux);
  if (!(memkind == AIR_MEM_FILL_BYTE)) b = force(e, read_value(e, v->b, Y), Y);
  if (vector) {
    static const AirE2kOpcode ops[] = {AIR_E2K_ANDD, AIR_E2K_ORD, AIR_E2K_XORD};
    unsigned c = force(e, read_value(e, v->c, Z), Z);
    for (unsigned i = 0; i < 2; ++i) {
      alu(e, AIR_E2K_LDD, gpr(16+i), b, IMM(i*8));
      alu(e, AIR_E2K_LDD, gpr(18+i), c, IMM(i*8));
      alu(e, ops[v->aux], gpr(16+i), gpr(16+i), REG(gpr(18+i)));
    }
  } else if ((memkind == AIR_MEM_FILL_BYTE)) {
    if (!air_memory_mode_valid(v->aux)) return reject(e, "invalid e2k fill byte");
    move(e, Y, IMM(air_memory_fill_byte(v->aux) * UINT64_C(0x0101010101010101)));
  } else {
    unsigned src = 16;
    for (unsigned i = 0; i < n;) {
      unsigned width = chunk(n - i);
      alu(e, memory_op(width, 0), gpr(src), b, IMM(i));
      if ((memkind == AIR_MEM_COMPARE_DIFFERENT)) {
        alu(e, memory_op(width, 0), gpr(17), a, IMM(i));
        alu(e, AIR_E2K_XORD, gpr(18), gpr(16), REG(gpr(17)));
        alu(e, AIR_E2K_ORD, gpr(19), i ? gpr(19) : U(0), REG(gpr(18)));
      } else ++src;
      i += width;
    }
    if ((memkind == AIR_MEM_COMPARE_DIFFERENT)) {
      alu(e, AIR_E2K_CMPEDB, 0, gpr(19), IMM(0));
      merge(e, d, U(0), IMM(1), P(0, 1));
      return !e->reason;
    }
  }
  unsigned src = 16;
  for (unsigned i = 0; i < n;) {
    unsigned width = chunk(n - i);
    alu(e, memory_op(width, 1), (memkind == AIR_MEM_FILL_BYTE) ? Y : gpr(src++), a, IMM(i));
    i += width;
  }
  move(e, d, REG(a));
  return !e->reason;
}

/* Color-keyed 8-bit blit: for i in [0, len): if (src[i] != key) dst[i] = src[i].
 * On E8C2 (iset >= 5), processes 32 bytes/iter (2x128-bit QPF SIMD) inside an
 * %lsr1 hardware loop using L1D doubleword loads (avoiding v5 LDQP L1 bypass) +
 * qppackdl/qpcmpeqb/qpand/qpandn/qpor/qpswitchd, followed by a branch-free
 * predicated %lsr1 byte tail. Returns original dst. */
static int blit_key8(Emitter *e, const AirValue *v, unsigned d) {
  if (v->imm > 255u) return reject(e, "invalid e2k blit_key8 key");
  uint64_t key = v->imm & 0xffu;
  unsigned a = force(e, read_value(e, v->a, X), X);
  unsigned b = force(e, read_value(e, v->b, Y), Y);
  unsigned c = force(e, read_value(e, v->c, Z), Z);
  unsigned r_ret = gpr(16), r_dst = gpr(17), r_src = gpr(18), r_len = gpr(19);
  unsigned q_key = gpr(20);
  move(e, r_ret, REG(a));
  move(e, r_dst, REG(a));
  move(e, r_src, REG(b));
  move(e, r_len, REG(c));
  unsigned br_done0 = 0;
  if (!local_cmp_branch(e, AIR_E2K_CMPEDB, r_len, IMM(0), 0, &br_done0)) return 0;

  unsigned br_tail_len = 0, br_tail_ovl = 0, br_done1 = 0;
  int use_vec = (e->iset >= 5);
  if (use_vec) {
    if (!local_cmp_branch(e, AIR_E2K_CMPBDB, r_len, IMM(32), 0, &br_tail_len)) return 0;

    /* Guard forward overlap (dst - src < 32 unsigned) for byte-exact semantics. */
    alu(e, AIR_E2K_SUBD, X, r_dst, REG(r_src));
    if (!local_cmp_branch(e, AIR_E2K_CMPBDB, X, IMM(32), 0, &br_tail_ovl)) return 0;

    uint64_t key64 = key * UINT64_C(0x0101010101010101);
    alu(e, AIR_E2K_SHRD, X, r_len, IMM(5));
    alu(e, AIR_E2K_ANDD, r_len, r_len, IMM(31));
    move(e, q_key, IMM(key64));
    alu(e, AIR_E2K_QPPACKDL, q_key, q_key, REG(q_key));
    alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR, 0, IMM(UINT64_C(0x1000002000000000)));
    alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR1, 0, REG(X));
    if (!flush(e)) return 0;

    unsigned disp_vec = e->length;
    AirE2kBundle disp_pkt = {0};
    if (!air_e2k_disp(&disp_pkt, 2, 8) || !air_e2k_nop(&disp_pkt, 4) ||
        !append(e, &disp_pkt) || !align_target(e))
      return 0;
    if (!air_e2k_patch_disp(e->code + disp_vec, e->length - disp_vec,
                            (int64_t)e->length - (int64_t)disp_vec))
      return reject(e, "e2k blit_key8 vec disp patch failed");

    unsigned s0 = gpr(21), s1 = gpr(22), s2 = gpr(23), s3 = gpr(24);
    unsigned d0 = gpr(25), d1 = gpr(26), d2 = gpr(27), d3 = gpr(28);
    unsigned m0 = gpr(29), m1 = gpr(30);
    alu(e, AIR_E2K_LDD, s0, r_src, IMM(0));
    alu(e, AIR_E2K_LDD, s1, r_src, IMM(8));
    alu(e, AIR_E2K_LDD, s2, r_src, IMM(16));
    alu(e, AIR_E2K_LDD, s3, r_src, IMM(24));
    alu(e, AIR_E2K_LDD, d0, r_dst, IMM(0));
    alu(e, AIR_E2K_LDD, d1, r_dst, IMM(8));
    alu(e, AIR_E2K_LDD, d2, r_dst, IMM(16));
    alu(e, AIR_E2K_LDD, d3, r_dst, IMM(24));
    alu(e, AIR_E2K_QPPACKDL, s0, s1, REG(s0));
    alu(e, AIR_E2K_QPPACKDL, s2, s3, REG(s2));
    alu(e, AIR_E2K_QPPACKDL, d0, d1, REG(d0));
    alu(e, AIR_E2K_QPPACKDL, d2, d3, REG(d2));
    alu(e, AIR_E2K_QPCMPEQB, m0, s0, REG(q_key));
    alu(e, AIR_E2K_QPCMPEQB, m1, s2, REG(q_key));
    alu(e, AIR_E2K_QPAND, d0, d0, REG(m0));
    alu(e, AIR_E2K_QPANDN, s0, s0, REG(m0));
    alu(e, AIR_E2K_QPAND, d2, d2, REG(m1));
    alu(e, AIR_E2K_QPANDN, s2, s2, REG(m1));
    alu(e, AIR_E2K_QPOR, s0, s0, REG(d0));
    alu(e, AIR_E2K_QPOR, s2, s2, REG(d2));
    alu(e, AIR_E2K_QPSWITCHD, s1, 0, REG(s0));
    alu(e, AIR_E2K_QPSWITCHD, s3, 0, REG(s2));
    alu(e, AIR_E2K_STD, s0, r_dst, IMM(0));
    alu(e, AIR_E2K_STD, s1, r_dst, IMM(8));
    alu(e, AIR_E2K_STD, s2, r_dst, IMM(16));
    alu(e, AIR_E2K_STD, s3, r_dst, IMM(24));
    alu(e, AIR_E2K_ADDD, r_src, r_src, IMM(32));
    alu(e, AIR_E2K_ADDD, r_dst, r_dst, IMM(32));
    issue(e, (AirE2kInsn){.dst = 2, .control = AIR_E2K_CT_LOOP});
    if (!flush(e)) return 0;

    if (!local_cmp_branch(e, AIR_E2K_CMPEDB, r_len, IMM(0), 0, &br_done1)) return 0;
  }

  if (!align_target(e)) return 0;
  unsigned tail_pos = e->length;
  if (use_vec) {
    if (!air_e2k_patch_disp(e->code + br_tail_len, e->length - br_tail_len,
                            (int64_t)tail_pos - (int64_t)br_tail_len) ||
        !air_e2k_patch_disp(e->code + br_tail_ovl, e->length - br_tail_ovl,
                            (int64_t)tail_pos - (int64_t)br_tail_ovl))
      return reject(e, "e2k blit_key8 tail branch patch failed");
  }

  alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR, 0, IMM(UINT64_C(0x1000002000000000)));
  alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR1, 0, REG(r_len));
  if (!flush(e)) return 0;
  unsigned disp_tail = e->length;
  AirE2kBundle disp_tail_pkt = {0};
  if (!air_e2k_disp(&disp_tail_pkt, 2, 8) || !air_e2k_nop(&disp_tail_pkt, 4) ||
      !append(e, &disp_tail_pkt) || !align_target(e))
    return 0;
  if (!air_e2k_patch_disp(e->code + disp_tail, e->length - disp_tail,
                          (int64_t)e->length - (int64_t)disp_tail))
    return reject(e, "e2k blit_key8 tail disp patch failed");

  alu(e, AIR_E2K_LDB, X, r_src, IMM(0));
  alu(e, AIR_E2K_CMPEDB, 0, X, IMM(key));
  issue(e, (AirE2kInsn){.op = AIR_E2K_STB, .dst = X, .src1 = r_dst,
                        .src2 = IMM(0), .condition = P(0, 1)});
  alu(e, AIR_E2K_ADDD, r_src, r_src, IMM(1));
  alu(e, AIR_E2K_ADDD, r_dst, r_dst, IMM(1));
  issue(e, (AirE2kInsn){.dst = 2, .control = AIR_E2K_CT_LOOP});
  if (!flush(e)) return 0;

  if (!align_target(e)) return 0;
  unsigned done_pos = e->length;
  if (!air_e2k_patch_disp(e->code + br_done0, e->length - br_done0,
                          (int64_t)done_pos - (int64_t)br_done0))
    return reject(e, "e2k blit_key8 done0 branch patch failed");
  if (use_vec && !air_e2k_patch_disp(e->code + br_done1, e->length - br_done1,
                                     (int64_t)done_pos - (int64_t)br_done1))
    return reject(e, "e2k blit_key8 done1 branch patch failed");

  move(e, d, REG(r_ret));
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

static int e2k_can_coalesce_dst(const AirValue *v) {
  switch (v->op) {
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
  case AIR_NEG: case AIR_BNOT:
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: case AIR_FMA:
  case AIR_FNEG: case AIR_FABS: case AIR_FCONVERT: case AIR_I2F:
  case AIR_SELECT:
    return 1;
  case AIR_LOAD:
    return ((unsigned)v->aux & 15u) == 8u;
  default:
    return 0;
  }
}

static int value(Emitter *e, unsigned id, unsigned block_end, unsigned *condition, int fuse) {
  const AirValue *v = &e->f->v[id];
  /* Coalesce single-use ALU/FP/64-bit-load directly into the destination
   * promoted frame or AirVar register when consumed by AIR_STORE/AIR_VSET
   * with no intervening read/write, call, or still-live aliased value in
   * that target register. Eliminates redundant `addd 0, tmp, dst` copies. */
  if ((e->f->e2k_opt_flags & AIR_E2K_OPT_GREG_SPILL) &&
      !(e->active_guard && v->op == AIR_SELECT) &&
      e->a.reg[id] >= 0 && e->a.reg[id] < (int)AIR_E2K_CSAVE_FIRST &&
      v->type != AIR_F32 && e2k_can_coalesce_dst(v) &&
      e->a.last[id] > id + 1 && e->a.last[id] <= block_end) {
    unsigned u = e->a.last[id] - 1;
    const AirValue *nx = &e->f->v[u];
    unsigned bstart = e->cur_block ? e->cur_block->start : 0u;
    if (e->a.last[u] && nx->op == AIR_STORE && e->f->v[nx->a].op == AIR_FRAME_ADDR &&
        nx->b == id && e->nframe_regs) {
      int64_t foff = (int64_t)e->f->v[nx->a].imm;
      int freg = -1;
      for (unsigned fr = 0; fr < e->nframe_regs; ++fr)
        if (e->frame_reg_off[fr] == foff) { freg = e->frame_reg_id[fr]; break; }
      if (freg >= 0) {
        int clear = 1;
        /* Do not overwrite freg if an earlier value aliasing freg is still live past id. */
        for (unsigned g = bstart; g < id; ++g) {
          if (e->a.last[g] > id + 1 && e->a.reg[g] == freg) {
            clear = 0;
            break;
          }
        }
        for (unsigned j = id + 1; clear && j < u; ++j) {
          if (!e->a.last[j]) continue;
          const AirValue *mv = &e->f->v[j];
          if (air_e2k_call_site(e->f, mv) ||
              ((mv->op == AIR_LOAD || mv->op == AIR_STORE) &&
               e->f->v[mv->a].op == AIR_FRAME_ADDR &&
               (int64_t)e->f->v[mv->a].imm == foff) ||
              mv->a == id || mv->b == id || mv->c == id) {
            clear = 0;
            break;
          }
        }
        if (clear) e->a.reg[id] = freg;
      }
    }
    if (e->a.last[u] && nx->op == AIR_VSET && nx->a == id && e->a.var_reg[nx->imm] >= 0) {
      int vreg = e->a.var_reg[nx->imm];
      int clear = 1;
      /* Do not overwrite vreg if an earlier value aliasing vreg is still live past id. */
      for (unsigned g = bstart; g < id; ++g) {
        if (e->a.last[g] > id + 1 && e->a.reg[g] == vreg) {
          clear = 0;
          break;
        }
      }
      for (unsigned j = id + 1; clear && j < u; ++j) {
        if (!e->a.last[j]) continue;
        const AirValue *mv = &e->f->v[j];
        if (air_e2k_call_site(e->f, mv) ||
            ((mv->op == AIR_VGET || mv->op == AIR_VSET) && mv->imm == nx->imm) ||
            mv->a == id || mv->b == id || mv->c == id) {
          clear = 0;
          break;
        }
      }
      if (clear) e->a.reg[id] = vreg;
    }
  }
  unsigned d = e->a.reg[id] < 0 ? pick_tmp(e, Z) : gpr((unsigned)e->a.reg[id]);
  AirE2kOperand a;
  switch (v->op) {
  case AIR_NOP: case AIR_IMM: return 1;
  case AIR_ARG: {
    unsigned ck = e->cur_block ? (unsigned)(e->cur_block - e->f->block) : 0u;
    int pre_call = !e->plan.ncalls ||
                   (e->blk_prior_call && !e->blk_prior_call[ck] && id < e->blk_first_call[ck]);
    if (!e->plan.ncalls && v->imm < 8 && v->type != AIR_F32) {
      /* No instruction clobbers the argument bank until the final move
       * to r0. Aliasing a read-only argument needs no actual GPR copy. */
      e->a.reg[id] = (int)v->imm;
      return 1;
    }
    if (pre_call && v->imm < 8) {
      move(e, d, REG(gpr((unsigned)v->imm)));
      break;
    }
    if (!argument(e, d, (unsigned)v->imm)) return 0;
    break;
  }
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
    /* Two host-mirrored TLS slot selectors (%g16/%g17 at byte offsets 0 and 8). */
    if (v->imm == AIR_E2K_T_TLS0) move(e, d, REG(air_e2k_g(AIR_E2K_TLS0)));
    else if (v->imm == AIR_E2K_T_TLS1) move(e, d, REG(air_e2k_g(AIR_E2K_TLS1)));
    else return reject(e, "e2k only exposes two TLS slot selectors (offsets 0 and 8)");
    break;
  case AIR_LOAD: case AIR_STORE:
    if (v->op == AIR_LOAD && e->aau_nstreams) {
      for (unsigned s = 0; s < e->aau_nstreams; ++s) {
        if (e->aau_streams[s].load_id != id) continue;
        unsigned w = e->aau_streams[s].width;
        unsigned fmt = w == 1 ? AIR_E2K_MOVA_B : w == 2 ? AIR_E2K_MOVA_H :
                       w == 4 ? AIR_E2K_MOVA_W : AIR_E2K_MOVA_D;
        unsigned area = s >> 1, half = s & 1u;
        issue(e, (AirE2kInsn){.control = AIR_E2K_MOVA, .dst = d,
                              .src1 = (fmt << 12) | (area << 6) | 1u,
                              .src2 = IMM(half)});
        if (w < 8 && (v->aux & 16) && !extend(e, d, REG(d), w, 1)) return 0;
        if (v->type == AIR_F32 && !extend(e, d, REG(d), 4, 0)) return 0;
        save(e, id, d);
        return !e->reason;
      }
    }
    if (e->nframe_regs && e->f->v[v->a].op == AIR_FRAME_ADDR) {
      int64_t foff = (int64_t)e->f->v[v->a].imm;
      int freg = -1;
      for (unsigned fr = 0; fr < e->nframe_regs; ++fr)
        if (e->frame_reg_off[fr] == foff) { freg = e->frame_reg_id[fr]; break; }
      if (freg >= 0) {
        if (v->op == AIR_STORE) {
          move(e, gpr((unsigned)freg), read_value(e, v->b, pick_tmp(e, Z)));
          return 1;
        }
        if (e->a.reg[id] >= 0 && v->type != AIR_F32) {
          unsigned end = e->a.last[id] < block_end ? e->a.last[id] : block_end;
          int stable = 1;
          for (unsigned j = id + 1; j < end; ++j) {
            if (!e->a.last[j]) continue;
            const AirValue *u = &e->f->v[j];
            if ((u->op == AIR_STORE && e->f->v[u->a].op == AIR_FRAME_ADDR &&
                 (int64_t)e->f->v[u->a].imm == foff) ||
                (freg < (int)AIR_E2K_CSAVE_FIRST && air_e2k_call_site(e->f, u))) {
              stable = 0;
              break;
            }
          }
          if (stable) {
            e->a.reg[id] = freg;
            return 1;
          }
        }
        move(e, d, REG(gpr((unsigned)freg)));
        break;
      }
    }
    if (!memory(e, v, d)) return 0;
    if (v->op == AIR_STORE) return 1;
    break;
  case AIR_ATOMIC_RMW: case AIR_ATOMIC_CAS:
    if (!atomic_value(e, v, d)) return 0;
    break;
  case AIR_BITOP:
    if (!bitop(e, v, d)) return 0;
    break;
   case AIR_MEMORY:  case AIR_V128_BIN_MEM:
    if (!small_memory(e, v, d)) return 0;
    break;
  case AIR_BLIT_KEY8:
    if (!blit_key8(e, v, d)) return 0;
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
  case AIR_AND: case AIR_OR:
    if (e->f->e2k_opt_flags & AIR_E2K_OPT_PLS_PRED) {
      int ia = pred_val_idx(e, v->a), ib = pred_val_idx(e, v->b);
      if (ia >= 0 && ib >= 0) {
        unsigned pa = e->pred_val_cond[ia], pb = e->pred_val_cond[ib];
        unsigned pr = pick_pred(e), res_p;
        int is_or = (v->op == AIR_OR);
        /* Try 2-level PLS0..PLS2 tree collapse (3 or 4 leaves in 1 cycle)
         * when children have matching conjunctive polarity. */
        uint8_t leaves[4];
        unsigned nleaves = 0;
        unsigned na = e->pred_val_nleaves[ia], nb = e->pred_val_nleaves[ib];
        int match_a = (na == 1) || (na == 2 && (int)e->pred_val_inv[ia] == is_or);
        int match_b = (nb == 1) || (nb == 2 && (int)e->pred_val_inv[ib] == is_or);
        if (match_a && match_b && na + nb <= 4) {
          if (na == 1) leaves[nleaves++] = (uint8_t)(is_or ? invert_cond(pa) : pa);
          else { leaves[nleaves++] = e->pred_val_leaves[ia][0]; leaves[nleaves++] = e->pred_val_leaves[ia][1]; }
          if (nb == 1) leaves[nleaves++] = (uint8_t)(is_or ? invert_cond(pb) : pb);
          else { leaves[nleaves++] = e->pred_val_leaves[ib][0]; leaves[nleaves++] = e->pred_val_leaves[ib][1]; }
        }
        if (nleaves == 4) {
          pls_landp4(e, pr, leaves[0], leaves[1], leaves[2], leaves[3]);
          res_p = P(pr, is_or ? 1 : 0);
        } else if (nleaves == 3) {
          pls_landp3(e, pr, leaves[0], leaves[1], leaves[2]);
          res_p = P(pr, is_or ? 1 : 0);
        } else if (!is_or) {
          pls_landp(e, pr, pa, pb);
          res_p = P(pr, 0);
        } else {
          /* De Morgan: (pa || pb) == !(~pa && ~pb). */
          pls_landp(e, pr, invert_cond(pa), invert_cond(pb));
          res_p = P(pr, 1);
        }
        if (fuse) {
          *condition = res_p;
          return !e->reason;
        }
        if (feeds_pls_logic(e, e->cur_block, id)) {
          if (nleaves == 2) pred_val_put_tree(e, id, res_p, 2u, (unsigned)is_or, leaves);
          else pred_val_put(e, id, res_p);
          return !e->reason;
        }
        merge(e, d, U(0), IMM(1), res_p);
        save(e, id, d);
        return !e->reason;
      }
    }
    /* Fuse single-use 64-bit/32-bit `(a & b) == 0` / `!= 0` into E2K `cmpandedb`/`cmpandesb`. */
    if (v->op == AIR_AND && (e->f->e2k_opt_flags & (AIR_E2K_OPT_IFCONV | AIR_E2K_OPT_PLS_PRED)) &&
        (air_int_width(v->type) == 64 || e2k_is_i32(v->type)) && e->cur_block && e->pred_val_n < 16 &&
        e->a.last[id] > id + 1 && e->a.last[id] <= e->cur_block->end) {
      unsigned u = e->a.last[id] - 1;
      const AirValue *uv = &e->f->v[u];
      int is_z = (uv->op == AIR_ZERO && uv->a == id) ||
                 (uv->op == AIR_ICMP && ((AirCc)uv->aux == AIR_CC_EQ || (AirCc)uv->aux == AIR_CC_NE) &&
                  ((uv->a == id && is_zero_imm(e->f, uv->b)) || (uv->b == id && is_zero_imm(e->f, uv->a))));
      if (is_z && is_pred_sole_use(e, e->cur_block, id, u)) {
        unsigned pr = pick_pred(e);
        unsigned ta = pick_tmp(e, X), tb = pick_tmp(e, Y);
        int is32 = e2k_is_i32(v->type);
        AirE2kOperand oa = read_value(e, v->a, ta), ob = read_value(e, v->b, tb);
        if (is32) { oa = narrow_imm(oa); ob = narrow_imm(ob); }
        if (oa.kind && !ob.kind) { AirE2kOperand tmp = oa; oa = ob; ob = tmp; }
        /* cmpandedb/cmpandesb sets %pred = ((a & b) == 0); invert so pred_val = ((a & b) != 0). */
        alu(e, is32 ? AIR_E2K_CMPANDESB : AIR_E2K_CMPANDEDB, pr, left(e, oa, ta), ob);
        pred_val_put(e, id, P(pr, 1));
        return !e->reason;
      }
    }
    /* fall through */
  case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    /* Fuse 64-bit contiguous bitfield extract & shifted masks into 1-cycle
     * E2K getfd (v3+) and getfzd (v5+, clears low 0..7 bits; semantics.md). */
    if (!e2k_is_i32(v->type) && air_int_width(v->type) == 64 && e->cur_block) {
      if (v->op == AIR_SHR && e->f->v[v->b].op == AIR_IMM &&
          e->f->v[v->b].imm >= 1u && e->f->v[v->b].imm <= 63u &&
          id + 1u < e->cur_block->end && e->a.last[id] == id + 2u) {
        const AirValue *nv = &e->f->v[id + 1u];
        if (nv->op == AIR_AND && !e2k_is_i32(nv->type) && air_int_width(nv->type) == 64) {
          unsigned other = (nv->a == id) ? nv->b : (nv->b == id ? nv->a : UINT_MAX);
          if (other != UINT_MAX && e->f->v[other].op == AIR_IMM) {
            uint64_t m = e->f->v[other].imm;
            unsigned k = (unsigned)e->f->v[v->b].imm;
            if (m && (m & (m + 1u)) == 0) {
              unsigned len = (unsigned)__builtin_ctzll(m + 1u);
              if (len >= 1u && len <= 63u && k + len <= 64u)
                return 1; /* Fused into next AIR_AND as 1c GETFD. */
            }
          }
        }
      }
      if (v->op == AIR_AND) {
        unsigned src_id = v->a, mask_id = v->b;
        if (e->f->v[src_id].op == AIR_IMM && e->f->v[mask_id].op != AIR_IMM) {
          unsigned t = src_id; src_id = mask_id; mask_id = t;
        }
        if (e->f->v[mask_id].op == AIR_IMM) {
          uint64_t m = e->f->v[mask_id].imm;
          if (src_id + 1u == id && id > e->cur_block->start && e->a.last[src_id] == id + 1u &&
              e->f->v[src_id].op == AIR_SHR && !e2k_is_i32(e->f->v[src_id].type) &&
              air_int_width(e->f->v[src_id].type) == 64 && e->f->v[e->f->v[src_id].b].op == AIR_IMM &&
              m && (m & (m + 1u)) == 0) {
            unsigned k = (unsigned)e->f->v[e->f->v[src_id].b].imm;
            unsigned len = (unsigned)__builtin_ctzll(m + 1u);
            if (k >= 1u && k <= 63u && len >= 1u && len <= 63u && k + len <= 64u) {
              unsigned tx = pick_tmp(e, X);
              unsigned base = left(e, read_value(e, e->f->v[src_id].a, tx), tx);
              alu(e, AIR_E2K_GETFD, d, base, IMM(k | (len << 6)));
              break;
            }
          }
          /* Contiguous shifted mask ((1<<len)-1)<<s with 1<=s<=7 -> 1c GETFZD (v5+). */
          if (e->iset >= 5 && m && (m & 1u) == 0) {
            unsigned s = (unsigned)__builtin_ctzll(m);
            uint64_t ms = m >> s;
            if (s >= 1u && s <= 7u && (ms & (ms + 1u)) == 0) {
              unsigned len = (unsigned)__builtin_ctzll(ms + 1u);
              if (len >= 1u && s + len <= 63u) {
                unsigned tx = pick_tmp(e, X);
                unsigned base = left(e, read_value(e, src_id, tx), tx);
                alu(e, AIR_E2K_GETFZD, d, base, IMM(((len + s) << 6) | (s << 13)));
                break;
              }
            }
          }
          /* Fuse (x & ((1<<len)-1)) << s (1<=s<=7) into next AIR_SHL as 1c GETFZD (v5+). */
          if (e->iset >= 5 && m && (m & (m + 1u)) == 0 &&
              id + 1u < e->cur_block->end && e->a.last[id] == id + 2u) {
            const AirValue *nv = &e->f->v[id + 1u];
            if (nv->op == AIR_SHL && !e2k_is_i32(nv->type) && air_int_width(nv->type) == 64 &&
                nv->a == id && e->f->v[nv->b].op == AIR_IMM) {
              unsigned s = (unsigned)e->f->v[nv->b].imm;
              unsigned len = (unsigned)__builtin_ctzll(m + 1u);
              if (s >= 1u && s <= 7u && len >= 1u && len + s <= 63u)
                return 1; /* Fused into next AIR_SHL as 1c GETFZD. */
            }
          }
        }
      }
      if (v->op == AIR_SHL && e->iset >= 5 && e->f->v[v->b].op == AIR_IMM &&
          v->a + 1u == id && id > e->cur_block->start && e->a.last[v->a] == id + 1u &&
          e->f->v[v->a].op == AIR_AND && !e2k_is_i32(e->f->v[v->a].type) &&
          air_int_width(e->f->v[v->a].type) == 64) {
        unsigned s = (unsigned)e->f->v[v->b].imm;
        const AirValue *av = &e->f->v[v->a];
        unsigned src_id = av->a, mask_id = av->b;
        if (e->f->v[src_id].op == AIR_IMM && e->f->v[mask_id].op != AIR_IMM) {
          unsigned t = src_id; src_id = mask_id; mask_id = t;
        }
        if (s >= 1u && s <= 7u && e->f->v[mask_id].op == AIR_IMM) {
          uint64_t m = e->f->v[mask_id].imm;
          if (m && (m & (m + 1u)) == 0) {
            unsigned len = (unsigned)__builtin_ctzll(m + 1u);
            if (len >= 1u && len + s <= 63u) {
              unsigned tx = pick_tmp(e, X);
              unsigned base = left(e, read_value(e, src_id, tx), tx);
              unsigned off = (64u - s) & 63u;
              alu(e, AIR_E2K_GETFZD, d, base, IMM(off | ((len + s) << 6) | (s << 13)));
              break;
            }
          }
        }
      }
    }
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    if (!binary(e, v, d)) return 0;
    break;
  case AIR_SEXT: case AIR_ZEXT:
    if (!extend(e, d, read_value(e, v->a, X), (unsigned)v->aux, v->op == AIR_SEXT)) return 0;
    break;
  case AIR_NEG: case AIR_BNOT: {
    int is32 = e2k_is_i32(v->type);
    AirE2kOperand av = read_value(e, v->a, X);
    alu(e, v->op == AIR_NEG ? (is32 ? AIR_E2K_SUBS : AIR_E2K_SUBD)
                            : (is32 ? AIR_E2K_ORNS : AIR_E2K_ORND),
        d, U(0), is32 ? narrow_imm(av) : av);
    break;
  }
  case AIR_ZERO: case AIR_ICMP: case AIR_FCMP: {
    /* Fuse single-use (a < b ? a : b) / (a > b ? a : b) FP select directly into
     * 2-cycle E2K fmind/fmaxd/fmins/fmaxs (x86 minsd/maxsd NaN/zero semantics). */
    if (v->op == AIR_FCMP && e->cur_block &&
        ((AirCc)v->aux == AIR_CC_SLT || (AirCc)v->aux == AIR_CC_SGT) &&
        e->a.last[id] > id + 1 && e->a.last[id] <= e->cur_block->end) {
      unsigned su = e->a.last[id] - 1;
      const AirValue *sv = &e->f->v[su];
      if (sv->op == AIR_SELECT && air_is_float_type(sv->type) &&
          sv->a == id && sv->b == v->a && sv->c == v->b &&
          !(e->cur_block->exit == AIR_JNZ && e->cur_block->result == id) &&
          is_pred_sole_use(e, e->cur_block, id, su))
        return 1;
    }
    unsigned p = 0;
    if (v->op == AIR_ZERO) {
      unsigned pa = pred_val_find(e, v->a);
      if (pa) p = invert_cond(pa);
    } else if (v->op == AIR_ICMP &&
               ((AirCc)v->aux == AIR_CC_EQ || (AirCc)v->aux == AIR_CC_NE)) {
      unsigned pa = 0;
      if (is_zero_imm(e->f, v->b)) pa = pred_val_find(e, v->a);
      else if (is_zero_imm(e->f, v->a)) pa = pred_val_find(e, v->b);
      if (pa) p = ((AirCc)v->aux == AIR_CC_EQ) ? invert_cond(pa) : pa;
    }
    if (!p) p = compare(e, v);
    if (fuse) {
      *condition = p;
      return !e->reason;
    }
    if (feeds_pls_logic(e, e->cur_block, id)) {
      pred_val_put(e, id, p);
      return !e->reason;
    }
    merge(e, d, U(0), IMM(1), p);
    break;
  }
  case AIR_SELECT: {
    if (air_is_float_type(v->type) && e->cur_block && v->a >= e->cur_block->start &&
        v->a < id && e->f->v[v->a].op == AIR_FCMP) {
      const AirValue *fv = &e->f->v[v->a];
      if (((AirCc)fv->aux == AIR_CC_SLT || (AirCc)fv->aux == AIR_CC_SGT) &&
          v->b == fv->a && v->c == fv->b &&
          e->a.last[v->a] == id + 1 &&
          !(e->cur_block->exit == AIR_JNZ && e->cur_block->result == v->a) &&
          is_pred_sole_use(e, e->cur_block, v->a, id)) {
        *condition = 0;
        int single = v->type == AIR_F32;
        AirE2kOpcode mop = ((AirCc)fv->aux == AIR_CC_SLT)
          ? (single ? AIR_E2K_FMINS : AIR_E2K_FMIND)
          : (single ? AIR_E2K_FMAXS : AIR_E2K_FMAXD);
        unsigned tx = pick_tmp(e, X), ty = pick_tmp(e, Y);
        unsigned lhs = left(e, read_value(e, v->b, tx), tx);
        alu(e, mop, d, lhs, read_value(e, v->c, ty));
        break;
      }
    }
    unsigned p = *condition;
    *condition = 0;
    if (!p) p = pred_val_find(e, v->a);
    if (!p) {
      unsigned pr = pick_pred(e);
      int c32 = e2k_is_i32(e->f->v[v->a].type);
      AirE2kOperand cv = read_value(e, v->a, pick_tmp(e, X));
      alu(e, c32 ? AIR_E2K_CMPESB : AIR_E2K_CMPEDB, pr, U(0), c32 ? narrow_imm(cv) : cv);
      p = P(pr, 1);
    }
    unsigned tx = pick_tmp(e, X), ty = pick_tmp(e, Y);
    if (e2k_is_i32(v->type)) {
      unsigned on_false = left(e, narrow_imm(read_value(e, v->c, tx)), tx);
      merge32(e, d, on_false, narrow_imm(read_value(e, v->b, ty)), p);
    } else {
      unsigned on_false = left(e, read_value(e, v->c, tx), tx);
      merge(e, d, on_false, read_value(e, v->b, ty), p);
    }
    break;
  }
  case AIR_WORD_BUILTIN: {
    if (!air_word_builtin_mode_valid(v->aux))
      return reject(e, "invalid AIR_WORD_BUILTIN mode on e2k");
    AirWordBuiltinKind wk = air_word_builtin_kind(v->aux);
    unsigned wbytes = air_word_builtin_bytes(v->aux);
    unsigned tx = pick_tmp(e, X);
    AirE2kOperand av = read_value(e, v->a, tx);
    if (wbytes == 4) av = narrow_imm(av);
    switch (wk) {
    case AIR_WORD_OP_POPCNT:
      alu(e, wbytes == 4 ? AIR_E2K_POPCNTS : AIR_E2K_POPCNTD, d, 0, av);
      break;
    case AIR_WORD_OP_CTZ: {
      /* On E2K, lzcntd(0)==64 and lzcnts(0)==32: bitrev + lzcnt gives exact
       * AIR_WORD_ZERO_WIDTH trailing-zero count in 2 cycles. */
      unsigned ty = pick_tmp(e, Y);
      alu(e, wbytes == 4 ? AIR_E2K_BITREVS : AIR_E2K_BITREVD, ty, 0, av);
      alu(e, wbytes == 4 ? AIR_E2K_LZCNTS : AIR_E2K_LZCNTD, d, 0, REG(ty));
      break;
    }
    case AIR_WORD_OP_BSR: {
      unsigned ty = pick_tmp(e, Y);
      alu(e, wbytes == 4 ? AIR_E2K_LZCNTS : AIR_E2K_LZCNTD, ty, 0, av);
      alu(e, wbytes == 4 ? AIR_E2K_SUBS : AIR_E2K_SUBD, d,
          wbytes == 4 ? U(31) : left(e, IMM(63), tx), REG(ty));
      break;
    }
    case AIR_WORD_OP_ROR: {
      unsigned cnt = air_word_builtin_count(v->aux);
      unsigned lhs = left(e, av, tx);
      alu(e, wbytes == 4 ? AIR_E2K_SCRS : AIR_E2K_SCRD, d, lhs, IMM(cnt));
      break;
    }
    default:
      return reject(e, "unsupported AIR_WORD_BUILTIN kind on e2k");
    }
    break;
  }
  case AIR_PREFETCH: {
    /* E8C2 has no hardware data prefetcher (relcc2 timing.md:889, 1012-1033):
     * emit speculative byte load to %empty (0xdf). On E8C2 (iset==5), mas=0
     * prefetches into L1+L2 cleanly (PREFETCH_EMPTY erratum is v6-only); on
     * v6+ use mas=0x20 (L2) to stay erratum-safe. */
    unsigned tx = pick_tmp(e, X);
    unsigned addr = left(e, read_value(e, v->a, tx), tx);
    uint8_t pmas = (e->iset == 5) ? 0u : AIR_E2K_MAS_L1_BYPASS;
    issue(e, (AirE2kInsn){.op = AIR_E2K_LDB, .dst = AIR_E2K_EMPTY, .src1 = addr,
                          .src2 = IMM(0), .speculative = 1, .mas = pmas});
    return !e->reason;
  }
  case AIR_FMA: case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCONVERT:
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

/* Pad code stream so [e->length .. e->length + table_bytes) never touches an
 * MCSTBug-146897 forbidden 4 KiB window ([0xdc0..0xe00) or [0xee0..0x1000)). */
static int align_table_146897(Emitter *e, unsigned table_bytes) {
  for (unsigned guard = 0; guard < 3; ++guard) {
    unsigned po = (e->f->e2k_code_page_offset + e->length) & 4095u;
    size_t pad = 0;
    if (po < 0xdc0u && po + table_bytes > 0xdc0u) {
      pad = (0xe00u + table_bytes <= 0xee0u) ? (size_t)(0xe00u - po) : (size_t)(0x1000u - po);
    } else if (po >= 0xdc0u && po < 0xe00u) {
      pad = (0xe00u + table_bytes <= 0xee0u) ? (size_t)(0xe00u - po) : (size_t)(0x1000u - po);
    } else if (po >= 0xe00u && po + table_bytes > 0xee0u) {
      pad = (size_t)(0x1000u - po);
    }
    if (!pad) return 1;
    if (pad > AIR_MAX_BYTES - e->length)
      return reject(e, "e2k switch table padding exceeds code limit");
    if (e->capacity - e->length < pad) {
      uint8_t *p = reserve(e->code, &e->capacity, e->length + (unsigned)pad, 1);
      if (!p) return reject(e, "e2k switch table pad alloc failed");
      e->code = p;
    }
    if (!air_e2k_pad(e->code + e->length, pad))
      return reject(e, "e2k switch table pad failed");
    if (e->f->e2k_stats) {
      unsigned pkts = ((unsigned)pad + AIR_E2K_BUNDLE_MAX - 1) / AIR_E2K_BUNDLE_MAX;
      e->stats.padding_packets += pkts;
      e->stats.padding_bytes += (unsigned)pad;
      e->stats.packet_count += pkts;
      e->stats.occupancy[0] += pkts;
    }
    e->length += (unsigned)pad;
  }
  return 1;
}

/* Intervals are disjoint in signed-key order. Dense switches emit a flat O(1)
 * PIC 16-byte unconditional `ibranch` trampoline table (zero data-cache loads,
 * valid E2K bundles for AOT decoding, MCSTBug-146897-safe). Small single-key
 * switches evaluate all compares in 1 bundle; sparse trees use type-9 splits. */
static int switch_tree(Emitter *e, unsigned cur_block, unsigned selector,
                       unsigned start, unsigned count, unsigned otherwise) {
  const AirSwitchCase *cases = e->f->switch_cases;
  if (count >= 5) {
    int64_t min_k = cases[start].key;
    const AirSwitchCase *last_c = &cases[start + count - 1u];
    uint64_t span_u = (uint64_t)(last_c->key - min_k) + (uint64_t)last_c->span;
    uint64_t covered = 0;
    for (unsigned j = 0; j < count; ++j) covered += (uint64_t)cases[start + j].span + 1u;
    if (span_u < 128u && covered * 2u >= span_u + 1u) {
      unsigned entries = (unsigned)(span_u + 1u);
      unsigned table_bytes = entries * 16u;
      if (e->length + table_bytes + 4096u < AIR_MAX_BYTES) {
        unsigned idx_r = selector;
        if (min_k != 0) {
          alu(e, AIR_E2K_SUBD, Y, selector, IMM((uint64_t)min_k));
          idx_r = Y;
        }
        /* Range guard (type-9 %MLOCK || ~%cmpN when enabled on real silicon).
         * Never elide on otherwise == cur_block + 1 because trampoline follows. */
        unsigned guard_site = 0;
        if (!local_cmp_branch(e, AIR_E2K_CMPBDB, idx_r, IMM(entries), 1, &guard_site) ||
            !fixup(e, FIX_BRANCH, guard_site, guard_site, otherwise))
          return 0;

        e->link_base = e->link_site = UINT_MAX;
        alu(e, AIR_E2K_RRD_IP, Z, 0, IMM(0));
        if (e->reason) return 0;
        e->refs[e->n - 1].kind = REF_CALL_IP;
        alu(e, AIR_E2K_SHLD, Y, idx_r, IMM(4)); /* 16 bytes per ibranch slot */
        reference(e, Z, Z, (Reference){.kind = REF_LINK});
        alu(e, AIR_E2K_ADDD, Z, Z, REG(Y));
        control(e, AIR_E2K_PREP_MOVTD, 1, REG(Z), 0);
        control(e, AIR_E2K_CT, 1, IMM(0), 0);
        if (!flush(e)) return 0;
        if (e->link_base == UINT_MAX || e->link_site == UINT_MAX)
          return reject(e, "missing e2k switch table ip/literal");
        unsigned rrd_ip = e->link_base, lit_site = e->link_site;

        if (!align_table_146897(e, table_bytes)) return 0;
        unsigned table_pos = e->length;
        air_e2k_write_literal64(e->code + lit_site, (uint64_t)(table_pos - rrd_ip));

        unsigned ci = 0;
        for (unsigned k = 0; k < entries; ++k) {
          int64_t key = min_k + (int64_t)k;
          while (ci < count && key > cases[start + ci].key + (int64_t)cases[start + ci].span)
            ++ci;
          unsigned tgt = (ci < count && key >= cases[start + ci].key)
                           ? cases[start + ci].block : otherwise;
          unsigned slot_pos = e->length;
          AirE2kBundle tr = {0};
          if (!air_e2k_ibranch(&tr, 0, AIR_E2K_ALWAYS) || !append(e, &tr))
            return 0;
          if (e->length - slot_pos != 16u)
            return reject(e, "e2k switch trampoline slot size mismatch");
          if (!fixup(e, FIX_BRANCH, slot_pos, slot_pos, tgt)) return 0;
        }
        return 1;
      }
    }
  }
  if (count > 4) {
    unsigned mid = count / 2;
    unsigned split;
    if (!local_cmp_branch(e, AIR_E2K_CMPLDB, selector, IMM(cases[start + mid].key), 0, &split) ||
        !switch_tree(e, cur_block, selector, start + mid, count - mid, otherwise) ||
        !align_target(e) || !patch_to_here(e, split)) return 0;
    return switch_tree(e, cur_block, selector, start, mid, otherwise);
  }
  if (count >= 2) {
    int all_single = 1;
    for (unsigned j = 0; j < count; ++j)
      if (cases[start + j].span) { all_single = 0; break; }
    if (all_single) {
      /* Issue all 2..4 integer compares in parallel across ALC0/1/3/4! */
      for (unsigned j = 0; j < count; ++j)
        alu(e, AIR_E2K_CMPEDB, 6u + j, selector, IMM(cases[start + j].key));
      for (unsigned j = 0; j < count; ++j)
        if (!end_branch(e, cur_block, cases[start + j].block, P(6u + j, 0))) return 0;
      return end_branch(e, cur_block, otherwise, AIR_E2K_ALWAYS);
    }
  }
  for (unsigned j = 0; j < count; ++j) {
    const AirSwitchCase *c = &cases[start + j];
    if (c->span) {
      alu(e, AIR_E2K_SUBD, Y, selector, IMM(c->key));
      alu(e, AIR_E2K_CMPBEDB, 0, Y, IMM(c->span));
    } else alu(e, AIR_E2K_CMPEDB, 0, selector, IMM(c->key));
    if (!end_branch(e, cur_block, c->block, P(0, 0))) return 0;
  }
  return end_branch(e, cur_block, otherwise, AIR_E2K_ALWAYS);
}

static int exit_block(Emitter *e, unsigned cur_block, const AirBlock *b,
                      unsigned condition, int prepared, int link_hoisted) {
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
        if (!link_hoisted) {
          slot(e, &e->stats.return_pc, 1, LINK, e->frame_size - 8);
          control(e, AIR_E2K_PREP_MOVTD, 3, REG(LINK), 0);
        }
        slot(e, &e->stats.caller_fp, 1, FP, e->frame_size - 16);
      }
    }
#if AIR_E2K_LINK_BYPASS
    /* Even a high-pressure leaf may have overwritten the caller's pair. */
    if (!mirror(e)) alu(e, AIR_E2K_CMPEDB, AIR_E2K_RESEED, U(0), IMM(0));
#endif
    {
      AirType rtype = e->f->v[b->result].type;
      if (e2k_is_i32(rtype)) {
        if (!extend(e, R0, read_value(e, b->result, X), 4, rtype == AIR_I32)) return 0;
      } else {
        move(e, R0, read_value(e, b->result, X));
      }
    }
    if (e->csave_mask) {
      unsigned coff = e->csaves;
      for (unsigned k = 0; k < AIR_E2K_CSAVE_COUNT; ++k) {
        if (!(e->csave_mask & (1u << k))) continue;
        slot(e, &e->stats.caller_saves, 1, air_e2k_g(26u + k), coff);
        coff += 8;
      }
    }
    if (e->frame_size) alu(e, AIR_E2K_ADDD, SP, SP, IMM(e->frame_size));
    /* Every dam_hoist_region() lock (mas=0x4,sm) is paired with an unconditional
     * check-and-unlock (mas=0x3) in the same straight-line region, so no DAM
     * entries outlive a region and epilogue mmurw %dam_inv (+5c) is unnecessary. */
    (void)e->used_dam;
    control(e, AIR_E2K_CT, 3, IMM(0), 0);
    return flush(e);
  case AIR_JMP: return end_branch(e, cur_block, b->target, AIR_E2K_ALWAYS);
  case AIR_JNZ: {
    if (!condition) {
      unsigned pr = pick_pred(e);
      int c32 = e2k_is_i32(e->f->v[b->result].type);
      AirE2kOperand cv = read_value(e, b->result, pick_tmp(e, X));
      alu(e, c32 ? AIR_E2K_CMPESB : AIR_E2K_CMPEDB, pr, U(0), c32 ? narrow_imm(cv) : cv);
      condition = P(pr, 1);
    }
    unsigned ft = air_jnz_false(b, cur_block);
    if (!prepared && b->target == cur_block + 1u && ft != cur_block + 1u)
      return end_branch(e, cur_block, ft, invert_cond(condition));
    if (!prepared) {
      if (!end_branch(e, cur_block, b->target, condition)) return 0;
    } else {
      control(e, AIR_E2K_CT, 2, IMM(0), condition);
      if (!flush(e)) return 0;
    }
    if (ft != cur_block + 1u)
      return end_branch(e, cur_block, ft, AIR_E2K_ALWAYS);
    return 1;
  }
  case AIR_JMPI:
    control(e, AIR_E2K_PREP_MOVTD, 1, read_value(e, b->result, X), 0);
    control(e, AIR_E2K_CT, 1, IMM(0), 0);
    return flush(e);
  case AIR_SWITCH: {
    const AirSwitch *sw = &e->f->switches[b->target];
    unsigned selector = force(e, read_value(e, b->result, X), X);
    return switch_tree(e, cur_block, selector, sw->start, sw->count, sw->default_block);
  }
  case AIR_TRAP:
    /* Non-speculative divide by zero synchronously traps on every v3+
     * CPU. Co-issue an unconditional self-branch so the trap packet also
     * satisfies the AOT text invariant (final packet ends with transfer). */
    if (!e->n && !align_target(e)) return 0;
    alu(e, AIR_E2K_UDIVD, X, U(0), IMM(0));
    control(e, AIR_E2K_IBRANCH, 0, IMM(0), AIR_E2K_ALWAYS);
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
  if (b->exit != AIR_JNZ || b->target != k || air_jnz_false(b, k) != k + 1u) return 0;
  for (unsigned j = b->start; j < b->end; ++j) {
    if (!e->a.last[j]) continue;
    const AirValue *v = f->v + j;
    if (air_e2k_call_site(f, v) || v->op == AIR_ATOMIC_RMW ||
        v->op == AIR_ATOMIC_CAS || v->op == AIR_BITOP ||
        v->op == AIR_BLIT_KEY8)
      return 0;
  }
  return 1;
}

static int loop_entry(Emitter *e) {
  e->branch_site = UINT_MAX;
  issue(e, (AirE2kInsn){.control=AIR_E2K_PREP_DISP, .dst=2, .src2=IMM(0), .ipd=0});
  return flush(e) && e->branch_site != UINT_MAX && align_target(e) &&
         patch_to_here(e, e->branch_site);
}

static int ifconv_arm_ok(const Emitter *e, unsigned k) {
  const AirFunction *f = e->f;
  const AirBlock *b = &f->block[k];
  unsigned live = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    if (!e->a.last[i]) continue;
    if (++live > 36 || air_mem_is_volatile(&f->v[i])) return 0;
    switch (f->v[i].op) {
    case AIR_NOP: case AIR_IMM: case AIR_ARG: case AIR_COPY:
    case AIR_BITCAST_F2I: case AIR_BITCAST_I2F:
    /* Predicate producers are pure: a predicated compare keeps its old
     * predicate when the guard is false, and every consumer guard ANDs
     * that same literal away, so the stale value is never observed.
     * AIR_SELECT emits merged,sm into an SSA temp under active_guard. */
    case AIR_ICMP: case AIR_FCMP: case AIR_ZERO: case AIR_SELECT:
    case AIR_VGET: case AIR_VSET: case AIR_FRAME_ADDR: case AIR_LOAD: case AIR_STORE:
    case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_UMULHI:
    case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    case AIR_SEXT: case AIR_ZEXT: case AIR_NEG: case AIR_BNOT:
    case AIR_WORD_BUILTIN: case AIR_PREFETCH:
    case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FMA: case AIR_FNEG: case AIR_FABS:
    case AIR_FSQRT: case AIR_FCONVERT: case AIR_I2F:
      break;
    case AIR_U2F:
      if (f->v[f->v[i].a].type != AIR_U32) return 0;
      break;
    default:
      return 0;
    }
  }
  return 1;
}

/* Nested hyperblock planning. A conditional at k opens a span [k+1, join)
 * entered only through its fallthrough. Every block gets a guard that is the
 * conjunction of branch literals on the paths reaching it, so a diamond's
 * arms are predicated with G&C and G&!C and never clobber each other; the
 * diamond join runs under G. Guards are combined with PLS0 landp. Legality is
 * proved before anything is emitted:
 *   1. every span block is if-convertible, has no explicit predecessor
 *      outside the span (single entry) and only forward exits to a later
 *      span block or to join;
 *   2. postdominators over span+join give every branch a join;
 *   3. a block reached twice must be reached with the same conjunction, or
 *      be the sealed join of a branch whose guard every later edge implies;
 *   4. the number of predicate ANDs fits the rotating predicate budget.
 * When a guard is false every literal conditioned on it is ANDed away, so a
 * stale predicate value can never make a guarded block execute. */
enum { HYPER_MAX_BLOCKS = 14, HYPER_MAX_LANDP = 10 };

static int hyper_merge(uint32_t *guard, uint8_t *assigned, uint8_t *sealed,
                       unsigned dst, uint32_t mask, unsigned join) {
  if (dst == join) return 1;
  if (sealed[dst]) return (mask & guard[dst]) == guard[dst];
  if (!assigned[dst]) { guard[dst] = mask; assigned[dst] = 1; return 1; }
  return guard[dst] == mask;
}

static int ifconv_hyper_plan(const Emitter *e, const uint8_t *in_deg, unsigned k,
                             unsigned *join_out, uint32_t *masks, unsigned *landp_count) {
  const AirFunction *f = e->f;
  const AirBlock *b = &f->block[k];
  unsigned start = k + 1;
  unsigned b_ft = air_jnz_false(b, k);
  int outer_true_arm = 0;
  unsigned join = 0;
  if (b_ft == start && b->target > k + 2 && in_deg[start] == 0) {
    join = b->target;
    outer_true_arm = 0;
  } else if (b->target == start && b_ft > k + 2 && in_deg[start] == 1) {
    join = b_ft;
    outer_true_arm = 1;
  } else {
    return 0;
  }
  unsigned n = join - start;
  if (join <= k + 1 || join >= f->nb || n > HYPER_MAX_BLOCKS) return 0;
  for (unsigned m = start; m < join; m++) {
    const AirBlock *bm = &f->block[m];
    if (!ifconv_arm_ok(e, m)) return 0;
    unsigned preds = (m == start && outer_true_arm) ? 1u : 0u;
    for (unsigned j = start; j < join; j++) {
      if (j == m) continue;
      const AirBlock *bj = &f->block[j];
      if ((bj->exit == AIR_JMP || bj->exit == AIR_JNZ) && bj->target == m) ++preds;
      if (bj->exit == AIR_JNZ) {
        unsigned jft = air_jnz_false(bj, j);
        if (jft != j + 1u && jft == m) ++preds;
      }
    }
    if (in_deg[m] != preds) return 0;
    if (bm->exit == AIR_NEXT) continue;
    if (bm->exit == AIR_JMP && bm->target > m && bm->target <= join) continue;
    if (bm->exit == AIR_JNZ) {
      unsigned mft = air_jnz_false(bm, m);
      if ((mft == m + 1u && bm->target > m && bm->target <= join) ||
          (bm->target == m + 1u && mft > m && mft <= join))
        continue;
    }
    return 0;
  }
  uint64_t pd[HYPER_MAX_BLOCKS + 1];
  uint64_t all = n + 1 >= 64 ? ~UINT64_C(0) : ((UINT64_C(1) << (n + 1)) - 1);
  for (unsigned i = 0; i <= n; i++) pd[i] = all;
  pd[n] = UINT64_C(1) << n;
  for (unsigned rounds = 0; rounds < 2 * n + 4; rounds++) {
    int changed = 0;
    for (unsigned ii = n; ii-- > 0;) {
      const AirBlock *bm = &f->block[start + ii];
      uint64_t next = all;
      if (bm->exit == AIR_NEXT) next &= pd[ii + 1];
      else if (bm->exit == AIR_JMP) next &= pd[bm->target - start];
      else if (bm->exit == AIR_JNZ) {
        unsigned mft = air_jnz_false(bm, start + ii);
        next &= pd[bm->target - start] & pd[mft - start];
      }
      uint64_t npd = next | (UINT64_C(1) << ii);
      if (npd != pd[ii]) { pd[ii] = npd; changed = 1; }
    }
    if (!changed) break;
  }
  uint32_t guard[HYPER_MAX_BLOCKS + 1] = {0};
  uint8_t assigned[HYPER_MAX_BLOCKS + 1] = {0}, sealed[HYPER_MAX_BLOCKS + 1] = {0};
  guard[0] = outer_true_arm ? (1u << 0) : (1u << 1);
  assigned[0] = 1;
  unsigned branch = 1; /* outer branch owns literals 0 (true) and 1 (false) */
  for (unsigned ii = 0; ii < n; ii++) {
    if (!assigned[ii]) return 0;
    const AirBlock *bm = &f->block[start + ii];
    if (bm->exit == AIR_JNZ) {
      unsigned ji = n, best = 0;
      for (unsigned t = 0; t <= n; t++) {
        if (t == ii || !(pd[ii] & (UINT64_C(1) << t))) continue;
        unsigned size = (unsigned)__builtin_popcountll(pd[t]);
        if (size > best) { best = size; ji = t; }
      }
      if (ji <= ii || branch > 7) return 0;
      uint32_t on_true = 1u << (2 * branch), on_false = 1u << (2 * branch + 1);
      ++branch;
      unsigned ti = bm->target - start;
      unsigned fi = air_jnz_false(bm, start + ii) - start;
      if (fi != ji && !hyper_merge(guard, assigned, sealed, fi, guard[ii] | on_false, n))
        return 0;
      if (ti != ji && !hyper_merge(guard, assigned, sealed, ti, guard[ii] | on_true, n))
        return 0;
      if (!hyper_merge(guard, assigned, sealed, ji, guard[ii], n)) return 0;
      sealed[ji] = 1;
    } else {
      unsigned ti = bm->exit == AIR_NEXT ? ii + 1 : bm->target - start;
      if (!hyper_merge(guard, assigned, sealed, ti, guard[ii], n)) return 0;
    }
  }
  unsigned landp = 0;
  for (unsigned ii = 0; ii < n; ii++) {
    if (!assigned[ii]) return 0;
    int seen = 0;
    for (unsigned jj = 0; jj < ii; jj++)
      if (assigned[jj] && guard[jj] == guard[ii]) { seen = 1; break; }
    unsigned bits = (unsigned)__builtin_popcount(guard[ii]);
    if (!seen && bits > 1) landp += bits - 1;
  }
  if (landp > HYPER_MAX_LANDP) return 0;
  for (unsigned ii = 0; ii < n; ii++) masks[ii] = guard[ii];
  *join_out = join;
  *landp_count = landp;
  return 1;
}

static int ifconv_emit_arm(Emitter *e, unsigned k, unsigned guard,
                           unsigned *exit_cond) {
  const AirBlock *b = &e->f->block[k];
  const AirBlock *prev_block = e->cur_block;
  e->cur_block = b;
  e->active_guard = guard;
  unsigned cond = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    if (!e->a.last[i]) continue;
    e->line = (unsigned)e->f->v[i].line;
    /* The exit predicate is wanted as a predicate, not a 0/1 GPR, but only
     * when the branch is its last use; otherwise materialize it normally. */
    int fuse = exit_cond && i == b->result && b->exit == AIR_JNZ &&
               e->a.last[i] == b->end;
    if (!value(e, i, b->end, &cond, fuse)) {
      e->active_guard = 0;
      e->cur_block = prev_block;
      return 0;
    }
    if (fuse) *exit_cond = cond;
  }
  e->active_guard = 0;
  e->cur_block = prev_block;
  return 1;
}

typedef struct {
  unsigned iv_var, cmp_id, inc_id, bound_kind;
  uint64_t bound_val;
  int is_signed;
  int is32;
} HwLoopInfo;

/* Match a single-block leaf counted self-loop suitable for E2K-v5 %lsr1
 * hardware loop mode (zero compare and zero cmp->ct stall in the loop body). */
static int match_hw_loop(const Emitter *e, unsigned k, HwLoopInfo *out) {
  const AirFunction *f = e->f;
  const AirBlock *b = &f->block[k];
  if (!(f->e2k_opt_flags & AIR_E2K_OPT_HW_LOOP) || e->iset < 5 ||
      f->e2k_blocks || !self_loop(e, k) || b->end - b->start > 96)
    return 0;
  unsigned cid = b->result;
  if (cid < b->start || cid >= b->end || !e->a.last[cid] || e->a.last[cid] != b->end)
    return 0;
  const AirValue *cv = &f->v[cid];
  if (cv->op != AIR_ICMP) return 0;
  AirCc cc = (AirCc)cv->aux;
  if (cc != AIR_CC_SLT && cc != AIR_CC_ULT && cc != AIR_CC_SGT && cc != AIR_CC_UGT)
    return 0;
  int swap = (cc == AIR_CC_SGT || cc == AIR_CC_UGT);
  unsigned lhs_id = swap ? cv->b : cv->a, rhs_id = swap ? cv->a : cv->b;
  if (lhs_id < b->start || lhs_id >= cid || rhs_id < b->start || rhs_id >= cid)
    return 0;
  unsigned iw = air_int_width(f->v[lhs_id].type);
  if ((iw != 64 && iw != 32) || air_int_width(f->v[rhs_id].type) != iw)
    return 0;
  const AirValue *lv = &f->v[lhs_id];
  if (lv->op != AIR_ADD) return 0;
  unsigned va = lv->a, vb = lv->b;
  if (f->v[va].op == AIR_IMM && f->v[va].imm == 1) { unsigned t = va; va = vb; vb = t; }
  if (f->v[vb].op != AIR_IMM || f->v[vb].imm != 1 || f->v[va].op != AIR_VGET)
    return 0;
  unsigned iv_var = (unsigned)f->v[va].imm;
  if (iv_var >= f->nvars || !e->a.var_reg || e->a.var_reg[iv_var] < 0 ||
      air_int_width(f->vars[iv_var].type) != iw)
    return 0;

  /* Match loop-invariant 64-bit/32-bit bound (immediate or register-promoted AirVar). */
  const AirValue *rv = &f->v[rhs_id];
  unsigned bkind = 0;
  uint64_t bval = 0;
  if (rv->op == AIR_IMM) {
    bkind = 0; bval = iw == 32 ? (uint32_t)rv->imm : rv->imm;
  } else if (rv->op == AIR_VGET && rv->imm < f->nvars && rv->imm != iv_var &&
             e->a.var_reg[rv->imm] >= 0 && air_int_width(f->vars[rv->imm].type) == iw) {
    bkind = 1; bval = rv->imm;
  } else {
    return 0;
  }

  /* Verify single VSET(iv_var, lhs_id), invariant bound, sole use of cid,
   * and no calls/atomics/divides that could clobber %lsr1 or flush mid-block. */
  unsigned iv_sets = 0;
  for (unsigned i = b->start; i < b->end; ++i) {
    if (!e->a.last[i]) continue;
    const AirValue *v = &f->v[i];
    if (air_mem_is_volatile(v) || air_e2k_call_site(f, v) ||
        v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS ||
        v->op == AIR_BITOP || v->op == AIR_UDIV || v->op == AIR_SDIV ||
        v->op == AIR_UMOD || v->op == AIR_SMOD || air_memory_is(v->op, v->aux, AIR_MEM_COPY_SNAPSHOT) ||
        air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_DIFFERENT) || v->op == AIR_V128_BIN_MEM ||
        v->op == AIR_BLIT_KEY8)
      return 0;
    if (i > cid && (v->a == cid || v->b == cid || v->c == cid)) return 0;
    if (v->op == AIR_VSET) {
      if (v->imm == iv_var) {
        if (v->a != lhs_id) return 0;
        iv_sets++;
      } else if (bkind == 1 && v->imm == bval) {
        return 0;
      }
    }
  }
  if (iv_sets != 1) return 0;
  *out = (HwLoopInfo){iv_var, cid, lhs_id, bkind, bval, (cc == AIR_CC_SLT || cc == AIR_CC_SGT), iw == 32};
  return 1;
}

/* Match a 2-block or multi-block if-convertible hyperblock counted for-loop
 * (test=k, body=[k+1..tail], tail->JMP k) suitable for E2K-v5 %lsr/%lsr1
 * hardware loop mode, using AirLoopInfo for exact natural-loop/latch analysis.
 * Returns:
 *   1 = normal entry at test=k (in_deg[k+1]==0, zero-trip guard at k)
 *   2 = rotated do-while entry at k+1 (in_deg[k]==1, only reached from tail) */
static int match_hw_loop_2blk(const Emitter *e, const uint8_t *in_deg,
                              unsigned k, HwLoopInfo *out,
                              unsigned *tail_out, unsigned *exit_blk) {
  const AirFunction *f = e->f;
  if (!(f->e2k_opt_flags & AIR_E2K_OPT_HW_LOOP) || e->iset < 5 ||
      f->e2k_blocks || !in_deg || k + 2 >= f->nb)
    return 0;
  const AirBlock *test = &f->block[k];
  if (test->exit != AIR_JNZ || test->target == k || test->target == k + 1 ||
      air_jnz_false(test, k) != k + 1u) return 0;
  if (test->end - test->start > 16) return 0;

  /* Locate single-latch backedge block `tail` via AirLoopInfo when available
   * (supporting both normal header=k and rotated header=k+1 loops up to 24 blocks). */
  unsigned tail = UINT_MAX;
  if (e->has_loop_info) {
    if (!e->loop_info.is_header) return 0;
    if (e->loop_info.is_header[k]) {
      for (unsigned li = 0; li < e->loop_info.nloops; ++li) {
        const AirLoop *lp = &e->loop_info.loops[li];
        if (lp->header == k) {
          if (!lp->single_latch) return 0;
          unsigned cand = e->loop_info.latches[lp->latch_off];
          if (cand > k && cand < f->nb && cand - k <= 24 &&
              f->block[cand].exit == AIR_JMP && f->block[cand].target == k)
            tail = cand;
          break;
        }
      }
    } else if (e->loop_info.is_header[k + 1]) {
      for (unsigned li = 0; li < e->loop_info.nloops; ++li) {
        const AirLoop *lp = &e->loop_info.loops[li];
        if (lp->header == k + 1) {
          if (!lp->single_latch || e->loop_info.latches[lp->latch_off] != k) return 0;
          for (unsigned bi = 0; bi < lp->block_cnt; ++bi) {
            unsigned m = e->loop_info.blocks[lp->block_off + bi];
            if (m > k && m < f->nb && m - k <= 24 &&
                f->block[m].exit == AIR_JMP && f->block[m].target == k) {
              if (tail != UINT_MAX) return 0;
              tail = m;
            }
          }
          break;
        }
      }
    } else {
      return 0;
    }
  } else {
    unsigned max_tail = k + 24 < f->nb ? k + 24 : f->nb - 1;
    for (unsigned m = k + 1; m <= max_tail; ++m) {
      if (f->block[m].exit == AIR_JMP && f->block[m].target == k) {
        tail = m;
        break;
      }
    }
  }
  if (tail == UINT_MAX || tail - k > 24) return 0;
  if (test->target > k && test->target <= tail) return 0;

  int mode = 0;
  if (in_deg[k + 1] == 0) mode = 1;
  else if (in_deg[k] == 1) mode = 2; /* k is ONLY entered from tail->JMP k */
  else return 0;

  /* Verify [k+1 .. tail] is a single-entry, single-exit if-convertible DAG. */
  unsigned total_live = 0;
  uint8_t is_arm[24] = {0};
  for (unsigned m = k + 1; m <= tail; ++m) {
    const AirBlock *bm = &f->block[m];
    for (unsigned i = bm->start; i < bm->end; ++i)
      if (e->a.last[i]) total_live++;
    if (total_live > 128) return 0;
    if (m == tail) break;
    if (bm->exit == AIR_NEXT) {
      if (in_deg[m + 1] != 0) return 0;
    } else if (bm->exit == AIR_JNZ && m + 2 <= tail &&
               (f->e2k_opt_flags & AIR_E2K_OPT_IFCONV) &&
               !air_pgo_branch_biased(f, m)) {
      unsigned mft = air_jnz_false(bm, m);
      int pol_a = (mft == m + 1u && bm->target == m + 2u && in_deg[m + 1] == 0);
      int pol_b = (bm->target == m + 1u && mft == m + 2u && in_deg[m + 1] == 1);
      if (!pol_a && !pol_b) return 0;
      const AirBlock *b1 = &f->block[m + 1];
      int single_arm = (b1->exit == AIR_NEXT || (b1->exit == AIR_JMP && b1->target == m + 2)) &&
                       ifconv_arm_ok(e, m + 1);
      int two_arm = !single_arm && m + 3 <= tail &&
                    b1->exit == AIR_JMP && b1->target == m + 3 &&
                    in_deg[m + 2] == 1 &&
                    (f->block[m + 2].exit == AIR_NEXT ||
                     (f->block[m + 2].exit == AIR_JMP && f->block[m + 2].target == m + 3)) &&
                    ifconv_arm_ok(e, m + 1) && ifconv_arm_ok(e, m + 2);
      if (single_arm) {
        unsigned merge_blk = m + 2;
        unsigned internal = 1u + (b1->exit == AIR_JMP && b1->target == merge_blk);
        if (in_deg[merge_blk] != internal) return 0;
        is_arm[m + 1 - (k + 1)] = 1;
        m += 1;
      } else if (two_arm) {
        unsigned merge_blk = m + 3;
        unsigned internal = 1u + (f->block[m + 2].exit == AIR_JMP && f->block[m + 2].target == merge_blk);
        if (in_deg[merge_blk] != internal) return 0;
        is_arm[m + 1 - (k + 1)] = 1;
        is_arm[m + 2 - (k + 1)] = 1;
        m += 2;
      } else {
        return 0;
      }
    } else {
      return 0;
    }
  }

  /* Verify test block has no side effects. */
  for (unsigned i = test->start; i < test->end; ++i) {
    if (!e->a.last[i]) continue;
    AirOp op = f->v[i].op;
    if (op != AIR_VGET && op != AIR_IMM && op != AIR_COPY && op != AIR_NOP &&
        op != AIR_ZERO && op != AIR_ICMP)
      return 0;
  }

  /* Peel optional AIR_ZERO / AIR_COPY on test->result to find the exit ICMP. */
  unsigned cid = test->result;
  int inverted = 0;
  for (unsigned step = 0; step < 4; ++step) {
    if (cid < test->start || cid >= test->end) return 0;
    if (f->v[cid].op == AIR_COPY) { cid = f->v[cid].a; continue; }
    if (f->v[cid].op == AIR_ZERO) { inverted ^= 1; cid = f->v[cid].a; continue; }
    break;
  }
  const AirValue *cv = &f->v[cid];
  if (cv->op != AIR_ICMP) return 0;
  AirCc cc = inverted ? (AirCc)cv->aux : air_invert_icmp((AirCc)cv->aux);
  if (cc != AIR_CC_SLT && cc != AIR_CC_ULT && cc != AIR_CC_SGT && cc != AIR_CC_UGT)
    return 0;
  int swap = (cc == AIR_CC_SGT || cc == AIR_CC_UGT);
  unsigned lhs_id = swap ? cv->b : cv->a, rhs_id = swap ? cv->a : cv->b;
  if (lhs_id < test->start || lhs_id >= cid || rhs_id < test->start || rhs_id >= cid)
    return 0;
  unsigned iw = air_int_width(f->v[lhs_id].type);
  if ((iw != 64 && iw != 32) || air_int_width(f->v[rhs_id].type) != iw)
    return 0;
  if (f->v[lhs_id].op != AIR_VGET) return 0;
  unsigned iv_var = (unsigned)f->v[lhs_id].imm;
  if (iv_var >= f->nvars || !e->a.var_reg || e->a.var_reg[iv_var] < 0 ||
      air_int_width(f->vars[iv_var].type) != iw)
    return 0;

  const AirValue *rv = &f->v[rhs_id];
  unsigned bkind = 0;
  uint64_t bval = 0;
  if (rv->op == AIR_IMM) {
    bkind = 0; bval = iw == 32 ? (uint32_t)rv->imm : rv->imm;
  } else if (rv->op == AIR_VGET && rv->imm < f->nvars && rv->imm != iv_var &&
             e->a.var_reg[rv->imm] >= 0 && air_int_width(f->vars[rv->imm].type) == iw) {
    bkind = 1; bval = rv->imm;
  } else {
    return 0;
  }

  /* Verify [k+1..tail] has no calls/atomics/divides, invariant bound, and
   * exactly one UNCONDITIONAL unit increment VSET(iv_var, ADD(VGET(iv_var), 1)). */
  unsigned iv_sets = 0;
  for (unsigned m = k + 1; m <= tail; ++m) {
    const AirBlock *bm = &f->block[m];
    for (unsigned i = bm->start; i < bm->end; ++i) {
      if (!e->a.last[i]) continue;
      const AirValue *v = &f->v[i];
      if (air_mem_is_volatile(v) || air_e2k_call_site(f, v) ||
          v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS ||
          v->op == AIR_BITOP || v->op == AIR_UDIV || v->op == AIR_SDIV ||
          v->op == AIR_UMOD || v->op == AIR_SMOD || air_memory_is(v->op, v->aux, AIR_MEM_COPY_SNAPSHOT) ||
          air_memory_is(v->op, v->aux, AIR_MEM_COMPARE_DIFFERENT) || v->op == AIR_V128_BIN_MEM ||
          v->op == AIR_BLIT_KEY8)
        return 0;
      if (v->op == AIR_VSET) {
        if (v->imm == iv_var) {
          if (is_arm[m - (k + 1)]) return 0; /* Must be unconditional! */
          unsigned src = v->a;
          if (src < bm->start || src >= i || f->v[src].op != AIR_ADD) return 0;
          unsigned va = f->v[src].a, vb = f->v[src].b;
          if (f->v[va].op == AIR_IMM && f->v[va].imm == 1) { unsigned t = va; va = vb; vb = t; }
          if (f->v[vb].op != AIR_IMM || f->v[vb].imm != 1 ||
              f->v[va].op != AIR_VGET || f->v[va].imm != iv_var)
            return 0;
          iv_sets++;
        } else if (bkind == 1 && v->imm == bval) {
          return 0;
        }
      }
    }
  }
  if (iv_sets != 1) return 0;
  *out = (HwLoopInfo){iv_var, UINT_MAX, UINT_MAX, bkind, bval, (cc == AIR_CC_SLT || cc == AIR_CC_SGT), iw == 32};
  *tail_out = tail;
  *exit_blk = test->target;
  return mode;
}

static unsigned peel_copy_id(const AirFunction *f, unsigned id) {
  for (unsigned step = 0; step < 4 && f->v[id].op == AIR_COPY; ++step)
    id = f->v[id].a;
  return id;
}

static int aau_base_reg(const Emitter *e, unsigned id, unsigned iv_var,
                        const uint8_t *var_written, unsigned *reg_out) {
  const AirFunction *f = e->f;
  id = peel_copy_id(f, id);
  const AirValue *v = &f->v[id];
  if (air_int_width(v->type) != 64) return 0;
  if (v->op == AIR_VGET && v->imm < f->nvars && v->imm != iv_var &&
      !var_written[v->imm] && e->a.var_reg && e->a.var_reg[v->imm] >= 0) {
    *reg_out = gpr((unsigned)e->a.var_reg[v->imm]);
    return 1;
  }
  if (v->op == AIR_ARG && v->imm < 8 && !e->plan.ncalls) {
    *reg_out = gpr((unsigned)v->imm);
    return 1;
  }
  return 0;
}

static int aau_match_iv_scaled(const AirFunction *f, unsigned id,
                               const HwLoopInfo *hw, unsigned width,
                               unsigned *scale_out, int64_t *byte_off_out) {
  id = peel_copy_id(f, id);
  const AirValue *v = &f->v[id];
  unsigned step = 0;
  unsigned iv_node = UINT_MAX;
  if (v->op == AIR_VGET && v->imm == hw->iv_var && width == 1) {
    step = 1;
    iv_node = id;
  } else if (id == hw->inc_id && width == 1) {
    step = 1;
    iv_node = id;
  } else if (v->op == AIR_SHL && f->v[v->b].op == AIR_IMM && f->v[v->b].imm <= 5) {
    unsigned s = 1u << (unsigned)f->v[v->b].imm;
    if (s >= width && (s % width) == 0) {
      step = s;
      iv_node = peel_copy_id(f, v->a);
    }
  } else if (v->op == AIR_MUL &&
             ((f->v[v->b].op == AIR_IMM) || (f->v[v->a].op == AIR_IMM))) {
    unsigned imm_id = f->v[v->b].op == AIR_IMM ? v->b : v->a;
    unsigned oth_id = imm_id == v->b ? v->a : v->b;
    uint64_t m = f->v[imm_id].imm;
    if (m >= width && m <= 256u && (m % width) == 0) {
      step = (unsigned)m;
      iv_node = peel_copy_id(f, oth_id);
    }
  }
  if (!step || iv_node == UINT_MAX) return 0;

  int64_t elem_bias = 0;
  if (f->v[iv_node].op == AIR_VGET && f->v[iv_node].imm == hw->iv_var) {
    elem_bias = 0;
  } else if (iv_node == hw->inc_id) {
    elem_bias = 1;
  } else if (f->v[iv_node].op == AIR_ADD) {
    unsigned a = peel_copy_id(f, f->v[iv_node].a);
    unsigned b = peel_copy_id(f, f->v[iv_node].b);
    if (f->v[a].op == AIR_IMM) { unsigned t = a; a = b; b = t; }
    if (f->v[b].op == AIR_IMM && f->v[a].op == AIR_VGET && f->v[a].imm == hw->iv_var) {
      int64_t c = hw->is32 ? (int64_t)(int32_t)f->v[b].imm : (int64_t)f->v[b].imm;
      if (c < -4096 || c > 4096) return 0;
      elem_bias = c;
    } else {
      return 0;
    }
  } else {
    return 0;
  }
  *scale_out = step;
  *byte_off_out = elem_bias * (int64_t)step;
  return 1;
}

/* Match up to 2 read-only affine streaming array loads in an unconditional
 * single-block %lsr1 loop body for E2K-v5 AAU/APB autonomous prefetch. */
static void match_aau_loop(Emitter *e, unsigned body_blk, const HwLoopInfo *hw) {
  e->aau_nstreams = 0;
  const AirFunction *f = e->f;
  if (!(f->e2k_opt_flags & AIR_E2K_OPT_AAU) || e->iset < 5 ||
      f->e2k_blocks || f->nvars > 256)
    return;
#if AIR_EXPERIMENTAL_E2K_UNROLL
  if (e->ordered_guest_memory) return;
#endif
  /* Skip short constant loops (<64 iters): non-pipelined 5c mova + ~35c APB
   * setup/prefill/teardown only pays off on larger streams (relcc2 apb.md:362). */
  if (hw->bound_kind == 0 && hw->bound_val < 64) return;

  const AirBlock *bm = &f->block[body_blk];
  uint8_t var_written[256] = {0};
  for (unsigned i = bm->start; i < bm->end; ++i) {
    if (!e->a.last[i]) continue;
    const AirValue *v = &f->v[i];
    if (air_mem_is_volatile(v) || air_e2k_call_site(f, v) ||
        v->op == AIR_BOUNDS_CHECK || v->op == AIR_LADDR ||
        air_memory_writes(v->op, v->aux) ||
        v->op == AIR_V128_ARITH_MEM || v->op == AIR_V128_BIN_MEM ||
        v->op == AIR_BLIT_KEY8)
      return;
    /* APB is incoherent with stores (apb.md:211): disallow non-frame stores and
     * require private_frame so escaped stack slots can never alias base_reg. */
    if (v->op == AIR_STORE && (!e->private_frame || f->v[v->a].op != AIR_FRAME_ADDR))
      return;
    if (v->op == AIR_VSET && v->imm < 256)
      var_written[v->imm] = 1;
  }

  for (unsigned i = bm->start; i < bm->end && e->aau_nstreams < 2; ++i) {
    if (!e->a.last[i]) continue;
    const AirValue *v = &f->v[i];
    if (v->op != AIR_LOAD || f->v[v->a].op == AIR_FRAME_ADDR) continue;
    unsigned w = (unsigned)v->aux & 15u;
    if (w != 1 && w != 2 && w != 4 && w != 8) continue;

    unsigned addr = peel_copy_id(f, v->a);
    int64_t extra_off = 0;
    if ((f->v[addr].op == AIR_ADD || f->v[addr].op == AIR_SUB) &&
        f->v[f->v[addr].b].op == AIR_IMM && !air_is_float_type(f->v[f->v[addr].b].type)) {
      int64_t imm = (int64_t)f->v[f->v[addr].b].imm;
      if (f->v[addr].op == AIR_SUB) imm = -imm;
      if (imm >= -65536 && imm <= 65536 &&
          f->v[peel_copy_id(f, f->v[addr].a)].op == AIR_ADD) {
        extra_off = imm;
        addr = peel_copy_id(f, f->v[addr].a);
      }
    }
    if (f->v[addr].op != AIR_ADD) continue;
    unsigned a0 = f->v[addr].a, a1 = f->v[addr].b;
    unsigned base_reg = 0, scale = 0;
    int64_t boff = 0;
    int ok = (aau_base_reg(e, a0, hw->iv_var, var_written, &base_reg) &&
              aau_match_iv_scaled(f, a1, hw, w, &scale, &boff)) ||
             (aau_base_reg(e, a1, hw->iv_var, var_written, &base_reg) &&
              aau_match_iv_scaled(f, a0, hw, w, &scale, &boff));
    if (!ok) continue;

    unsigned s = e->aau_nstreams++;
    e->aau_streams[s].load_id = i;
    e->aau_streams[s].base_reg = base_reg;
    e->aau_streams[s].iv_scale = scale;
    e->aau_streams[s].byte_off = boff + extra_off;
    e->aau_streams[s].incr_elems = scale / w;
    e->aau_streams[s].width = w;
  }
}

/* Emit E2K-v5 AAU descriptor writes (%aad, %aaind, %aaincr), %lsr/%lsr1
 * counters (strictly before bap for kernel trap-restart correctness), ldisp
 * %ctpr2, bap + 22-cycle APB prefill lead, and the 16-byte .Lapb fapb packet. */
static int emit_aau_loop_prelude(Emitter *e, unsigned iv_r, unsigned trip_r,
                                 int sign_ext_iv32) {
  unsigned nst = e->aau_nstreams;
  alu(e, AIR_E2K_ADDS, Y, U(0), IMM(0));
  if (!flush(e)) return 0;

  for (unsigned s = 0; s < nst; ++s) {
    unsigned base_r = e->aau_streams[s].base_reg;
    unsigned scale = e->aau_streams[s].iv_scale;
    int64_t boff = e->aau_streams[s].byte_off;
    unsigned iv_use = iv_r;
    if (sign_ext_iv32) {
      /* Under dbl=1, negative 32-bit IVs would zero-extend to ~4 GiB and put
       * %aaind 4-32 GiB OOB, spinning in the E8C2 kernel (apb.md:721-727). */
      if (!extend(e, Z, REG(iv_r), 4, 1)) return 0;
      iv_use = Z;
    }
    if (scale == 1) {
      alu(e, AIR_E2K_ADDD, Z, base_r, REG(iv_use));
    } else if ((scale & (scale - 1u)) == 0) {
      unsigned sh = 0;
      while ((1u << sh) < scale) ++sh;
      alu(e, AIR_E2K_SHLD, Z, iv_use, IMM(sh));
      alu(e, AIR_E2K_ADDD, Z, base_r, REG(Z));
    } else {
      alu(e, AIR_E2K_MULD, Z, iv_use, IMM(scale));
      alu(e, AIR_E2K_ADDD, Z, base_r, REG(Z));
    }
    if (boff) alu(e, AIR_E2K_ADDD, Z, Z, IMM((uint64_t)boff));
    if (!flush(e)) return 0;

    AirE2kBundle aau_pkt = {0};
    if (!air_e2k_aaurw(&aau_pkt, 2, 0, Y, air_e2k_aad(s)) ||
        !air_e2k_aaurw(&aau_pkt, 5, 1, Z, air_e2k_aaind(s + 1u)) ||
        !append(e, &aau_pkt))
      return 0;

    move(e, Z, IMM(e->aau_streams[s].incr_elems));
    if (!flush(e)) return 0;
    AirE2kBundle inc_pkt = {0};
    if (!air_e2k_aaurw(&inc_pkt, 2, 1, Z, air_e2k_aaincr(s + 1u)) ||
        !append(e, &inc_pkt))
      return 0;
  }

  alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR, 0, IMM(UINT64_C(0x1000002000000000)));
  alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR1, 0, REG(trip_r));
  if (!flush(e)) return 0;

  unsigned ldisp_site = e->length;
  AirE2kBundle ldisp_pkt = {0};
  if (!air_e2k_ldisp(&ldisp_pkt, 8) || !append(e, &ldisp_pkt)) return 0;

  AirE2kBundle bap_pkt = {0};
  if (!air_e2k_bap(&bap_pkt) || !append(e, &bap_pkt)) return 0;

  unsigned disp_site = e->length;
  AirE2kBundle d1 = {0}, d2 = {0}, d3 = {0}, ct_pkt = {0};
  if (!air_e2k_disp(&d1, 1, 8) || !air_e2k_nop(&d1, 7) || !append(e, &d1) ||
      !air_e2k_nop(&d2, 7) || !append(e, &d2) ||
      !air_e2k_nop(&d3, 4) || !append(e, &d3) ||
      !air_e2k_ct(&ct_pkt, 1, AIR_E2K_ALWAYS) || !append(e, &ct_pkt) ||
      !align_target(e))
    return 0;

  unsigned apb_site = e->length;
  if (!air_e2k_patch_disp(e->code + ldisp_site, apb_site - ldisp_site,
                          (int64_t)apb_site - (int64_t)ldisp_site))
    return reject(e, "e2k aau ldisp patch failed");

  if (e->capacity - e->length < 16 && e->capacity < AIR_MAX_BYTES) {
    uint8_t *code = reserve(e->code, &e->capacity, e->length + AIR_E2K_BUNDLE_MAX, 1);
    if (!code) return reject(e, "e2k apb allocation failed");
    e->code = code;
  }
  if (e->capacity - e->length < 16)
    return reject(e, "e2k apb code size limit exceeded");
  unsigned fmt0 = e->aau_streams[0].width == 1 ? 1u : e->aau_streams[0].width == 2 ? 2u :
                  e->aau_streams[0].width == 4 ? 3u : 4u;
  uint32_t aps0 = air_e2k_fapb(1u, fmt0, 16u, 0u, 1u, 1u, 5u, 0u);
  uint32_t aps1 = 0;
  if (nst >= 2) {
    unsigned fmt1 = e->aau_streams[1].width == 1 ? 1u : e->aau_streams[1].width == 2 ? 2u :
                    e->aau_streams[1].width == 4 ? 3u : 4u;
    aps1 = air_e2k_fapb(0u, fmt1, 16u, 1u, 2u, 2u, 5u, 0u);
  }
  air_e2k_pack_apb(e->code + e->length, aps0, 0u, aps1, 0u);
  if (e->f->e2k_stats) {
    ++e->stats.packet_count;
    ++e->stats.occupancy[0];
  }
  e->length += 16;
  if (!align_target(e)) return 0;
  if (!air_e2k_patch_disp(e->code + disp_site, e->length - disp_site,
                          (int64_t)e->length - (int64_t)disp_site))
    return reject(e, "e2k aau loop disp patch failed");

  e->loop_mode_active = 1;
  e->stats.aau_streams += nst;
  return 1;
}

static int emit_aau_loop_teardown(Emitter *e) {
  e->loop_mode_active = 0;
  e->aau_nstreams = 0;
  alu(e, AIR_E2K_ADDS, Y, U(0), IMM(0));
  if (!flush(e) || !align_target(e)) return 0;
  AirE2kBundle stop_pkt = {0};
  if (!air_e2k_disp(&stop_pkt, 2, 0) ||
      !air_e2k_aaurw(&stop_pkt, 2, 0, Y, air_e2k_aabf(0)) ||
      !air_e2k_nop(&stop_pkt, 2) ||
      !append(e, &stop_pkt))
    return 0;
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
  /* Run cross-arch global SSA (GVN/const/copy/phi-fold/DCE) and 2-round LICM
   * just like x86-64/ARM64/s390x so E2K loops get hoisted invariants & clean
   * induction variables before HW-loop, AAU, and VLIW scheduling. */
  if (f->e2k_opt_flags && !f->nasms && !f->has_setjmp && !f->e2k_blocks) {
    AirSsaStats ssa = air_global_ssa_policy(f, &e->a, 0);
    if ((ssa.folds || ssa.dead) && !air_optimize(f, &e->a))
      return reject(e, "e2k post-SSA AIR optimization failed");
    if (f->use_cfg_analysis) {
      for (unsigned round = 0; round < 2 && air_licm(f, &e->a, 1); ++round) {
        if (!air_optimize(f, &e->a))
          return reject(e, "e2k post-LICM AIR optimization failed");
      }
    }
  }
  /* Run #2 private-slot bitset DSE/RSE, #3 cross-block slot RLE, local AA RLE,
   * and (on AOT/CFG-enabled functions) #5 cheap sparse MemorySSA even though
   * E2K skips pre-RA sched.c: cuts redundant ALC2/ALC5 memory traffic before
   * E2K's post-RA VLIW scheduler packs bundles. */
  if ((f->use_cfg_analysis || f->e2k_opt_flags) && !f->has_setjmp &&
      !f->bc_fail_fn && f->nb <= 1024) {
    AirAaFacts aa = {0};
    if (air_aa_facts_build(f, &aa)) {
      unsigned fwd = 0;
      if (air_aa_eliminate_redundant_loads(f, &aa, &fwd) && fwd && e->a.last) {
        memset(e->a.last, 0, f->nv * sizeof *e->a.last);
        for (unsigned k = 0; k < f->nb; ++k)
          air_liveness_block(f, &e->a, &f->block[k]);
      }
      air_aa_facts_dispose(&aa);
    }
  }
  /* E2K already runs a dedicated 6-wide post-RA VLIW packet scheduler
   * (e2k_sched.c) with linear-size O(N) token-chain dependencies and
   * hyperblock IFCONV. Live Elbrus-8SV (e2k E8C2) profiling showed pre-RA
   * sched.c added +16% compile time with zero bundle/IPC gain, so skip
   * pre-RA scheduling entirely and let e2k_sched.c own VLIW bundling. */
  if (f->e2k_opt_flags & AIR_E2K_OPT_FP_OPT) {
    /* Fold exact compile-time integer-to-float conversions (e.g. power-of-2
     * scale constants) into FP immediates so downstream pow2 FDIV->FMUL
     * sees the constant and no runtime idtofd/istofs is emitted. */
    for (unsigned i = 0; i < f->nv; ++i) {
      if (!e->a.last[i]) continue;
      AirValue *v = &f->v[i];
      if ((v->op != AIR_I2F && v->op != AIR_U2F) || f->v[v->a].op != AIR_IMM)
        continue;
      uint64_t raw = f->v[v->a].imm;
      if (v->type == AIR_F64) {
        if (v->op == AIR_I2F) {
          int64_t iv = (int64_t)raw;
          double dv = (double)iv;
          if (dv >= -9223372036854775808.0 && dv < 9223372036854775808.0 &&
              (int64_t)dv == iv) {
            uint64_t bits = 0;
            memcpy(&bits, &dv, 8);
            v->op = AIR_IMM;
            v->imm = bits;
          }
        } else {
          double dv = (double)raw;
          if (dv < 18446744073709551616.0 && (uint64_t)dv == raw) {
            uint64_t bits = 0;
            memcpy(&bits, &dv, 8);
            v->op = AIR_IMM;
            v->imm = bits;
          }
        }
      } else if (v->type == AIR_F32) {
        if (v->op == AIR_I2F) {
          int64_t iv = (int64_t)raw;
          float fv = (float)iv;
          if (fv >= -9223372036854775808.0f && fv < 9223372036854775808.0f &&
              (int64_t)fv == iv) {
            uint32_t bits = 0;
            memcpy(&bits, &fv, 4);
            v->op = AIR_IMM;
            v->imm = bits;
          }
        } else {
          float fv = (float)raw;
          if (fv < 18446744073709551616.0f && (uint64_t)fv == raw) {
            uint32_t bits = 0;
            memcpy(&bits, &fv, 4);
            v->op = AIR_IMM;
            v->imm = bits;
          }
        }
      }
    }
  }
  e->block = malloc(f->nb * sizeof(*e->block));
  if (!e->block) return reject(e, "e2k label allocation failed");
  uint8_t *in_deg = NULL, *loop_hdr = NULL;
  if ((f->e2k_opt_flags & (AIR_E2K_OPT_IFCONV | AIR_E2K_OPT_IPD_POLICY |
                           AIR_E2K_OPT_HW_LOOP | AIR_E2K_OPT_AAU)) &&
      !f->e2k_blocks && f->nb >= 2) {
    in_deg = calloc(f->nb, 1);
    loop_hdr = calloc(f->nb, 1);
    if (in_deg) {
      for (unsigned k = 0; k < f->nb; ++k) {
        const AirBlock *bk = &f->block[k];
        for (unsigned i = bk->start; i < bk->end; ++i)
          if (e->a.last[i] && f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux < f->nb)
            if (in_deg[f->v[i].aux] < 255) ++in_deg[f->v[i].aux];
        if ((bk->exit == AIR_JMP || bk->exit == AIR_JNZ) && bk->target < f->nb) {
          if (in_deg[bk->target] < 255) ++in_deg[bk->target];
          if (loop_hdr && bk->target <= k) loop_hdr[bk->target] = 1;
        }
        if (bk->exit == AIR_JNZ) {
          unsigned ft = air_jnz_false(bk, k);
          if (ft != k + 1u && ft < f->nb) {
            if (in_deg[ft] < 255) ++in_deg[ft];
            if (loop_hdr && ft <= k) loop_hdr[ft] = 1;
          }
        }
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
  int keep_pro_open = (f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY) &&
                      ((in_deg && f->nb >= 1 && in_deg[0] == 0) || f->nb == 1) &&
                      !self_loop(e, 0);
  if (!plan_frame(e) || !prologue(e, keep_pro_open)) { free(in_deg); free(loop_hdr); return 0; }
  unsigned base_region_cap = e->region_cap;
  unsigned hw_loop_tail = UINT_MAX, hw_loop_exit = 0, hw_loop_skip_blk = UINT_MAX;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    e->cur_loop_depth = e->has_loop_info ? air_loop_depth_of(&e->loop_info, k) : 0;
    e->region_cap = (e->cur_loop_depth > 0 && (f->e2k_opt_flags & AIR_E2K_OPT_SCHED_L1))
                    ? REGION : base_region_cap;
#if AIR_EXPERIMENTAL_E2K_PACKED
    e->packed_cursor = 0;
#endif
    int prepared = (hw_loop_tail == UINT_MAX) && self_loop(e, k);
    HwLoopInfo hw = {0};
    unsigned hw2_tail = UINT_MAX, hw2_exit = 0;
    int hw_loop2 = (hw_loop_tail == UINT_MAX && !prepared)
                   ? match_hw_loop_2blk(e, in_deg, k, &hw, &hw2_tail, &hw2_exit) : 0;
    int hw_loop = (hw_loop_tail == UINT_MAX && !hw_loop2 && prepared) && match_hw_loop(e, k, &hw);
    if ((prepared || hw_loop2) && !flush(e)) { free(in_deg); free(loop_hdr); return 0; }
    if (!e->n) {
      /* E8C2 L1I line size is 256 bytes. If a loop header would land in the
       * last 64 bytes of a 256B line, pad to the next 256B line so the hot
       * loop body does not straddle two L1I lines on every iteration. */
      int is_hdr = e->has_loop_info
        ? (e->loop_info.is_header && e->loop_info.is_header[k] != 0)
        : (loop_hdr && loop_hdr[k]);
      if (is_hdr && (f->e2k_opt_flags & AIR_E2K_OPT_IPD_POLICY)) {
        unsigned line_off = (e->f->e2k_code_page_offset + e->length) & 255u;
        if (line_off >= 192u) {
          size_t pad = 256u - line_off;
          if (pad <= AIR_MAX_BYTES - e->length) {
            if (e->capacity - e->length < pad) {
              uint8_t *p = reserve(e->code, &e->capacity, e->length + (unsigned)pad, 1);
              if (!p) { free(in_deg); free(loop_hdr); return reject(e, "e2k loop align alloc failed"); }
              e->code = p;
            }
            if (air_e2k_pad(e->code + e->length, pad)) {
              if (e->f->e2k_stats) {
                unsigned pkts = ((unsigned)pad + AIR_E2K_BUNDLE_MAX - 1) / AIR_E2K_BUNDLE_MAX;
                e->stats.padding_packets += pkts;
                e->stats.padding_bytes += (unsigned)pad;
                e->stats.packet_count += pkts;
                e->stats.occupancy[0] += pkts;
              }
              e->length += (unsigned)pad;
            }
          }
        }
      }
      if (!align_target(e)) { free(in_deg); free(loop_hdr); return 0; }
    }
    if (k != hw_loop_skip_blk) e->block[k] = e->length;
    if (hw_loop2) {
      /* Counted for-loop or hyperblock loop lowered to E2K-v5 %lsr/%lsr1:
       * mode 1 (entry at k): zero-trip guard -> %lsr/%lsr1 -> disp %ctpr2.
       * mode 2 (rotated entry at k+1): k is dead latch; prelude at k+1 computes
       * trip = (iv < bound) ? (bound - iv) : 1 -> %lsr/%lsr1 -> disp %ctpr2.
       * Normal generate() loop then emits [k+1..hw_loop_tail] with full ifconv
       * into one hyperblock region, closing with ct %ctpr2 ? %NOT_LOOP_END. */
      unsigned iv_r = gpr((unsigned)e->a.var_reg[hw.iv_var]);
      AirE2kOperand bnd = hw.bound_kind == 0 ? IMM(hw.bound_val)
                                             : REG(gpr((unsigned)e->a.var_reg[hw.bound_val]));
      if (hw.is32) bnd = narrow_imm(bnd);
      AirE2kOpcode cmp_op = hw.is32
        ? (hw.is_signed ? AIR_E2K_CMPLSB : AIR_E2K_CMPBSB)
        : (hw.is_signed ? AIR_E2K_CMPLDB : AIR_E2K_CMPBDB);
      AirE2kOpcode sub_op = hw.is32 ? AIR_E2K_SUBS : AIR_E2K_SUBD;
      if (hw_loop2 == 1) {
        alu(e, cmp_op, 0, iv_r, bnd);
        issue(e, (AirE2kInsn){.src2=IMM(0), .condition=P(0, 1), .control=AIR_E2K_IBRANCH});
        if (!flush(e)) { free(in_deg); free(loop_hdr); return 0; }
        if (!fixup(e, FIX_BRANCH, e->branch_site, e->branch_site, hw2_exit)) {
          free(in_deg); free(loop_hdr); return 0;
        }
        unsigned bnd_r = left(e, bnd, Y);
        alu(e, sub_op, X, bnd_r, REG(iv_r));
      } else {
        /* Mode 2: external preheader jumps to e->block[k+1]. */
        e->block[k + 1] = e->length;
        hw_loop_skip_blk = k + 1;
        alu(e, cmp_op, 0, iv_r, bnd);
        unsigned bnd_r = left(e, bnd, Y);
        alu(e, sub_op, X, bnd_r, REG(iv_r));
        merge(e, X, U(1), REG(X), P(0, 0));
      }
      if (hw2_tail == k + 1) match_aau_loop(e, k + 1, &hw);
      if (e->aau_nstreams) {
        if (!emit_aau_loop_prelude(e, iv_r, X, hw.is32 && hw.is_signed)) {
          free(in_deg); free(loop_hdr); return 0;
        }
      } else {
        alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR, 0, IMM(UINT64_C(0x1000002000000000)));
        alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR1, 0, REG(X));
        if (!flush(e)) { free(in_deg); free(loop_hdr); return 0; }
        unsigned disp_site = e->length;
        AirE2kBundle disp_pkt = {0};
        if (!air_e2k_disp(&disp_pkt, 2, 8) || !air_e2k_nop(&disp_pkt, 4) ||
            !append(e, &disp_pkt) || !align_target(e)) {
          free(in_deg); free(loop_hdr); return 0;
        }
        if (!air_e2k_patch_disp(e->code + disp_site, e->length - disp_site,
                                (int64_t)e->length - (int64_t)disp_site)) {
          free(in_deg); free(loop_hdr); return reject(e, "e2k hw loop2 disp patch failed");
        }
      }
      hw_loop_tail = hw2_tail;
      hw_loop_exit = hw2_exit;
      continue;
    }
    if (hw_loop) {
      /* E2K-v5 %lsr/%lsr1 hardware counted loop prelude (runs once on entry):
       * trip = (iv < bound) ? (bound - iv) : 1; rwd %lsr (semc=1, vlc=1);
       * rwd trip, %lsr1; disp %ctpr2, loop_body + nop 4 (>=4c lsr1, 5c disp). */
      unsigned iv_r = gpr((unsigned)e->a.var_reg[hw.iv_var]);
      AirE2kOperand bnd = hw.bound_kind == 0 ? IMM(hw.bound_val)
                                             : REG(gpr((unsigned)e->a.var_reg[hw.bound_val]));
      if (hw.is32) bnd = narrow_imm(bnd);
      AirE2kOpcode cmp_op = hw.is32
        ? (hw.is_signed ? AIR_E2K_CMPLSB : AIR_E2K_CMPBSB)
        : (hw.is_signed ? AIR_E2K_CMPLDB : AIR_E2K_CMPBDB);
      AirE2kOpcode sub_op = hw.is32 ? AIR_E2K_SUBS : AIR_E2K_SUBD;
      alu(e, cmp_op, 0, iv_r, bnd);
      unsigned bnd_r = left(e, bnd, Y);
      alu(e, sub_op, X, bnd_r, REG(iv_r));
      merge(e, X, U(1), REG(X), P(0, 0));
      match_aau_loop(e, k, &hw);
      if (e->aau_nstreams) {
        if (!emit_aau_loop_prelude(e, iv_r, X, hw.is32 && hw.is_signed)) {
          free(in_deg); free(loop_hdr); return 0;
        }
      } else {
        alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR, 0, IMM(UINT64_C(0x1000002000000000)));
        alu(e, AIR_E2K_RWD, AIR_E2K_SR_LSR1, 0, REG(X));
        if (!flush(e)) { free(in_deg); free(loop_hdr); return 0; }
        unsigned disp_site = e->length;
        AirE2kBundle disp_pkt = {0};
        if (!air_e2k_disp(&disp_pkt, 2, 8) || !air_e2k_nop(&disp_pkt, 4) ||
            !append(e, &disp_pkt) || !align_target(e)) {
          free(in_deg); free(loop_hdr); return 0;
        }
        if (!air_e2k_patch_disp(e->code + disp_site, e->length - disp_site,
                                (int64_t)e->length - (int64_t)disp_site)) {
          free(in_deg); free(loop_hdr); return reject(e, "e2k hw loop disp patch failed");
        }
      }
    } else if (prepared && !loop_entry(e)) { free(in_deg); free(loop_hdr); return 0; }
#if AIR_EXPERIMENTAL_E2K_UNROLL
    e->ordered_guest_memory = e->unroll_body && k == e->unroll_body;
    unsigned packets = e->stats.packet_count, slots = e->stats.alu_slots;
    unsigned nops = e->stats.nop_cycles;
#endif
    unsigned condition = 0;
    int tail_done = 0;
    int link_hoisted = 0;
    e->cur_block = b;
    e->pred_val_n = 0;
    /* Hoist the non-leaf return-PC load (ldd [SP + frame_size - 8]) and
     * movtd %ctpr3 to the top of AIR_RET blocks when no call, atomic, bitop,
     * or raw asm appears in the block. Since [SP + frame_size - 8] is the
     * private header slot and movtd -> ct takes 9 cycles on E2K-v5, issuing it
     * upfront overlaps return-PC preparation with the block body, %g26..%g31
     * callee-save restores, FP restore, and addd SP. Requires k > 0 or
     * prologue_fused so Packet 0's std LINK has already executed. */
    if (b->exit == AIR_RET && e->plan.ncalls && !prepared &&
#if AIR_E2K_LINK_BYPASS
        !mirror(e) &&
#endif
        (k > 0 || e->prologue_fused) && b->end > b->start) {
      int can_hoist = 1;
      for (unsigned j = b->start; j < b->end; ++j) {
        if (!e->a.last[j]) continue;
        AirOp jo = f->v[j].op;
        if (air_e2k_call_site(f, &f->v[j]) || jo == AIR_ATOMIC_RMW ||
            jo == AIR_ATOMIC_CAS || jo == AIR_BITOP || jo == AIR_BLIT_KEY8) {
          can_hoist = 0;
          break;
        }
      }
      if (can_hoist) {
        slot(e, &e->stats.return_pc, 1, LINK, e->frame_size - 8);
        control(e, AIR_E2K_PREP_MOVTD, 3, REG(LINK), 0);
        link_hoisted = 1;
      }
    }
    for (unsigned i = b->start; i < b->end; ++i) {
      if (!e->a.last[i]) continue;
      if (hw_loop && i == hw.cmp_id) continue;
      e->line = (unsigned)f->v[i].line;
      /* Tail-call optimization: if the last live op in a block returning via
       * AIR_RET is an AIR_CALL with <=8 args whose result is returned directly,
       * and no frame address escapes (private_frame), tear down our frame and
       * jump directly to the callee. */
      if ((f->e2k_opt_flags & AIR_E2K_OPT_TCO) && !f->is_aot && !prepared &&
          e->private_frame && !f->has_setjmp && !f->is_vararg && !f->extra_frame &&
          b->exit == AIR_RET && b->result == i &&
          f->v[i].op == AIR_CALL && f->v[i].type != AIR_F32 &&
          !f->calls[f->v[i].aux].is_vararg && !f->calls[f->v[i].aux].has_vargc_val &&
          f->calls[f->v[i].aux].nargs <= 8 && e->plan.ncalls) {
        int is_last_live = 1;
        for (unsigned j = i + 1; j < b->end; ++j)
          if (e->a.last[j]) { is_last_live = 0; break; }
        if (is_last_live) {
          if (!tail_call(e, i)) { free(in_deg); free(loop_hdr); return 0; }
          tail_done = 1;
          break;
        }
      }
      /* Compare + select/branch: the product stays a predicate, not a 0/1
       * word which would immediately be compared to zero. With rotating
       * predicates (IFCONV), allow non-adjacent branch fusion within the
       * block as long as no call/select/flush intervenes. */
      int fuse = i + 1 == b->end && b->exit == AIR_JNZ && b->result == i;
      int is_pls_logic = (f->e2k_opt_flags & AIR_E2K_OPT_PLS_PRED) &&
                         (f->v[i].op == AIR_AND || f->v[i].op == AIR_OR) &&
                         pred_val_find(e, f->v[i].a) && pred_val_find(e, f->v[i].b);
      if (!fuse && (f->e2k_opt_flags & (AIR_E2K_OPT_IFCONV | AIR_E2K_OPT_PLS_PRED)) &&
          b->exit == AIR_JNZ && b->result == i && e->a.last[i] == b->end &&
          (is_cmp_op(f->v[i].op) || is_pls_logic) &&
          b->end - i <= 48 && e->n + (b->end - i) * 4u < e->region_cap) {
        unsigned pred_uses = 0;
        int can_fuse = 1;
        for (unsigned j = i + 1; j < b->end; ++j) {
          if (!e->a.last[j]) continue;
          pred_uses += e2k_op_pred_cost(f, &f->v[j]);
          if (pred_uses > 12u) {
            can_fuse = 0;
            break;
          }
        }
        fuse = can_fuse;
      }
      if (!fuse && i + 1 < b->end && e->a.last[i] == i + 2 && e->a.last[i+1]) {
        const AirValue *next = &f->v[i+1];
        fuse = next->op == AIR_SELECT && next->a == i && next->b != i && next->c != i;
      }
      if (!value(e, i, b->end, &condition, fuse)) { free(in_deg); free(loop_hdr); return 0; }
    }
    if (tail_done) continue;
    e->line = (unsigned)air_block_line(f, k);
    /* Predicated if-conversion: fold single-arm skips (if (c) { body }) and
     * 2-arm diamonds (if (c) { A } else { B }) into the same VLIW region for
     * both explicit 2-target AIR_JNZ polarities, eliminating ibranch (+6c). */
    if (in_deg && (f->e2k_opt_flags & AIR_E2K_OPT_IFCONV) && !prepared &&
        b->exit == AIR_JNZ && k + 2 < f->nb &&
        !air_pgo_branch_biased(f, k) && e->n + 48 < e->region_cap) {
      unsigned b_ft = air_jnz_false(b, k);
      int pol_a = (b_ft == k + 1u && b->target == k + 2u && in_deg[k + 1] == 0);
      int pol_b = (b->target == k + 1u && b_ft == k + 2u && in_deg[k + 1] == 1);
      if (pol_a || pol_b) {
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
            int c32 = e2k_is_i32(f->v[b->result].type);
            AirE2kOperand cv = read_value(e, b->result, pick_tmp(e, X));
            alu(e, c32 ? AIR_E2K_CMPESB : AIR_E2K_CMPEDB, pr, U(0), c32 ? narrow_imm(cv) : cv);
            condition = P(pr, 1);
          }
          unsigned arm1_cond = pol_b ? condition : invert_cond(condition);
          unsigned arm2_cond = pol_b ? invert_cond(condition) : condition;
          e->block[k + 1] = e->length;
          if (!ifconv_emit_arm(e, k + 1, arm1_cond, NULL)) { free(in_deg); free(loop_hdr); return 0; }
          if (two_arm) {
            e->block[k + 2] = e->length;
            if (!ifconv_emit_arm(e, k + 2, arm2_cond, NULL)) { free(in_deg); free(loop_hdr); return 0; }
            unsigned merge_blk = k + 3;
            unsigned internal_edges = 1u + (f->block[k + 2].exit == AIR_JMP &&
                                            f->block[k + 2].target == merge_blk);
            k += 2;
            if (in_deg[merge_blk] == internal_edges && !self_loop(e, merge_blk) &&
                e->n + 32 < e->region_cap)
              continue;
          } else {
            unsigned merge_blk = k + 2;
            unsigned internal_edges = 1u + (b1->exit == AIR_JMP && b1->target == merge_blk);
            k += 1;
            if (in_deg[merge_blk] == internal_edges && !self_loop(e, merge_blk) &&
                e->n + 32 < e->region_cap)
              continue;
          }
          if (!flush(e)) { free(in_deg); free(loop_hdr); return 0; }
          continue;
        }
      }
    }
    /* Nested hyperblock: a multi-block single-arm span with internal
     * diamonds. Both arms of an interior diamond are predicated with
     * complementary guards merged by PLS0 landp, and interior joins run
     * under the guard of the branch that opened them, so neither arm can
     * clobber the other. Legality and guard masks come from
     * ifconv_hyper_plan before anything is emitted. */
    if (in_deg && (f->e2k_opt_flags & AIR_E2K_OPT_IFCONV) && !prepared &&
        b->exit == AIR_JNZ && k + 2 < f->nb &&
        !air_pgo_branch_biased(f, k) && e->n + 48 < e->region_cap) {
      uint32_t masks[HYPER_MAX_BLOCKS];
      unsigned join = 0, landp = 0;
      if (ifconv_hyper_plan(e, in_deg, k, &join, masks, &landp)) {
        unsigned lit[16] = {0};
        unsigned memo_mask[HYPER_MAX_BLOCKS], memo_pred[HYPER_MAX_BLOCKS], nmemo = 0;
        unsigned branch = 1; /* literals 0/1 belong to the outer branch */
        if (!condition) {
          unsigned pr = pick_pred(e);
          int c32 = e2k_is_i32(f->v[b->result].type);
          AirE2kOperand cv = read_value(e, b->result, pick_tmp(e, X));
          alu(e, c32 ? AIR_E2K_CMPESB : AIR_E2K_CMPEDB, pr, U(0), c32 ? narrow_imm(cv) : cv);
          condition = P(pr, 1);
        }
        lit[0] = condition;
        lit[1] = invert_cond(condition);
        int ok = 1;
        for (unsigned m = k + 1; m < join && ok; m++) {
          uint32_t mask = masks[m - (k + 1)];
          unsigned guard = 0;
          if (mask) {
            for (unsigned q = 0; q < nmemo; q++)
              if (memo_mask[q] == mask) { guard = memo_pred[q]; break; }
            if (!guard) {
              unsigned acc = 0;
              for (unsigned bit = 0; bit < 16 && ok; bit++) {
                if (!(mask & (1u << bit))) continue;
                if (!lit[bit]) { ok = 0; break; }
                if (!acc) acc = lit[bit];
                else {
                  unsigned dst = pick_pred(e);
                  pls_landp(e, dst, acc, lit[bit]);
                  acc = P(dst, 0);
                }
              }
              guard = acc;
              if (ok) { memo_mask[nmemo] = mask; memo_pred[nmemo++] = guard; }
            }
          }
          if (!ok) break;
          e->block[m] = e->length;
          unsigned exit_cond = 0;
          if (!ifconv_emit_arm(e, m, guard, &exit_cond)) { ok = 0; break; }
          if (f->block[m].exit == AIR_JNZ) {
            if (!exit_cond) {
              /* The exit value is also consumed later in GPR form, so the
               * fuse path above declined; re-derive the predicate from the
               * materialized 0/1 boolean instead. */
              unsigned pr = pick_pred(e);
              int c32 = e2k_is_i32(f->v[f->block[m].result].type);
              AirE2kOperand cv = read_value(e, f->block[m].result, pick_tmp(e, X));
              alu(e, c32 ? AIR_E2K_CMPESB : AIR_E2K_CMPEDB, pr, U(0), c32 ? narrow_imm(cv) : cv);
              exit_cond = P(pr, 1);
            }
            lit[2 * branch] = exit_cond;
            lit[2 * branch + 1] = invert_cond(exit_cond);
            branch++;
          }
        }
        if (!ok) { free(in_deg); free(loop_hdr); return 0; }
        unsigned internal_edges = 1;
        for (unsigned m = k + 1; m < join; m++) {
          internal_edges += ((f->block[m].exit == AIR_JMP ||
                              f->block[m].exit == AIR_JNZ) &&
                             f->block[m].target == join);
          if (f->block[m].exit == AIR_JNZ) {
            unsigned mft = air_jnz_false(&f->block[m], m);
            internal_edges += (mft != m + 1u && mft == join);
          }
        }
        k = join - 1;
        if (in_deg[join] == internal_edges && !self_loop(e, join) &&
            e->n + 32 < e->region_cap)
          continue;
        if (!flush(e)) { free(in_deg); free(loop_hdr); return 0; }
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
    if (k == hw_loop_tail) {
      int was_aau = e->loop_mode_active;
      issue(e, (AirE2kInsn){.dst = was_aau ? 1u : 2u, .src1 = was_aau ? 1u : 0u,
                            .control = AIR_E2K_CT_LOOP});
      if (!flush(e)) { free(in_deg); free(loop_hdr); return 0; }
      if (was_aau && !emit_aau_loop_teardown(e)) {
        free(in_deg); free(loop_hdr); return 0;
      }
      if (hw_loop_exit != k + 1) {
        issue(e, (AirE2kInsn){.src2=IMM(0), .condition=AIR_E2K_ALWAYS, .control=AIR_E2K_IBRANCH});
        if (!flush(e) || !fixup(e, FIX_BRANCH, e->branch_site, e->branch_site, hw_loop_exit)) {
          free(in_deg); free(loop_hdr); return 0;
        }
      }
      hw_loop_tail = UINT_MAX;
    } else if (hw_loop) {
      int was_aau = e->loop_mode_active;
      issue(e, (AirE2kInsn){.dst = was_aau ? 1u : 2u, .src1 = was_aau ? 1u : 0u,
                            .control = AIR_E2K_CT_LOOP});
      if (!flush(e)) { free(in_deg); free(loop_hdr); return 0; }
      if (was_aau && !emit_aau_loop_teardown(e)) {
        free(in_deg); free(loop_hdr); return 0;
      }
    } else if (!exit_block(e, k, b, condition, prepared, link_hoisted)) { free(in_deg); free(loop_hdr); return 0; }
#if AIR_EXPERIMENTAL_E2K_UNROLL
    if (e->ordered_guest_memory) {
      e->stats.unroll_body_packets = e->stats.packet_count - packets;
      e->stats.unroll_body_alu_slots = e->stats.alu_slots - slots;
      e->stats.unroll_body_nop_cycles = e->stats.nop_cycles - nops;
    }
#endif
  }
  free(in_deg);
  free(loop_hdr);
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
    if (b->exit == AIR_NEXT)
      mark_entry(e, k + 1, queue, &count);
    else if (b->exit == AIR_JNZ)
      mark_entry(e, air_jnz_false(b, k), queue, &count);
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

/* Keep direct calls fail-closed and stop optional frame SSA/loop cloning
 * before either sees a marked function. The regular AIR optimizer still
 * sees and can optimize its pure values. */
static int memory_modes(const AirFunction *f, int *ordered, AirCompileError *error) {
  *ordered = 0;
  for (unsigned i = 0; i < f->nv; ++i) {
    if (!air_native_mem_mode_valid(f, i))
      return air_compile_fail(error, "invalid AIR memory mode", (unsigned)f->v[i].line);
    if (air_mem_is_volatile(&f->v[i])) {
      if (!AIR_EXPERIMENTAL_E2K_VOLATILE)
        return air_compile_fail(error, "volatile AIR memory is unsupported on this target",
                                (unsigned)f->v[i].line);
      *ordered = 1;
    }
  }
  return 1;
}

#if AIR_EXPERIMENTAL_E2K_UNROLL
static int compile_e2k(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                        AirCompileError *error, unsigned unroll_body, unsigned exact,
                        int ordered) {
#else
int air_compile_e2k(AirFunction *f, AirMachineCode *out, AirRelocs *relocs,
                    AirCompileError *error) {
  int ordered;
  if (!memory_modes(f, &ordered, error)) return 0;
#endif
  (void)ordered;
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
  if (!ordered && (f->e2k_ssa_flags & AIR_E2K_SSA_FRAME))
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
  if (e.has_loop_info) {
    air_loop_info_free(&e.loop_info);
    air_flow_free(&e.loop_flow);
  }
  free(e.blk_prior_call);
  free(e.blk_first_call);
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
  int ordered;
  if (!memory_modes(f, &ordered, error)) return 0;
  if (ordered) return compile_e2k(f, out, relocs, error, 0, 0, 1);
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
      return compile_e2k(f, out, relocs, error, 0, 0, 0);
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
      int ok = compile_e2k(&wider, out, relocs, error, exact ? loop.body : f->nb+2, exact, 0);
      e2k_loop_dispose(&wider);
      if (ok) {
        if (f->e2k_blocks) memcpy(f->e2k_blocks->offsets, offsets, f->nb*sizeof *offsets);
        return 1;
      }
      if (error) *error = (AirCompileError){0};
    }
  }
  return compile_e2k(f, out, relocs, error, 0, 0, 0);
}
#endif
