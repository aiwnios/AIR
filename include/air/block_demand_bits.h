/* Experimental forward-only block SSA demanded-bit census.  The AIR value
 * IDs are topological inside every block; VSET/VGET are deliberately opaque
 * interfaces to later cross-SSA/phi formation.  This is a reverse DAG walk,
 * not a second IR or iterative solver.  No cross-block value demand is guessed.
 */
#pragma once
#include "block_ir.h"
#include "block_demand_bits_seed.h"

/* Return the demand on one explicit operand; default is full observability.
 * We never weaken traps, calls, addresses, FP, flags, vector or atomic ops.
 * Unvalidated modes deliberately fail closed.  Shift counts are only
 * interpreted when they are ordinary literals in [0,63]; no masked invalid
 * count assumptions are made.  Store narrowing applies only to plain integer
 * scalar accesses, with the original memory address and operation unchanged. */
typedef struct {uint64_t a,b,c;} AirDbReads;
/* One dispatch per value, not one dispatch and width query for each edge.
 * Returning three masks also avoids computing the same carry prefix twice. */
static inline __attribute__((always_inline)) AirDbReads air_db_reads(
    const AirFunction *f,const AirValue *v,int arity,uint64_t d) {
  AirDbReads r={AIR_DB_FULL,AIR_DB_FULL,AIR_DB_FULL};
  if(!arity)return r;
  const AirValue *a=f->v+v->a,*b=arity>=2?f->v+v->b:a;
  int aw=air_db_word(a),bw=arity>=2&&air_db_word(b);
  if(v->op==AIR_STORE){
    if(bw&&air_db_word(v)&&(v->aux==1||v->aux==2||v->aux==4))r.b=air_db_low((unsigned)v->aux*8u);
    return r;
  }
  if(!air_db_word(v))return r;
  switch(v->op){
  case AIR_COPY:case AIR_BNOT:if(aw)r.a=d;break;
  case AIR_ZEXT:case AIR_SEXT:{
    if(!aw||(v->aux!=1&&v->aux!=2&&v->aux!=4))break;
    unsigned n=(unsigned)v->aux*8u;uint64_t low=air_db_low(n);
    r.a=(d&low)|((v->op==AIR_SEXT&&(d&~low))?(UINT64_C(1)<<(n-1)):0);break;
  }
  case AIR_ADD:case AIR_SUB:case AIR_MUL:
    if(aw&&bw)r.a=r.b=air_db_prefix(d);break;
  case AIR_NEG:if(aw)r.a=air_db_prefix(d);break;
  case AIR_AND:case AIR_OR:case AIR_XOR:
    if(!aw||!bw)break;
    r.a=r.b=d;
    if(v->op==AIR_AND){if(air_db_imm(b))r.a&=b->imm;if(air_db_imm(a))r.b&=a->imm;}
    else if(v->op==AIR_OR){if(air_db_imm(b))r.a&=~b->imm;if(air_db_imm(a))r.b&=~a->imm;}
    break;
  case AIR_SELECT:
    if(bw)r.b=d;if(arity==3&&air_db_word(f->v+v->c))r.c=d;break;
  case AIR_SHL:case AIR_SHR:case AIR_SAR:{
    if(!aw||!air_db_imm(b)||b->imm>=64)break;
    unsigned n=(unsigned)b->imm;
    r.a=v->op==AIR_SHL?d>>n:d<<n;
    if(v->op==AIR_SAR&&n&&(d>>(64-n)))r.a|=UINT64_C(1)<<63;
    break;
  }
  default:break;
  }
  return r;
}

typedef struct {unsigned blocks,seeds,ext,mask,removed,oversize;} AirDemandBitsStats;
/* All IDs must belong to this precise block and precede the use (established
 * by air_valid). Calls have extra descriptor operands, exactly as liveness.
 * The allocation is bounded to one block, and reused across seeded blocks.
 * Mode 0 is absent; mode 1 counts but does not mutate; mode 2 applies.
 */
static AirDemandBitsStats air_demand_bits(AirFunction *f,AirAllocation *alloc,int mode) {
  AirDemandBitsStats s={0};uint64_t small[128],*heap=NULL,*dem=small;unsigned cap=128;
  if(!mode||!f->nv||!alloc->last||alloc->cap<f->nv||f->nasms||f->npins||f->x64_gnu_setjmp)return s;
  for(unsigned k=0;k<f->nb;k++){
    AirBlock *b=f->block+k;unsigned n=b->end-b->start;
    if(!n||!alloc->block_flags||k>=alloc->bcap||!(alloc->block_flags[k]&AIR_BLK_HAS_DBIT_SEED))continue;
    if(n>AIR_DB_MAX_BLOCK){s.oversize++;continue;}
    if(n>cap){unsigned need=cap;while(need<n)need*=2;
      uint64_t *p=realloc(heap,(size_t)need*sizeof *p);if(!p)break;heap=p;dem=heap;cap=need;}
    memset(dem,0,(size_t)n*sizeof *dem);
    if(air_exit_has_value(b->exit))dem[b->result-b->start]=AIR_DB_FULL;
#define AIR_DB_MARK(id,mask) (dem[(id)-b->start]|=(mask))
    for(unsigned i=b->end;i-->b->start;){
      const AirValue *v=f->v+i;
      /* Unknown operations remain full roots even if stale liveness says
       * dead; this over-demand is intentional and makes proof independent
       * of allocation freshness after a CFG edit. */
      if(v->op==AIR_CALL){
        const AirCall *c=f->calls+v->aux;
        if(!c->is_short)AIR_DB_MARK(v->a,AIR_DB_FULL);
        for(unsigned j=0;j<c->nargs;j++)AIR_DB_MARK(f->call_args[c->arg_start+j].val,AIR_DB_FULL);
        if(c->has_vargc_val)AIR_DB_MARK(c->vargc_val,AIR_DB_FULL);
        continue;
      }
      int arity=air_mode_arity(v->op, v->aux);if(arity<=0)continue;
      AirDbReads reads=air_db_reads(f,v,arity,dem[i-b->start]);
      if(arity>=1)AIR_DB_MARK(v->a,reads.a);
      if(arity>=2)AIR_DB_MARK(v->b,reads.b);
      if(arity==3)AIR_DB_MARK(v->c,reads.c);
    }
#undef AIR_DB_MARK
    unsigned edits=0,seeds=0;
    /* The backwards proof was performed on the original DAG.  If a rewrite
     * is permitted, its replacement input's demand is unchanged for the bits
     * that matter.  Thus simultaneous remapping preserves the proof. Reuse
     * the now-dead demand slab for relative-ID replacement links. */
    for(unsigned i=b->start;i<b->end;i++){
      unsigned src;uint64_t changed;uint64_t d=dem[i-b->start];
      if(alloc->last[i]&&air_db_seed(f,i,&src,&changed)){
        seeds++;
        if(d&&!(d&changed)){
          if(f->v[i].op==AIR_ZEXT||f->v[i].op==AIR_SEXT)s.ext++;else s.mask++;
          dem[i-b->start]=1+(uint64_t)(src-b->start);edits++;continue;
        }
      }
      dem[i-b->start]=0;
    }
    if(seeds){s.blocks++;s.seeds+=seeds;}
    if(mode!=2||!edits)continue;
    /* Canonicalize aliases in topological order, then remap all direct uses.
     * Calls/exits have full demands so cannot reference a selected seed;
     * keep explicit conservative remapping for maintenance and dead uses. */
#define AIR_DB_REMAP(id) do {uint64_t r=dem[(id)-b->start];if(r)(id)=b->start+(unsigned)(r-1);}while(0)
    for(unsigned i=b->start;i<b->end;i++){
      AirValue *v=f->v+i;uint64_t r=dem[i-b->start];
      if(r){unsigned src=b->start+(unsigned)(r-1);AIR_DB_REMAP(src);dem[i-b->start]=1+(uint64_t)(src-b->start);air_make_nop(v);continue;}
      if(v->op==AIR_CALL){AirCall *c=f->calls+v->aux;if(!c->is_short)AIR_DB_REMAP(v->a);
        for(unsigned j=0;j<c->nargs;j++)AIR_DB_REMAP(f->call_args[c->arg_start+j].val);
        if(c->has_vargc_val)AIR_DB_REMAP(c->vargc_val);continue;}
      int arity=air_mode_arity(v->op, v->aux);
      if(arity>=1)AIR_DB_REMAP(v->a);
      if(arity>=2)AIR_DB_REMAP(v->b);
      if(arity==3)AIR_DB_REMAP(v->c);
    }
    if(air_exit_has_value(b->exit))AIR_DB_REMAP(b->result);
#undef AIR_DB_REMAP
    air_liveness_block(f,alloc,b);s.removed+=edits;
  }
  free(heap);return s;
}
