/* Reusable pointer-root alias facts and block-local memory passes.
 *
 * air_aa.h owns the data model and the pure may-alias queries; this header
 * owns the parts that need the rest of the AIR block IR: the bounded facts
 * builder and the redundant-load elimination consumer. Everything is
 * header-only so header-only embedders (and the scheduler unit harness)
 * get the same implementation as the compiled library.
 */
#pragma once
#include "air_aa.h"
#include "block_ir.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>


#define AA_MULTI UINT32_MAX

typedef struct {
  int64_t off;
  unsigned slot; /* AIR_ARG slot, or UINT_MAX when the home is unusable */
} AaHome;

static inline void *aa_array(size_t n, size_t sz) {
  return n ? calloc(n, sz) : NULL;
}

static inline uint32_t aa_value_root(const AirAaFacts *fa, unsigned id) {
  return fa->value_root && id < fa->nvalues ? fa->value_root[id] : 0;
}

static inline int64_t aa_value_offset(const AirAaFacts *fa, unsigned id) {
  return fa->value_offset && id < fa->nvalues ? fa->value_offset[id] : 0;
}

static inline int aa_value_exact(const AirAaFacts *fa, unsigned id) {
  return fa->value_exact && id < fa->nvalues && fa->value_exact[id];
}

static inline unsigned aa_home_slot(const AaHome *homes, unsigned n, int64_t off) {
  for (unsigned i = 0; i < n; i++)
    if (homes[i].off == off && homes[i].slot != UINT_MAX) return homes[i].slot + 1;
  return 0;
}

/* Does an access of `width` bytes at `off` touch the 8-byte pointer home at
 * `home`? An unknown width is conservatively one byte. */
static inline int aa_home_overlaps_off(int64_t off, unsigned width, int64_t home) {
  return air_aa_ranges_overlap((AirFrameRange){off, width ? width : 1u, 1},
                               (AirFrameRange){home, 8, 1});
}

static inline int aa_home_overlaps(const AirFunction *f, unsigned addr,
                                   unsigned width, int64_t home) {
  int64_t off;
  return air_aa_frame_offset(f, addr, &off) &&
         aa_home_overlaps_off(off, width, home);
}

/* Is this the entry store that installs a restrict AIR_ARG into its home? */
static inline int aa_param_home_store(const AirFunction *f, const AaHome *homes,
                               unsigned nhomes, const AirValue *v) {
  if (v->op != AIR_STORE || v->b >= f->nv) return 0;
  const AirValue *src = &f->v[v->b];
  if (src->op != AIR_ARG || src->imm >= f->argc || !f->param_restrict ||
      !f->param_restrict[src->imm]) return 0;
  int64_t off;
  return air_aa_frame_offset(f, v->a, &off) &&
         aa_home_slot(homes, nhomes, off) == src->imm + 1;
}

static inline void aa_mark_escaped(AirAaFacts *fa, unsigned value) {
  uint32_t r = aa_value_root(fa, value);
  if (r) fa->root_clean[r - 1] = 0;
}

/* Return the call record for an AIR_CALL value only when its index and
 * argument slice are in bounds (air_aa_facts_build may see skip_verify IR). */
static inline const AirCall *aa_call_record(const AirFunction *f,
                                            const AirValue *v) {
  if (!f || !f->calls || v->aux < 0 || (unsigned)v->aux >= f->ncalls)
    return NULL;
  const AirCall *c = &f->calls[(unsigned)v->aux];
  if (c->nargs && (!f->call_args || c->arg_start > f->ncall_args ||
                   c->nargs > f->ncall_args - c->arg_start))
    return NULL;
  if (c->has_vargc_val && c->vargc_val >= f->nv)
    return NULL;
  return c;
}

/* Identify AirVars that have a single AIR_VSET in the entry block (block 0)
 * storing a constant AIR_FRAME_ADDR offset (e.g. &local_array[0] hoisted into
 * a register across a loop, like scratch[6] in kissfft kf_bfly4). */
static inline void aa_build_var_frame_bases(const AirFunction *f, AirAaFacts *fa) {
  if (!f || !f->nv || !f->v || !f->nvars || !f->nb || !f->block) return;
  uint8_t *cnt = aa_array(f->nvars, 1);
  uint8_t *known = aa_array(f->nvars, 1);
  int64_t *offs = aa_array(f->nvars, sizeof *offs);
  if (!cnt || !known || !offs) { free(cnt); free(known); free(offs); return; }
  unsigned entry_end = f->block[0].end;
  int any = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_VSET || v->imm >= f->nvars) continue;
    unsigned s = (unsigned)v->imm;
    if (cnt[s] < 2) cnt[s]++;
    if (cnt[s] == 1 && i < entry_end) {
      int64_t off = 0;
      if (air_aa_frame_offset(f, v->a, &off)) {
        known[s] = 1;
        offs[s] = off;
        any = 1;
      }
    } else {
      known[s] = 0;
    }
  }
  free(cnt);
  if (!any) { free(known); free(offs); return; }
  fa->nvars = f->nvars;
  fa->var_frame_known = known;
  fa->var_frame_off = offs;
}

/* Prove that no AIR_FRAME_ADDR (or derived pointer) escapes the function or is
 * accessed through a non-constant offset. When true, every frame access has
 * frame.known == 1 and can never alias any non-frame (frame.known == 0) access. */
static inline uint8_t aa_frame_no_escape(const AirFunction *f, const AirAaFacts *fa) {
  if (!f || !f->nv || !f->v || f->has_setjmp || f->nasms || f->is_vararg)
    return 0;
  uint8_t *taint = aa_array(f->nv, 1);
  if (!taint) return 0;
  int escaped = 0;
  for (unsigned i = 0; i < f->nv && !escaped; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_NOP) continue;
    if (v->op == AIR_FRAME_ADDR) { taint[i] = 1; continue; }
    if (v->op == AIR_VGET && fa && fa->var_frame_known &&
        v->imm < fa->nvars && fa->var_frame_known[v->imm]) {
      taint[i] = 1;
      continue;
    }
    if (v->op == AIR_VSET && fa && fa->var_frame_known &&
        v->imm < fa->nvars && fa->var_frame_known[v->imm]) {
      continue; /* Sole entry VSET of a tracked constant frame base. */
    }
    if (v->op == AIR_COPY) {
      if (v->a < f->nv && taint[v->a]) taint[i] = 1;
      continue;
    }
    if (v->op == AIR_ADD || v->op == AIR_SUB) {
      if ((v->a < f->nv && taint[v->a]) || (v->b < f->nv && taint[v->b]))
        taint[i] = 1;
      continue;
    }
    if (v->op == AIR_LOAD) {
      if (v->a < f->nv && taint[v->a] && !air_aa_frame_offset_ex(fa, f, v->a, NULL))
        escaped = 1;
      continue;
    }
    if (v->op == AIR_STORE) {
      if (v->b < f->nv && taint[v->b]) escaped = 1;
      else if (v->a < f->nv && taint[v->a] && !air_aa_frame_offset_ex(fa, f, v->a, NULL))
        escaped = 1;
      continue;
    }
    if (f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) {
      unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
      int hw = 0;
      if (air_aa_wide_op_raw(v, raddr, rw, &nr, &wa, &ww, &hw)) {
        if ((v->op == AIR_V128_STORE && v->b < f->nv && taint[v->b]) ||
            (v->op == AIR_V128_BIN_RR &&
             ((v->b < f->nv && taint[v->b]) || (v->c < f->nv && taint[v->c])))) {
          escaped = 1;
          continue;
        }
        if (hw && wa < f->nv && taint[wa] &&
            !air_aa_frame_offset_ex(fa, f, wa, NULL)) {
          escaped = 1;
          continue;
        }
        for (unsigned r = 0; r < nr; r++) {
          if (raddr[r] < f->nv && taint[raddr[r]] &&
              !air_aa_frame_offset_ex(fa, f, raddr[r], NULL)) {
            escaped = 1;
            break;
          }
        }
        if (!escaped && hw && v->op != AIR_V128_STORE &&
            wa < f->nv && taint[wa])
          taint[i] = 1;
        continue;
      }
    }
    if (v->op == AIR_CALL) {
      const AirCall *c = aa_call_record(f, v);
      if (!c) { escaped = 1; break; }
      if ((!c->is_short && v->a < f->nv && taint[v->a]) ||
          (c->has_vargc_val && c->vargc_val < f->nv && taint[c->vargc_val])) {
        escaped = 1;
        break;
      }
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned av = f->call_args[c->arg_start + j].val;
        if (av < f->nv && taint[av]) { escaped = 1; break; }
      }
      continue;
    }
    int ar = air_arity(v->op);
    if ((ar >= 1 && v->a < f->nv && taint[v->a]) ||
        (ar >= 2 && v->b < f->nv && taint[v->b]) ||
        (ar == 3 && v->c < f->nv && taint[v->c]))
      escaped = 1;
  }
  for (unsigned k = 0; k < f->nb && !escaped; k++)
    if (air_exit_has_value(f->block[k].exit) && f->block[k].result < f->nv &&
        taint[f->block[k].result])
      escaped = 1;
  free(taint);
  return escaped ? 0u : 1u;
}

static inline int air_aa_facts_build(const AirFunction *f, AirAaFacts *out) {
  if (!out) return 0;
  *out = (AirAaFacts){0};
  if (!f || !f->nv) return 1;
  aa_build_var_frame_bases(f, out);
  out->frame_no_escape = aa_frame_no_escape(f, out);
  if (!f->argc || !f->param_restrict) return 1;
  unsigned nv = f->nv, nr = f->argc;
  int has_restrict = 0;
  for (unsigned r = 0; r < nr; r++)
    if (f->param_restrict[r]) { has_restrict = 1; break; }
  if (!has_restrict) return 1;
  AirAaFacts fa = {nv, nr, out->nvars, NULL, NULL, NULL, NULL,
                   out->var_frame_known, out->var_frame_off, out->frame_no_escape};
  out->var_frame_known = NULL;
  out->var_frame_off = NULL;
  fa.value_root = aa_array(nv, sizeof *fa.value_root);
  fa.value_offset = aa_array(nv, sizeof *fa.value_offset);
  fa.value_exact = aa_array(nv, 1);
  fa.root_clean = aa_array(nr, 1);
  if (!fa.value_root || !fa.value_offset || !fa.value_exact || !fa.root_clean) {
    air_aa_facts_dispose(&fa);
    return 0;
  }
  for (unsigned r = 0; r < nr; r++) fa.root_clean[r] = f->param_restrict[r] ? 1 : 0;

  /* Locate the entry spill of each restrict AIR_ARG into a frame home.
   * Two stores to the same home or two homes for one slot make it unusable. */
  AaHome *homes = aa_array(nr, sizeof *homes);
  if (!homes) {
    air_aa_facts_dispose(&fa);
    return 0;
  }
  unsigned nhomes = 0;
  const AirBlock *entry = f->nb ? &f->block[0] : NULL;
  for (unsigned i = 0; entry && i < entry->end; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_STORE || v->b >= f->nv) continue;
    const AirValue *src = &f->v[v->b];
    if (src->op != AIR_ARG || src->imm >= nr || !f->param_restrict[src->imm]) continue;
    int64_t off;
    if (!air_aa_frame_offset(f, v->a, &off)) continue;
    int merged = 0;
    for (unsigned h = 0; h < nhomes; h++)
      if (homes[h].off == off) {
        if (homes[h].slot != src->imm) homes[h].slot = UINT_MAX;
        merged = 1;
        break;
      }
    if (!merged && nhomes < nr) homes[nhomes++] = (AaHome){off, src->imm};
  }

  /* A home is attributable only when the entry store is its sole write and
   * every other use is a full-width pointer load. Any other use (a call
   * operand, a narrower load, a data store) makes it unknown. Accesses are
   * matched by overlap with the pointer-sized home, not by exact offset: a
   * partial store at home+4 corrupts the pointer just as well. */
  for (unsigned h = 0; h < nhomes; h++) {
    if (homes[h].slot == UINT_MAX) continue;
    unsigned stores = 0;
    int bad = 0;
    for (unsigned i = 0; i < nv && !bad; i++) {
      const AirValue *v = &f->v[i];
      int64_t off;
      unsigned w;
      if (v->op == AIR_LOAD || v->op == AIR_STORE) {
        w = (unsigned)v->aux & 15u;
        if (air_aa_frame_offset(f, v->a, &off) &&
            aa_home_overlaps_off(off, w, homes[h].off)) {
          if (v->op == AIR_STORE) stores++;
          else if (off != homes[h].off || w != 8u) bad = 1;
        }
      }
      if (v->op == AIR_CALL) {
        const AirCall *c = aa_call_record(f, v);
        if (!c) { bad = 1; continue; }
        if ((!c->is_short && aa_home_overlaps(f, v->a, 8, homes[h].off)) ||
            (c->has_vargc_val && aa_home_overlaps(f, c->vargc_val, 8, homes[h].off)))
          bad = 1;
        for (unsigned j = 0; j < c->nargs && !bad; j++)
          if (aa_home_overlaps(f, f->call_args[c->arg_start + j].val, 8,
                              homes[h].off))
            bad = 1;
        continue;
      }
      int ar = air_arity(v->op);
      if (ar >= 1 && v->op != AIR_LOAD && v->op != AIR_STORE &&
          aa_home_overlaps(f, v->a, 8, homes[h].off))
        bad = 1;
      if (ar >= 2 && aa_home_overlaps(f, v->b, 8, homes[h].off))
        bad = 1;
      if (ar == 3 && aa_home_overlaps(f, v->c, 8, homes[h].off))
        bad = 1;
    }
    if (bad || stores != 1) homes[h].slot = UINT_MAX;
  }

  uint32_t *var_root = aa_array(f->nvars, sizeof *var_root);
  if (f->nvars && !var_root) {
    free(homes);
    air_aa_facts_dispose(&fa);
    return 0;
  }

  /* Monotone fixpoint: a value/slot only moves unknown -> one root -> many. */
  for (unsigned round = 0; round <= f->nvars + 1; round++) {
    int changed = 0;
    for (unsigned i = 0; i < nv; i++) {
      const AirValue *v = &f->v[i];
      uint32_t root = 0;
      int64_t off = 0;
      int exact = 0;
      switch (v->op) {
      case AIR_ARG:
        if (v->imm < nr && f->param_restrict[v->imm]) {
          root = (uint32_t)v->imm + 1;
          exact = 1;
        }
        break;
      case AIR_COPY:
        root = aa_value_root(&fa, v->a);
        off = aa_value_offset(&fa, v->a);
        exact = aa_value_exact(&fa, v->a);
        break;
      case AIR_ADD:
      case AIR_SUB: {
        uint32_t ra = aa_value_root(&fa, v->a);
        uint32_t rb = aa_value_root(&fa, v->b);
        int is_sub = v->op == AIR_SUB;
        if (ra && rb) {
          /* Two pointers: the result is no longer either one. */
          fa.root_clean[ra - 1] = 0;
          fa.root_clean[rb - 1] = 0;
        } else if (ra || rb) {
          uint32_t r = ra ? ra : rb;
          unsigned base = ra ? v->a : v->b;
          unsigned other = ra ? v->b : v->a;
          if (is_sub && !ra) {
            /* imm - pointer is not a pointer into the object (air_aa.h's
             * derive rule treats a derived second operand as an escape). */
            fa.root_clean[r - 1] = 0;
            break;
          }
          root = r;
          off = aa_value_offset(&fa, base);
          exact = aa_value_exact(&fa, base);
          if (exact && other < nv && f->v[other].op == AIR_IMM) {
            int64_t imm = (int64_t)f->v[other].imm;
            if (is_sub && ra) imm = -imm;
            if ((imm > 0 && off > INT64_MAX - imm) ||
                (imm < 0 && off < INT64_MIN - imm)) exact = 0;
            else off += imm;
          } else {
            exact = 0;
          }
        }
        break;
      }
      case AIR_SELECT: {
        uint32_t rb = aa_value_root(&fa, v->b);
        uint32_t rc = aa_value_root(&fa, v->c);
        if (rb && rb == rc) root = rb;
        else if (rb || rc) {
          if (rb) fa.root_clean[rb - 1] = 0;
          if (rc) fa.root_clean[rc - 1] = 0;
        }
        break;
      }
      case AIR_LOAD: {
        int64_t home;
        if (((unsigned)v->aux & 15u) == 8u &&
            air_aa_frame_offset(f, v->a, &home))
          root = aa_home_slot(homes, nhomes, home);
        if (root) exact = 1; /* the home holds exactly this one pointer */
        break;
      }
      case AIR_VGET:
        if (v->imm < f->nvars && var_root[v->imm] != AA_MULTI)
          root = var_root[v->imm];
        break;
      case AIR_VSET:
        if (v->imm < f->nvars) {
          uint32_t r = aa_value_root(&fa, v->a);
          uint32_t cur = var_root[v->imm];
          if (r && cur == 0) {
            var_root[v->imm] = r;
            changed = 1;
          } else if (r && cur != r && cur != AA_MULTI) {
            var_root[v->imm] = AA_MULTI;
            fa.root_clean[cur - 1] = 0;
            fa.root_clean[r - 1] = 0;
            changed = 1;
          } else if (r && cur == AA_MULTI) {
            fa.root_clean[r - 1] = 0;
          } else if (!r && cur && cur != AA_MULTI) {
            /* The slot may now hold something that is not this root. */
            var_root[v->imm] = AA_MULTI;
            fa.root_clean[cur - 1] = 0;
            changed = 1;
          }
        }
        break;
      default:
        break;
      }
      if (!root) continue;
      if (fa.value_root[i] == 0) {
        fa.value_root[i] = root;
        fa.value_offset[i] = off;
        fa.value_exact[i] = (uint8_t)exact;
        changed = 1;
      } else if (fa.value_root[i] != root) {
        fa.root_clean[fa.value_root[i] - 1] = 0;
        fa.root_clean[root - 1] = 0;
        fa.value_root[i] = 0;
        changed = 1;
      } else if (exact && !fa.value_exact[i]) {
        fa.value_offset[i] = off;
        fa.value_exact[i] = 1;
        changed = 1;
      }
    }
    if (!changed) break;
  }

  /* Escape scan: every use of a rooted value must be an address use or a
   * tracked derivation. Anything else may publish the pointer. */
  for (unsigned u = 0; u < nv; u++) {
    const AirValue *v = &f->v[u];
    if (v->op == AIR_CALL) {
      const AirCall *c = aa_call_record(f, v);
      if (!c) {
        for (unsigned r = 0; r < nr; r++) fa.root_clean[r] = 0;
        continue;
      }
      if (!c->is_short) aa_mark_escaped(&fa, v->a);
      if (c->has_vargc_val) aa_mark_escaped(&fa, c->vargc_val);
      for (unsigned j = 0; j < c->nargs; j++)
        aa_mark_escaped(&fa, f->call_args[c->arg_start + j].val);
      continue;
    }
    if (v->op == AIR_STORE && aa_param_home_store(f, homes, nhomes, v)) {
      /* The entry spill is the definition site, not a leak. */
      continue;
    }
    switch (v->op) {
    case AIR_COPY:
    case AIR_VSET:
      continue;
    case AIR_ADD:
    case AIR_SUB:
    case AIR_SELECT:
      continue; /* handled by propagation above */
    case AIR_LOAD:
    case AIR_BOUNDS_CHECK:
    case AIR_MEMSET_SMALL:
    case AIR_STRLEN:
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
      continue;
    case AIR_STORE:
    case AIR_ATOMIC_RMW:
    case AIR_BITOP:
      aa_mark_escaped(&fa, v->b);
      continue;
    case AIR_ATOMIC_CAS:
      aa_mark_escaped(&fa, v->b);
      aa_mark_escaped(&fa, v->c);
      continue;
    default: {
      int ar = air_arity(v->op);
      if (ar >= 1) aa_mark_escaped(&fa, v->a);
      if (ar >= 2) aa_mark_escaped(&fa, v->b);
      if (ar == 3) aa_mark_escaped(&fa, v->c);
      continue;
    }
    }
  }
  for (unsigned k = 0; k < f->nb; k++)
    if (air_exit_has_value(f->block[k].exit))
      aa_mark_escaped(&fa, f->block[k].result);

  free(var_root);
  free(homes);
  *out = fa;
  return 1;
}

enum { AA_AVAIL_MAX = 64 };

typedef struct {
  unsigned value, addr, width, aux;
  AirType type;
  AirAaAccess acc;
  uint8_t narrow_store; /* 1 for 1/2/4B integer store -> rewrite load to SEXT/ZEXT */
} AaLoad;

/* Structural same-block address equivalence: proves two address value IDs
 * in block b compute the exact same pointer (e.g. Fout + (m<<3) + 4 emitted
 * twice before AEGraph CSE). For AIR_VGET, verifies no intervening AIR_VSET
 * writes the same slot between the two reads. */
static inline int aa_same_addr_expr(const AirFunction *f, const AirBlock *b,
                                    unsigned x, unsigned y, unsigned depth) {
  if (depth > 4 || x >= f->nv || y >= f->nv) return 0;
  while (f->v[x].op == AIR_COPY && f->v[x].a < f->nv) x = f->v[x].a;
  while (f->v[y].op == AIR_COPY && f->v[y].a < f->nv) y = f->v[y].a;
  if (x == y) return 1;
  const AirValue *vx = &f->v[x], *vy = &f->v[y];
  if (vx->op != vy->op || vx->type != vy->type) return 0;
  switch (vx->op) {
  case AIR_IMM:
  case AIR_ARG:
  case AIR_FRAME_ADDR:
    return vx->imm == vy->imm;
  case AIR_VGET: {
    if (vx->imm != vy->imm) return 0;
    if (x < b->start || x >= b->end || y < b->start || y >= b->end) return 0;
    unsigned lo = x < y ? x : y, hi = x < y ? y : x;
    for (unsigned p = lo + 1; p < hi; p++)
      if (f->v[p].op == AIR_VSET && f->v[p].imm == vx->imm) return 0;
    return 1;
  }
  case AIR_SEXT:
  case AIR_ZEXT:
    return vx->aux == vy->aux && aa_same_addr_expr(f, b, vx->a, vy->a, depth + 1);
  case AIR_ADD:
  case AIR_MUL:
    return (aa_same_addr_expr(f, b, vx->a, vy->a, depth + 1) &&
            aa_same_addr_expr(f, b, vx->b, vy->b, depth + 1)) ||
           (aa_same_addr_expr(f, b, vx->a, vy->b, depth + 1) &&
            aa_same_addr_expr(f, b, vx->b, vy->a, depth + 1));
  case AIR_SUB:
  case AIR_SHL:
    return aa_same_addr_expr(f, b, vx->a, vy->a, depth + 1) &&
           aa_same_addr_expr(f, b, vx->b, vy->b, depth + 1);
  default:
    return 0;
  }
}

static inline uint64_t aa_mask_width(unsigned width) {
  return width >= 8u ? UINT64_MAX : ((UINT64_C(1) << (width * 8u)) - 1u);
}

static inline uint64_t aa_extend_const(uint64_t raw, unsigned width, int is_signed) {
  uint64_t m = aa_mask_width(width);
  uint64_t u = raw & m;
  if (is_signed && width > 0u && width < 8u) {
    uint64_t sign = UINT64_C(1) << (width * 8u - 1u);
    if (u & sign) u |= ~m;
  }
  return u;
}

/* Bounded sparse cross-block constant propagation for private non-escaping
 * frame slots (d.txt P2): monotone must-intersection over CFG predecessors
 * (zero heap allocs, nb <= 64, <= 16 candidate slots, no speculative loads). */
static unsigned air_aa_cross_block_const_rle(AirFunction *f,
                                             const AirAaFacts *facts) {
  if (!f || !facts || !facts->frame_no_escape || f->has_setjmp ||
      f->nb <= 1 || f->nb > 64 || !f->nv)
    return 0;
  for (unsigned i = 0; i < f->nv; i++) {
    AirOp op = f->v[i].op;
    if (op == AIR_LADDR || op == AIR_STACK_ALLOC || op == AIR_WASM_TRY ||
        op == AIR_WASM_LONGJMP)
      return 0;
  }

  typedef struct { int64_t off; unsigned width; } ConstSlot;
  ConstSlot slots[16];
  unsigned nslots = 0;
  for (unsigned i = 0; i < f->nv && nslots < 16; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_STORE || air_mem_is_volatile(v) ||
        air_mem_has_unknown_mode(v) || ((unsigned)v->aux & 32u) ||
        v->b >= f->nv || f->v[v->b].op != AIR_IMM)
      continue;
    int64_t soff = 0;
    if (!air_aa_frame_offset_ex(facts, f, v->a, &soff) || soff >= 0) continue;
    unsigned sw = (unsigned)v->aux & 15u;
    if (sw != 1u && sw != 2u && sw != 4u && sw != 8u) continue;
    int dup = 0;
    for (unsigned s = 0; s < nslots; s++)
      if (slots[s].off == soff && slots[s].width == sw) { dup = 1; break; }
    if (!dup) slots[nslots++] = (ConstSlot){soff, sw};
  }
  if (!nslots) return 0;

  uint64_t preds[64] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint64_t bit = UINT64_C(1) << k;
    if (b->exit == AIR_NEXT) {
      if (k + 1 < f->nb) preds[k + 1] |= bit;
    } else if (b->exit == AIR_JMP) {
      if (b->target < f->nb) preds[b->target] |= bit;
    } else if (b->exit == AIR_JNZ) {
      if (b->target < f->nb) preds[b->target] |= bit;
      if (k + 1 < f->nb) preds[k + 1] |= bit;
    } else if (b->exit == AIR_SWITCH && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < f->nb) preds[sw->default_block] |= bit;
      for (unsigned ci = 0; ci < sw->count; ci++) {
        unsigned t = f->switch_cases[sw->start + ci].block;
        if (t < f->nb) preds[t] |= bit;
      }
    } else if (b->exit == AIR_JMPI) {
      return 0;
    }
  }

  /* 0 = UNDEF, 1 = CONST, 2 = NAC */
  uint8_t b_kill[64][16] = {{0}}, b_gen[64][16] = {{0}};
  uint64_t b_val[64][16] = {{0}};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_STORE) {
        int64_t soff = 0;
        unsigned sw = (unsigned)v->aux & 15u;
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || !sw) {
          for (unsigned s = 0; s < nslots; s++) { b_kill[k][s] = 1; b_gen[k][s] = 0; }
          continue;
        }
        if (!air_aa_frame_offset_ex(facts, f, v->a, &soff)) continue;
        AirFrameRange sr = {soff, sw, 1};
        int is_const_int = !((unsigned)v->aux & 32u) && v->b < f->nv &&
                           f->v[v->b].op == AIR_IMM;
        for (unsigned s = 0; s < nslots; s++) {
          AirFrameRange tr = {slots[s].off, slots[s].width, 1};
          if (soff == slots[s].off && sw == slots[s].width && is_const_int) {
            b_kill[k][s] = 1;
            b_gen[k][s] = 1;
            b_val[k][s] = f->v[v->b].imm & aa_mask_width(sw);
          } else if (air_aa_ranges_overlap(sr, tr)) {
            b_kill[k][s] = 1;
            b_gen[k][s] = 0;
          }
        }
      } else if (v->op == AIR_CALL) {
        /* frame_no_escape + !has_setjmp: calls cannot modify private local slots. */
      } else if (v->op == AIR_LOAD || v->op == AIR_VSET || v->op == AIR_VGET ||
                 v->op == AIR_NOP) {
      } else {
        unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
        int hw = 0;
        if (air_aa_wide_op_raw(v, raddr, rw, &nr, &wa, &ww, &hw)) {
          if (hw) {
            int64_t woff = 0;
            if (air_aa_frame_offset_ex(facts, f, wa, &woff)) {
              AirFrameRange wr = {woff, ww, 1};
              for (unsigned s = 0; s < nslots; s++) {
                AirFrameRange tr = {slots[s].off, slots[s].width, 1};
                if (air_aa_ranges_overlap(wr, tr)) {
                  b_kill[k][s] = 1; b_gen[k][s] = 0;
                }
              }
            }
          }
        } else if (air_value_memory_barrier(f, v)) {
          for (unsigned s = 0; s < nslots; s++) { b_kill[k][s] = 1; b_gen[k][s] = 0; }
        }
      }
    }
  }

  uint8_t st_in[64][16] = {{0}}, st_out[64][16] = {{0}};
  uint64_t val_in[64][16] = {{0}}, val_out[64][16] = {{0}};
  for (unsigned s = 0; s < nslots; s++) st_in[0][s] = 2; /* entry is NAC */
  for (unsigned k = 0; k < f->nb; k++) {
    for (unsigned s = 0; s < nslots; s++) {
      if (b_gen[k][s]) { st_out[k][s] = 1; val_out[k][s] = b_val[k][s]; }
      else if (b_kill[k][s]) { st_out[k][s] = 2; }
      else { st_out[k][s] = st_in[k][s]; val_out[k][s] = val_in[k][s]; }
    }
  }
  for (unsigned iter = 0; iter < 8; iter++) {
    int changed = 0;
    for (unsigned k = 1; k < f->nb; k++) {
      uint64_t pm = preds[k];
      if (!pm) continue;
      for (unsigned s = 0; s < nslots; s++) {
        uint8_t m_st = 0;
        uint64_t m_val = 0;
        uint64_t tmp = pm;
        while (tmp) {
          unsigned p = (unsigned)__builtin_ctzll(tmp);
          tmp &= tmp - 1u;
          uint8_t ps = st_out[p][s];
          if (ps == 0) continue;
          if (ps == 2) { m_st = 2; break; }
          if (m_st == 0) { m_st = 1; m_val = val_out[p][s]; }
          else if (m_val != val_out[p][s]) { m_st = 2; break; }
        }
        if (m_st != st_in[k][s] || (m_st == 1 && m_val != val_in[k][s])) {
          st_in[k][s] = m_st;
          val_in[k][s] = m_val;
          uint8_t nout = b_gen[k][s] ? 1 : (b_kill[k][s] ? 2 : m_st);
          uint64_t nval = b_gen[k][s] ? b_val[k][s] : m_val;
          if (nout != st_out[k][s] || (nout == 1 && nval != val_out[k][s])) {
            st_out[k][s] = nout;
            val_out[k][s] = nval;
            changed = 1;
          }
        }
      }
    }
    if (!changed) break;
  }

  unsigned folded = 0;
  for (unsigned k = 1; k < f->nb; k++) {
    if (!preds[k]) continue;
    uint8_t cur_st[16];
    uint64_t cur_val[16];
    int any_const = 0;
    for (unsigned s = 0; s < nslots; s++) {
      cur_st[s] = st_in[k][s];
      cur_val[s] = val_in[k][s];
      if (cur_st[s] == 1) any_const = 1;
    }
    if (!any_const) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_LOAD) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
            ((unsigned)v->aux & 32u) || !air_int_width(v->type))
          continue;
        int64_t roff = 0;
        unsigned rw = (unsigned)v->aux & 15u;
        if (!rw || !air_aa_frame_offset_ex(facts, f, v->a, &roff) || roff >= 0)
          continue;
        for (unsigned s = 0; s < nslots; s++) {
          if (cur_st[s] == 1 && slots[s].off == roff && slots[s].width == rw) {
            uint64_t norm = aa_extend_const(cur_val[s], rw,
                                            (((unsigned)v->aux >> 4) & 1u) != 0);
            v->op = AIR_IMM;
            v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
            v->imm = norm;
            folded++;
            break;
          }
        }
      } else if (v->op == AIR_STORE) {
        int64_t soff = 0;
        unsigned sw = (unsigned)v->aux & 15u;
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || !sw) {
          for (unsigned s = 0; s < nslots; s++) cur_st[s] = 2;
          continue;
        }
        if (!air_aa_frame_offset_ex(facts, f, v->a, &soff)) continue;
        AirFrameRange sr = {soff, sw, 1};
        for (unsigned s = 0; s < nslots; s++) {
          AirFrameRange tr = {slots[s].off, slots[s].width, 1};
          if (air_aa_ranges_overlap(sr, tr)) cur_st[s] = 2;
        }
      } else if (v->op == AIR_CALL || v->op == AIR_VSET || v->op == AIR_VGET ||
                 v->op == AIR_NOP) {
      } else {
        unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
        int hw = 0;
        if (air_aa_wide_op_raw(v, raddr, rw, &nr, &wa, &ww, &hw)) {
          if (hw) {
            int64_t woff = 0;
            if (air_aa_frame_offset_ex(facts, f, wa, &woff)) {
              AirFrameRange wr = {woff, ww, 1};
              for (unsigned s = 0; s < nslots; s++) {
                AirFrameRange tr = {slots[s].off, slots[s].width, 1};
                if (air_aa_ranges_overlap(wr, tr)) cur_st[s] = 2;
              }
            }
          }
        } else if (air_value_memory_barrier(f, v)) {
          for (unsigned s = 0; s < nslots; s++) cur_st[s] = 2;
        }
      }
    }
  }
  return folded;
}

static inline int air_aa_eliminate_redundant_loads(AirFunction *f, const AirAaFacts *facts,
                                     unsigned *forwarded) {
  if (forwarded) *forwarded = 0;
  if (!f || !f->v || !f->nv || !f->nb || !f->block || f->has_setjmp) return 1;
  unsigned count = air_aa_cross_block_const_rle(f, facts);
  unsigned *replacement = aa_array(f->nv, sizeof *replacement);
  if (!replacement) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    AaLoad avail[AA_AVAIL_MAX];
    unsigned navail = 0;
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_LOAD) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) {
          navail = 0;
          continue;
        }
        if (!((unsigned)v->aux & 15u) ||
            !(air_int_width(v->type) || air_is_float_type(v->type)))
          continue;
        AirAaAccess acc;
        /* A non-volatile load never writes memory; failing to classify its
         * address simply skips CSE for this load without wiping avail[]. */
        if (!air_aa_access(facts, f, i, &acc)) continue;
        unsigned hit = UINT_MAX;
        int hit_narrow = 0;
        for (unsigned j = 0; j < navail; j++) {
          const AaLoad *e = &avail[j];
          if (e->width != acc.width) continue;
          if (e->narrow_store) {
            if (((unsigned)v->aux & 32u) || air_int_width(v->type) != 64 ||
                air_int_width(e->type) != 64)
              continue;
          } else {
            if (e->type != v->type) continue;
            int aux_ok = (e->aux == (unsigned)v->aux) ||
                         ((e->width == 8u || air_is_float_type(v->type)) &&
                          (e->aux & ~16u) == ((unsigned)v->aux & ~16u));
            if (!aux_ok) continue;
          }
          if (e->addr == v->a ||
              air_aa_access_same_location(facts, &e->acc, &acc) ||
              aa_same_addr_expr(f, b, e->addr, v->a, 0)) {
            hit = e->value;
            hit_narrow = e->narrow_store;
            break;
          }
        }
        if (hit != UINT_MAX) {
          if (hit_narrow) {
            unsigned orig_addr = v->a, orig_aux = (unsigned)v->aux;
            v->op = (orig_aux & 16u) ? AIR_SEXT : AIR_ZEXT;
            v->a = hit;
            v->b = 0;
            v->c = 0;
            v->aux = (int)acc.width;
            v->imm = 0;
            if (navail == AA_AVAIL_MAX) {
              memmove(avail, avail + 1, (AA_AVAIL_MAX - 1) * sizeof *avail);
              navail--;
            }
            avail[navail++] =
                (AaLoad){i, orig_addr, acc.width, orig_aux, v->type, acc, 0};
          } else {
            replacement[i] = hit + 1u;
          }
          count++;
          continue;
        }
        if (navail == AA_AVAIL_MAX) {
          memmove(avail, avail + 1, (AA_AVAIL_MAX - 1) * sizeof *avail);
          navail--;
        }
        avail[navail++] =
            (AaLoad){i, v->a, acc.width, (unsigned)v->aux, v->type, acc, 0};
      } else if (v->op == AIR_STORE) {
        AirAaAccess acc;
        if (!air_aa_access(facts, f, i, &acc)) { navail = 0; continue; }
        /* Same-value Redundant Store Elimination (d.txt P1): if a non-volatile
         * store to a proven non-escaping private frame slot writes the exact
         * bits already known present at that location, suppress it without
         * disturbing avail[]. Intervening reads do not block this proof; FP
         * stores require exact SSA value ID identity (never FP equality). */
        if (facts && facts->frame_no_escape && acc.frame.known && acc.frame.offset < 0 &&
            !air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
            v->b < f->nv && f->v[v->b].op != AIR_ARG) {
          int same_store = 0;
          unsigned v_is_fp = ((unsigned)v->aux & 32u);
          for (unsigned j = 0; j < navail; j++) {
            const AaLoad *e = &avail[j];
            if (!e->acc.frame.known || e->acc.frame.offset != acc.frame.offset ||
                e->width != acc.width)
              continue;
            unsigned e_is_fp = (e->aux & 32u);
            if (e_is_fp != v_is_fp) continue;
            if (e->value == v->b) {
              same_store = 1;
              break;
            }
            if (!v_is_fp && e->value < f->nv && f->v[e->value].op == AIR_IMM &&
                f->v[v->b].op == AIR_IMM) {
              uint64_t mask = aa_mask_width(acc.width);
              if ((f->v[e->value].imm & mask) == (f->v[v->b].imm & mask)) {
                same_store = 1;
                break;
              }
            }
          }
          if (same_store) {
            v->op = AIR_NOP;
            count++;
            continue;
          }
        }
        unsigned kept = 0;
        for (unsigned j = 0; j < navail; j++)
          if (!!air_aa_access_disjoint(&avail[j].acc, &acc))
            avail[kept++] = avail[j];
        navail = kept;
        /* Store-to-load forwarding: exact forwarding for full-width 64-bit
         * ints & F64/F32, and in-place SEXT/ZEXT forwarding for narrow
         * 1/2/4-byte integer stores (eliminates x++ stack roundtrip stalls). */
        if (!air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
            v->b < f->nv) {
          AirType sty = f->v[v->b].type;
          int exact_ok = (acc.width == 8u && (sty == AIR_I64 || sty == AIR_U64 || sty == AIR_F64)) ||
                         (acc.width == 4u && sty == AIR_F32 && ((unsigned)v->aux & 32u));
          int narrow_ok = !exact_ok &&
                          (acc.width == 1u || acc.width == 2u || acc.width == 4u) &&
                          air_int_width(sty) == 64 && !((unsigned)v->aux & 32u);
          if (exact_ok || narrow_ok) {
            if (navail == AA_AVAIL_MAX) {
              memmove(avail, avail + 1, (AA_AVAIL_MAX - 1) * sizeof *avail);
              navail--;
            }
            avail[navail++] =
                (AaLoad){v->b, v->a, acc.width, (unsigned)v->aux, sty, acc,
                         narrow_ok ? 1u : 0u};
          }
        }
      } else if (v->op == AIR_VSET) {
        /* A compiler-owned virtual slot is not ordinary memory. */
      } else if ((f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) &&
                 (v->op == AIR_V128_LOAD || v->op == AIR_MEMCMP_SMALL)) {
        /* Read-only wide memory ops cannot invalidate cached scalar loads. */
      } else if ((f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) &&
                 (v->op == AIR_V128_STORE || v->op == AIR_V128_BIN_RR ||
                  v->op == AIR_V128_BIN_MEM || v->op == AIR_V128_LANE_MEM ||
                  v->op == AIR_V256_LANE_MEM || v->op == AIR_X64_V256_CMP ||
                  v->op == AIR_V128_FMA_ACCUM_MEM ||
                  v->op == AIR_MEMSET_SMALL || v->op == AIR_MEMCPY_SMALL)) {
        AirAaAccess wrds[3], wwr;
        unsigned wnrd = 0;
        int whw = 0;
        if (air_aa_wide_op_accesses(facts, f, i, wrds, &wnrd, &wwr, &whw)) {
          /* CompCert-style copy equation transport: when a small aggregate
           * copy moves between proven non-overlapping compiler-frame ranges,
           * shift any fully contained pre-copy source equations to the
           * destination before invalidating destination entries. Never keep
           * the source addr ID (UINT_MAX disables the addr-ID shortcut). */
          AaLoad shifted[16];
          unsigned nshifted = 0;
          if (v->op == AIR_MEMCPY_SMALL && wnrd == 1 && whw &&
              wrds[0].frame.known && wwr.frame.known &&
              wrds[0].frame.width && wwr.frame.width == wrds[0].frame.width &&
              air_aa_access_disjoint(&wrds[0], &wwr)) {
            int64_t s_lo = wrds[0].frame.offset;
            int64_t s_hi = s_lo + (int64_t)wrds[0].frame.width;
            int64_t delta = wwr.frame.offset - s_lo;
            for (unsigned j = 0; j < navail && nshifted < 16; j++) {
              const AaLoad *e = &avail[j];
              if (!e->acc.frame.known || !e->width) continue;
              int64_t e_lo = e->acc.frame.offset;
              int64_t e_hi = e_lo + (int64_t)e->width;
              if (e_lo < s_lo || e_hi > s_hi) continue;
              AirAaAccess dacc = wwr;
              dacc.frame.offset = e_lo + delta;
              dacc.frame.width = e->width;
              dacc.width = e->width;
              dacc.is_store = 0;
              dacc.type_tag = 0;
              shifted[nshifted++] = (AaLoad){
                  e->value, UINT_MAX, e->width, e->aux, e->type, dacc,
                  e->narrow_store};
            }
          }
          if (whw) {
            unsigned kept = 0;
            for (unsigned j = 0; j < navail; j++)
              if (air_aa_access_disjoint(&avail[j].acc, &wwr))
                avail[kept++] = avail[j];
            navail = kept;
          }
          for (unsigned j = 0; j < nshifted; j++) {
            if (navail == AA_AVAIL_MAX) {
              memmove(avail, avail + 1, (AA_AVAIL_MAX - 1) * sizeof *avail);
              navail--;
            }
            avail[navail++] = shifted[j];
          }
        } else {
          navail = 0;
        }
      } else if (v->op == AIR_CALL) {
        const AirCall *cr = aa_call_record(f, v);
        if (!cr || !cr->mem_read_only) navail = 0;
      } else if (air_value_memory_barrier(f, v) || v->op == AIR_X64_PAUSE) {
        /* Calls, atomics, memory-touching asm, stack changes and opaque
         * effects may touch anything the facts do not model. Memory-transparent
         * Assemblair contracts (ra->contract && ra->memory == 0) pass through. */
        navail = 0;
      }
    }
  }
  /* Resolve forwarding chains before rewriting so no use points at a load
   * that is about to become a NOP. replacement[i] stores target_id + 1 (0 = none)
   * so value index 0 (e.g. AIR_ARG(0)) can also be forwarded. */
  for (unsigned i = 0; i < f->nv; i++) {
    unsigned r = replacement[i], guard = 0;
    while (r && r - 1u < f->nv && replacement[r - 1u] && guard++ < f->nv)
      r = replacement[r - 1u];
    replacement[i] = r;
  }
  for (unsigned i = 0; i < f->nv; i++) {
    AirValue *v = &f->v[i];
    if (v->op == AIR_NOP) continue;
    if (v->op == AIR_CALL) {
      if (v->aux < 0 || (unsigned)v->aux >= f->ncalls) continue;
      AirCall *c = &f->calls[(unsigned)v->aux];
      if (!c->is_short && v->a < f->nv && replacement[v->a])
        v->a = replacement[v->a] - 1u;
      if (c->has_vargc_val && c->vargc_val < f->nv && replacement[c->vargc_val])
        c->vargc_val = replacement[c->vargc_val] - 1u;
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned *x = &f->call_args[c->arg_start + j].val;
        if (*x < f->nv && replacement[*x]) *x = replacement[*x] - 1u;
      }
      continue;
    }
    int ar = air_arity(v->op);
    if (ar >= 1 && v->a < f->nv && replacement[v->a]) v->a = replacement[v->a] - 1u;
    if (ar >= 2 && v->b < f->nv && replacement[v->b]) v->b = replacement[v->b] - 1u;
    if (ar == 3 && v->c < f->nv && replacement[v->c]) v->c = replacement[v->c] - 1u;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    if (air_exit_has_value(b->exit) && b->result < f->nv && replacement[b->result])
      b->result = replacement[b->result] - 1u;
  }
  for (unsigned i = 0; i < f->nv; i++)
    if (replacement[i]) f->v[i].op = AIR_NOP;
  free(replacement);

  /* Backwards local full-overwrite DSE on non-escaping private frame slots
   * (d.txt P1): suppress an earlier store completely overwritten later in the
   * same block with no intervening read, call, or barrier. Partial overlaps
   * and external/escaping slots are never dropped. */
  if (facts && facts->frame_no_escape) {
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      AirFrameRange killed[32];
      unsigned nkilled = 0;
      for (unsigned i = b->end; i-- > b->start;) {
        if (i >= f->nv) continue;
        AirValue *v = &f->v[i];
        if (v->op == AIR_NOP || v->op == AIR_VGET || v->op == AIR_VSET) continue;
        if (v->op == AIR_STORE) {
          unsigned sw = (unsigned)v->aux & 15u;
          if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || !sw) {
            nkilled = 0;
            continue;
          }
          int64_t soff = 0;
          if (!air_aa_frame_offset_ex(facts, f, v->a, &soff) || soff >= 0) continue;
          int covered = 0;
          for (unsigned j = 0; j < nkilled; j++) {
            if (killed[j].offset <= soff &&
                killed[j].offset + (int64_t)killed[j].width >= soff + (int64_t)sw) {
              covered = 1;
              break;
            }
          }
          if (covered && !(v->b < f->nv && f->v[v->b].op == AIR_ARG)) {
            v->op = AIR_NOP;
            count++;
            continue;
          }
          int dup = 0;
          for (unsigned j = 0; j < nkilled; j++) {
            if (killed[j].offset == soff && killed[j].width == sw) { dup = 1; break; }
          }
          if (!dup) {
            if (nkilled == 32) {
              memmove(killed, killed + 1, 31 * sizeof *killed);
              nkilled--;
            }
            killed[nkilled++] = (AirFrameRange){soff, sw, 1};
          }
        } else if (v->op == AIR_LOAD) {
          if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) {
            nkilled = 0;
            continue;
          }
          int64_t roff = 0;
          unsigned rw = (unsigned)v->aux & 15u;
          if (!rw) rw = 8u;
          if (!air_aa_frame_offset_ex(facts, f, v->a, &roff)) continue;
          AirFrameRange rr = {roff, rw, 1};
          unsigned kept = 0;
          for (unsigned j = 0; j < nkilled; j++)
            if (!air_aa_ranges_overlap(killed[j], rr))
              killed[kept++] = killed[j];
          nkilled = kept;
        } else {
          unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
          int hw = 0;
          if (air_aa_wide_op_raw(v, raddr, rw, &nr, &wa, &ww, &hw)) {
            for (unsigned r = 0; r < nr; r++) {
              int64_t roff = 0;
              if (!air_aa_frame_offset_ex(facts, f, raddr[r], &roff)) continue;
              AirFrameRange rr = {roff, rw[r], 1};
              unsigned kept = 0;
              for (unsigned j = 0; j < nkilled; j++)
                if (!air_aa_ranges_overlap(killed[j], rr))
                  killed[kept++] = killed[j];
              nkilled = kept;
            }
          } else if (v->op == AIR_CALL || air_value_memory_barrier(f, v) ||
                     v->op == AIR_X64_PAUSE) {
            nkilled = 0;
          }
        }
      }
    }
  }

  /* Private-frame dead-store elimination: when forwarding eliminated all reads
   * of a non-escaping local frame slot (soff < 0, e.g. x++ temps or scratch[]
   * structs), drop the now-unobserved stores too. */
  if (count && facts && facts->frame_no_escape) {
    AirFrameRange read_ranges[128];
    unsigned nreads = 0;
    int overflow = 0;
    for (unsigned i = 0; i < f->nv && !overflow; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_LOAD) {
        int64_t roff = 0;
        if (!air_aa_frame_offset_ex(facts, f, v->a, &roff)) continue;
        unsigned rw = (unsigned)v->aux & 15u;
        if (!rw) rw = 8u;
        if (nreads < 128) read_ranges[nreads++] = (AirFrameRange){roff, rw, 1};
        else overflow = 1;
        continue;
      }
      unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
      int hw = 0;
      if (air_aa_wide_op_raw(v, raddr, rw, &nr, &wa, &ww, &hw)) {
        for (unsigned r = 0; r < nr && !overflow; r++) {
          int64_t roff = 0;
          if (!air_aa_frame_offset_ex(facts, f, raddr[r], &roff)) continue;
          if (nreads < 128)
            read_ranges[nreads++] = (AirFrameRange){roff, rw[r], 1};
          else
            overflow = 1;
        }
        continue;
      }
      if (v->op == AIR_MEMCHR || v->op == AIR_STRLEN ||
          v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS ||
          v->op == AIR_BITOP || v->op == AIR_X64_ATOMIC_LOAD ||
          v->op == AIR_X64_ATOMIC_EXCHANGE ||
          v->op == AIR_X64_V128_CMP || v->op == AIR_X64_V128_MOVEMASK ||
          v->op == AIR_X64_V128_SHR_BYTES || v->op == AIR_X64_V128_MOVNTDQ ||
          v->op == AIR_X64_V256_MOVEMASK ||
          v->op == AIR_V128_LOAD || v->op == AIR_V128_BIN_MEM ||
          v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM ||
          v->op == AIR_V128_FMA_ACCUM_MEM || v->op == AIR_X64_V256_CMP ||
          v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMCMP_SMALL) {
        /* Any wide op that air_aa_wide_op_raw() declined must abort DSE. */
        overflow = 1;
      }
    }
    if (!overflow) {
      for (unsigned i = 0; i < f->nv; i++) {
        AirValue *v = &f->v[i];
        if (v->op != AIR_STORE || air_mem_is_volatile(v) ||
            air_mem_has_unknown_mode(v) ||
            (v->b < f->nv && f->v[v->b].op == AIR_ARG))
          continue;
        int64_t soff = 0;
        if (!air_aa_frame_offset_ex(facts, f, v->a, &soff) || soff >= 0) continue;
        unsigned sw = (unsigned)v->aux & 15u;
        if (!sw) continue;
        AirFrameRange sr = {soff, sw, 1};
        int observed = 0;
        for (unsigned r = 0; r < nreads; r++) {
          if (air_aa_ranges_overlap(sr, read_ranges[r])) { observed = 1; break; }
        }
        if (!observed) {
          v->op = AIR_NOP;
        }
      }
    }
  }

  if (forwarded) *forwarded = count;
  return 1;
}
