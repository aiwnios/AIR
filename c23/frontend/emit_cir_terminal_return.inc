/* Optimized, native source-C CIR only. Recognize normalized signed-int
 * compare -> optional bool cast -> branch with literal 1/0 or 0/1 returns. No
 * instruction is copied, floated or made speculative. */
typedef struct {
  CirId source, taken, otherwise, truth, result;
} CirCheckedReturn;

typedef struct { bool checked, ordinary; } CirTerminalFacts;

static bool cir_terminal_ordinary_edges(const CirFn *f,CirTerminalFacts *facts){
  if(facts->checked)return facts->ordinary;
  facts->checked=true;
  for(size_t k=0;k<f->len;k++)for(size_t n=0;n<f->blocks[k].len;n++){
    const CirInst *i=&f->blocks[k].inst[n];
    if(i->op==CIR_ASM||i->op==CIR_LABEL_MARK||i->op==CIR_LABEL_ADDR||
       i->op==CIR_INDIRECT_JUMP||cir_returns_twice(i))return false;
  }
  /* Later commits change only an ordinary terminator, never these facts. */
  return facts->ordinary=true;
}

static bool cir_terminal_i32(CirType type){
  return type.kind==CIR_INT&&type.bits==32&&type.size==4&&!type.flags&&!type.abi;
}

static bool cir_match_terminal_branch(const CirFn *f,CirId source,CirCheckedReturn *plan){
  const CirBlock *b=&f->blocks[source-1];
  if(b->len<2)return false;
  const CirInst *term=&b->inst[b->len-1];
  if(term->op!=CIR_BRANCH||!term->a||!term->yes||term->yes>f->len||
     !term->no||term->no>f->len||term->yes==term->no||
     term->yes==source||term->no==source||term->yes==1||term->no==1)return false;
  *plan=(CirCheckedReturn){source,term->yes,term->no,term->a,0};
  return true;
}

static bool cir_is_literal_return(const CirFn *f,CirId arm,uint64_t value){
  const CirBlock *b=&f->blocks[arm-1];
  return b->len==2&&b->inst[0].op==CIR_CONST&&b->inst[0].id&&
         b->inst[0].imm==value&&!b->inst[0].hi&&cir_terminal_i32(b->inst[0].type)&&
         b->inst[1].op==CIR_RETURN&&b->inst[1].a==b->inst[0].id;
}

static bool cir_prove_boolean_return_arms(const CirFn *f,CirTerminalFacts *facts,
                                          CirCheckedReturn *plan,bool inverted){
  if(!cir_is_literal_return(f,plan->taken,!inverted)||
     !cir_is_literal_return(f,plan->otherwise,inverted))return false;
  const CirBlock *b=&f->blocks[plan->source-1];
  const CirInst *cmp=&b->inst[b->len-2];
  if(cmp->id!=plan->truth)return false;
  if(cmp->op==CIR_CAST&&cmp->type.kind==CIR_INT&&cmp->type.bits==1&&
     cmp->type.size==1&&(cmp->type.flags&CIR_BOOL)&&b->len>=3){
    CirId from=cmp->a;
    --cmp;
    if(!from||cmp->id!=from)return false;
  }
  /* These produce exactly 0 or 1, including unordered float comparisons.
   * Keep the original result, so NaN truth and the evaluation of either
   * operand are unchanged. An arbitrary nonzero integer is not this fact. */
  if(!cir_terminal_i32(cmp->type))return false;
  switch(cmp->op){
  case CIR_EQ:case CIR_NE:case CIR_LT:case CIR_LE:case CIR_GT:case CIR_GE:
    if(!cir_terminal_ordinary_edges(f,facts))return false;
    plan->result=cmp->id;
    return true;
  default:return false;
  }
}

static bool cir_commit_return_truth(CirFn *f,const CirCheckedReturn *plan,bool inverted){
  CirBlock *b=&f->blocks[plan->source-1];
  size_t term_pos=b->len-1;
  CirInst *term=&b->inst[term_pos];
  if(!plan->result||term->op!=CIR_BRANCH||term->a!=plan->truth||
     term->yes!=plan->taken||term->no!=plan->otherwise)return false;
  SrcLoc loc=term->loc;
  CirId result=plan->result;
  if(inverted){
    /* Reserve the entire edit before changing any instruction or ID.
     * Negate the integer result, never swap an ordered floating predicate:
     * its complement must also be true when the original was unordered. */
    if(f->next_id>UINT_MAX-2||b->len>SIZE_MAX/sizeof *b->inst-2)return false;
    size_t need=b->len+2;
    if(need>b->cap){
      CirInst *room=realloc(b->inst,need*sizeof *room);
      if(!room)return false;
      b->inst=room;
      b->cap=need;
    }
    CirId zero=f->next_id++;
    result=f->next_id++;
    b->inst[term_pos++]=(CirInst){.op=CIR_CONST,.type=f->result,.id=zero,.loc=loc};
    b->inst[term_pos++]=(CirInst){.op=CIR_EQ,.type=f->result,.id=result,
                                  .a=plan->result,.b=zero,.loc=loc};
    b->len=need;
  }
  b->inst[term_pos]=(CirInst){.op=CIR_RETURN,.a=result,.loc=loc};
  return true;
}

#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cir_return.h>
#else
#include "air/bootstrap/rewrite_cir_return.h"
#endif

void cir_optimize_terminal_returns(CirModule *m){
  if(m->file_asm.len)return;
  for(size_t j=0;j<m->len;j++){
    CirFn *f=m->fns[j];
    if(f->len<3||f->len>256||f->gnu_setjmp||f->has_alloca||f->variadic||f->ms_abi||
       !cir_terminal_i32(f->result))continue;
    CirTerminalFacts facts={0};
    bool changed=false;
    for(CirId k=1;k<=f->len;k++)changed|=cir_rewrite_terminal_truth(f,&facts,k);
    /* Run the existing reachability walk only after a committed edit. It
     * keeps any arm still reached by another ordinary predecessor. */
    if(changed)cprune_unreachable(f);
  }
}
