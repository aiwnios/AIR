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
#include "block_mem_effects.h"
#include "block_flow.h"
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
  if (src->op != AIR_ARG || src->imm >= f->argc ||
      !air_aa_param_noalias(f, (unsigned)src->imm)) return 0;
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

/* A table symbol's imm is only a placeholder. Numeric facts cannot carry
 * its identity through masking, extension or a meet. */
static inline int aa_numeric_imm(const AirValue *v) {
  return v->op == AIR_IMM && v->symbol_kind == AIR_SYMBOL_NONE;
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
    if (v->op == AIR_NOP || v->op == AIR_PREFETCH) continue;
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
      if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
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
    int ar = air_mode_arity(v->op, v->aux);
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

/* Verify per-object AIR_OBJ_FRAME | AIR_OBJ_NON_ESCAPED facts at the AIR
 * level: an object is only safe to mark frame_private when every AIR value
 * derived from its AIR_FRAME_ADDR stays within frame.known == 1 accesses
 * (never escapes into an untracked AirVar, call, store value, select, or
 * non-constant offset). */
static inline uint32_t aa_obj_match(const AirFunction *f, uint8_t *ok, int64_t off) {
  uint32_t found = 0;
  for (unsigned k = 0; k < f->nobj_facts; k++) {
    if (!ok[k]) continue;
    const AirObjFact *of = &f->obj_facts[k];
    if (off >= (int64_t)of->offset && off < (int64_t)of->offset + (int64_t)of->size) {
      if (found) {
        if (found != UINT32_MAX) ok[found - 1u] = 0;
        ok[k] = 0;
        found = UINT32_MAX;
      } else {
        found = k + 1u;
      }
    }
  }
  return found;
}

static inline uint32_t aa_obj_merge(uint32_t a, uint32_t b) {
  if (!a) return b;
  if (!b) return a;
  return a == b ? a : UINT32_MAX;
}

static inline void aa_obj_poison(uint8_t *ok, unsigned nobj, uint32_t t) {
  if (!t) return;
  if (t == UINT32_MAX) memset(ok, 0, nobj);
  else if (t - 1u < nobj) ok[t - 1u] = 0;
}

static inline void aa_verify_frame_obj_facts(const AirFunction *f, AirAaFacts *out) {
  if (!f || !out || out->frame_no_escape || !f->nv || !f->v ||
      !f->obj_facts || !f->nobj_facts || f->has_setjmp || f->nasms ||
      f->npins || f->bc_fail_fn || f->is_vararg)
    return;
  unsigned ncand = 0;
  for (unsigned k = 0; k < f->nobj_facts; k++) {
    const AirObjFact *of = &f->obj_facts[k];
    if (of->kind == AIR_OBJ_FRAME && (of->flags & AIR_OBJ_NON_ESCAPED) &&
        of->size > 0 && of->offset < 0 &&
        (int64_t)of->offset + (int64_t)of->size <= 0)
      ncand++;
  }
  if (!ncand) return;
  uint8_t *ok = aa_array(f->nobj_facts, 1);
  uint32_t *tag = aa_array(f->nv, sizeof *tag);
  if (!ok || !tag) { free(ok); free(tag); return; }
  for (unsigned k = 0; k < f->nobj_facts; k++) {
    const AirObjFact *of = &f->obj_facts[k];
    if (of->kind == AIR_OBJ_FRAME && (of->flags & AIR_OBJ_NON_ESCAPED) &&
        of->size > 0 && of->offset < 0 &&
        (int64_t)of->offset + (int64_t)of->size <= 0)
      ok[k] = 1;
  }
  int vec_aa = (f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) != 0;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_NOP || v->op == AIR_PREFETCH) continue;
    if (v->op == AIR_FRAME_ADDR) {
      tag[i] = aa_obj_match(f, ok, (int64_t)v->imm);
      continue;
    }
    if (v->op == AIR_VGET) {
      if (out->var_frame_known && v->imm < out->nvars && out->var_frame_known[v->imm])
        tag[i] = aa_obj_match(f, ok, out->var_frame_off[v->imm]);
      continue;
    }
    if (v->op == AIR_VSET && out->var_frame_known && v->imm < out->nvars &&
        out->var_frame_known[v->imm])
      continue;
    if (v->op == AIR_COPY) {
      if (v->a < f->nv) tag[i] = tag[v->a];
      continue;
    }
    if (v->op == AIR_ADD || v->op == AIR_SUB) {
      uint32_t ta = v->a < f->nv ? tag[v->a] : 0u;
      uint32_t tb = v->b < f->nv ? tag[v->b] : 0u;
      tag[i] = aa_obj_merge(ta, tb);
      continue;
    }
    if (v->op == AIR_LOAD) {
      if (v->a < f->nv && tag[v->a] && !air_aa_frame_offset_ex(out, f, v->a, NULL))
        aa_obj_poison(ok, f->nobj_facts, tag[v->a]);
      continue;
    }
    if (v->op == AIR_STORE) {
      if (v->b < f->nv && tag[v->b]) aa_obj_poison(ok, f->nobj_facts, tag[v->b]);
      if (v->a < f->nv && tag[v->a] && !air_aa_frame_offset_ex(out, f, v->a, NULL))
        aa_obj_poison(ok, f->nobj_facts, tag[v->a]);
      continue;
    }
    {
      unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
      int hw = 0;
      if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
        if (v->op == AIR_V128_STORE && v->b < f->nv && tag[v->b])
          aa_obj_poison(ok, f->nobj_facts, tag[v->b]);
        if (v->op == AIR_V128_BIN_RR) {
          if (v->b < f->nv && tag[v->b]) aa_obj_poison(ok, f->nobj_facts, tag[v->b]);
          if (v->c < f->nv && tag[v->c]) aa_obj_poison(ok, f->nobj_facts, tag[v->c]);
        }
        if (hw && wa < f->nv && tag[wa] &&
            (!vec_aa || !air_aa_frame_offset_ex(out, f, wa, NULL)))
          aa_obj_poison(ok, f->nobj_facts, tag[wa]);
        for (unsigned r = 0; r < nr; r++) {
          if (raddr[r] < f->nv && tag[raddr[r]] &&
              (!vec_aa || !air_aa_frame_offset_ex(out, f, raddr[r], NULL)))
            aa_obj_poison(ok, f->nobj_facts, tag[raddr[r]]);
        }
        if (hw && v->op != AIR_V128_STORE && wa < f->nv && tag[wa])
          tag[i] = tag[wa];
        continue;
      }
    }
    if (v->op == AIR_CALL) {
      const AirCall *c = aa_call_record(f, v);
      if (!c) { memset(ok, 0, f->nobj_facts); break; }
      if (!c->is_short && v->a < f->nv && tag[v->a])
        aa_obj_poison(ok, f->nobj_facts, tag[v->a]);
      if (c->has_vargc_val && c->vargc_val < f->nv && tag[c->vargc_val])
        aa_obj_poison(ok, f->nobj_facts, tag[c->vargc_val]);
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned av = f->call_args[c->arg_start + j].val;
        if (av < f->nv && tag[av]) aa_obj_poison(ok, f->nobj_facts, tag[av]);
      }
      continue;
    }
    int ar = air_mode_arity(v->op, v->aux);
    if (ar >= 1 && v->a < f->nv && tag[v->a]) aa_obj_poison(ok, f->nobj_facts, tag[v->a]);
    if (ar >= 2 && v->b < f->nv && tag[v->b]) aa_obj_poison(ok, f->nobj_facts, tag[v->b]);
    if (ar == 3 && v->c < f->nv && tag[v->c]) aa_obj_poison(ok, f->nobj_facts, tag[v->c]);
  }
  for (unsigned k = 0; k < f->nb; k++) {
    if (air_exit_has_value(f->block[k].exit) && f->block[k].result < f->nv &&
        tag[f->block[k].result])
      aa_obj_poison(ok, f->nobj_facts, tag[f->block[k].result]);
  }
  free(tag);
  int any = 0;
  for (unsigned k = 0; k < f->nobj_facts; k++)
    if (ok[k]) { any = 1; break; }
  if (!any) { free(ok); return; }
  out->nobj_facts = f->nobj_facts;
  out->obj_frame_private = ok;
}

static inline int air_aa_facts_build(const AirFunction *f, AirAaFacts *out) {
  if (!out) return 0;
  *out = (AirAaFacts){0};
  if (!f || !f->nv) return 1;
  out->nvalues = f->nv;
  out->nvars = f->nvars;
  aa_build_var_frame_bases(f, out);
  out->frame_no_escape =
      (f->cir_frame_private && !f->has_setjmp && !f->nasms && !f->npins &&
       !f->bc_fail_fn)
          ? 1u
          : aa_frame_no_escape(f, out);
  aa_verify_frame_obj_facts(f, out);
  if (!f->argc || (!f->param_restrict && !f->obj_facts)) return 1;
  unsigned nv = f->nv, nr = f->argc;
  int has_restrict = 0;
  for (unsigned r = 0; r < nr; r++)
    if (air_aa_param_noalias(f, r)) { has_restrict = 1; break; }
  if (!has_restrict) return 1;
  AirAaFacts fa = {nv, nr, out->nvars, out->nobj_facts, NULL, NULL, NULL, NULL,
                   out->var_frame_known, out->var_frame_off,
                   out->obj_frame_private, out->frame_no_escape};
  out->var_frame_known = NULL;
  out->var_frame_off = NULL;
  out->obj_frame_private = NULL;
  fa.value_root = aa_array(nv, sizeof *fa.value_root);
  fa.value_offset = aa_array(nv, sizeof *fa.value_offset);
  fa.value_exact = aa_array(nv, 1);
  fa.root_clean = aa_array(nr, 1);
  if (!fa.value_root || !fa.value_offset || !fa.value_exact || !fa.root_clean) {
    air_aa_facts_dispose(&fa);
    return 0;
  }
  for (unsigned r = 0; r < nr; r++) fa.root_clean[r] = air_aa_param_noalias(f, r) ? 1 : 0;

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
    if (src->op != AIR_ARG || src->imm >= nr || !air_aa_param_noalias(f, (unsigned)src->imm)) continue;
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
      int ar = air_mode_arity(v->op, v->aux);
      if (ar >= 1 && v->op != AIR_LOAD && v->op != AIR_STORE && v->op != AIR_PREFETCH &&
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
        if (v->imm < nr && air_aa_param_noalias(f, (unsigned)v->imm)) {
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
          if (exact && other < nv && aa_numeric_imm(&f->v[other])) {
            int64_t imm = (int64_t)f->v[other].imm;
            if (is_sub && ra) {
              /* Checking the subtraction itself handles INT64_MIN without
               * negating it, including representable differences such as
               * -1 - INT64_MIN. An unrepresentable signed offset is unknown. */
              if ((imm < 0 && off > INT64_MAX + imm) ||
                  (imm > 0 && off < INT64_MIN + imm)) exact = 0;
              else off -= imm;
            } else if ((imm > 0 && off > INT64_MAX - imm) ||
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
      for (unsigned j = 0; j < c->nargs; j++) {
        if (!air_aa_call_arg_nocapture(f, (unsigned)v->aux, j))
          aa_mark_escaped(&fa, f->call_args[c->arg_start + j].val);
      }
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
    case AIR_PREFETCH: /* address hint does not publish the pointer */
    case AIR_BOUNDS_CHECK:
    case AIR_MEMSET_SMALL:
    case AIR_STRLEN:
    case AIR_BYTE_XLAT:
    case AIR_BYTE_SCAN_LUT:
    case AIR_CUSE:
    case AIR_STRCPY:
    case AIR_BLIT_KEY8:
    case AIR_MEMCPY_SMALL:
    case AIR_MEMCMP_SMALL:
    case AIR_MEMCHR:
    case AIR_V128_BIN_MEM:
      continue;
    case AIR_V128_LANE_MEM:
      if (air_lane_mem_le((unsigned)v->aux)) {
        aa_mark_escaped(&fa,v->a); aa_mark_escaped(&fa,v->b); aa_mark_escaped(&fa,v->c);
      }
      continue;
    case AIR_V128_FMA_ACCUM_MEM:
    case AIR_V256_LANE_MEM:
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
      int ar = air_mode_arity(v->op, v->aux);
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
  if (vx->op != vy->op || vx->type != vy->type || vx->symbol_kind || vy->symbol_kind) return 0;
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
  return air_width_mask(width * 8u);
}

static inline uint64_t aa_extend_const(uint64_t raw, unsigned width, int is_signed) {
  uint64_t out = raw;
  if (width > 0u && width < 8u &&
      air_eval_un(is_signed ? AIR_SEXT : AIR_ZEXT, (int)width, raw, &out))
    return out;
  return raw & aa_mask_width(width);
}

/* Shared 64-block CFG edge builder for small-function AA passes (rejects JMPI). */
static inline int aa_build_small_cfg(const AirFunction *f,
                                     uint64_t *preds, uint64_t *succs) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint64_t bit = UINT64_C(1) << k;
    if (b->exit == AIR_NEXT) {
      if (k + 1 < f->nb) {
        if (preds) preds[k + 1] |= bit;
        if (succs) succs[k] |= UINT64_C(1) << (k + 1);
      }
    } else if (b->exit == AIR_JMP) {
      if (b->target < f->nb) {
        if (preds) preds[b->target] |= bit;
        if (succs) succs[k] |= UINT64_C(1) << b->target;
      }
    } else if (b->exit == AIR_JNZ) {
      if (b->target < f->nb) {
        if (preds) preds[b->target] |= bit;
        if (succs) succs[k] |= UINT64_C(1) << b->target;
      }
      unsigned ft = air_jnz_false(b, k);
      if (ft < f->nb) {
        if (preds) preds[ft] |= bit;
        if (succs) succs[k] |= UINT64_C(1) << ft;
      }
    } else if (b->exit == AIR_SWITCH && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < f->nb) {
        if (preds) preds[sw->default_block] |= bit;
        if (succs) succs[k] |= UINT64_C(1) << sw->default_block;
      }
      for (unsigned ci = 0; ci < sw->count; ci++) {
        unsigned t = f->switch_cases[sw->start + ci].block;
        if (t < f->nb) {
          if (preds) preds[t] |= bit;
          if (succs) succs[k] |= UINT64_C(1) << t;
        }
      }
    } else if (b->exit == AIR_JMPI) {
      return 0;
    }
  }
  return 1;
}

/* #3 Cross-block RLE over known private frame slots: propagates identical
 * known AIR_IMM constants AND unmodified AIR_VGET(var_id) values along
 * single-predecessor edges and multi-predecessor must-intersection joins
 * (zero heap allocs, nb <= 64, <= 16 candidate slots, no speculative loads). */
static unsigned air_aa_cross_block_slot_rle(AirFunction *f,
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

  typedef struct { int64_t off; unsigned width; } RleSlot;
  RleSlot slots[16];
  unsigned nslots = 0;
  for (unsigned i = 0; i < f->nv && nslots < 16; i++) {
    const AirValue *v = &f->v[i];
    if (v->op != AIR_STORE || air_mem_is_volatile(v) ||
        air_mem_has_unknown_mode(v) || v->b >= f->nv)
      continue;
    const AirValue *rhs = &f->v[v->b];
    int ok_imm = !((unsigned)v->aux & 32u) && aa_numeric_imm(rhs);
    int ok_vget = rhs->op == AIR_VGET && rhs->imm < f->nvars && rhs->imm < 64 &&
                  (((unsigned)v->aux & 15u) == 8u);
    if (!ok_imm && !ok_vget) continue;
    int64_t soff = 0;
    if (!air_aa_frame_offset_ex(facts, f, v->a, &soff) || soff >= 0) continue;
    unsigned sw = (unsigned)v->aux & 15u;
    if (sw != 1u && sw != 2u && sw != 4u && sw != 8u) continue;
    int dup = 0;
    for (unsigned s = 0; s < nslots; s++)
      if (slots[s].off == soff && slots[s].width == sw) { dup = 1; break; }
    if (!dup) slots[nslots++] = (RleSlot){soff, sw};
  }
  if (!nslots) return 0;

  uint64_t preds[64] = {0};
  if (!aa_build_small_cfg(f, preds, NULL)) return 0;

  /* State: 0 = UNDEF, 1 = CONST, 2 = VGET(var_id), 3 = NAC */
  uint8_t b_kill[64][16] = {{0}}, b_gen[64][16] = {{0}};
  uint64_t b_val[64][16] = {{0}};
  uint64_t vset_kill[64] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VSET) {
        if (v->imm < 64) {
          vset_kill[k] |= UINT64_C(1) << v->imm;
          /* Any slot previously gen'd in block k from this var is invalidated. */
          for (unsigned s = 0; s < nslots; s++)
            if (b_gen[k][s] == 2 && b_val[k][s] == v->imm) {
              b_kill[k][s] = 1;
              b_gen[k][s] = 0;
            }
        }
      } else if (v->op == AIR_STORE) {
        int64_t soff = 0;
        unsigned sw = (unsigned)v->aux & 15u;
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || !sw) {
          for (unsigned s = 0; s < nslots; s++) { b_kill[k][s] = 1; b_gen[k][s] = 0; }
          continue;
        }
        if (!air_aa_frame_offset_ex(facts, f, v->a, &soff)) continue;
        AirFrameRange sr = {soff, sw, 1};
        int is_const_int = !((unsigned)v->aux & 32u) && v->b < f->nv &&
                           aa_numeric_imm(&f->v[v->b]);
        int is_vget8 = sw == 8u && v->b >= b->start && v->b < i &&
                       f->v[v->b].op == AIR_VGET &&
                       f->v[v->b].imm < f->nvars && f->v[v->b].imm < 64 &&
                       ((((unsigned)v->aux & 32u) != 0) ==
                        (air_is_float_type(f->vars[f->v[v->b].imm].type) != 0));
        if (is_vget8) {
          uint64_t vid = f->v[v->b].imm;
          for (unsigned j = v->b + 1; j < i; j++)
            if (f->v[j].op == AIR_VSET && f->v[j].imm == vid) { is_vget8 = 0; break; }
        }
        for (unsigned s = 0; s < nslots; s++) {
          AirFrameRange tr = {slots[s].off, slots[s].width, 1};
          if (soff == slots[s].off && sw == slots[s].width && is_const_int) {
            b_kill[k][s] = 1;
            b_gen[k][s] = 1;
            b_val[k][s] = f->v[v->b].imm & aa_mask_width(sw);
          } else if (soff == slots[s].off && sw == slots[s].width && is_vget8) {
            b_kill[k][s] = 1;
            b_gen[k][s] = 2;
            b_val[k][s] = f->v[v->b].imm;
          } else if (air_aa_ranges_overlap(sr, tr)) {
            b_kill[k][s] = 1;
            b_gen[k][s] = 0;
          }
        }
      } else if (v->op == AIR_CALL) {
        const AirCall *call = aa_call_record(f, v);
        if (!call || call->sysv_ret_abi)
          for (unsigned s = 0; s < nslots; s++)
            if (aa_call_writes_home(call, (AirFrameRange){slots[s].off, slots[s].width, 1})) {
              b_kill[k][s] = 1;
              b_gen[k][s] = 0;
            }
      } else if (v->op == AIR_LOAD || v->op == AIR_VGET || v->op == AIR_NOP) {
      } else {
        unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
        int hw = 0;
        if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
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
  for (unsigned s = 0; s < nslots; s++) st_in[0][s] = 3; /* entry is NAC */
  for (unsigned k = 0; k < f->nb; k++) {
    for (unsigned s = 0; s < nslots; s++) {
      if (b_gen[k][s]) { st_out[k][s] = b_gen[k][s]; val_out[k][s] = b_val[k][s]; }
      else if (b_kill[k][s]) { st_out[k][s] = 3; }
      else {
        uint8_t st = st_in[k][s];
        if (st == 2 && (vset_kill[k] & (UINT64_C(1) << val_in[k][s]))) st = 3;
        st_out[k][s] = st;
        val_out[k][s] = val_in[k][s];
      }
    }
  }
  int converged = 0;
  for (unsigned iter = 0; iter < f->nb + 2u; iter++) {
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
          if (ps == 3) { m_st = 3; break; }
          if (m_st == 0) { m_st = ps; m_val = val_out[p][s]; }
          else if (m_st != ps || m_val != val_out[p][s]) { m_st = 3; break; }
        }
        if (m_st != st_in[k][s] || ((m_st == 1 || m_st == 2) && m_val != val_in[k][s])) {
          st_in[k][s] = m_st;
          val_in[k][s] = m_val;
          uint8_t nout;
          uint64_t nval;
          if (b_gen[k][s]) {
            nout = b_gen[k][s]; nval = b_val[k][s];
          } else if (b_kill[k][s]) {
            nout = 3; nval = 0;
          } else if (m_st == 2 && (vset_kill[k] & (UINT64_C(1) << m_val))) {
            nout = 3; nval = 0;
          } else {
            nout = m_st; nval = m_val;
          }
          if (nout != st_out[k][s] || ((nout == 1 || nout == 2) && nval != val_out[k][s])) {
            st_out[k][s] = nout;
            val_out[k][s] = nval;
            changed = 1;
          }
        }
      }
    }
    if (!changed) { converged = 1; break; }
  }
  if (!converged) return 0;

  unsigned folded = 0;
  for (unsigned k = 1; k < f->nb; k++) {
    if (!preds[k]) continue;
    uint8_t cur_st[16];
    uint64_t cur_val[16];
    int any_avail = 0;
    for (unsigned s = 0; s < nslots; s++) {
      cur_st[s] = st_in[k][s];
      cur_val[s] = val_in[k][s];
      if (cur_st[s] == 1 || cur_st[s] == 2) any_avail = 1;
    }
    if (!any_avail) continue;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_VSET) {
        if (v->imm < 64) {
          for (unsigned s = 0; s < nslots; s++)
            if (cur_st[s] == 2 && cur_val[s] == v->imm) cur_st[s] = 3;
        }
      } else if (v->op == AIR_LOAD) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) continue;
        int64_t roff = 0;
        unsigned rw = (unsigned)v->aux & 15u;
        if (!rw || !air_aa_frame_offset_ex(facts, f, v->a, &roff) || roff >= 0)
          continue;
        for (unsigned s = 0; s < nslots; s++) {
          if (slots[s].off != roff || slots[s].width != rw) continue;
          if (cur_st[s] == 1 && !((unsigned)v->aux & 32u) && air_int_width(v->type)) {
            uint64_t norm = aa_extend_const(cur_val[s], rw,
                                            (((unsigned)v->aux >> 4) & 1u) != 0);
            v->op = AIR_IMM;
            v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
            v->imm = norm;
            folded++;
            break;
          }
          if (cur_st[s] == 2 && rw == 8u && cur_val[s] < f->nvars) {
            AirType vty = f->vars[cur_val[s]].type;
            int fp_load = (((unsigned)v->aux & 32u) != 0);
            int fp_var = (air_is_float_type(vty) != 0);
            if (fp_load == fp_var &&
                (vty == v->type || (!fp_load && air_int_width(vty) == 64 && air_int_width(v->type) == 64))) {
              v->op = AIR_VGET;
              v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
              v->imm = cur_val[s];
              f->vars[cur_val[s]].uses++;
              folded++;
              break;
            }
          }
        }
      } else if (v->op == AIR_STORE) {
        int64_t soff = 0;
        unsigned sw = (unsigned)v->aux & 15u;
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) || !sw) {
          for (unsigned s = 0; s < nslots; s++) cur_st[s] = 3;
          continue;
        }
        if (!air_aa_frame_offset_ex(facts, f, v->a, &soff)) continue;
        AirFrameRange sr = {soff, sw, 1};
        for (unsigned s = 0; s < nslots; s++) {
          AirFrameRange tr = {slots[s].off, slots[s].width, 1};
          if (air_aa_ranges_overlap(sr, tr)) cur_st[s] = 3;
        }
      } else if (v->op == AIR_CALL) {
        const AirCall *call = aa_call_record(f, v);
        if (!call || call->sysv_ret_abi)
          for (unsigned s = 0; s < nslots; s++)
            if (aa_call_writes_home(call, (AirFrameRange){slots[s].off, slots[s].width, 1}))
              cur_st[s] = 3;
      } else if (v->op == AIR_VGET || v->op == AIR_NOP) {
      } else {
        unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
        int hw = 0;
        if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
          if (hw) {
            int64_t woff = 0;
            if (air_aa_frame_offset_ex(facts, f, wa, &woff)) {
              AirFrameRange wr = {woff, ww, 1};
              for (unsigned s = 0; s < nslots; s++) {
                AirFrameRange tr = {slots[s].off, slots[s].width, 1};
                if (air_aa_ranges_overlap(wr, tr)) cur_st[s] = 3;
              }
            }
          }
        } else if (air_value_memory_barrier(f, v)) {
          for (unsigned s = 0; s < nslots; s++) cur_st[s] = 3;
        }
      }
    }
  }
  return folded;
}

/* Value-specific refinement of the opcode-level conservative fallback. */
static inline int aa_dse_unmodeled_read(const AirFunction *f, const AirValue *v) {
  return air_mode_may_read_memory(v->op, v->aux) &&
         (v->op != AIR_RAW_ASM || air_value_memory_barrier(f, v));
}

/* #2 Whole-function private-slot bitset DSE: backward liveness over disjoint
 * non-escaping private frame-slot IDs (<= 64 slots, nb <= 64, zero heap allocs)
 * with conservative call/barrier kills and zero generic alias searches. */
static unsigned air_aa_bitset_private_dse(AirFunction *f,
                                          const AirAaFacts *facts) {
  if (!f || !facts || !facts->frame_no_escape || f->has_setjmp ||
      !f->nb || f->nb > 64 || !f->nv)
    return 0;
  typedef struct { int64_t off; unsigned width; uint8_t ok; } DseSlot;
  DseSlot slots[64];
  unsigned nslots = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LADDR || v->op == AIR_STACK_ALLOC ||
        v->op == AIR_WASM_TRY || v->op == AIR_WASM_LONGJMP ||
        v->op == AIR_MEMCHR || v->op == AIR_STRLEN ||
        v->op == AIR_BYTE_XLAT || v->op == AIR_BYTE_SCAN_LUT || v->op == AIR_CUSE || v->op == AIR_STRCPY || v->op == AIR_BLIT_KEY8 ||
        v->op == AIR_ATOMIC_RMW || v->op == AIR_ATOMIC_CAS ||
        v->op == AIR_BITOP || v->op == AIR_X64_ATOMIC_LOAD ||
        v->op == AIR_X64_ATOMIC_EXCHANGE)
      return 0;
    if (v->op != AIR_STORE || air_mem_is_volatile(v) ||
        air_mem_has_unknown_mode(v))
      continue;
    int64_t soff = 0;
    unsigned sw = (unsigned)v->aux & 15u;
    if (!sw || !air_aa_frame_offset_ex(facts, f, v->a, &soff) || soff >= 0)
      continue;
    int dup = 0;
    for (unsigned s = 0; s < nslots; s++)
      if (slots[s].off == soff && slots[s].width == sw) { dup = 1; break; }
    if (!dup && nslots < 64) slots[nslots++] = (DseSlot){soff, sw, 1};
  }
  if (!nslots) return 0;

  /* Disqualify any slot that partially overlaps any other frame access. */
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LOAD || v->op == AIR_STORE) {
      int64_t off = 0;
      unsigned w = (unsigned)v->aux & 15u;
      if (!w) w = 8u;
      if (!air_aa_frame_offset_ex(facts, f, v->a, &off)) continue;
      AirFrameRange r = {off, w, 1};
      for (unsigned s = 0; s < nslots; s++) {
        if (!slots[s].ok) continue;
        if (slots[s].off == off && slots[s].width == w) continue;
        AirFrameRange tr = {slots[s].off, slots[s].width, 1};
        if (air_aa_ranges_overlap(r, tr)) slots[s].ok = 0;
      }
    } else {
      unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
      int hw = 0;
      if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
        for (unsigned r = 0; r < nr; r++) {
          int64_t roff = 0;
          if (!air_aa_frame_offset_ex(facts, f, raddr[r], &roff)) continue;
          AirFrameRange rr = {roff, rw[r], 1};
          for (unsigned s = 0; s < nslots; s++)
            if (slots[s].ok && air_aa_ranges_overlap(rr, (AirFrameRange){slots[s].off, slots[s].width, 1}))
              slots[s].ok = 0;
        }
        if (hw) {
          int64_t woff = 0;
          if (air_aa_frame_offset_ex(facts, f, wa, &woff)) {
            AirFrameRange wr = {woff, ww, 1};
            for (unsigned s = 0; s < nslots; s++)
              if (slots[s].ok && air_aa_ranges_overlap(wr, (AirFrameRange){slots[s].off, slots[s].width, 1}))
                slots[s].ok = 0;
          }
        }
      }
    }
  }
  uint64_t valid_mask = 0;
  for (unsigned s = 0; s < nslots; s++)
    if (slots[s].ok) valid_mask |= UINT64_C(1) << s;
  if (!valid_mask) return 0;

  uint64_t succs[64] = {0};
  if (!aa_build_small_cfg(f, NULL, succs)) return 0;

  uint64_t use[64] = {0}, def[64] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP || v->op == AIR_VGET || v->op == AIR_VSET) continue;
      if (v->op == AIR_LOAD) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) {
          use[k] |= valid_mask & ~def[k];
          continue;
        }
        int64_t roff = 0;
        unsigned rw = (unsigned)v->aux & 15u;
        if (!rw) rw = 8u;
        if (!air_aa_frame_offset_ex(facts, f, v->a, &roff)) continue;
        for (unsigned s = 0; s < nslots; s++) {
          if (!(valid_mask & (UINT64_C(1) << s))) continue;
          if (slots[s].off == roff && slots[s].width == rw) {
            if (!(def[k] & (UINT64_C(1) << s))) use[k] |= UINT64_C(1) << s;
            break;
          }
        }
      } else if (v->op == AIR_STORE) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) {
          use[k] |= valid_mask & ~def[k];
          continue;
        }
        int64_t soff = 0;
        unsigned sw = (unsigned)v->aux & 15u;
        if (!sw || !air_aa_frame_offset_ex(facts, f, v->a, &soff)) continue;
        for (unsigned s = 0; s < nslots; s++) {
          if (!(valid_mask & (UINT64_C(1) << s))) continue;
          if (slots[s].off == soff && slots[s].width == sw) {
            def[k] |= UINT64_C(1) << s;
            break;
          }
        }
      } else if (v->op == AIR_CALL ||
                 air_value_memory_barrier(f, v) || aa_dse_unmodeled_read(f, v)) {
        /* Conservative call/barrier kill: mark all not-yet-overwritten slots live. */
        use[k] |= valid_mask & ~def[k];
      } else {
        unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
        int hw = 0;
        if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw) && nr)
          use[k] |= valid_mask & ~def[k];
      }
    }
  }

  uint64_t live_in[64] = {0}, live_out[64] = {0};
  int converged = 0;
  for (unsigned iter = 0; iter < f->nb + 2u; iter++) {
    int changed = 0;
    for (unsigned k = f->nb; k-- > 0;) {
      uint64_t out_m = 0, sm = succs[k];
      while (sm) {
        unsigned t = (unsigned)__builtin_ctzll(sm);
        sm &= sm - 1u;
        out_m |= live_in[t];
      }
      uint64_t in_m = use[k] | (out_m & ~def[k]);
      if (out_m != live_out[k] || in_m != live_in[k]) {
        live_out[k] = out_m;
        live_in[k] = in_m;
        changed = 1;
      }
    }
    if (!changed) { converged = 1; break; }
  }
  if (!converged) return 0;

  unsigned removed = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint64_t live = live_out[k];
    for (unsigned i = b->end; i-- > b->start;) {
      if (i >= f->nv) continue;
      AirValue *v = &f->v[i];
      if (v->op == AIR_NOP || v->op == AIR_VGET || v->op == AIR_VSET) continue;
      if (v->op == AIR_STORE) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) {
          live = valid_mask;
          continue;
        }
        int64_t soff = 0;
        unsigned sw = (unsigned)v->aux & 15u;
        if (!sw || !air_aa_frame_offset_ex(facts, f, v->a, &soff)) continue;
        for (unsigned s = 0; s < nslots; s++) {
          uint64_t bit = UINT64_C(1) << s;
          if (!(valid_mask & bit)) continue;
          if (slots[s].off == soff && slots[s].width == sw) {
            if (!(live & bit) && !(v->b < f->nv && f->v[v->b].op == AIR_ARG)) {
              v->op = AIR_NOP;
              removed++;
            } else {
              live &= ~bit;
            }
            break;
          }
        }
      } else if (v->op == AIR_LOAD) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) {
          live = valid_mask;
          continue;
        }
        int64_t roff = 0;
        unsigned rw = (unsigned)v->aux & 15u;
        if (!rw) rw = 8u;
        if (!air_aa_frame_offset_ex(facts, f, v->a, &roff)) continue;
        for (unsigned s = 0; s < nslots; s++) {
          uint64_t bit = UINT64_C(1) << s;
          if (!(valid_mask & bit)) continue;
          if (slots[s].off == roff && slots[s].width == rw) {
            live |= bit;
            break;
          }
        }
      } else if (v->op == AIR_CALL ||
                 air_value_memory_barrier(f, v) || aa_dse_unmodeled_read(f, v)) {
        live = valid_mask;
      } else {
        unsigned raddr[3], rw[3], nr = 0, wa = 0, ww = 0;
        int hw = 0;
        if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw) && nr)
          live = valid_mask;
      }
    }
  }
  return removed;
}

/* Hoisted once-per-process ablation/profiling knobs for #2/#3/#5. */
typedef struct {
  int no_bitset_dse, no_xblk_rle, no_mssa;
} AirAaEnvOpts;

static inline AirAaEnvOpts air_aa_env_opts(void) {
  static int inited = 0;
  static AirAaEnvOpts opts = {0};
  if (!__atomic_load_n(&inited, __ATOMIC_ACQUIRE)) {
    const char *e1 = getenv("AIR_NO_BITSET_DSE");
    const char *e2 = getenv("AIR_NO_XBLK_RLE");
    const char *e3 = getenv("AIR_NO_MSSA");
    opts.no_bitset_dse = (e1 && *e1 && strcmp(e1, "0") != 0) ? 1 : 0;
    opts.no_xblk_rle = (e2 && *e2 && strcmp(e2, "0") != 0) ? 1 : 0;
    opts.no_mssa = (e3 && *e3 && strcmp(e3, "0") != 0) ? 1 : 0;
    __atomic_store_n(&inited, 1, __ATOMIC_RELEASE);
  }
  return opts;
}

/* #5 Cheap Sparse MemorySSA (T2+ / -O2+ / AOT via f->use_cfg_analysis):
 * One compact CFG memory-def chain (<= 255 defs, nb <= 64, nv <= 2048,
 * zero heap allocs), pruned MemPhis at multi-pred merges, and lazy bounded
 * alias-clobber queries (max 16 steps). Admits private frame slots and clean
 * restrict param roots; refuses unknown root 0 and expensive/opaque functions. */
typedef struct {
  uint16_t prev;          /* previous MemDef (0=LiveOnEntry, >=256=MemPhi(d-256)) */
  uint16_t blk;           /* owning block */
  uint32_t val_idx;       /* AIR_STORE / AIR_CALL / barrier index */
  uint8_t is_store;       /* 1 if non-volatile AIR_STORE with classified acc */
  uint8_t is_call;        /* 1 if AIR_CALL */
  uint8_t is_clobber_all; /* 1 if unknown write/volatile/barrier */
  AirAaAccess acc;
} AirMssaDef;

typedef struct {
  int kind;     /* 0 = none, 1 = CONST, 2 = VGET */
  uint64_t val; /* masked imm or var_id */
} AirMssaResult;

/* Wide chains store one link per value and one exit per block. A link
 * names value i+1, phi nv+1+k or zero (live on entry). Classify stores
 * lazily with the same AA facts and query budget as the compact path. */
typedef struct {
  AirFlow graph;
  uint32_t *prev,*exit,*last_set;
} AirMssaWide;

static AirMssaResult air_mssa_query(const AirFunction *f, const AirAaFacts *facts,
                                    const AirAaAccess *lacc, unsigned load_aux,
                                    AirType load_type, uint32_t cur_def,
                                    const AirMssaDef *defs,
                                    const uint64_t *preds,
                                    const uint16_t *blk_exit_def,
                                    const uint64_t *vset_blocks,
                                    uint64_t vset_seen,
                                    uint64_t visited_phis,
                                    unsigned *steps_left,const AirMssaWide *wide) {
  AirMssaResult none = {0, 0};
  while (cur_def != 0) {
    if (*steps_left == 0) return none;
    (*steps_left)--;
    unsigned base = wide ? f->nv + 1 : 256;
    if (cur_def >= base) {
      unsigned pb = cur_def - base;
      if (pb >= f->nb)
        return none;
      const AirFlow *g = wide ? &wide->graph : NULL;
      uint64_t pm = 0;
      unsigned np;
      if (g) {
        np = g->roff[pb + 1] - g->roff[pb];
      } else {
        if (visited_phis & (UINT64_C(1) << pb))
          return none;
        visited_phis |= UINT64_C(1) << pb;
        pm = preds[pb];
        np = __builtin_popcountll(pm);
      }
      /* The shared decreasing step counter also bounds cyclic wide phis. */
      if (!np || np > *steps_left || (!g && np > 4))
        return none;
      AirMssaResult acc_res = {0};
      for (unsigned j = 0; j < np; j++) {
        unsigned p = g ? g->from[g->roff[pb] + j] : air_cfg_take(&pm);
        AirMssaResult pr = air_mssa_query(
            f, facts, lacc, load_aux, load_type, wide ? wide->exit[p] : blk_exit_def[p], defs,
            preds, blk_exit_def, vset_blocks, vset_seen, visited_phis, steps_left, wide);
        if (!pr.kind)
          return none;
        if (!acc_res.kind)
          acc_res = pr;
        else if (acc_res.kind != pr.kind || acc_res.val != pr.val)
          return none;
      }
      return acc_res;
    }
    AirMssaDef temp;
    const AirMssaDef *d;
    if (wide) {
      unsigned i = cur_def - 1;
      const AirValue *v = f->v + i;
      temp = (AirMssaDef){.val_idx = i};
      if (v->op == AIR_CALL) {
        temp.is_call = 1;
      } else {
        if (v->op != AIR_STORE || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v) ||
            !air_aa_access(facts, f, i, &temp.acc))
          return none;
        temp.is_store = 1;
      }
      d = &temp;
    } else
      d = &defs[cur_def];
    unsigned previous = wide ? wide->prev[d->val_idx] : d->prev;
    if (d->is_clobber_all) return none;
    if (d->is_call) {
      const AirCall *call = aa_call_record(f, &f->v[d->val_idx]);
      if (!call || aa_call_writes_home(call, lacc->frame)) return none;
      if (air_aa_call_is_readonly(f, (unsigned)f->v[d->val_idx].aux) ||
          (lacc->frame_private && facts->frame_no_escape)) {
        cur_def = previous;
        continue;
      }
      return none;
    }
    if (d->is_store) {
      const AirValue *sv = &f->v[d->val_idx];
      AirAaAccess sacc = d->acc;
      sacc.is_store = 0;
      if (air_aa_access_same_location(facts, &sacc, lacc) &&
          d->acc.width == lacc->width && sv->b < f->nv) {
        const AirValue *rhs = &f->v[sv->b];
        unsigned s_fp = ((unsigned)sv->aux & 32u);
        unsigned l_fp = (load_aux & 32u);
        if (!s_fp && !l_fp && aa_numeric_imm(rhs) && air_int_width(load_type)) {
          return (AirMssaResult){1, rhs->imm & aa_mask_width(lacc->width)};
        }
        if(wide){
          /* All writes must precede the read in the store's own block.
           * A cyclic writer may execute again before reaching the load. */
          if(s_fp==l_fp&&lacc->width==8u&&rhs->op==AIR_VGET&&
             rhs->type==load_type&&
             f->vars[rhs->imm].type==load_type&&
             ((l_fp!=0)==(air_is_float_type(load_type)!=0))){
            unsigned def=wide->last_set[rhs->imm];
            if(!def || (def<=sv->b && wide->graph.block[def-1]==wide->graph.block[sv->b] &&
                        !wide->graph.cyclic[wide->graph.block[def-1]]))
              return (AirMssaResult){2,rhs->imm};
          }
          return none;
        }
        if (s_fp == l_fp && lacc->width == 8u && rhs->op == AIR_VGET &&
            rhs->imm < f->nvars && rhs->imm < 64u &&
            !(vset_seen & (UINT64_C(1) << rhs->imm)) &&
            !(vset_blocks[rhs->imm] & ~(UINT64_C(1) << d->blk))) {
          /* Verify VGET is in d->blk before sv and var isn't VSET after VGET. */
          const AirBlock *db = &f->block[d->blk];
          int clob = !(sv->b >= db->start && sv->b < d->val_idx);
          for (unsigned j = sv->b + 1; !clob && j < db->end && j < f->nv; j++)
            if (f->v[j].op == AIR_VSET && f->v[j].imm == rhs->imm) { clob = 1; break; }
          AirType vty = f->vars[rhs->imm].type;
          if (!clob && ((l_fp != 0) == (air_is_float_type(vty) != 0)) &&
              (vty == load_type || (!l_fp && air_int_width(vty) == 64 && air_int_width(load_type) == 64)))
            return (AirMssaResult){2, rhs->imm};
        }
        return none;
      }
      if (air_aa_access_disjoint(lacc, &d->acc)) {
        cur_def = previous;
        continue;
      }
      return none;
    }
    return none;
  }
  return none;
}

static inline unsigned air_mssa_wide(AirFunction *f, const AirAaFacts *facts) {
  AirMssaWide w = {0};
  AirFlow *g = &w.graph;
  unsigned folded = 0, base = f->nv + 1;
  if (!air_flow_prepare(f, g))
    goto done;
  w.prev = calloc(f->nv + f->nb + f->nvars, sizeof *w.prev);
  if (!w.prev)
    goto done;
  w.exit = w.prev + f->nv;
  w.last_set = w.exit + f->nb;
  for (unsigned k = 0; k < f->nb; k++) {
    if (!g->reachable[k])
      continue;
    unsigned cur = 0;
    if (k) {
      cur = base + k;
      if (g->roff[k + 1] == g->roff[k] + 1) {
        unsigned p = g->from[g->roff[k]];
        if (p < k)
          cur = w.exit[p];
      }
    }
    for (unsigned i = f->block[k].start; i < f->block[k].end; i++) {
      const AirValue *v = f->v + i;
      if (v->op == AIR_STACK_ALLOC)
        goto done;
      w.prev[i] = cur;
      if (v->op == AIR_VSET) {
        unsigned prior = w.last_set[v->imm];
        w.last_set[v->imm] =
            (prior == AIR_FLOW_NONE || (prior && g->block[prior - 1] != k)) ? AIR_FLOW_NONE : i + 1;
      } else if (v->op == AIR_STORE || v->op == AIR_CALL ||
                 (v->op == AIR_LOAD
                      ? (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
                      : (v->op != AIR_NOP && v->op != AIR_VGET && air_value_memory_barrier(f, v))))
        cur = i + 1;
    }
    w.exit[k] = cur;
  }
  for (unsigned i = 0; i < f->nv; i++) {
    AirValue *v = f->v + i;
    if (v->op != AIR_LOAD || !w.prev[i] || air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
      continue;
    AirAaAccess acc;
    if (!air_aa_access(facts, f, i, &acc) || !(acc.frame_private || (acc.root_clean && acc.exact)))
      continue;
    unsigned budget = 16;
    AirMssaResult r = air_mssa_query(f, facts, &acc, v->aux, v->type, w.prev[i], NULL, NULL, NULL,
                                     NULL, 0, 0, &budget, &w);
    if (!r.kind)
      continue;
    if (r.kind == 1)
      r.val = aa_extend_const(r.val, acc.width, ((unsigned)v->aux & 16) != 0);
    else
      f->vars[r.val].uses++;
    *v = (AirValue){.op = r.kind == 1 ? AIR_IMM : AIR_VGET,
                    .type = v->type,
                    .imm = r.val,
                    .line = v->line,
                    .debug_location = v->debug_location};
    folded++;
  }
done:
  free(w.prev);
  air_flow_free(g);
  return folded;
}

static unsigned air_aa_sparse_mssa_rle(AirFunction *f, const AirAaFacts *facts) {
  if(f&&facts&&f->use_cfg_analysis&&f->nb>1&&(f->nb>64||f->nv>2048)&&air_flow_enabled())
    return air_mssa_wide(f,facts);
  if (!f || !facts || !f->use_cfg_analysis || f->has_setjmp ||
      f->nb <= 1 || f->nb > 64 || !f->nv || f->nv > 2048)
    return 0;
  /* Quick exit if neither frame_no_escape nor any clean restrict root exists. */
  int any_clean_root = 0;
  for (unsigned r = 0; r < facts->nroots; r++)
    if (facts->root_clean && facts->root_clean[r]) { any_clean_root = 1; break; }
  if (!facts->frame_no_escape && !any_clean_root) return 0;

  uint64_t preds[64] = {0};
  if (!aa_build_small_cfg(f, preds, NULL)) return 0;
  for (unsigned i = 0; i < f->nv; i++) {
    AirOp op = f->v[i].op;
    if (op == AIR_LADDR || op == AIR_STACK_ALLOC || op == AIR_WASM_TRY ||
        op == AIR_WASM_LONGJMP)
      return 0;
  }

  AirMssaDef defs[256];
  unsigned ndefs = 1; /* 0 = LiveOnEntry */
  uint16_t blk_entry_def[64] = {0}, blk_exit_def[64] = {0};
  uint64_t vset_blocks[64] = {0};
  uint16_t val_prev_def_off[64] = {0}; /* block start def for second pass */
  for (unsigned k = 0; k < f->nb; k++) {
    uint64_t pm = preds[k];
    unsigned np = (unsigned)__builtin_popcountll(pm);
    uint16_t cur = 0;
    if (k == 0 || np == 0) {
      cur = 0;
    } else if (np == 1) {
      unsigned p = (unsigned)__builtin_ctzll(pm);
      /* If pred appears later in array (non-RPO), conservatively use MemPhi. */
      cur = (p < k) ? blk_exit_def[p] : (uint16_t)(256u + k);
    } else {
      cur = (uint16_t)(256u + k);
    }
    blk_entry_def[k] = cur;
    val_prev_def_off[k] = cur;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VSET) {
        if (v->imm < 64u) vset_blocks[v->imm] |= UINT64_C(1) << k;
      } else if (v->op == AIR_STORE) {
        if (ndefs >= 256u) return air_flow_enabled()?air_mssa_wide(f,facts):0;
        AirMssaDef d = {0};
        d.prev = cur; d.blk = (uint16_t)k; d.val_idx = i;
        if (!air_mem_is_volatile(v) && !air_mem_has_unknown_mode(v) &&
            air_aa_access(facts, f, i, &d.acc)) {
          d.is_store = 1;
        } else {
          d.is_clobber_all = 1;
        }
        defs[ndefs] = d;
        cur = (uint16_t)ndefs++;
      } else if (v->op == AIR_CALL) {
        if (ndefs >= 256u) return air_flow_enabled()?air_mssa_wide(f,facts):0;
        AirMssaDef d = {0};
        d.prev = cur; d.blk = (uint16_t)k; d.val_idx = i;
        d.is_call = 1;
        defs[ndefs] = d;
        cur = (uint16_t)ndefs++;
      } else if (v->op != AIR_LOAD && v->op != AIR_NOP && v->op != AIR_VGET &&
                 air_value_memory_barrier(f, v)) {
        if (ndefs >= 256u) return air_flow_enabled()?air_mssa_wide(f,facts):0;
        AirMssaDef d = {0};
        d.prev = cur; d.blk = (uint16_t)k; d.val_idx = i;
        d.is_clobber_all = 1;
        defs[ndefs] = d;
        cur = (uint16_t)ndefs++;
      }
    }
    blk_exit_def[k] = cur;
  }

  /* Prune trivial MemPhis where all predecessors share the exact same exit def. */
  for (unsigned k = 1; k < f->nb; k++) {
    if (blk_entry_def[k] != (uint16_t)(256u + k)) continue;
    uint64_t pm = preds[k];
    if (!pm) continue;
    uint16_t common = 0xFFFFu;
    int same = 1;
    while (pm) {
      unsigned p = (unsigned)__builtin_ctzll(pm);
      pm &= pm - 1u;
      if (common == 0xFFFFu) common = blk_exit_def[p];
      else if (blk_exit_def[p] != common) { same = 0; break; }
    }
    if (same && common != 0xFFFFu && common != (uint16_t)(256u + k)) {
      blk_entry_def[k] = common;
      val_prev_def_off[k] = common;
      for (unsigned d = 1; d < ndefs; d++)
        if (defs[d].blk == k && defs[d].prev == (uint16_t)(256u + k))
          defs[d].prev = common;
    }
  }

  /* Lazy bounded queries for cross-block loads on private or clean-restrict roots.
   * When PGO counts are attached, skip proven-zero cold blocks completely. */
  unsigned folded = 0;
  for (unsigned k = 1; k < f->nb; k++) {
    if (!preds[k]) continue;
    if (f->block_counts && f->block_counts[k] == 0) continue;
    uint16_t cur = val_prev_def_off[k];
    uint64_t local_vset = 0;
    const AirBlock *b = &f->block[k];
    unsigned d_cursor = 1;
    while (d_cursor < ndefs && defs[d_cursor].blk < k) d_cursor++;
    for (unsigned i = b->start; i < b->end && i < f->nv; i++) {
      AirValue *v = &f->v[i];
      if (v->op == AIR_VSET && v->imm < 64u) {
        local_vset |= UINT64_C(1) << v->imm;
      } else if (d_cursor < ndefs && defs[d_cursor].blk == k &&
                 defs[d_cursor].val_idx == i) {
        cur = (uint16_t)d_cursor++;
      } else if (v->op == AIR_LOAD) {
        if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) continue;
        AirAaAccess lacc;
        if (!air_aa_access(facts, f, i, &lacc)) continue;
        /* Only query private frame slots or clean exact restrict param roots. */
        if (!(lacc.frame_private || (lacc.root_clean && lacc.exact))) continue;
        unsigned budget = 16u;
        AirMssaResult res = air_mssa_query(
            f, facts, &lacc, (unsigned)v->aux, v->type, cur, defs, preds,
            blk_exit_def, vset_blocks, local_vset, 0, &budget,NULL);
        if (res.kind == 1) {
          uint64_t norm = aa_extend_const(res.val, lacc.width,
                                          (((unsigned)v->aux >> 4) & 1u) != 0);
          v->op = AIR_IMM;
          v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
          v->imm = norm;
          folded++;
        } else if (res.kind == 2 && res.val < f->nvars) {
          v->op = AIR_VGET;
          v->a = 0; v->b = 0; v->c = 0; v->aux = 0;
          v->imm = res.val;
          f->vars[res.val].uses++;
          folded++;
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
  AirAaEnvOpts aa_opts = air_aa_env_opts();
  unsigned count = aa_opts.no_xblk_rle ? 0u : air_aa_cross_block_slot_rle(f, facts);
  if (!aa_opts.no_mssa) count += air_aa_sparse_mssa_rle(f, facts);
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
        int hit_narrow = 0, hit_copy = 0;
        for (unsigned j = 0; j < navail; j++) {
          const AaLoad *e = &avail[j];
          if (e->width != acc.width) continue;
          int int64_bitcast = 0;
          if (e->narrow_store) {
            if (((unsigned)v->aux & 32u) || air_int_width(v->type) != 64 ||
                air_int_width(e->type) != 64)
              continue;
          } else {
            if (e->type != v->type) {
              /* 8-byte AIR_I64 <-> AIR_U64 stores/loads carry identical 64-bit
               * values; forward via AIR_COPY to preserve the consumer's type. */
              if (e->width == 8u && !((e->aux | (unsigned)v->aux) & 32u) &&
                  air_int_width(e->type) == 64 && air_int_width(v->type) == 64)
                int64_bitcast = 1;
              else
                continue;
            }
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
            hit_copy = int64_bitcast;
            break;
          }
        }
        if (hit != UINT_MAX) {
          if (hit_narrow || hit_copy) {
            unsigned orig_addr = v->a, orig_aux = (unsigned)v->aux;
            v->op = hit_narrow ? ((orig_aux & 16u) ? AIR_SEXT : AIR_ZEXT) : AIR_COPY;
            v->a = hit;
            v->b = 0;
            v->c = 0;
            v->aux = hit_narrow ? (int)acc.width : 0;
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
            if (!v_is_fp && e->value < f->nv && aa_numeric_imm(&f->v[e->value]) &&
                aa_numeric_imm(&f->v[v->b])) {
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
                 v->op == AIR_V128_LOAD && !v->aux && v->type == AIR_SVEC) {
        /* Repeated packed loads in a straight-line arithmetic chain are
         * bit-identical until a possibly aliasing write. Use existing
         * scalar/copy/call invalidation. An unknown pointer only matches
         * an identical address expression and is killed by unknown stores.
         * Do not turn a distant reload into a long-lived vector spill. */
        unsigned width = air_val_vec_bytes(v);
        AirAaAccess acc = {0};
        acc.width = width;
        (void)air_aa_access(facts, f, i, &acc);
        unsigned hit = UINT_MAX;
        for (unsigned j = navail; j-- > 0;) {
          const AaLoad *e = &avail[j];
          if (e->type == AIR_SVEC && e->width == width && !e->aux &&
              e->value < i && i - e->value <= 64 &&
              (e->addr == v->a || air_aa_access_same_location(facts, &e->acc, &acc) ||
               aa_same_addr_expr(f, b, e->addr, v->a, 0))) {
            hit = e->value;
            break;
          }
        }
        if (hit != UINT_MAX) {
          replacement[i] = hit + 1;
          count++;
        } else {
          if (navail == AA_AVAIL_MAX) {
            memmove(avail, avail + 1, (AA_AVAIL_MAX - 1) * sizeof *avail);
            navail--;
          }
          avail[navail++] = (AaLoad){i, v->a, width, 0, AIR_SVEC, acc, 0};
        }
      } else if ((f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) &&
                 (v->op == AIR_V128_LOAD || v->op == AIR_MEMCMP_SMALL)) {
        /* Aligned loads may trap. Leave them at their original positions. */
      } else if ((f->x64_opt_flags & AIR_X64_OPT_VECTOR_AA) &&
                 (v->op == AIR_V128_STORE || v->op == AIR_V128_BIN_RR ||
                  v->op == AIR_V128_BIN_MEM || v->op == AIR_V128_LANE_MEM ||
                  v->op == AIR_V256_LANE_MEM ||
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
        if (!cr) navail = 0;
        else if (!air_aa_call_is_readonly(f, (unsigned)v->aux)) {
          /* Same frame-only call effect as canonical memory availability.
           * Neither escaped frames nor hidden structure returns qualify. */
          if (!cr->sysv_ret_abi && facts && facts->frame_no_escape &&
              air_aa_call_is_frame_readonly(f, (unsigned)v->aux)) {
            unsigned kept = 0;
            for (unsigned j = 0; j < navail; j++)
              if (avail[j].acc.frame.known && avail[j].acc.frame.offset < 0)
                avail[kept++] = avail[j];
            navail = kept;
          } else navail = 0;
        } else if (cr->sysv_ret_abi) {
          unsigned kept = 0;
          for (unsigned j = 0; j < navail; j++)
            if (!aa_call_writes_home(cr, avail[j].acc.frame))
              avail[kept++] = avail[j];
          navail = kept;
        }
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
    int ar = air_mode_arity(v->op, v->aux);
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

  /* #2 Whole-function private-slot bitset DSE (catches intra-block and
   * cross-block dead stores over disjoint private slots with conservative call
   * kills and zero generic alias search). Falls back to per-block overwrite
   * DSE for >64 blocks. */
  unsigned dse_removed = 0;
  if (!aa_opts.no_bitset_dse && facts && facts->frame_no_escape && f->nb <= 64) {
    dse_removed += air_aa_bitset_private_dse(f, facts);
  } else if (!aa_opts.no_bitset_dse && facts && facts->frame_no_escape) {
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
          if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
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
                     aa_dse_unmodeled_read(f, v)) {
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
      if (air_aa_wide_op_raw(f, v, raddr, rw, &nr, &wa, &ww, &hw)) {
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
      /* Fixed-width footprints above are precise. An implicit read such as
       * strlen or movemask that was not described must conservatively keep
       * stores. The established no-escape proof already rules out passing
       * this frame to a call. Transparent raw asm cannot observe it. */
      if (v->op != AIR_CALL && aa_dse_unmodeled_read(f, v))
        overflow = 1;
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

  if (forwarded) *forwarded = count ? count : dse_removed;
  return 1;
}
