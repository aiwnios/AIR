/* Native borrowed-RPN proof for one test-before-body loop. Accesses are
 * resolved before exposing a virtual read, but original stores survive. */
typedef struct {
  uint32_t pos,frame;
  uint8_t carried,discarded;
} HolyCLoopValue;

static int holyc_loop_read(AirCirLoopSlot *p,HolyCLoopValue v,unsigned role,bool store){
  if(v.discarded)return -1;
  if(!v.frame)return v.carried;
  if(v.frame!=p->home||role==AIR_CIR_LOOP_PRE||store||p->nread==AIR_CIR_LOOP_MAX_READS)return -1;
  p->read[p->nread++]=(AirCirLoopSite){v.pos,v.pos,v.pos,(uint8_t)role};
  return 1;
}

static void holyc_loop_stage(const CLIrArray *ir,const int *nodes,int n,
                             const CLFuncInfo *info,AirCirLoopSlot *p){
  if(n<12||n>64||info->param_count<0||info->param_count>6)return;
  int head=-1,branch=-1,back=-1,exit=-1,ret=-1;
  const void *head_label=NULL,*exit_label=NULL;
  for(int k=0;k<n;k++){
    const CLFlatNode *nd=CL_IrNode(ir,(uint32_t)nodes[k]);
    const void *label=CL_NODE_MISC(nd);
    if(nd->flags&ICF_LOCK_EXPR)return;
    switch(nd->op){
    case IC_LABEL:
      if(!label)return;
      if(head<0&&k>0){head=k;head_label=label;}
      else if(exit<0&&back>=0&&k==back+1&&label==exit_label)exit=k;
      else if(ret<0||k!=n-1||label==head_label||label==exit_label)return;
      break;
    case IC_GOTO_IF:
      if(head<0||branch>=0||!label||label==head_label||k<=head+1)return;
      branch=k;exit_label=label;
      break;
    case IC_GOTO:
      if(branch<0||back>=0||label!=head_label||k<=branch+1)return;
      back=k;
      break;
    case IC_RET:
      if(exit<0||ret>=0||k<=exit+1)return;
      ret=k;
      break;
    default:if(ret>=0)return;
    }
  }
  if(head<0||branch<0||back<0||exit<0||ret<0)return;
  const int first[AIR_CIR_LOOP_PARTS]={0,head,branch+1,exit};
  const int last[AIR_CIR_LOOP_PARTS]={head-1,branch,back,ret};
  p->part[AIR_CIR_LOOP_PRE]=(AirCirLoopPart){nodes[0],nodes[head-1],1,{AIR_CIR_LOOP_TEST,0}};
  p->part[AIR_CIR_LOOP_TEST]=(AirCirLoopPart){nodes[head],nodes[branch],2,{AIR_CIR_LOOP_OUT,AIR_CIR_LOOP_BODY}};
  p->part[AIR_CIR_LOOP_BODY]=(AirCirLoopPart){nodes[branch+1],nodes[back],1,{AIR_CIR_LOOP_TEST,0}};
  p->part[AIR_CIR_LOOP_OUT]=(AirCirLoopPart){nodes[exit],nodes[ret],0,{0,0}};
  unsigned seen=0,arg_mask=0;
  for(unsigned role=0;role<AIR_CIR_LOOP_PARTS;role++){
    HolyCLoopValue stack[64];unsigned sp=0;bool store=false;
    for(int k=first[role];k<=last[role];k++){
      uint32_t pos=(uint32_t)nodes[k];
      const CLFlatNode *nd=CL_IrNode(ir,pos);
      HolyCLoopValue produced={.pos=pos};
      switch(nd->op){
      case __IC_SET_FRAME_SIZE:
        if(role!=AIR_CIR_LOOP_PRE||sp||seen++)return;
        continue;
      case IC_NOP:case IC_LABEL:continue;
      case __IC_ARG:{
        if(role!=AIR_CIR_LOOP_PRE||sp!=1||nd->integer>=(uint64_t)info->param_count)return;
        unsigned arg=(unsigned)nd->integer;
        const CLFlatNode *d=CL_IrNode(ir,stack[--sp].pos);
        if(d->op!=IC_BASE_PTR||d->raw!=RT_I64i||(int64_t)d->integer!=-16-8*(int64_t)arg||
           (arg_mask&(1u<<arg)))return;
        arg_mask|=1u<<arg;
        continue;
      }
      case IC_BASE_PTR:{
        int64_t off=(int64_t)nd->integer;
        if(nd->raw!=RT_I64i||!off||off%8||off<-56||off>65536||off>info->frame_size||
           (nd->length&~127)==0x544c0000)return;
        if(off>0)produced.frame=(uint32_t)off;
        else{
          if(off>-16)return;
          unsigned a=(unsigned)((-off-16)/8);
          bool initializing=k+1<n&&CL_IrNode(ir,(uint32_t)nodes[k+1])->op==__IC_ARG;
          if(a>=6||(!initializing&&!(arg_mask&(1u<<a))))return;
        }
        break;
      }
      case IC_EQ:{
        if((role!=AIR_CIR_LOOP_PRE&&role!=AIR_CIR_LOOP_BODY)||store||sp!=2||!stack[0].frame||
           CL_IrNode(ir,stack[1].pos)->raw!=RT_I64i)return;
        int dep=holyc_loop_read(p,stack[1],role,store);
        if(dep<0||(role==AIR_CIR_LOOP_BODY&&!dep))return;
        if(role==AIR_CIR_LOOP_PRE)p->home=stack[0].frame;
        else if(p->home!=stack[0].frame)return;
        p->write[role==AIR_CIR_LOOP_BODY]=(AirCirLoopSite){pos,stack[1].pos,stack[1].pos,(uint8_t)role};
        store=true;produced.discarded=1;
        break;
      }
      case IC_GOTO_IF:case IC_RET:
        if(role!=(nd->op==IC_RET?AIR_CIR_LOOP_OUT:AIR_CIR_LOOP_TEST)||k!=last[role]||sp!=1||
           (nd->op==IC_RET&&nd->raw!=RT_I64i)||holyc_loop_read(p,stack[0],role,store)!=1)return;
        sp=0;
        continue;
      case IC_GOTO:
        if(role!=AIR_CIR_LOOP_BODY||k!=last[role])return;
        continue;
      case IC_I64:case IC_TO_I64:case IC_LNOT:
      case IC_ADD:case IC_SUB:case IC_MUL:case IC_AND:case IC_OR:case IC_XOR:
      case IC_LT:case IC_LE:case IC_GT:case IC_GE:case IC_EQ_EQ:case IC_NE:
        if(nd->raw!=RT_I64i)return;
        break;
      default:return;
      }
      int pop,push;
      rpn_arity(nd->op,nd->length,&pop,&push);
      if(pop<0||(unsigned)pop>sp||push!=1)return;
      sp-=(unsigned)pop;
      if(!produced.discarded)for(unsigned o=sp;o<sp+(unsigned)pop;o++){
        int dep=holyc_loop_read(p,stack[o],role,store);
        if(dep<0)return;
        produced.carried|=(uint8_t)dep;
      }
      if(sp>=64)return;
      stack[sp++]=produced;
    }
    if(role==AIR_CIR_LOOP_PRE||role==AIR_CIR_LOOP_BODY){
      if(!store||sp!=1||!stack[0].discarded)return;
    }else if(sp)return;
  }
  if(seen!=1||arg_mask!=(1u<<(unsigned)info->param_count)-1u)return;
  (void)air_cir_loop_finish(p);
}
