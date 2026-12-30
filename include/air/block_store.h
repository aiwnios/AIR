/* Per-block value storage with stable value IDs (AirBlockStore).
 *
 * Eliminates O(nv) whole-function memmove() shifts and manual call_args[] /
 * switches[] relocations during mid-end IR edits (LICM, inlining, diamond
 * if-conversion, block merging, compaction, edge splitting, block renumbering).
 *
 * Model:
 *   - Values live in bs->v[0..bs->nv) at stable integer IDs. Existing IDs
 *     never move when blocks grow, shrink, splice, split, or reorder, so
 *     AirValue.{a,b,c}, AirCall.vargc_val, AirCallArg.val, AirBlock.result,
 *     and AirSwitch* need ZERO relocation during editing.
 *   - Each block b owns a dynamic ID array (inline buffer for <= 16 ops so
 *     small blocks incur zero per-block heap allocations, spilling to heap
 *     transparently when larger) plus its terminator metadata.
 *   - air_bstore_commit_to_fn() / air_bstore_commit_ex() linearizes live
 *     blocks back into dense flat AirFunction arrays in ONE O(nv + nb +
 *     ncall_args + nswitches) pass, remapping every operand, call_args row,
 *     switch target, LADDR target, and explicit 2-target AIR_JNZ once.
 *   - All mutations are OOM-safe: allocation failures leave AirBlockStore and
 *     the target AirFunction intact and leak-free on air_bstore_free().
 *
 * Header-only with static inline helpers so consumers across all targets
 * (including -Wall -Wextra -Werror=unused-function hygiene checks) compile
 * cleanly. */
#pragma once

#include "ir.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
  AIR_BSTORE_NONE = UINT32_MAX,
  AIR_BSTORE_INLINE = 16u
};

/* Per-block instruction ID list + terminator metadata.
 * Never holds self-pointers into inline_ids[], so realloc() of bs->blocks[]
 * is always pointer-safe. */
typedef struct {
  uint32_t *heap_ids; /* NULL while stored in inline_ids[] */
  uint32_t len, cap;
  uint32_t inline_ids[AIR_BSTORE_INLINE];
  AirExit exit;
  uint32_t result;       /* stable value ID when air_exit_has_value(exit) */
  uint32_t target;       /* JMP / JNZ(yes) / SWITCH index */
  uint32_t target_false; /* JNZ(no) when flags & AIR_BLOCK_EXPLICIT_FALSE */
  uint8_t flags;         /* AIR_BLOCK_* flags */
  uint8_t dead;          /* 1 = block dropped when compact_blocks != 0 */
  int line;
} AirBlockSlot;

typedef struct {
  AirValue *v;
  uint32_t nv, vcap;
  AirBlockSlot *blocks;
  uint32_t nb, bcap;
  uint32_t *owner; /* stable value ID -> owning block ID, or AIR_BSTORE_NONE */
  uint32_t owner_cap;
  uint8_t compact_nops;   /* 1 = drop unreferenced AIR_NOPs on commit */
  uint8_t compact_blocks; /* 1 = drop dead blocks & renumber targets on commit */
} AirBlockStore;

static inline uint32_t *air_bslot_ids(AirBlockSlot *b) {
  return b->heap_ids ? b->heap_ids : b->inline_ids;
}

static inline const uint32_t *air_bslot_ids_const(const AirBlockSlot *b) {
  return b->heap_ids ? b->heap_ids : b->inline_ids;
}

static inline uint32_t air_bstore_jnz_false(const AirBlockSlot *b, uint32_t k) {
  return (b->flags & AIR_BLOCK_EXPLICIT_FALSE) ? b->target_false : k + 1u;
}

static inline void air_bstore_set_jnz_false(AirBlockSlot *b, uint32_t no) {
  b->target_false = no;
  b->flags |= AIR_BLOCK_EXPLICIT_FALSE;
}

static inline void air_bstore_clear_jnz_false(AirBlockSlot *b) {
  b->target_false = 0;
  b->flags &= (uint8_t)~AIR_BLOCK_EXPLICIT_FALSE;
}

static inline void air_bstore_set_jnz(AirBlockSlot *b, uint32_t cond,
                                      uint32_t yes, uint32_t no) {
  b->exit = AIR_JNZ;
  b->result = cond;
  b->target = yes;
  b->target_false = no;
  b->flags |= AIR_BLOCK_EXPLICIT_FALSE;
}

static inline void air_bstore_init(AirBlockStore *bs) {
  if (!bs) return;
  *bs = (AirBlockStore){0};
}

static inline void air_bstore_free(AirBlockStore *bs) {
  if (!bs) return;
  if (bs->blocks) {
    for (uint32_t k = 0; k < bs->nb; k++)
      free(bs->blocks[k].heap_ids);
    free(bs->blocks);
  }
  free(bs->v);
  free(bs->owner);
  *bs = (AirBlockStore){0};
}

static inline int air_bstore_reserve_vals(AirBlockStore *bs, uint32_t need) {
  if (need > AIR_MAX_VALUES) return 0;
  if (need > bs->vcap) {
    uint32_t nc = bs->vcap ? bs->vcap : 64u;
    while (nc < need) {
      if (nc >= AIR_MAX_VALUES / 2u) { nc = AIR_MAX_VALUES; break; }
      nc *= 2u;
    }
    AirValue *nv = (AirValue *)realloc(bs->v, (size_t)nc * sizeof *nv);
    if (!nv) return 0;
    bs->v = nv;
    bs->vcap = nc;
  }
  if (need > bs->owner_cap) {
    uint32_t nc = bs->owner_cap ? bs->owner_cap : 64u;
    while (nc < need) {
      if (nc >= AIR_MAX_VALUES / 2u) { nc = AIR_MAX_VALUES; break; }
      nc *= 2u;
    }
    uint32_t *no = (uint32_t *)realloc(bs->owner, (size_t)nc * sizeof *no);
    if (!no) return 0;
    bs->owner = no;
    bs->owner_cap = nc;
  }
  return 1;
}

static inline int air_bstore_reserve_blocks(AirBlockStore *bs, uint32_t need) {
  if (need > AIR_MAX_BLOCKS) return 0;
  if (need <= bs->bcap) return 1;
  uint32_t nc = bs->bcap ? bs->bcap : 16u;
  while (nc < need) {
    if (nc >= AIR_MAX_BLOCKS / 2u) { nc = AIR_MAX_BLOCKS; break; }
    nc *= 2u;
  }
  AirBlockSlot *nb = (AirBlockSlot *)realloc(bs->blocks, (size_t)nc * sizeof *nb);
  if (!nb) return 0;
  bs->blocks = nb;
  bs->bcap = nc;
  return 1;
}

static inline int air_bslot_reserve(AirBlockSlot *b, uint32_t need) {
  if (need > AIR_MAX_VALUES) return 0;
  if (need <= b->cap) return 1;
  uint32_t nc = b->cap >= AIR_BSTORE_INLINE ? b->cap : AIR_BSTORE_INLINE;
  while (nc < need) {
    if (nc >= AIR_MAX_VALUES / 2u) { nc = AIR_MAX_VALUES; break; }
    nc *= 2u;
  }
  if (!b->heap_ids) {
    uint32_t *p = (uint32_t *)malloc((size_t)nc * sizeof *p);
    if (!p) return 0;
    if (b->len) memcpy(p, b->inline_ids, (size_t)b->len * sizeof *p);
    b->heap_ids = p;
    b->cap = nc;
    return 1;
  }
  uint32_t *p = (uint32_t *)realloc(b->heap_ids, (size_t)nc * sizeof *p);
  if (!p) return 0;
  b->heap_ids = p;
  b->cap = nc;
  return 1;
}

/* Populate an AirBlockStore from a flat AirFunction in O(nv + nb).
 * Returns 1 on success, 0 on OOM/invalid input (leaving bs clean/zeroed). */
static inline int air_bstore_from_fn(AirBlockStore *bs, const AirFunction *f) {
  if (!bs || !f || !f->nb || !f->block || (f->nv && !f->v) ||
      f->nb > AIR_MAX_BLOCKS || f->nv > AIR_MAX_VALUES)
    return 0;
  air_bstore_init(bs);
  uint32_t vcap = f->nv < 32u ? 64u : (f->nv <= AIR_MAX_VALUES / 2u ? f->nv * 2u : AIR_MAX_VALUES);
  uint32_t bcap = f->nb < 8u ? 16u : (f->nb <= AIR_MAX_BLOCKS / 2u ? f->nb * 2u : AIR_MAX_BLOCKS);
  if (!air_bstore_reserve_vals(bs, vcap) || !air_bstore_reserve_blocks(bs, bcap)) {
    air_bstore_free(bs);
    return 0;
  }
  if (f->nv) {
    memcpy(bs->v, f->v, (size_t)f->nv * sizeof *bs->v);
    for (uint32_t i = 0; i < f->nv; i++) bs->owner[i] = AIR_BSTORE_NONE;
  }
  bs->nv = f->nv;
  bs->nb = 0;
  for (uint32_t k = 0; k < f->nb; k++) {
    const AirBlock *fb = &f->block[k];
    if (fb->start > fb->end || fb->end > f->nv) {
      air_bstore_free(bs);
      return 0;
    }
    AirBlockSlot *slot = &bs->blocks[k];
    *slot = (AirBlockSlot){
      .heap_ids = NULL,
      .len = 0,
      .cap = AIR_BSTORE_INLINE,
      .exit = fb->exit,
      .result = fb->result,
      .target = fb->target,
      .target_false = fb->target_false,
      .flags = fb->flags,
      .dead = 0,
      .line = fb->line,
    };
    bs->nb = k + 1u;
    uint32_t len = fb->end - fb->start;
    if (len) {
      if (!air_bslot_reserve(slot, len)) {
        air_bstore_free(bs);
        return 0;
      }
      uint32_t *dst = air_bslot_ids(slot);
      for (uint32_t j = 0; j < len; j++) {
        uint32_t id = fb->start + j;
        dst[j] = id;
        bs->owner[id] = k;
      }
      slot->len = len;
    }
  }
  return 1;
}

/* Allocate a new value at a stable ID without attaching it to a block yet.
 * Returns the new stable ID, or AIR_BSTORE_NONE on OOM / value-limit. */
static inline uint32_t air_bstore_alloc_val(AirBlockStore *bs, AirValue val,
                                            uint32_t owner_blk) {
  if (!bs || bs->nv >= AIR_MAX_VALUES) return AIR_BSTORE_NONE;
  if (!air_bstore_reserve_vals(bs, bs->nv + 1u)) return AIR_BSTORE_NONE;
  uint32_t id = bs->nv++;
  bs->v[id] = val;
  bs->owner[id] = owner_blk;
  return id;
}

/* Append an already-allocated value ID to block `blk` in amortized O(1). */
static inline int air_bstore_append_id(AirBlockStore *bs, uint32_t blk, uint32_t id) {
  if (!bs || blk >= bs->nb || id >= bs->nv) return 0;
  AirBlockSlot *slot = &bs->blocks[blk];
  if (!air_bslot_reserve(slot, slot->len + 1u)) return 0;
  air_bslot_ids(slot)[slot->len++] = id;
  bs->owner[id] = blk;
  return 1;
}

/* Allocate and append a new AirValue to block `blk` in amortized O(1).
 * Returns the new stable ID, or AIR_BSTORE_NONE on failure. */
static inline uint32_t air_bstore_append(AirBlockStore *bs, uint32_t blk, AirValue val) {
  if (!bs || blk >= bs->nb || bs->nv >= AIR_MAX_VALUES) return AIR_BSTORE_NONE;
  AirBlockSlot *slot = &bs->blocks[blk];
  if (!air_bslot_reserve(slot, slot->len + 1u)) return AIR_BSTORE_NONE;
  uint32_t id = air_bstore_alloc_val(bs, val, blk);
  if (id == AIR_BSTORE_NONE) return AIR_BSTORE_NONE;
  air_bslot_ids(slot)[slot->len++] = id;
  return id;
}

/* Insert `count` already-allocated value IDs before `pos` in block `blk` in
 * O(block_len + count). Zero relocation of other blocks or call_args[]. */
static inline int air_bstore_insert_ids_before(AirBlockStore *bs, uint32_t blk,
                                               uint32_t pos, const uint32_t *ids,
                                               uint32_t count) {
  if (!bs || blk >= bs->nb) return 0;
  AirBlockSlot *slot = &bs->blocks[blk];
  if (pos > slot->len) return 0;
  if (!count) return 1;
  if (count > AIR_MAX_VALUES - slot->len) return 0;
  if (!air_bslot_reserve(slot, slot->len + count)) return 0;
  uint32_t *dst = air_bslot_ids(slot);
  if (pos < slot->len)
    memmove(dst + pos + count, dst + pos, (size_t)(slot->len - pos) * sizeof *dst);
  memcpy(dst + pos, ids, (size_t)count * sizeof *dst);
  slot->len += count;
  for (uint32_t j = 0; j < count; j++) {
    if (ids[j] < bs->nv) bs->owner[ids[j]] = blk;
  }
  return 1;
}

/* Allocate and insert a new AirValue before `pos` in block `blk` in O(block_len).
 * Returns the new stable ID, or AIR_BSTORE_NONE on failure. */
static inline uint32_t air_bstore_insert_before(AirBlockStore *bs, uint32_t blk,
                                                uint32_t pos, AirValue val) {
  if (!bs || blk >= bs->nb || bs->nv >= AIR_MAX_VALUES) return AIR_BSTORE_NONE;
  AirBlockSlot *slot = &bs->blocks[blk];
  if (pos > slot->len) return AIR_BSTORE_NONE;
  if (!air_bslot_reserve(slot, slot->len + 1u)) return AIR_BSTORE_NONE;
  uint32_t id = air_bstore_alloc_val(bs, val, blk);
  if (id == AIR_BSTORE_NONE) return AIR_BSTORE_NONE;
  uint32_t *dst = air_bslot_ids(slot);
  if (pos < slot->len)
    memmove(dst + pos + 1u, dst + pos, (size_t)(slot->len - pos) * sizeof *dst);
  dst[pos] = id;
  slot->len++;
  return id;
}

/* Remove instruction at index `pos` in block `blk` in O(block_len).
 * Stable IDs of all remaining values are untouched. */
static inline int air_bstore_erase(AirBlockStore *bs, uint32_t blk, uint32_t pos) {
  if (!bs || blk >= bs->nb) return 0;
  AirBlockSlot *slot = &bs->blocks[blk];
  if (pos >= slot->len) return 0;
  uint32_t *dst = air_bslot_ids(slot);
  uint32_t id = dst[pos];
  if (id < bs->nv) bs->owner[id] = AIR_BSTORE_NONE;
  if (pos + 1u < slot->len)
    memmove(dst + pos, dst + pos + 1u, (size_t)(slot->len - pos - 1u) * sizeof *dst);
  slot->len--;
  return 1;
}

/* Remove instruction with stable value ID `id` from block `blk`. */
static inline int air_bstore_erase_id(AirBlockStore *bs, uint32_t blk, uint32_t id) {
  if (!bs || blk >= bs->nb) return 0;
  AirBlockSlot *slot = &bs->blocks[blk];
  const uint32_t *ids = air_bslot_ids_const(slot);
  for (uint32_t i = 0; i < slot->len; i++) {
    if (ids[i] == id) return air_bstore_erase(bs, blk, i);
  }
  return 0;
}

/* Replace the AirValue stored at stable ID `id` in O(1). */
static inline int air_bstore_replace_val(AirBlockStore *bs, uint32_t id, AirValue val) {
  if (!bs || id >= bs->nv) return 0;
  bs->v[id] = val;
  return 1;
}

/* Append a new empty block and return its block ID, or AIR_BSTORE_NONE on OOM. */
static inline uint32_t air_bstore_append_block(AirBlockStore *bs, AirExit exit,
                                               uint32_t target, int line) {
  if (!bs || bs->nb >= AIR_MAX_BLOCKS) return AIR_BSTORE_NONE;
  if (!air_bstore_reserve_blocks(bs, bs->nb + 1u)) return AIR_BSTORE_NONE;
  uint32_t id = bs->nb++;
  bs->blocks[id] = (AirBlockSlot){
    .heap_ids = NULL,
    .len = 0,
    .cap = AIR_BSTORE_INLINE,
    .exit = exit,
    .result = 0,
    .target = target,
    .target_false = 0,
    .flags = 0,
    .dead = 0,
    .line = line,
  };
  return id;
}

/* Move all instruction IDs from `src_blk` onto the end of `dst_blk` in
 * O(src_len) with ZERO operand or call_args[] relocation. `src_blk` becomes
 * empty (caller updates terminators). */
static inline int air_bstore_splice_block(AirBlockStore *bs, uint32_t dst_blk,
                                          uint32_t src_blk) {
  if (!bs || dst_blk >= bs->nb || src_blk >= bs->nb || dst_blk == src_blk) return 0;
  AirBlockSlot *dst = &bs->blocks[dst_blk];
  AirBlockSlot *src = &bs->blocks[src_blk];
  if (!src->len) return 1;
  if (src->len > AIR_MAX_VALUES - dst->len) return 0;
  if (!air_bslot_reserve(dst, dst->len + src->len)) return 0;
  uint32_t *d = air_bslot_ids(dst);
  const uint32_t *s = air_bslot_ids_const(src);
  memcpy(d + dst->len, s, (size_t)src->len * sizeof *d);
  for (uint32_t j = 0; j < src->len; j++) {
    if (s[j] < bs->nv) bs->owner[s[j]] = dst_blk;
  }
  dst->len += src->len;
  src->len = 0;
  return 1;
}

/* Empty all instructions from `blk` and reset its terminator to `new_exit`. */
static inline int air_bstore_clear_block(AirBlockStore *bs, uint32_t blk, AirExit new_exit) {
  if (!bs || blk >= bs->nb) return 0;
  AirBlockSlot *slot = &bs->blocks[blk];
  const uint32_t *ids = air_bslot_ids_const(slot);
  for (uint32_t j = 0; j < slot->len; j++) {
    if (ids[j] < bs->nv) bs->owner[ids[j]] = AIR_BSTORE_NONE;
  }
  slot->len = 0;
  slot->exit = new_exit;
  slot->result = 0;
  slot->target = 0;
  slot->target_false = 0;
  slot->flags = 0;
  return 1;
}

/* Mark a block dead (to be dropped on commit when compact_blocks == 1). */
static inline int air_bstore_remove_block(AirBlockStore *bs, uint32_t blk) {
  if (!bs || blk >= bs->nb) return 0;
  if (!air_bstore_clear_block(bs, blk, AIR_TRAP)) return 0;
  bs->blocks[blk].dead = 1;
  return 1;
}

/* Split block `blk` at instruction index `split_pos`:
 *   - `blk` retains ids[0..split_pos) and ends with AIR_JMP -> tail.
 *   - New block `tail` receives ids[split_pos..len) and `blk`'s original
 *     terminator (preserving explicit false target if `blk` ended in JNZ,
 *     and materializing AIR_NEXT as AIR_JMP to `blk + 1` when non-adjacent).
 * Returns `tail` block ID, or AIR_BSTORE_NONE on failure (with `blk` untouched). */
static inline uint32_t air_bstore_split_block(AirBlockStore *bs, uint32_t blk,
                                              uint32_t split_pos) {
  if (!bs || blk >= bs->nb) return AIR_BSTORE_NONE;
  if (split_pos > bs->blocks[blk].len) return AIR_BSTORE_NONE;
  uint32_t tail_id = air_bstore_append_block(bs, AIR_TRAP, 0, bs->blocks[blk].line);
  if (tail_id == AIR_BSTORE_NONE) return AIR_BSTORE_NONE;
  AirBlockSlot *head = &bs->blocks[blk];
  AirBlockSlot *tail = &bs->blocks[tail_id];
  uint32_t move_len = head->len - split_pos;
  if (move_len) {
    if (!air_bslot_reserve(tail, move_len)) {
      bs->nb--;
      return AIR_BSTORE_NONE;
    }
    const uint32_t *hids = air_bslot_ids_const(head);
    uint32_t *tids = air_bslot_ids(tail);
    memcpy(tids, hids + split_pos, (size_t)move_len * sizeof *tids);
    for (uint32_t j = 0; j < move_len; j++) {
      if (tids[j] < bs->nv) bs->owner[tids[j]] = tail_id;
    }
    tail->len = move_len;
    head->len = split_pos;
  }
  tail->exit = head->exit;
  tail->result = head->result;
  tail->target = head->target;
  tail->target_false = head->target_false;
  tail->flags = head->flags;
  /* Preserve original fallthrough semantics since tail sits at tail_id != blk. */
  if (tail->exit == AIR_NEXT) {
    tail->exit = AIR_JMP;
    tail->target = blk + 1u;
  } else if (tail->exit == AIR_JNZ && !(tail->flags & AIR_BLOCK_EXPLICIT_FALSE)) {
    air_bstore_set_jnz_false(tail, blk + 1u);
  }
  head->exit = AIR_JMP;
  head->result = 0;
  head->target = tail_id;
  air_bstore_clear_jnz_false(head);
  return tail_id;
}

/* Split control-flow edge `src -> dst` by inserting an empty bridge block `B`
 * (`AIR_JMP -> dst`, line = src.line) and retargeting the matching arm of `src`.
 * For `AIR_JNZ`, `is_false_arm == 0` splits the taken (`target`) arm and
 * `is_false_arm != 0` splits the false (`target_false`) arm using explicit
 * 2-target AIR_JNZ (no renumbering needed).
 * Returns `B`, or AIR_BSTORE_NONE on invalid edge / OOM. */
static inline uint32_t air_bstore_split_edge(AirBlockStore *bs, uint32_t src,
                                             uint32_t dst, int is_false_arm) {
  if (!bs || src >= bs->nb || dst >= bs->nb) return AIR_BSTORE_NONE;
  const AirBlockSlot *sb = &bs->blocks[src];
  switch (sb->exit) {
  case AIR_JMP:
    if (is_false_arm || sb->target != dst) return AIR_BSTORE_NONE;
    break;
  case AIR_NEXT:
    if (is_false_arm || src + 1u != dst) return AIR_BSTORE_NONE;
    break;
  case AIR_JNZ:
    if (!is_false_arm) {
      if (sb->target != dst) return AIR_BSTORE_NONE;
    } else {
      if (air_bstore_jnz_false(sb, src) != dst) return AIR_BSTORE_NONE;
    }
    break;
  default:
    return AIR_BSTORE_NONE;
  }
  uint32_t bridge = air_bstore_append_block(bs, AIR_JMP, dst, sb->line);
  if (bridge == AIR_BSTORE_NONE) return AIR_BSTORE_NONE;
  AirBlockSlot *from = &bs->blocks[src];
  if (from->exit == AIR_JNZ) {
    if (!is_false_arm) from->target = bridge;
    else air_bstore_set_jnz_false(from, bridge);
  } else {
    from->exit = AIR_JMP;
    from->target = bridge;
  }
  return bridge;
}

/* Linearize `bs` back into flat dense `AirFunction *f` in ONE O(nv + nb +
 * ncall_args + nswitches) pass.
 *
 * Parameters:
 *   - custom_bmap / custom_nb: optional caller-supplied block map
 *     `custom_bmap[old_blk] = new_blk` (or AIR_BSTORE_NONE if dropped),
 *     supporting custom permutations or return-block merging. When NULL,
 *     blocks keep their order (dropping `dead` blocks if bs->compact_blocks).
 *   - out_vmap: optional caller-supplied buffer of size `bs->nv` filled with
 *     `old_stable_id -> new_flat_id` (or AIR_BSTORE_NONE if dropped).
 *
 * Atomic on OOM: if any allocation fails, `f` is left completely untouched.
 * Borrowed literal arrays (`f->vcap == 0` or `f->bcap == 0`) are written
 * in-place when `new_nv <= f->nv` / `new_nb <= f->nb`, and fail cleanly
 * (without freeing caller storage) if growth is needed. */
static inline int air_bstore_commit_ex(AirBlockStore *bs, AirFunction *f,
                                       const uint32_t *custom_bmap,
                                       uint32_t custom_nb,
                                       uint32_t *out_vmap) {
  if (!bs || !f || !bs->nb) return 0;
  uint32_t old_nb = bs->nb;
  uint32_t *bmap_alloc = NULL;
  const uint32_t *bmap = custom_bmap;
  uint32_t new_nb = custom_nb;

  if (!bmap) {
    bmap_alloc = (uint32_t *)malloc((size_t)old_nb * sizeof *bmap_alloc);
    if (!bmap_alloc) return 0;
    new_nb = 0;
    for (uint32_t k = 0; k < old_nb; k++) {
      if (bs->compact_blocks && bs->blocks[k].dead)
        bmap_alloc[k] = AIR_BSTORE_NONE;
      else
        bmap_alloc[k] = new_nb++;
    }
    bmap = bmap_alloc;
  }
  if (!new_nb || new_nb > AIR_MAX_BLOCKS) {
    free(bmap_alloc);
    return 0;
  }

  /* Build inverse order: order[new_k] = canonical old_k emitting block new_k.
   * For merged blocks (two old blocks mapping to the same new_k, e.g. return
   * deduplication), the first live (!dead) old block owns the body. */
  uint32_t *order = (uint32_t *)malloc((size_t)new_nb * sizeof *order);
  if (!order) {
    free(bmap_alloc);
    return 0;
  }
  for (uint32_t nk = 0; nk < new_nb; nk++) order[nk] = AIR_BSTORE_NONE;
  for (uint32_t k = 0; k < old_nb; k++) {
    uint32_t nk = bmap[k];
    if (nk == AIR_BSTORE_NONE) continue;
    if (nk >= new_nb) {
      free(order);
      free(bmap_alloc);
      return 0;
    }
    if (order[nk] == AIR_BSTORE_NONE && !bs->blocks[k].dead)
      order[nk] = k;
  }
  for (uint32_t nk = 0; nk < new_nb; nk++) {
    if (order[nk] == AIR_BSTORE_NONE) {
      free(order);
      free(bmap_alloc);
      return 0;
    }
  }

  /* Count kept values and check literal-array capacity bounds up front. */
  uint8_t *nop_keep = NULL;
  if (bs->compact_nops && bs->nv) {
    nop_keep = (uint8_t *)calloc(bs->nv, 1);
    if (!nop_keep) {
      free(order);
      free(bmap_alloc);
      return 0;
    }
    for (uint32_t nk = 0; nk < new_nb; nk++) {
      const AirBlockSlot *sb = &bs->blocks[order[nk]];
      if (air_exit_has_value(sb->exit) && sb->result < bs->nv)
        nop_keep[sb->result] = 1;
      const uint32_t *ids = air_bslot_ids_const(sb);
      for (uint32_t j = 0; j < sb->len; j++) {
        uint32_t id = ids[j];
        if (id >= bs->nv) continue;
        const AirValue *v = &bs->v[id];
        if (v->op == AIR_NOP) continue;
        int ar = air_arity(v->op);
        if (ar >= 1 && v->a < bs->nv) nop_keep[v->a] = 1;
        if (ar >= 2 && v->b < bs->nv) nop_keep[v->b] = 1;
        if (ar == 3 && v->c < bs->nv) nop_keep[v->c] = 1;
        if (v->op == AIR_CALL && f->calls && (unsigned)v->aux < f->ncalls) {
          const AirCall *c = &f->calls[v->aux];
          if (!c->is_short && v->a < bs->nv) nop_keep[v->a] = 1;
          if (c->has_vargc_val && c->vargc_val < bs->nv) nop_keep[c->vargc_val] = 1;
          for (unsigned a = 0; a < c->nargs; a++) {
            unsigned av = f->call_args[c->arg_start + a].val;
            if (av < bs->nv) nop_keep[av] = 1;
          }
        }
      }
    }
  }

  uint32_t new_nv = 0;
  for (uint32_t nk = 0; nk < new_nb; nk++) {
    const AirBlockSlot *sb = &bs->blocks[order[nk]];
    const uint32_t *ids = air_bslot_ids_const(sb);
    for (uint32_t j = 0; j < sb->len; j++) {
      uint32_t id = ids[j];
      if (id >= bs->nv) {
        free(nop_keep);
        free(order);
        free(bmap_alloc);
        return 0;
      }
      if (nop_keep && bs->v[id].op == AIR_NOP && !nop_keep[id]) continue;
      if (new_nv >= AIR_MAX_VALUES) {
        free(nop_keep);
        free(order);
        free(bmap_alloc);
        return 0;
      }
      new_nv++;
    }
  }

  /* Even unused call descriptors must point at a valid value ID (< new_nv). */
  if (!new_nv && (f->ncall_args || f->ncalls)) {
    free(nop_keep);
    free(order);
    free(bmap_alloc);
    return 0;
  }
  /* Borrowed literal arrays (cap == 0) cannot be grown or freed. */
  if ((!f->vcap && new_nv > f->nv) || (!f->bcap && new_nb > f->nb)) {
    free(nop_keep);
    free(order);
    free(bmap_alloc);
    return 0;
  }

  uint32_t *vmap = (uint32_t *)malloc((bs->nv ? (size_t)bs->nv : 1u) * sizeof *vmap);
  AirValue *new_v = new_nv ? (AirValue *)malloc((size_t)new_nv * sizeof *new_v) : NULL;
  AirBlock *new_blk = (AirBlock *)malloc((size_t)new_nb * sizeof *new_blk);
  if (!vmap || (new_nv && !new_v) || !new_blk) {
    free(vmap);
    free(new_v);
    free(new_blk);
    free(nop_keep);
    free(order);
    free(bmap_alloc);
    return 0;
  }
  for (uint32_t i = 0; i < bs->nv; i++) vmap[i] = AIR_BSTORE_NONE;

  /* Pass 1: assign dense flat IDs and emit raw AirValues in block order. */
  uint32_t cur = 0;
  for (uint32_t nk = 0; nk < new_nb; nk++) {
    uint32_t ok_idx = order[nk];
    const AirBlockSlot *sb = &bs->blocks[ok_idx];
    const uint32_t *ids = air_bslot_ids_const(sb);
    uint32_t bstart = cur;
    for (uint32_t j = 0; j < sb->len; j++) {
      uint32_t id = ids[j];
      if (nop_keep && bs->v[id].op == AIR_NOP && !nop_keep[id]) continue;
      vmap[id] = cur;
      new_v[cur++] = bs->v[id];
    }
    AirBlock nbk = {
      .start = bstart,
      .end = cur,
      .result = sb->result,
      .target = sb->target,
      .exit = sb->exit,
      .line = sb->line,
      .target_false = sb->target_false,
      .flags = sb->flags,
    };
    if (air_exit_has_value(nbk.exit)) {
      if (nbk.result >= bs->nv || vmap[nbk.result] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      nbk.result = vmap[nbk.result];
    } else {
      nbk.result = 0;
    }
    if (nbk.exit == AIR_JMP) {
      if (nbk.target >= old_nb || bmap[nbk.target] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      nbk.target = bmap[nbk.target];
      air_block_clear_jnz_false(&nbk);
    } else if (nbk.exit == AIR_JNZ) {
      uint32_t orig_ft = air_bstore_jnz_false(sb, ok_idx);
      if (nbk.target >= old_nb || bmap[nbk.target] == AIR_BSTORE_NONE ||
          orig_ft >= old_nb || bmap[orig_ft] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      uint32_t nt = bmap[nbk.target];
      uint32_t nft = bmap[orig_ft];
      nbk.target = nt;
      if ((sb->flags & AIR_BLOCK_EXPLICIT_FALSE) || nft != nk + 1u)
        air_block_set_jnz_false(&nbk, nft);
      else
        air_block_clear_jnz_false(&nbk);
    } else if (nbk.exit == AIR_NEXT) {
      uint32_t orig_next = ok_idx + 1u;
      if (orig_next >= old_nb || bmap[orig_next] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      uint32_t nn = bmap[orig_next];
      if (nn == nk + 1u) {
        nbk.target = 0;
      } else {
        nbk.exit = AIR_JMP;
        nbk.target = nn;
      }
      air_block_clear_jnz_false(&nbk);
    } else {
      air_block_clear_jnz_false(&nbk);
    }
    new_blk[nk] = nbk;
  }

  /* Pass 2: remap all instruction operands and LADDR targets once. */
  for (uint32_t i = 0; i < new_nv; i++) {
    AirValue *v = &new_v[i];
    int ar = air_arity(v->op);
    if (ar >= 1) {
      if (v->a >= bs->nv || vmap[v->a] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      v->a = vmap[v->a];
    }
    if (ar >= 2) {
      if (v->b >= bs->nv || vmap[v->b] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      v->b = vmap[v->b];
    }
    if (ar == 3) {
      if (v->c >= bs->nv || vmap[v->c] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      v->c = vmap[v->c];
    }
    if (v->op == AIR_CALL && f->calls && (unsigned)v->aux < f->ncalls &&
        !f->calls[v->aux].is_short) {
      if (v->a >= bs->nv || vmap[v->a] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      v->a = vmap[v->a];
    }
    if (v->op == AIR_LADDR) {
      unsigned tb = (unsigned)v->aux;
      if (tb >= old_nb || bmap[tb] == AIR_BSTORE_NONE) {
        free(vmap); free(new_v); free(new_blk);
        free(nop_keep); free(order); free(bmap_alloc);
        return 0;
      }
      v->aux = (int)bmap[tb];
    }
  }

  /* Commit point — no fallible allocations remain below this line. */
  /* Remap each physical call_args[], calls[].vargc_val, switches[], and
   * switch_cases[] row ONCE (safe even when descriptors share rows). */
  for (unsigned j = 0; j < f->ncall_args; j++) {
    uint32_t old_val = f->call_args[j].val;
    if (old_val < bs->nv)
      f->call_args[j].val = vmap[old_val] != AIR_BSTORE_NONE ? vmap[old_val] : 0u;
  }
  for (unsigned j = 0; j < f->ncalls; j++) {
    if (f->calls[j].has_vargc_val && f->calls[j].vargc_val < bs->nv) {
      uint32_t mv = vmap[f->calls[j].vargc_val];
      f->calls[j].vargc_val = mv != AIR_BSTORE_NONE ? mv : 0u;
    }
  }
  for (unsigned s = 0; s < f->nswitches; s++) {
    unsigned *t = &f->switches[s].default_block;
    *t = (*t < old_nb && bmap[*t] != AIR_BSTORE_NONE) ? bmap[*t] : 0u;
  }
  for (unsigned s = 0; s < f->nswitch_cases; s++) {
    unsigned *t = &f->switch_cases[s].block;
    *t = (*t < old_nb && bmap[*t] != AIR_BSTORE_NONE) ? bmap[*t] : 0u;
  }

  /* Copy in-place if f's existing buffer fits (also preserves AIR_LITERAL
   * borrowed stack arrays and pre-reserved capacities); otherwise swap in. */
  if (!f->vcap || new_nv <= f->vcap) {
    if (new_nv) memcpy(f->v, new_v, (size_t)new_nv * sizeof *new_v);
    free(new_v);
  } else {
    free(f->v);
    f->v = new_v;
    f->vcap = new_nv;
  }
  f->nv = new_nv;

  if (!f->bcap || new_nb <= f->bcap) {
    memcpy(f->block, new_blk, (size_t)new_nb * sizeof *new_blk);
    free(new_blk);
  } else {
    free(f->block);
    f->block = new_blk;
    f->bcap = new_nb;
  }
  f->nb = new_nb;

  if (out_vmap && bs->nv)
    memcpy(out_vmap, vmap, (size_t)bs->nv * sizeof *vmap);

  free(vmap);
  free(nop_keep);
  free(order);
  free(bmap_alloc);
  return 1;
}

static inline int air_bstore_commit_to_fn(AirBlockStore *bs, AirFunction *f) {
  return air_bstore_commit_ex(bs, f, NULL, 0, NULL);
}
