/* Native source-CIR proof for one exact signed scalar cell. This uses the
 * actual CIR block and definition identities, not the source's loop syntax. */
static bool cir_loop_home(const CirFn *f,CirId home){
  const CirBlock *b=&f->blocks[0];
  for(size_t k=0;k+1<b->len;k++){
    const CirInst *i=&b->inst[k];
    if(i->id==home&&i->op==CIR_LOCAL&&i->type.kind==CIR_PTR&&!i->type.flags&&i->imm==8&&i->hi==8)
      return true;
  }
  return false;
}

static void cir_loop_stage(const CirFn *f,AirCirLoopSlot *p){
  if(f->len!=AIR_CIR_LOOP_PARTS||f->nparams>6||f->variadic||f->ms_abi||f->has_alloca||
     f->gnu_setjmp||!cir_shared_i64(f->result))return;
  for(unsigned a=0;a<f->nparams;a++)if(!cir_shared_i64(f->params[a]))return;
  uint32_t start[AIR_CIR_LOOP_PARTS],order=1;
  const CirInst *term[AIR_CIR_LOOP_PARTS];
  for(unsigned j=0;j<AIR_CIR_LOOP_PARTS;j++){
    const CirBlock *b=&f->blocks[j];
    if(!b->len||b->len>64||order+b->len>65)return;
    start[j]=order;order+=(uint32_t)b->len;
    term[j]=&b->inst[b->len-1];
  }
  if(term[0]->op!=CIR_JUMP||term[0]->yes<2||term[0]->yes>AIR_CIR_LOOP_PARTS)return;
  unsigned test=term[0]->yes-1;
  if(term[test]->op!=CIR_BRANCH)return;
  unsigned a=term[test]->yes,b=term[test]->no;
  if(a<2||a>AIR_CIR_LOOP_PARTS||b<2||b>AIR_CIR_LOOP_PARTS||a==b||a==test+1||b==test+1)return;
  a--;b--;
  unsigned body=term[a]->op==CIR_JUMP?a:b, out=body==a?b:a;
  if(term[body]->op!=CIR_JUMP||term[body]->yes!=test+1||term[out]->op!=CIR_RETURN)return;
  unsigned map[AIR_CIR_LOOP_PARTS]={0};
  map[test]=AIR_CIR_LOOP_TEST;map[body]=AIR_CIR_LOOP_BODY;map[out]=AIR_CIR_LOOP_OUT;
  for(unsigned j=0;j<AIR_CIR_LOOP_PARTS;j++){
    unsigned role=map[j];
    p->part[role]=(AirCirLoopPart){.first=start[j],.last=start[j]+(uint32_t)f->blocks[j].len-1};
    if(term[j]->op!=CIR_RETURN){
      p->part[role].nsucc=term[j]->op==CIR_BRANCH?2:1;
      p->part[role].succ[0]=(uint8_t)map[term[j]->yes-1];
      if(term[j]->op==CIR_BRANCH)p->part[role].succ[1]=(uint8_t)map[term[j]->no-1];
    }
  }
  CirId param_home[6]={0};unsigned param_init[6]={0};
  const CirBlock *entry=&f->blocks[0];
  for(unsigned k=1;k+1<entry->len;k++){
    const CirInst *i=&entry->inst[k],*prev=&entry->inst[k-1];
    if(i->op!=CIR_STORE||prev->op!=CIR_PARAM||prev->id!=i->b)continue;
    if(prev->imm>=f->nparams||!cir_loop_home(f,i->a)||!cir_shared_i64(i->type)||!cir_shared_i64(prev->type))return;
    unsigned arg=(unsigned)prev->imm;
    if(param_home[arg])return;
    for(unsigned n=0;n<f->nparams;n++)if(param_home[n]==i->a)return;
    param_home[arg]=i->a;param_init[arg]=k;
  }
  for(unsigned k=0;k+1<entry->len;k++){
    const CirInst *i=&entry->inst[k];
    if(i->op!=CIR_STORE)continue;
    unsigned n=0;
    while(n<f->nparams&&param_home[n]!=i->a)n++;
    if(n<f->nparams)continue;
    if(p->home||!cir_loop_home(f,i->a))return;
    p->home=i->a;
  }
  if(!p->home)return;
  for(unsigned j=0;j<AIR_CIR_LOOP_PARTS;j++){
    const CirBlock *block=&f->blocks[j];unsigned role=map[j];
    bool dep[64]={0},store=false;
    for(unsigned k=0;k<block->len;k++){
      const CirInst *i=&block->inst[k];
      unsigned pos=start[j]+k,arg=0,def=k;
      while(arg<f->nparams&&param_home[arg]!=i->a)arg++;
      for(unsigned d=0;d<k;d++){
        CirId id=block->inst[d].id;
        if(id&&id==i->b)def=d;
        if(id&&(id==i->a||id==i->b)&&dep[d])dep[k]=true;
      }
      if(i->b==p->home)return;
      for(unsigned n=0;n<f->nparams;n++)if(param_home[n]&&param_home[n]==i->b)return;
      if((i->a==p->home||arg<f->nparams)&&i->op!=CIR_LOAD&&i->op!=CIR_STORE)return;
      switch(i->op){
      case CIR_LOCAL:case CIR_PARAM:
        if(role!=AIR_CIR_LOOP_PRE)return;
        break;
      case CIR_LOAD:
        if(!i->a||!i->id||!cir_shared_i64(i->type))return;
        if(i->a==p->home){
          if(role==AIR_CIR_LOOP_PRE||store||p->nread==AIR_CIR_LOOP_MAX_READS)return;
          p->read[p->nread++]=(AirCirLoopSite){pos,i->id,pos,(uint8_t)role};
          dep[k]=true;
        }else if(arg==f->nparams||(role==AIR_CIR_LOOP_PRE&&k<=param_init[arg]))return;
        break;
      case CIR_STORE:
        if(!i->a||!cir_shared_i64(i->type))return;
        if(i->a==p->home){
          if((role!=AIR_CIR_LOOP_PRE&&role!=AIR_CIR_LOOP_BODY)||store||def==k||
             !cir_shared_i64(block->inst[def].type)||(role==AIR_CIR_LOOP_BODY&&!dep[k]))return;
          p->write[role==AIR_CIR_LOOP_BODY]=(AirCirLoopSite){pos,i->b,start[j]+def,(uint8_t)role};
          store=true;
        }else if(arg==f->nparams||role!=AIR_CIR_LOOP_PRE||k!=param_init[arg])return;
        break;
      case CIR_CONST:case CIR_CAST:case CIR_ADD:case CIR_SUB:case CIR_MUL:
      case CIR_AND:case CIR_OR:case CIR_XOR:case CIR_EQ:case CIR_NE:
      case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
        if(i->type.kind!=CIR_INT||(i->type.flags&&i->type.flags!=(CIR_BOOL|CIR_UNSIGNED)))return;
        break;
      case CIR_BRANCH:case CIR_RETURN:
        if(i!=term[j]||!dep[k])return;
        break;
      case CIR_JUMP:
        if(i!=term[j])return;
        break;
      default:return;
      }
    }
  }
  (void)air_cir_loop_finish(p);
}

static unsigned cir_loop_lower(Fn *s,const CirInst *i,const AirCirLoopSlot *p,
                               AirCirLoopBindings *b,uint32_t pos,unsigned bb){
  AirFunction *f=&s->f;unsigned before=f->nv;
  unsigned id=lower(s,i);
  if(i->op==CIR_LOAD){
    int n=air_cir_loop_site(p,0,i->a,pos,i->id);
    if(n>=0)air_cir_loop_bind_site(b,p,0,(unsigned)n,bb,id,0);
  }else if(i->op==CIR_STORE){
    int n=air_cir_loop_site(p,1,i->a,pos,i->b);
    if(n<0)return id;
    if(b->set_seen&(1u<<n)){b->failed=1;return id;}
    const Value *home=&s->values[p->home];unsigned v;
    if(home->virtual_local){
      if(f->nv==before){b->failed=1;return id;}
      v=f->nv-1;
    }else{
      unsigned val=get(s,i->b);
      v=put(s,AIR_VSET,AIR_I64,val,0,0,b->slot);f->vars[b->slot].uses++;
    }
    air_cir_loop_bind_site(b,p,1,(unsigned)n,bb,v,!home->virtual_local);
  }
  return id;
}
