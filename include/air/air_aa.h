/* Shared frame-range alias and escape facts.
 *
 * A frame range is a byte interval [offset, offset + width) reached through
 * AIR_FRAME_ADDR with a constant offset. Values that are not provably such a
 * range are "unknown" and conservatively alias everything.
 *
 * These helpers are the single definition of that reasoning for the
 * scheduler, the frame reload cache, LICM and TCO. They deliberately do not
 * infer object boundaries from disjoint frame offsets: a disjoint result only
 * proves that two accesses cannot touch the same bytes.
 *
 * All queries are pure, allocation-free and safe for malformed ranges. See
 * docs/air-aa.md for the contract and examples.
 */
#pragma once
#include "ir.h"
#include <stdlib.h>

/* A provable frame byte range, or an unknown location when known == 0.
 * width is a native access width (1, 2, 4 or 8) for known ranges. */
typedef struct {
  int64_t offset;
  uint32_t width;
  int known;
} AirFrameRange;

/* How one use of a frame-derived pointer affects its escape state. */
typedef enum {
  AIR_AA_USE_NONE = 0,    /* not derived, or used only as a contained address */
  AIR_AA_USE_DERIVED = 1, /* still a pointer into the same frame */
  AIR_AA_USE_ESCAPE = 2   /* may outlive or leave the frame */
} AirAaUse;

static inline AirFrameRange air_aa_unknown(void) {
  return (AirFrameRange){0, 0, 0};
}

/* Classify addr as a direct AIR_FRAME_ADDR range of `width` bytes.
 * Returns 1 and fills *out when addr is in range, is AIR_FRAME_ADDR, and
 * width is 1, 2, 4 or 8. Returns 0 otherwise. This mirrors the historical
 * checks in the scheduler, reload cache, LICM and TCO. */
static inline int air_aa_frame_range(const AirFunction *f, unsigned addr,
                                     unsigned width, AirFrameRange *out) {
  if (addr >= f->nv) return 0;
  const AirValue *v = &f->v[addr];
  if (v->op != AIR_FRAME_ADDR) return 0;
  if (width != 1 && width != 2 && width != 4 && width != 8) return 0;
  if (out) *out = (AirFrameRange){(int64_t)v->imm, width, 1};
  return 1;
}

/* Same as air_aa_frame_range() for a load/store value, whose width is
 * encoded in v->aux & 15. Returns 0 for non-memory ops and invalid widths. */
static inline int air_aa_mem_range(const AirFunction *f, unsigned id,
                                   AirFrameRange *out) {
  if (id >= f->nv) return 0;
  const AirValue *v = &f->v[id];
  if (v->op != AIR_LOAD && v->op != AIR_STORE) return 0;
  return air_aa_frame_range(f, v->a, (unsigned)v->aux & 15u, out);
}

/* 1 if the two byte ranges overlap, 0 if they are provably disjoint.
 * Overflow-safe: an unrepresentable end conservatively reports overlap.
 * Ignores `known`; callers decide what an unknown range means. */
static inline int air_aa_ranges_overlap(AirFrameRange a, AirFrameRange b) {
  if (a.offset > INT64_MAX - (int64_t)a.width ||
      b.offset > INT64_MAX - (int64_t)b.width)
    return 1;
  int64_t a_end = a.offset + (int64_t)a.width;
  int64_t b_end = b.offset + (int64_t)b.width;
  return !(a_end <= b.offset || b_end <= a.offset);
}

/* The caller spills register results into its own frame even if the
 * callee is read-only and no frame pointer escapes. Use the same padded
 * home as air_valid, including both COMPLEX_X87 lanes. */
static inline int aa_call_writes_home(const AirCall *call, AirFrameRange access) {
  if (!call) return 1;
  if (!call->sysv_ret_abi) return 0;
  unsigned size = air_x64_result_home_bytes(call->sysv_ret_abi);
  AirFrameRange home = {call->sysv_ret_offset, size, 1};
  return !access.known || air_aa_ranges_overlap(home, access);
}

/* 1 if both locations are known and describe the same offset and width. */
static inline int air_aa_ranges_equal(AirFrameRange a, AirFrameRange b) {
  return a.known && b.known && a.offset == b.offset && a.width == b.width;
}

/* 1 if `inner` is fully covered by `outer`. Used to prove that a store
 * initializes a whole slot, not merely that it touches it. */
static inline int air_aa_ranges_contains(AirFrameRange outer,
                                         AirFrameRange inner) {
  if (inner.width > outer.width) return 0;
  if (inner.offset < outer.offset) return 0;
  uint64_t delta = (uint64_t)inner.offset - (uint64_t)outer.offset;
  return delta <= (uint64_t)outer.width - inner.width;
}

/* Conservative alias answer: unknown locations may alias anything; two
 * known frame ranges alias iff they overlap. */
static inline int air_aa_may_alias(AirFrameRange a, AirFrameRange b) {
  if (!a.known || !b.known) return 1;
  return air_aa_ranges_overlap(a, b);
}

/* Classify one use of a value derived from a frame address. da/db/dc say
 * whether operands a/b/c are derived frame pointers. This is the TCO escape
 * rule, shared so that other passes cannot silently drift from it. */
static inline AirAaUse air_aa_derive_use(const AirValue *v,
                                         int da, int db, int dc) {
  switch (v->op) {
  case AIR_COPY:
    return AIR_AA_USE_DERIVED;
  case AIR_ADD:
    /* Base + offset stays derived; adding two pointers is treated as escape. */
    return (da && db) ? AIR_AA_USE_ESCAPE : AIR_AA_USE_DERIVED;
  case AIR_SUB:
    return db ? AIR_AA_USE_ESCAPE : AIR_AA_USE_DERIVED;
  case AIR_SELECT:
    return da ? AIR_AA_USE_ESCAPE : AIR_AA_USE_DERIVED;
  case AIR_LOAD:
  case AIR_V128_LOAD:
  case AIR_BOUNDS_CHECK:
  case AIR_MEMSET_SMALL:
  case AIR_STRLEN:
    /* Only operand a exists and is used purely as a memory address. */
    return AIR_AA_USE_NONE;
  case AIR_STORE:
  case AIR_V128_STORE:
  case AIR_ATOMIC_RMW:
  case AIR_BITOP:
    /* Address a is safe; storing a frame pointer (b) into memory escapes. */
    return db ? AIR_AA_USE_ESCAPE : AIR_AA_USE_NONE;
  case AIR_ATOMIC_CAS:
  case AIR_V128_BIN_RR:
    /* Address a is safe; comparing/storing a frame pointer (b/c) escapes. */
    return (db || dc) ? AIR_AA_USE_ESCAPE : AIR_AA_USE_NONE;
  case AIR_MEMCPY_SMALL:
  case AIR_MEMCMP_SMALL:
  case AIR_MEMCHR:
  case AIR_V128_BIN_MEM:
  case AIR_V128_LANE_MEM:
  case AIR_V128_FMA_ACCUM_MEM:
  case AIR_V256_LANE_MEM:
  case AIR_X64_V256_CMP:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
    /* All operands are memory addresses for local byte-range access. */
    return AIR_AA_USE_NONE;
  default:
    /* Any other use (VSET, PIN_SET, arithmetic, ...) may leak the address. */
    return AIR_AA_USE_ESCAPE;
  }
}

/* Bitmask of operands (1=a, 2=b, 4=c) that escape when air_aa_derive_use()
 * reports AIR_AA_USE_ESCAPE. Keeping this next to the classifier prevents the
 * escape analysis from marking an address operand that was only dereferenced. */
static inline unsigned air_aa_escape_operands(const AirValue *v,
                                              int da, int db, int dc) {
  switch (v->op) {
  case AIR_ADD:
    return (da && db) ? 3u : 0u;
  case AIR_SUB:
    return db ? 2u : 0u;
  case AIR_SELECT:
    return da ? 1u : 0u;
  case AIR_STORE:
  case AIR_V128_STORE:
  case AIR_ATOMIC_RMW:
  case AIR_BITOP:
    return db ? 2u : 0u;
  case AIR_ATOMIC_CAS:
  case AIR_V128_BIN_RR:
    return (db ? 2u : 0u) | (dc ? 4u : 0u);
  default:
    return (da ? 1u : 0u) | (db ? 2u : 0u) | (dc ? 4u : 0u);
  }
}

/* A call may read private frame memory unless proven otherwise. The
 * frontend's frame_read_only guarantee constrains writes only, so reads stay
 * conservatively possible. */
static inline int air_aa_call_may_read_frame(const AirCall *c) {
  (void)c;
  return 1;
}

/* A call may write private frame memory unless the frontend guaranteed the
 * private frame is read-only for it (AirCall.frame_read_only). */
static inline int air_aa_call_may_write_frame(const AirCall *c) {
  return c ? !c->frame_read_only : 1;
}

/* CIR-to-AIR provenance queries (allocation-free, safe when metadata is NULL). */
static inline const AirCallEffect *air_aa_call_effect(const AirFunction *f,
                                                      unsigned call_idx) {
  if (!f || !f->call_effects || call_idx >= f->ncall_effects) return NULL;
  return &f->call_effects[call_idx];
}

/* Value-numberable native direct scalar calls. Strong bits are a
 * producer proof, never inferred from PURE/READONLY or no-frame-write. */
static inline int air_aa_call_is_scalar_total(const AirFunction *f,unsigned ci) {
  const AirCallEffect *ef=air_aa_call_effect(f,ci);
  const uint32_t mask=AIR_CALL_EFF_READNONE|AIR_CALL_EFF_TOTAL;
  if(!ef||(ef->flags&mask)!=mask||!f->calls||ci>=f->ncalls)return 0;
  const AirCall *c=&f->calls[ci];
  return c->is_short&&c->short_data_idx>=0&&c->nargs<=3&&
    !c->ret_f64&&!c->is_vararg&&!c->has_vargc_val&&!c->sysv_ret_abi&&
    !c->is_self_tail&&!c->is_sibling_tail&&!c->musttail&&!c->x64_private_return&&
    !c->x64_ms_abi&&!c->x64_tls_gd&&!c->x64_preserve_none;
}
static inline int air_aa_has_scalar_total_call(const AirFunction *f) {
  if(!f||!f->call_effects)return 0;
  for(unsigned i=0;i<f->ncalls&&i<f->ncall_effects;i++)if(air_aa_call_is_scalar_total(f,i))return 1;
  return 0;
}
/* Cheap bounded admission for call-only canonical SSA. The ordinary
 * dominator pass still proves exact operands and scope. */
static inline int air_aa_repeated_total_call(const AirFunction *f) {
  if(!f||!f->call_effects||f->ncalls<2||f->ncalls>64)return 0;
  for(unsigned i=0;i<f->ncalls&&i<f->ncall_effects;i++)if(air_aa_call_is_scalar_total(f,i))
    for(unsigned j=0;j<i;j++)
      if(f->calls[j].short_data_idx==f->calls[i].short_data_idx&&
         f->calls[j].nargs==f->calls[i].nargs&&air_aa_call_is_scalar_total(f,j))return 1;
  return 0;
}

static inline int air_aa_call_is_readonly(const AirFunction *f, unsigned call_idx) {
  if (!f || !f->calls || call_idx >= f->ncalls) return 0;
  if (f->calls[call_idx].mem_read_only) return 1;
  const AirCallEffect *ef = air_aa_call_effect(f, call_idx);
  return ef && (ef->flags & (AIR_CALL_EFF_PURE | AIR_CALL_EFF_READONLY)) != 0;
}

static inline int air_aa_call_is_frame_readonly(const AirFunction *f, unsigned call_idx) {
  if (!f || !f->calls || call_idx >= f->ncalls) return 0;
  if (f->calls[call_idx].frame_read_only || f->calls[call_idx].mem_read_only) return 1;
  const AirCallEffect *ef = air_aa_call_effect(f, call_idx);
  return ef && (ef->flags & (AIR_CALL_EFF_PURE | AIR_CALL_EFF_READONLY |
                             AIR_CALL_EFF_NO_FRAME_WRITE)) != 0;
}

static inline int air_aa_call_arg_nocapture(const AirFunction *f, unsigned call_idx,
                                            unsigned arg_idx) {
  const AirCallEffect *ef = air_aa_call_effect(f, call_idx);
  if (!ef) return 0;
  if (arg_idx < 64u && ((ef->nocapture_args >> arg_idx) & 1u)) return 1;
  return (ef->flags & AIR_CALL_EFF_NOCAPTURE) != 0 && ef->nocapture_args == 0;
}

static inline int air_aa_param_noalias(const AirFunction *f, unsigned param_idx) {
  if (!f || param_idx >= f->argc) return 0;
  if (f->param_restrict && f->param_restrict[param_idx]) return 1;
  if (f->obj_facts) {
    for (unsigned i = 0; i < f->nobj_facts; i++) {
      const AirObjFact *of = &f->obj_facts[i];
      if (of->kind == AIR_OBJ_PARAM && of->size == param_idx &&
          (of->flags & AIR_OBJ_NOALIAS))
        return 1;
    }
  }
  return 0;
}

/* ---------------------------------------------------------------------------
 * Pointer-root alias facts
 *
 * The frame-range query above reasons only about direct AIR_FRAME_ADDR
 * operands. These facts add a second, orthogonal proof: a pointer value may
 * be derived from a `restrict`-qualified parameter (a *root*), possibly with
 * a constant byte offset, and the root may be *clean* (no copy of it ever
 * escaped the function). Two accesses through distinct clean roots cannot
 * touch the same object while either access writes it; C 6.7.3.1 promises
 * that an object modified through one restrict pointer is not accessed
 * through an unrelated one.
 *
 * Building the facts is a bounded may-analysis (air_aa_facts_build, include/air/block_aa.h);
 * querying them is pure and allocation-free. Anything the analysis cannot
 * attribute is root 0 and aliases everything, exactly like an unknown frame
 * range. The facts never claim object boundaries: a root identifies a
 * pointer *permission*, not an allocation.
 * ------------------------------------------------------------------------- */

typedef struct {
  unsigned nvalues, nroots, nvars, nobj_facts;
  uint32_t *value_root;  /* nvalues: 0 unknown, else root + 1 */
  int64_t *value_offset; /* nvalues: meaningful only when value_exact[id] */
  uint8_t *value_exact;  /* nvalues: the offset is a constant byte offset */
  uint8_t *root_clean;   /* nroots: restrict-qualified and never escaped */
  uint8_t *var_frame_known; /* nvars: 1 when slot has sole VSET of const frame off */
  int64_t *var_frame_off;   /* nvars: frame offset when var_frame_known[s] == 1 */
  uint8_t *obj_frame_private; /* nobj_facts: 1 when AIR_OBJ_FRAME verified non-escaped in AIR */
  uint8_t frame_no_escape; /* 1 when no AIR_FRAME_ADDR escapes or uses var idx */
} AirAaFacts;

static inline void air_aa_facts_dispose(AirAaFacts *facts) {
  if (!facts) return;
  free(facts->value_root);
  free(facts->value_offset);
  free(facts->value_exact);
  free(facts->root_clean);
  free(facts->var_frame_known);
  free(facts->var_frame_off);
  free(facts->obj_frame_private);
  *facts = (AirAaFacts){0};
}

static inline int air_aa_frame_obj_private(const AirAaFacts *fa,
                                           const AirFunction *f,
                                           AirFrameRange access) {
  if (!fa || !fa->obj_frame_private || !f || !f->obj_facts ||
      fa->nobj_facts != f->nobj_facts || !access.known || f->has_setjmp ||
      f->nasms || f->npins || f->bc_fail_fn)
    return 0;
  for (unsigned i = 0; i < f->nobj_facts; i++) {
    if (!fa->obj_frame_private[i]) continue;
    const AirObjFact *of = &f->obj_facts[i];
    if (of->kind == AIR_OBJ_FRAME && (of->flags & AIR_OBJ_NON_ESCAPED) && of->size &&
        air_aa_ranges_contains((AirFrameRange){(int64_t)of->offset, of->size, 1}, access))
      return 1;
  }
  return 0;
}

static inline unsigned air_aa_facts_root(const AirAaFacts *fa, unsigned id) {
  if (!fa || !fa->value_root || id >= fa->nvalues) return 0;
  return fa->value_root[id];
}

static inline int air_aa_facts_exact(const AirAaFacts *fa, unsigned id) {
  return fa && fa->value_exact && id < fa->nvalues && fa->value_exact[id];
}

static inline int64_t air_aa_facts_offset(const AirAaFacts *fa, unsigned id) {
  if (!fa || !fa->value_offset || id >= fa->nvalues) return 0;
  return fa->value_offset[id];
}

/* root is the encoded root + 1 returned by air_aa_facts_root(). */
static inline int air_aa_facts_clean(const AirAaFacts *fa, unsigned root) {
  if (!root || !fa || !fa->root_clean) return 0;
  unsigned r = root - 1;
  return r < fa->nroots && fa->root_clean[r] != 0;
}

/* One memory access described for the alias query. width 0 means the value is
 * not a scalar memory access and the query conservatively answers "may". */
typedef struct {
  AirFrameRange frame;
  unsigned root;   /* 0 unknown, else root + 1 */
  int64_t offset;  /* valid when exact */
  unsigned width;
  int exact;
  int is_store;
  /* Frontend type class carried in AIR LOAD/STORE imm (0 = unknown). Legacy
   * nonzero classes are disjoint when unequal; marked C classes additionally
   * require declared-object provenance (see air_aa_type_disjoint). */
  uint32_t type_tag;
  /* The root is a restrict permission that stayed non-escaping. Folded in
   * here so the disjointness query needs no fact table. */
  int root_clean;
  /* 1 when this access is at a known frame offset in a function where no
   * AIR_FRAME_ADDR escapes or is accessed via a variable offset. */
  uint8_t frame_private;
} AirAaAccess;

/* Resolve a COPY/ADD/SUB chain over AIR_FRAME_ADDR (or a single-def AirVar
 * holding a constant frame address when fa != NULL) to a constant byte offset. */
static inline int air_aa_frame_offset_ex(const AirAaFacts *fa,
                                         const AirFunction *f, unsigned addr,
                                         int64_t *offset) {
  int64_t extra = 0;
  for (unsigned steps = 0; steps < 32; steps++) {
    if (addr >= f->nv) return 0;
    const AirValue *p = &f->v[addr];
    if (p->op == AIR_FRAME_ADDR) {
      int64_t base = (int64_t)p->imm;
      if ((extra > 0 && base > INT64_MAX - extra) ||
          (extra < 0 && base < INT64_MIN - extra)) return 0;
      if (offset) *offset = base + extra;
      return 1;
    }
    if (p->op == AIR_VGET && fa && fa->var_frame_known &&
        p->imm < fa->nvars && fa->var_frame_known[p->imm]) {
      int64_t base = fa->var_frame_off[p->imm];
      if ((extra > 0 && base > INT64_MAX - extra) ||
          (extra < 0 && base < INT64_MIN - extra)) return 0;
      if (offset) *offset = base + extra;
      return 1;
    }
    if (p->op == AIR_COPY) { addr = p->a; continue; }
    if (p->op == AIR_ADD || p->op == AIR_SUB) {
      int sign = p->op == AIR_ADD ? 1 : -1;
      unsigned imm_id = f->nv;
      if (p->b < f->nv && f->v[p->b].op == AIR_IMM) { imm_id = p->b; addr = p->a; }
      else if (sign > 0 && p->a < f->nv && f->v[p->a].op == AIR_IMM) { imm_id = p->a; addr = p->b; }
      else return 0;
      if (f->v[imm_id].symbol_kind) return 0;
      int64_t imm = (int64_t)f->v[imm_id].imm;
      if (sign > 0) {
        if ((imm > 0 && extra > INT64_MAX - imm) ||
            (imm < 0 && extra < INT64_MIN - imm)) return 0;
        extra += imm;
      } else {
        if ((imm < 0 && extra > INT64_MAX + imm) ||
            (imm > 0 && extra < INT64_MIN + imm)) return 0;
        extra -= imm;
      }
      continue;
    }
    return 0;
  }
  return 0;
}

static inline int air_aa_frame_offset(const AirFunction *f, unsigned addr,
                                      int64_t *offset) {
  return air_aa_frame_offset_ex(NULL, f, addr, offset);
}

/* Classify a wide (16B/32B/small-mem) address into frame range + restrict root.
 * Requires AIR_X64_OPT_VECTOR_AA so legacy callers without wide-AA stay unchanged.
 * Returns 1 when either a proven frame interval or a clean restrict root is known. */
static inline int air_aa_wide_addr_access(const AirAaFacts *fa,
                                          const AirFunction *f,
                                          unsigned addr, unsigned width,
                                          int is_store, AirAaAccess *out) {
  if (!f || addr >= f->nv || !width ||
      !(f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA))
    return 0;
  AirAaAccess a = {air_aa_unknown(), 0, 0, width, 0, is_store, 0, 0, 0};
  int64_t off = 0;
  if (air_aa_frame_offset_ex(fa, f, addr, &off) &&
      off <= -(int64_t)width && off >= -(int64_t)f->frame_size) {
    a.frame = (AirFrameRange){off, width, 1};
    if ((fa && fa->frame_no_escape) || air_aa_frame_obj_private(fa, f, a.frame))
      a.frame_private = 1;
  }
  a.root = air_aa_facts_root(fa, addr);
  a.exact = air_aa_facts_exact(fa, addr);
  a.offset = air_aa_facts_offset(fa, addr);
  a.root_clean = air_aa_facts_clean(fa, a.root);
  if (!a.frame.known && !a.root_clean) return 0;
  if (out) *out = a;
  return 1;
}

/* Exact byte footprint for a register-SSA vector load/store (16B/32B/64B).
 * AIR_V128_STORE may carry its concrete width on either the store itself or
 * its stored vector operand; hardcoding 16B lets the scheduler hoist scalar
 * reads from lanes 2..7 above a 32B/64B vector store to frame scratch. */
static inline unsigned air_aa_vec_op_width(const AirFunction *f, const AirValue *v) {
  unsigned w = air_val_vec_bytes(v);
  if (!w && v->op == AIR_V128_STORE && f && v->b < f->nv)
    w = air_val_vec_bytes(&f->v[v->b]);
  return w ? w : 16u;
}

/* Separately proved vector frame footprint (16B/32B/64B single-address ops). */
static inline int air_aa_v128_frame_access_ex(const AirAaFacts *fa,
                                              const AirFunction *f,
                                              unsigned id, AirFrameRange *out) {
  if (!f || id >= f->nv || !(f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA)) return 0;
  const AirValue *v = &f->v[id];
  if (v->op != AIR_V128_LOAD && v->op != AIR_V128_STORE) return 0;
  unsigned w = air_aa_vec_op_width(f, v);
  int64_t off;
  if (!air_aa_frame_offset_ex(fa, f, v->a, &off) ||
      off > -(int64_t)w || off < -(int64_t)f->frame_size)
    return 0;
  if (out) *out = (AirFrameRange){off, w, 1};
  return 1;
}

static inline int air_aa_v128_frame_access(const AirFunction *f, unsigned id,
                                           AirFrameRange *out) {
  return air_aa_v128_frame_access_ex(NULL, f, id, out);
}

/* Internal helper: extract raw (addr_id, byte_width) footprints for any wide
 * vector or small-memory op independent of AIR_X64_OPT_VECTOR_AA (used both
 * by air_aa_wide_op_accesses and by private-frame DSE soundness checks). */
static inline int air_aa_wide_op_raw(const AirFunction *f, const AirValue *v,
                                     unsigned read_addrs[3],
                                     unsigned read_widths[3],
                                     unsigned *nreads_out,
                                     unsigned *write_addr_out,
                                     unsigned *write_width_out,
                                     int *has_write_out) {
  unsigned nr = 0;
  int hw = 0;
  unsigned wa = 0, ww = 0;
  switch (v->op) {
  case AIR_V128_LOAD:
    read_addrs[nr] = v->a; read_widths[nr++] = air_val_vec_bytes(v) ? air_val_vec_bytes(v) : 16u;
    break;
  case AIR_V128_STORE:
    wa = v->a; ww = air_aa_vec_op_width(f, v); hw = 1;
    break;
  case AIR_V128_BIN_RR:
    wa = v->a; ww = 16u; hw = 1;
    break;
  case AIR_V128_BIN_MEM:
    wa = v->a; ww = 16u; hw = 1;
    read_addrs[nr] = v->b; read_widths[nr++] = 16u;
    read_addrs[nr] = v->c; read_widths[nr++] = 16u;
    break;
  case AIR_V128_FMA_ACCUM_MEM:
    wa = v->a; ww = 16u; hw = 1;
    read_addrs[nr] = v->a; read_widths[nr++] = 16u;
    read_addrs[nr] = v->b; read_widths[nr++] = 16u;
    read_addrs[nr] = v->c; read_widths[nr++] = 16u;
    break;
  case AIR_X64_V256_CMP:
    wa = v->a; ww = 32u; hw = 1;
    read_addrs[nr] = v->b; read_widths[nr++] = 32u;
    read_addrs[nr] = v->c; read_widths[nr++] = 32u;
    break;
  case AIR_V128_LANE_MEM:
  case AIR_V256_LANE_MEM: {
    unsigned vb = (v->op == AIR_V256_LANE_MEM) ? 32u : 16u;
    unsigned lane = (unsigned)v->aux & ~(unsigned)AIR_LANE_ACCUMULATE;
    int acc = ((unsigned)v->aux & AIR_LANE_ACCUMULATE) != 0;
    if (lane == AIR_LANE_SPLAT) {
      unsigned sw = (unsigned)v->imm;
      if (acc || (sw != 1u && sw != 2u && sw != 4u && sw != 8u)) return 0;
      wa = v->a; ww = vb; hw = 1;
      read_addrs[nr] = v->b; read_widths[nr++] = sw;
    } else if (lane == AIR_LANE_WIDEN_Z || lane == AIR_LANE_WIDEN_S) {
      unsigned sw = (unsigned)v->imm & 15u, dw = ((unsigned)v->imm >> 4) & 15u;
      if (acc || !sw || !dw || dw <= sw || (vb % dw)) return 0;
      wa = v->a; ww = vb; hw = 1;
      read_addrs[nr] = v->b; read_widths[nr++] = (vb / dw) * sw;
    } else if (lane == AIR_LANE_NARROW) {
      unsigned sw = (unsigned)v->imm & 15u, dw = ((unsigned)v->imm >> 4) & 15u;
      if (acc || !sw || !dw || sw <= dw || (vb % sw)) return 0;
      wa = v->a; ww = (vb / sw) * dw; hw = 1;
      read_addrs[nr] = v->b; read_widths[nr++] = vb;
    } else if (lane == AIR_LANE_ADDW32_LO || lane == AIR_LANE_ADDW32_HI) {
      wa = v->a; ww = vb; hw = 1;
      read_addrs[nr] = v->b; read_widths[nr++] = vb;
      if (acc) { read_addrs[nr] = v->a; read_widths[nr++] = vb; }
    } else if (lane == AIR_LANE_SHL || lane == AIR_LANE_SHR ||
               lane == AIR_LANE_SAR) {
      if (acc) return 0;
      wa = v->a; ww = vb; hw = 1;
      read_addrs[nr] = v->b; read_widths[nr++] = vb;
      read_addrs[nr] = v->c; read_widths[nr++] = 8u;
    } else {
      wa = v->a; ww = vb; hw = 1;
      read_addrs[nr] = v->b; read_widths[nr++] = vb;
      read_addrs[nr] = v->c; read_widths[nr++] = vb;
      if (acc || lane == AIR_LANE_PAIR_ADD64 || lane == AIR_LANE_PAIR_MUL32) {
        read_addrs[nr] = v->a; read_widths[nr++] = vb;
      }
    }
    break;
  }
  case AIR_MEMSET_SMALL: {
    unsigned n = (unsigned)v->imm;
    if (!n || n > 128u) return 0;
    wa = v->a; ww = n; hw = 1;
    break;
  }
  case AIR_MEMCPY_SMALL: {
    unsigned n = (unsigned)v->imm;
    if (!n || n > 128u) return 0;
    wa = v->a; ww = n; hw = 1;
    read_addrs[nr] = v->b; read_widths[nr++] = n;
    break;
  }
  case AIR_MEMCMP_SMALL: {
    unsigned n = (unsigned)v->imm;
    if (!n || n > 128u) return 0;
    read_addrs[nr] = v->a; read_widths[nr++] = n;
    read_addrs[nr] = v->b; read_widths[nr++] = n;
    break;
  }
  default:
    return 0;
  }
  if (nreads_out) *nreads_out = nr;
  if (write_addr_out) *write_addr_out = wa;
  if (write_width_out) *write_width_out = ww;
  if (has_write_out) *has_write_out = hw;
  return 1;
}

/* Classify every memory footprint (reads + optional write) of a wide vector
 * or small-memory op (V128_LOAD/STORE/BIN_RR/BIN_MEM/LANE_MEM/FMA_ACCUM_MEM,
 * V256_LANE_MEM, X64_V256_CMP, MEMSET/MEMCPY/MEMCMP_SMALL). Returns 1 only
 * when EVERY footprint of the op is proven (known frame range or clean
 * restrict root), keeping unproven pointer ops conservatively opaque. */
static inline int air_aa_wide_op_accesses(const AirAaFacts *fa,
                                          const AirFunction *f, unsigned id,
                                          AirAaAccess reads[3],
                                          unsigned *nreads_out,
                                          AirAaAccess *write_out,
                                          int *has_write_out) {
  if (nreads_out) *nreads_out = 0;
  if (has_write_out) *has_write_out = 0;
  if (!f || id >= f->nv || !(f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA))
    return 0;
  unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
  int hw = 0;
  if (!air_aa_wide_op_raw(f, &f->v[id], raddr, rw, &nr, &wa, &ww, &hw))
    return 0;
  AirAaAccess wr = {air_aa_unknown(), 0, 0, 0, 0, 0, 0, 0, 0};
  if (hw && !air_aa_wide_addr_access(fa, f, wa, ww, 1, &wr)) return 0;
  for (unsigned r = 0; r < nr; r++) {
    if (!air_aa_wide_addr_access(fa, f, raddr[r], rw[r], 0, &reads[r]))
      return 0;
  }
  if (nreads_out) *nreads_out = nr;
  if (write_out && hw) *write_out = wr;
  if (has_write_out) *has_write_out = hw;
  return 1;
}

/* Classify one AIR_LOAD/AIR_STORE (or single-address V128_LOAD/STORE/BIN_RR
 * or MEMSET_SMALL under AIR_X64_OPT_VECTOR_AA). The address may be a COPY,
 * ADD or SUB chain over a direct frame address or a rooted pointer. */
static inline int air_aa_access(const AirAaFacts *fa, const AirFunction *f,
                                unsigned id, AirAaAccess *out) {
  if (!f || id >= f->nv) return 0;
  const AirValue *v = &f->v[id];
  if (v->op != AIR_LOAD && v->op != AIR_STORE) {
    if (v->op == AIR_V128_LOAD || v->op == AIR_V128_STORE ||
        v->op == AIR_V128_BIN_RR)
      return air_aa_wide_addr_access(fa, f, v->a,
                                     v->op == AIR_V128_BIN_RR ? 16u : air_aa_vec_op_width(f, v),
                                     v->op != AIR_V128_LOAD, out);
    if (v->op == AIR_MEMSET_SMALL) {
      unsigned n = (unsigned)v->imm;
      if (!n || n > 128u) return 0;
      return air_aa_wide_addr_access(fa, f, v->a, n, 1, out);
    }
    return 0;
  }
  unsigned width = (unsigned)v->aux & 15u;
  if (width != 1 && width != 2 && width != 4 && width != 8) return 0;
  AirAaAccess a = {air_aa_unknown(), 0, 0, width, 0, v->op == AIR_STORE,
                   (uint32_t)v->imm, 0, 0};
  int64_t frame_off;
  if (air_aa_frame_offset_ex(fa, f, v->a, &frame_off)) {
    a.frame = (AirFrameRange){frame_off, width, 1};
    if ((fa && fa->frame_no_escape) || air_aa_frame_obj_private(fa, f, a.frame))
      a.frame_private = 1;
  }
  a.root = air_aa_facts_root(fa, v->a);
  a.exact = air_aa_facts_exact(fa, v->a);
  a.offset = air_aa_facts_offset(fa, v->a);
  a.root_clean = air_aa_facts_clean(fa, a.root);
  if (out) *out = a;
  return 1;
}

/* Source-native C scalar classes carry a declared-storage attestation.
 * A write through an unknown allocation pointer may establish effective type,
 * so don't infer disjointness between two such pointers. The legacy AIR
 * producer contract (different nonzero unmarked tags) remains unchanged.
 * Marked and unmarked namespaces never prove disjointness with each other. */
#define AIR_AA_C_SCALAR_TAG UINT32_C(0x80000000)
#define AIR_AA_C_DECLARED   UINT32_C(0x40000000)
enum { AIR_AA_C_INT16=1, AIR_AA_C_INT32, AIR_AA_C_INT64,
       AIR_AA_C_FLOAT32, AIR_AA_C_FLOAT64, AIR_AA_C_PTR };
static inline int air_aa_type_disjoint(uint32_t a,uint32_t b) {
  if(!a||!b)return 0;
  if((a|b)&AIR_AA_C_SCALAR_TAG) {
    if(!(a&AIR_AA_C_SCALAR_TAG)||!(b&AIR_AA_C_SCALAR_TAG)||
       !((a|b)&AIR_AA_C_DECLARED))return 0;
    uint32_t ac=a&~(AIR_AA_C_SCALAR_TAG|AIR_AA_C_DECLARED);
    uint32_t bc=b&~(AIR_AA_C_SCALAR_TAG|AIR_AA_C_DECLARED);
    return ac>=AIR_AA_C_INT16&&ac<=AIR_AA_C_PTR&&
           bc>=AIR_AA_C_INT16&&bc<=AIR_AA_C_PTR&&ac!=bc;
  }
  return a!=b;
}

/* Stable, reusable alias query for the scheduler, redundant-load elimination,
 * CFG/PRE lanes and vectorization legality. Allocation-free and independent of
 * any analysis state: the facts are already folded into the two accesses.
 *
 * Returns 1 only with a proof that a and b cannot name the same bytes:
 *   - disjoint source type classes (C requires declared-storage evidence);
 *   - disjoint known frame byte ranges;
 *   - distinct clean restrict roots where at least one access writes;
 *   - one root at exact, non-overlapping constant offsets.
 * Returns 0 for every unknown (unproven ranges, non-restrict pointers, two
 * reads through different roots, ...), i.e. unknown always stays may-alias. */
static inline int air_aa_access_disjoint(const AirAaAccess *a,
                                         const AirAaAccess *b) {
  if (!a->width || !b->width) return 0;
  /* Proven exact byte overlap (same frame interval or same root+offset) MUST
   * override TBAA so explicit in-place reinterpretation never reorders. */
  if (a->frame.known && b->frame.known)
    return !air_aa_ranges_overlap(a->frame, b->frame);
  if ((a->frame_private && !b->frame.known) ||
      (b->frame_private && !a->frame.known)) return 1;
  if (a->root && b->root) {
    if (a->root == b->root && a->exact && b->exact) {
      return !air_aa_ranges_overlap((AirFrameRange){a->offset, a->width, 1},
                                    (AirFrameRange){b->offset, b->width, 1});
    }
    if (a->root != b->root && (a->is_store || b->is_store) &&
        a->root_clean && b->root_clean) return 1;
  }
  if (air_aa_type_disjoint(a->type_tag, b->type_tag)) return 1;
  return 0;
}

/* Compatibility spelling used by the scheduler: not proven disjoint. */
static inline int air_aa_access_may_alias(const AirAaFacts *fa,
                                          const AirAaAccess *a,
                                          const AirAaAccess *b) {
  (void)fa;
  return !air_aa_access_disjoint(a, b);
}

/* 1 when two reads are proven to name the same bytes: same clean root and
 * constant offset and width, or identical known frame ranges. */
static inline int air_aa_access_same_location(const AirAaFacts *fa,
                                              const AirAaAccess *a,
                                              const AirAaAccess *b) {
  (void)fa;
  if (a->width != b->width || a->is_store || b->is_store) return 0;
  if (a->root && a->root == b->root && a->exact && b->exact &&
      a->offset == b->offset) return 1;
  return a->frame.known && b->frame.known &&
         air_aa_ranges_equal(a->frame, b->frame);
}


