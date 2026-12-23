/* Included by block_ir.h. Track proven native frame byte ranges within each
 * block. A pointer may escape, but unknown writes and calls kill the cached
 * values. Native lowering gives declared incoming homes their own frame
 * storage too; the ABI's actual incoming stack area is not tracked. */
#pragma once
#include "air_aa.h"

enum { AIR_RELOAD_SLOTS = 8, AIR_RELOAD_DISTANCE = 16 };

typedef struct {
  int64_t offset;
  unsigned value, width, aux;
  AirType type;
  unsigned origin; /* defining value for a store-forward entry */
} AirReloadEntry;

#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#  include <air/rules/rewrite_frame_reload.h>
#else
#  include "bootstrap/rewrite_frame_reload.h"
#endif

typedef struct {
  AirReloadEntry entries[AIR_RELOAD_SLOTS];
  unsigned count, next;
} AirReloadCache;

static int air_reload_frame_enabled(const AirFunction *f) {
  return (f->frame_size > 0 || f->neg_span >= 16) &&
         air_function_asm_memory_transparent(f) && !f->npins && !f->bc_fail_fn;
}

/* Keep the existing reload policy in cyclic functions. Reusing an
 * earlier value lengthens its live range, and extra spills in a hot loop
 * can cost more than the removed load. Every cycle has a backward edge
 * in layout order; indirect jumps are necessarily conservative. */
static int air_reload_may_loop(const AirFunction *f) {
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if (b->exit==AIR_JMPI ||
        ((b->exit==AIR_JMP || b->exit==AIR_JNZ) && b->target<=k)) return 1;
    if (b->exit==AIR_SWITCH) {
      const AirSwitch *sw=&f->switches[b->target];
      if (sw->default_block<=k) return 1;
      for (unsigned i=0;i<sw->count;i++)
        if (f->switch_cases[sw->start+i].block<=k) return 1;
    }
  }
  return 0;
}

static int air_reload_private_frame(const AirFunction *f) {
  if (f->frame_size <= 0 || !air_function_asm_memory_transparent(f) ||
      f->npins || f->bc_fail_fn) return 0;
  unsigned loads=0;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    int arity=air_arity(v->op);
    if (arity>=1 && f->v[v->a].op==AIR_FRAME_ADDR) {
      if (v->op!=AIR_LOAD && v->op!=AIR_STORE) return 0;
      loads+=v->op==AIR_LOAD;
    }
    if (arity>=2 && f->v[v->b].op==AIR_FRAME_ADDR) return 0;
    if (arity==3 && f->v[v->c].op==AIR_FRAME_ADDR) return 0;
    if (v->op==AIR_CALL) {
      const AirCall *call=&f->calls[v->aux];
      if ((!call->is_short && f->v[v->a].op==AIR_FRAME_ADDR) ||
          (call->has_vargc_val && f->v[call->vargc_val].op==AIR_FRAME_ADDR))
        return 0;
      for (unsigned j=0;j<call->nargs;j++)
        if (f->v[f->call_args[call->arg_start+j].val].op==AIR_FRAME_ADDR) return 0;
    }
  }
  if (loads<2) return 0;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if (air_exit_has_value(b->exit) &&
        f->v[b->result].op==AIR_FRAME_ADDR) return 0;
  }
  return 1;
}

/*@ predicate air_valid_reload_width(integer w) = w == 1 || w == 2 || w == 4 || w == 8;
    predicate air_exists_reload_range(AirFunction *f,integer off,integer w,integer extended) =
      (-((integer)f->frame_size) <= off && off + w <= 0) ||
      (extended != 0 && 16 <= off <= f->neg_span &&
       off + w <= (integer)f->neg_span + 8);
*/
/*@ requires \valid_read(f) && \valid_read(v) && \valid(offset);
    requires \valid_read(f->v + v->a);
    requires \separated(offset, f, v, f->v + v->a);
    assigns *offset;
    ensures \result == 0 || \result == ((unsigned)v->aux & 15u);
    ensures \result != 0 <==> f->v[v->a].op == AIR_FRAME_ADDR &&
             air_valid_reload_width((unsigned)v->aux & 15u) &&
             air_exists_reload_range(f,(int64_t)f->v[v->a].imm,((unsigned)v->aux & 15u),extended);
    ensures \result != 0 ==> *offset == (int64_t)f->v[v->a].imm;
    ensures \result == 0 ==> *offset == \old(*offset);
*/
static unsigned air_reload_range(const AirFunction *f, const AirValue *v,
                                 int64_t *offset, int extended) {
  AirFrameRange range;
  if (!air_aa_frame_range(f, v->a, v->aux & 15u, &range)) return 0;
  unsigned width=range.width;
  int64_t off=range.offset;
  int local=off>=-(int64_t)f->frame_size && off<=-(int64_t)width;
  int home=extended && off>=16 && off<=f->neg_span &&
           off+width<=(int64_t)f->neg_span+8;
  if (!local && !home) return 0;
  *offset=off;
  return width;
}

static void air_reload_remember(AirReloadCache *cache, AirReloadEntry entry) {
  unsigned j=cache->count<AIR_RELOAD_SLOTS?cache->count++:cache->next;
  cache->next=(j+1)%AIR_RELOAD_SLOTS;
  cache->entries[j]=entry;
}

/* Return the known SSA value on a hit. The defining load or store has
 * already executed in this block, so no memory access is speculated. */
static unsigned air_reload_step(AirReloadCache *cache, const AirFunction *f,
                                unsigned i, int extended) {
  const AirValue *v=&f->v[i];
  int64_t off;
  if (air_mem_has_unknown_mode(v)) {
    cache->count=0;
    return i;
  }
  if (air_mem_is_volatile(v)) {
    /* An unrelated volatile access cannot alias a private non-escaping
     * frame slot, so only entries that fail the generated effect-ordering
     * predicate are invalidated. The volatile access itself is never cached
     * or forwarded across. */
    if (!cache->count) return i;
    int is_private=air_reload_private_frame(f);
    unsigned width=air_reload_range(f,v,&off,extended);
    int is_store=v->op==AIR_STORE;
    unsigned kept=0;
    for (unsigned j=0;j<cache->count;j++) {
      const AirReloadEntry *entry=&cache->entries[j];
      int entry_private=is_private && entry->offset<0;
      int overlaps=width && air_aa_ranges_overlap(
          (AirFrameRange){off,width,1},
          (AirFrameRange){entry->offset,entry->width,1});
      if (air_rule_frame_effect_preserves_entry(
              entry_private, width!=0, overlaps, is_store, 1, 0, 0))
        cache->entries[kept++]=*entry;
    }
    cache->count=kept;
    if (!kept) cache->next=0;
    return i;
  }
  if (v->op==AIR_LOAD) {
    unsigned width=air_reload_range(f,v,&off,extended);
    if (!width || !air_int_width(v->type)) return i;
    for (unsigned j=0;j<cache->count;j++) {
      const AirReloadEntry *entry=&cache->entries[j];
      if (entry->offset!=off || entry->width!=width || entry->type!=v->type) continue;
      unsigned distance=i-entry->value;
      if (entry->aux==UINT32_MAX) {
        /* Store-to-load forwarding re-proves the exact store/load pair:
           same private slot, width and type, with nothing between that
           could write, order against or escape it. This is not a LOAD
           entry. */
        int64_t pair_offset;
        if (distance<=AIR_RELOAD_DISTANCE &&
            air_rule_frame_private_store_load(f,entry->origin,i,&pair_offset) &&
            pair_offset==off) return entry->value;
      } else if (air_rule_frame_cached_load_available(
                     entry->aux, (unsigned)v->aux, width,
                     entry->type == AIR_U64, v->type == AIR_U64, distance)) {
        /* The 4-byte U64 pair also needs the draft's private-frame
           ownership proof; every other exact width keeps the incumbent
           policy. */
        if (width != 4u) return entry->value;
        int64_t pair_offset;
        if (air_rule_frame_private_load_pair(f, entry->value, i, &pair_offset) &&
            pair_offset == off)
          return entry->value;
      }
    }
    air_reload_remember(cache,(AirReloadEntry){off,i,width,(unsigned)v->aux,v->type,UINT32_MAX});
  } else if (v->op==AIR_STORE) {
    unsigned width=air_reload_range(f,v,&off,extended);
    if (!width) {
      cache->count=0;
    } else {
      unsigned kept=0;
      for (unsigned j=0;j<cache->count;j++) {
        const AirReloadEntry *entry=&cache->entries[j];
        int overlaps=air_aa_ranges_overlap((AirFrameRange){off,width,1},
            (AirFrameRange){entry->offset,entry->width,1});
        if (air_rule_frame_effect_preserves_entry(
                entry->offset<0, 1, overlaps, 1, 0, 0, 0))
          cache->entries[kept++]=*entry;
      }
      cache->count=kept;
      cache->next=0;
      /* With no truncation or extension, both signed and unsigned reads
       * of this type recover exactly the stored bits. */
      const AirValue *value=&f->v[v->b];
      if (extended && !(v->aux&32) && air_int_width(value->type)==width*8 &&
          i-v->b<=AIR_RELOAD_DISTANCE)
        air_reload_remember(cache,(AirReloadEntry){off,v->b,width,UINT32_MAX,value->type,i});
    }
  } else if (cache->count && v->op!=AIR_VSET && air_has_side_effect(v->op) &&
             air_value_memory_barrier(f, v)) {
    if (!air_rule_frame_effect_preserves_entry(0, 0, 0, 0, 0, 0, 1))
      cache->count=0;
  }
  return i;
}
