/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#ifndef AIR_REWRITE_FRAME_RELOAD_H
#define AIR_REWRITE_FRAME_RELOAD_H

/* The host already matched offset, width and type on a real cached LOAD
 * in this block and maintained effect/alias validity. Store-forwarding
 * wildcard entries are separate; this proves no frame ownership. A
 * 4-byte pair must also be the draft's zero-extending U32-to-U64 loads;
 * every other exact width keeps the incumbent policy. */
static inline int air_rule_frame_cached_load_available(
    unsigned prior_mode, unsigned mode, unsigned width,
    int prior_zero_extended, int zero_extended, unsigned distance) {
  return prior_mode == mode && distance <= 16u &&
         (width != 4u || (prior_zero_extended && zero_extended));
}

/* private_frame_zext32_loads: the ordered pair are two ordinary
 * 4-byte AIR_U64 loads of the same fully contained, 4-byte
 * aligned private frame interval, zero-extended from 32 bits. The
 * frame may not escape: a derived address, a call argument, a stored or a
 * returned frame address fails closed. */
static inline int air_rule_frame_private_load_pair(
    const AirFunction *f, unsigned earlier, unsigned later, int64_t *offset) {
  if (!f || !offset || earlier >= later || later >= f->nv)
    return 0;
  const AirValue *first = &f->v[earlier], *second = &f->v[later];
  if (first->op != AIR_LOAD || second->op != AIR_LOAD ||
      first->type != AIR_U64 || second->type != AIR_U64 ||
      first->aux != 4u || second->aux != 4u)
    return 0;
  const AirValue *left = &f->v[first->a], *right = &f->v[second->a];
  if (left->op != AIR_FRAME_ADDR || right->op != AIR_FRAME_ADDR ||
      left->imm != right->imm || left->aux || right->aux)
    return 0;
  int64_t off = (int64_t)left->imm;
  if (off > -4 || off < -(int64_t)f->frame_size ||
      (off & 3))
    return 0;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    int arity = air_mode_arity(v->op, v->aux);
    if (arity >= 1 && f->v[v->a].op == AIR_FRAME_ADDR &&
        v->op != AIR_LOAD && v->op != AIR_STORE)
      return 0;
    if (arity >= 2 && f->v[v->b].op == AIR_FRAME_ADDR) return 0;
    if (arity == 3 && f->v[v->c].op == AIR_FRAME_ADDR) return 0;
    if (v->op == AIR_CALL) {
      const AirCall *call = &f->calls[v->aux];
      if ((!call->is_short && f->v[v->a].op == AIR_FRAME_ADDR) ||
          (call->has_vargc_val && f->v[call->vargc_val].op == AIR_FRAME_ADDR))
        return 0;
      for (unsigned j = 0; j < call->nargs; j++)
        if (f->v[f->call_args[call->arg_start + j].val].op == AIR_FRAME_ADDR)
          return 0;
    }
  }
  for (unsigned k = 0; k < f->nb; k++)
    if (air_exit_has_value(f->block[k].exit) &&
        f->v[f->block[k].result].op == AIR_FRAME_ADDR)
      return 0;
  *offset = off;
  return 1;
}

/* private_frame_exact_store_load / same_block_forward_available: the
 * later load reads exactly the width and type an earlier store wrote to the
 * same aligned private frame slot, and no intervening write, volatile or
 * opaque operation may change or order against that slot. Reads do not
 * change it. The frame may not escape. */
static inline int air_rule_frame_private_store_load(
    const AirFunction *f, unsigned earlier, unsigned later, int64_t *offset) {
  if (!f || !offset || earlier >= later || later >= f->nv) return 0;
  const AirValue *store = &f->v[earlier], *load = &f->v[later];
  if (store->op != AIR_STORE || load->op != AIR_LOAD) return 0;
  unsigned width = (unsigned)store->aux & 15u;
  /* The load's signed flag is bit-identical at full width; volatile and
   * extension flags are not. */
  if ((width != 1 && width != 2 && width != 4 && width != 8) ||
      (store->aux & ~15) || (load->aux & ~(15 | 16)) ||
      ((unsigned)load->aux & 15u) != width) return 0;
  const AirValue *stored = &f->v[store->b];
  if (load->type != stored->type || air_int_width(load->type) != width * 8)
    return 0;
  const AirValue *left = &f->v[store->a], *right = &f->v[load->a];
  if (left->op != AIR_FRAME_ADDR || right->op != AIR_FRAME_ADDR ||
      left->imm != right->imm || left->aux || right->aux) return 0;
  int64_t off = (int64_t)left->imm;
  if (off > -(int64_t)width || off < -(int64_t)f->frame_size ||
      (off & (int64_t)(width - 1))) return 0;
  for (unsigned i = earlier + 1; i < later; i++) {
    const AirValue *v = &f->v[i];
    int arity = air_mode_arity(v->op, v->aux);
    if (arity >= 1 && f->v[v->a].op == AIR_FRAME_ADDR &&
        v->op != AIR_LOAD && v->op != AIR_STORE)
      return 0;
    if (arity >= 2 && f->v[v->b].op == AIR_FRAME_ADDR) return 0;
    if (arity == 3 && f->v[v->c].op == AIR_FRAME_ADDR) return 0;
    if (v->op == AIR_CALL) {
      const AirCall *call = &f->calls[v->aux];
      if ((!call->is_short && f->v[v->a].op == AIR_FRAME_ADDR) ||
          (call->has_vargc_val && f->v[call->vargc_val].op == AIR_FRAME_ADDR))
        return 0;
      for (unsigned j = 0; j < call->nargs; j++)
        if (f->v[f->call_args[call->arg_start + j].val].op == AIR_FRAME_ADDR)
          return 0;
    }
  }
  for (unsigned j = earlier + 1; j < later; j++) {
    const AirValue *v = &f->v[j];
    if (v->op == AIR_VSET) continue;
    if (v->op == AIR_STORE || v->op == AIR_ATOMIC_RMW) {
      const AirValue *base = v->op == AIR_STORE ? &f->v[v->a] : 0;
      unsigned access = (unsigned)v->aux & 15u;
      if (!base || base->op != AIR_FRAME_ADDR ||
          (access != 1 && access != 2 && access != 4 && access != 8) ||
          air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
        return 0;
      int64_t voff = (int64_t)base->imm;
      if (!(voff + (int64_t)access <= off || off + (int64_t)width <= voff))
        return 0;
      continue;
    }
    if (v->op == AIR_LOAD) {
      if (air_mem_is_volatile(v) || air_mem_has_unknown_mode(v)) return 0;
      continue;
    }
    if (!air_edge_pure(v->op)) return 0;
  }
  *offset = off;
  return 1;
}

/* Effect-ordering predicate for private non-escaping frame reload entries.
 * An unrelated volatile access cannot alias a proven private frame slot, so
 * its cache entry survives. Calls, inline asm, fences, unknown memory modes,
 * and overlapping stores or volatile accesses still invalidate. */
static inline int air_rule_frame_effect_preserves_entry(
    int entry_is_private_frame, int access_is_frame_range,
    int access_overlaps_entry, int access_is_store,
    int access_is_volatile, int access_has_unknown_mode,
    int is_call_or_barrier) {
  if (is_call_or_barrier || access_has_unknown_mode) return 0;
  if (!access_is_frame_range)
    return entry_is_private_frame && access_is_volatile ? 1 : 0;
  if (access_overlaps_entry && (access_is_store || access_is_volatile))
    return 0;
  return 1;
}

#endif
