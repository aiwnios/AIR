/* Internal demanded-bit seed definition, shared by liveness summary and
 * late proof. Only native experimental builds instantiate it. */
#pragma once
#define AIR_DB_FULL UINT64_MAX
#define AIR_DB_MAX_BLOCK 65536u
static inline int air_db_word(const AirValue *v) {
  return v->type==AIR_U64||v->type==AIR_I64;
}
static inline int air_db_imm(const AirValue *v) {
  return v->op==AIR_IMM && v->symbol_kind==AIR_SYMBOL_NONE && air_db_word(v);
}
static inline uint64_t air_db_low(unsigned bits) {
  return bits==64 ? AIR_DB_FULL : (UINT64_C(1)<<bits)-1;
}
/* The lower operands of a wraparound sum/product/subtraction can contribute
 * a carry to any demanded output bit, never the reverse. */
static inline uint64_t air_db_prefix(uint64_t d) {
  d|=d>>1; d|=d>>2; d|=d>>4; d|=d>>8; d|=d>>16; d|=d>>32; return d;
}
/* A candidate replaces one pure instruction with an already available exact
 * same-type input. 'changed' denotes bits that can differ, conservatively.
 * Do not interpret symbolic IMMs as integer masks. */
static inline int air_db_seed(const AirFunction *f,unsigned i,unsigned *src,uint64_t *changed) {
  const AirValue *v=f->v+i;
  if(v->op==AIR_ZEXT||v->op==AIR_SEXT){
    if(!air_db_word(v))return 0;
    if(v->aux!=1&&v->aux!=2&&v->aux!=4)return 0;
    *src=v->a;*changed=~air_db_low((unsigned)v->aux*8u);
  }else if(v->op==AIR_AND||v->op==AIR_OR||v->op==AIR_XOR){
    if(!air_db_word(v))return 0;
    const AirValue *r=f->v+v->b;
    *src=v->a;
    if(!air_db_imm(r)){r=f->v+v->a;*src=v->b;}
    if(!air_db_imm(r))return 0;
    *changed=v->op==AIR_AND?~r->imm:r->imm;
  }else return 0;
  return *changed && f->v[*src].type==v->type && f->v[*src].symbol_kind==AIR_SYMBOL_NONE;
}

/* Cached per-process experimental policy; initialization in x64 entry.
 * Mode 0 disables analysis; 1 census; 2 apply; 3 apply with traces.
 * Only a relaxed load per block dispatches to a specialized liveness worker.
 */
static int air_db_policy;
