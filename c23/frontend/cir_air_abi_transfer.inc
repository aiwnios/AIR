/* A C ABI value may have two eightbyte SSA lanes, but its transport object
 * is lowered to a private 16-byte address, often (frame+15)&-16. Preserve
 * the original lanes instead of spilling and reloading them. Match only
 * compiler-allocated roots, with no mutable or exposed aliases. */
static bool abi_transfer_body(const AirFunction *f){
  for(unsigned i=0;i<f->nv;i++)switch(f->v[i].op){
  case AIR_NOP:case AIR_IMM:case AIR_ARG:case AIR_FRAME_ADDR:case AIR_COPY:
  case AIR_ADD:case AIR_SUB:case AIR_MUL:case AIR_AND:case AIR_OR:case AIR_XOR:
  case AIR_SHL:case AIR_SHR:case AIR_SAR:case AIR_ICMP:case AIR_SELECT:
  case AIR_SEXT:case AIR_ZEXT:case AIR_BITCAST_F2I:case AIR_BITCAST_I2F:
  case AIR_LOAD:case AIR_STORE:case AIR_V128_LOAD:case AIR_V128_STORE:break;
  case AIR_MEMORY:
    if(!air_memory_is(f->v[i].op,f->v[i].aux,AIR_MEM_COPY_SNAPSHOT))return false;
    break;
  case AIR_CALL:break;
  default:return false;
  }
  return true;
}
static void forward_abi_home(Fn *s,unsigned raw,unsigned root,int limit){
  AirFunction *f=&s->f;uint8_t alias[256]={0},load[256]={0};unsigned store[2]={0};
  if(f->v[raw].op!=AIR_FRAME_ADDR || root>=f->nv)return;
  int64_t lo=(int64_t)f->v[raw].imm;
  alias[root]=1;
  for(unsigned i=0;i<f->nv;i++){
    const AirValue *v=f->v+i;
    if(i==raw)continue;
    if(i>raw&&i<=root)continue; /* exact frame_at alignment recipe */
    if(v->op==AIR_FRAME_ADDR&&(int64_t)v->imm>=lo&&(int64_t)v->imm<limit)return;
    const unsigned ar=(unsigned)air_mode_arity(v->op, v->aux);
    unsigned ids[3]={v->a,v->b,v->c};
    for(unsigned n=0;n<ar;n++){
      unsigned id=ids[n];
      if(id>=i)return;
      if(id>=raw&&id<root&&f->v[id].op!=AIR_IMM)return;
    }
    if(v->op==AIR_CALL){
      const AirCall *c=&f->calls[v->aux];unsigned size=air_x64_result_home_bytes(c->sysv_ret_abi);
      if(c->sysv_ret_abi&&(int64_t)c->sysv_ret_offset<limit&&(int64_t)c->sysv_ret_offset+size>lo)return;
      if(!c->is_short&&((v->a>=raw&&v->a<=root)||alias[v->a]))return;
      if(c->has_vargc_val)return;
      for(unsigned j=0;j<c->nargs;j++){
        unsigned id=f->call_args[c->arg_start+j].val;
        if((id>=raw&&id<=root)||alias[id])return;
      }
    }
    unsigned a=ar>0?alias[v->a]:0,b=ar>1?alias[v->b]:0;
    if(ar==3&&alias[v->c])return;
    if(!a&&!b)continue;
    if(v->op==AIR_ADD&&((a==1&&!b)||(b==1&&!a))){
      const AirValue *off=f->v+(a?v->b:v->a);
      if(off->op==AIR_IMM&&!off->symbol_kind&&off->imm==8){alias[i]=2;continue;}
    }
    if(!a||b||v->flags||v->imm||(v->aux!=8&&v->aux!=40))return;
    unsigned lane=a-1;
    if(v->op==AIR_STORE&&!store[lane]){
      AirType t=f->v[v->b].type;
      if(t!=(v->aux==40?AIR_F64:AIR_U64))return;
      store[lane]=i+1;
    }else if(v->op==AIR_LOAD&&store[lane]&&v->type==(v->aux==40?AIR_F64:AIR_U64)){
      load[i]=(uint8_t)a;
    }else return;
  }
  unsigned ret=f->block[0].result;
  if((ret>=raw&&ret<=root)||alias[ret]||!store[0]||!store[1])return;
  unsigned hits=0;
  for(unsigned i=0;i<f->nv;i++)if(load[i]){
    unsigned val=f->v[store[load[i]-1]-1].b;AirType t=f->v[val].type,u=f->v[i].type;
    AirOp op=t==u?AIR_COPY:t==AIR_F64?AIR_BITCAST_F2I:AIR_BITCAST_I2F;
    f->v[i]=(AirValue){.op=op,.type=u,.a=val,.line=f->v[i].line};hits++;
  }
  if(hits)for(unsigned j=0;j<2;j++)f->v[store[j]-1]=(AirValue){.op=AIR_NOP,.type=AIR_U64};
}
static void forward_abi_transfers(Fn *s){
  AirFunction *f=&s->f;
  if(!s->nabi_homes||f->nb!=1||f->nv>256||f->block[0].exit!=AIR_RET||
     (!f->ncalls&&!f->sysv_ret_abi)||f->nasms||f->npins||f->nvars||s->has_frame_address||
     f->has_setjmp||f->x64_gnu_setjmp||f->x64_realign_rsp||f->bc_fail_fn||!abi_transfer_body(f))return;
  for(unsigned j=0;j<s->nabi_homes;j++)
    forward_abi_home(s,s->abi_homes[j].raw,s->abi_homes[j].root,s->abi_homes[j].limit);
}
