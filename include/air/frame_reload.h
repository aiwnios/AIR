/* Included by block_ir.h. These facts apply only to native, private frame
 * bytes. No conclusions are drawn about heap pointers or incoming homes. */
#pragma once

enum { AIR_RELOAD_SLOTS = 8, AIR_RELOAD_DISTANCE = 16 };

typedef struct {
  int64_t offset;
  unsigned id;
  unsigned aux;
  AirType type;
} AirReloadEntry;

typedef struct {
  AirReloadEntry entries[AIR_RELOAD_SLOTS];
  unsigned count, next;
} AirReloadCache;

static int air_reload_private_frame(const AirFunction *f) {
  if (f->frame_size <= 0 || f->nasms || f->npins || f->bc_fail_fn) return 0;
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
    if ((b->exit==AIR_RET || b->exit==AIR_JMPI || b->exit==AIR_JNZ) &&
        f->v[b->result].op==AIR_FRAME_ADDR) return 0;
  }
  return 1;
}

static unsigned air_reload_range(const AirFunction *f, const AirValue *v,
                                 int64_t *offset) {
  const AirValue *base=&f->v[v->a];
  unsigned width=v->aux&15u;
  if (base->op!=AIR_FRAME_ADDR || (width!=1 && width!=2 && width!=4 && width!=8))
    return 0;
  int64_t off=(int64_t)base->imm;
  if (off<-(int64_t)f->frame_size || off>-(int64_t)width) return 0;
  *offset=off;
  return width;
}

/* Return the earlier load on a hit. It has already executed and dominates
 * the second load within the block, so there is no speculative memory read. */
static unsigned air_reload_step(AirReloadCache *cache, const AirFunction *f,
                                unsigned i) {
  const AirValue *v=&f->v[i];
  int64_t off;
  if (v->op==AIR_LOAD) {
    if (!air_int_width(v->type) || !air_reload_range(f,v,&off)) return i;
    for (unsigned j=0;j<cache->count;j++) {
      const AirReloadEntry *entry=&cache->entries[j];
      if (entry->offset==off && entry->aux==(unsigned)v->aux &&
          entry->type==v->type && i-entry->id<=AIR_RELOAD_DISTANCE)
        return entry->id;
    }
    unsigned j=cache->count<AIR_RELOAD_SLOTS?cache->count++:cache->next;
    cache->next=(j+1)%AIR_RELOAD_SLOTS;
    cache->entries[j]=(AirReloadEntry){off,i,(unsigned)v->aux,v->type};
  } else if (cache->count && v->op==AIR_STORE) {
    unsigned width=air_reload_range(f,v,&off);
    if (!width) {
      cache->count=0;
    } else {
      unsigned kept=0;
      for (unsigned j=0;j<cache->count;j++) {
        AirReloadEntry entry=cache->entries[j];
        unsigned len=entry.aux&15u;
        if (off+width<=entry.offset || entry.offset+len<=off)
          cache->entries[kept++]=entry;
      }
      cache->count=kept;
      cache->next=0;
    }
  } else if (cache->count && v->op!=AIR_VSET && air_has_side_effect(v->op)) {
    cache->count=0;
  }
  return i;
}
