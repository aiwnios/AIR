#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "air/block_ssa.h"

static void check_diamond(int variant) {
  /* The extra slot keeps this fixture on the global SSA path. */
  AirValue v[] = {
    {.op=AIR_ARG},
    {.op=AIR_IMM,.imm=21}, {.op=AIR_VSET,.a=1}, {.op=AIR_NOP},
    {.op=AIR_IMM,.imm=21}, {.op=AIR_VSET,.a=4},
    {.op=AIR_VGET},
  };
  AirBlock b[] = {
    {.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=4,.exit=AIR_JMP,.target=3},
    {.start=4,.end=6,.exit=AIR_NEXT},
    {.start=6,.end=7,.exit=AIR_RET,.result=6},
  };
  AirVar slots[1] = {{0}};
  AirFunction f = {.v=v,.nv=7,.block=b,.nb=4,.vars=slots,.nvars=1,.argc=1};
  if (variant == 1) v[4].imm = 22;
  if (variant == 2) v[5].op = AIR_NOP; /* One incoming definition is missing. */
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a));
  AirSsaStats r = air_global_ssa(&f, &a);
  assert(r.phis == 1 && air_valid(&f));
  if (variant) {
    assert(!r.folds && !r.dead && v[6].op == AIR_VGET && f.nvars == 1);
  } else {
    assert(r.folds == 1 && r.dead == 2 && f.nvars == 0);
    assert(v[6].op == AIR_IMM && v[6].imm == 21);
  }
  free(a.last); free(a.reg); free(a.spill);
}

/* Both arms copy the same never-written slot into the join slot. */
static void check_diamond_slot(int variant) {
  AirValue v[] = {
    {.op=AIR_ARG},
    {.op=AIR_VGET,.imm=1}, {.op=AIR_VSET,.a=1,.imm=2}, {.op=AIR_NOP},
    {.op=AIR_VGET,.imm=1}, {.op=AIR_VSET,.a=4,.imm=2},
    {.op=AIR_VGET,.imm=2},
  };
  AirBlock b[] = {
    {.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=4,.exit=AIR_JMP,.target=3},
    {.start=4,.end=6,.exit=AIR_NEXT},
    {.start=6,.end=7,.exit=AIR_RET,.result=6},
  };
  if (variant) v[4].imm = 0; /* second arm reads the other slot */
  AirVar slots[3] = {{0},{0},{0}};
  AirFunction f = {.v=v,.nv=7,.block=b,.nb=4,.vars=slots,.nvars=3,.argc=1};
  AirAllocation a = {0};
  assert(air_valid(&f));
  assert(air_optimize(&f, &a));
  AirSsaStats r = air_global_ssa(&f, &a);
  if (!air_valid(&f)) {
    for (unsigned q=0;q<f.nv;q++) fprintf(stderr,"V%u op=%d a=%u imm=%u\n",q,v[q].op,v[q].a,v[q].imm);
    fprintf(stderr,"nvars=%u\n",f.nvars);
  }
  assert(air_valid(&f));
  if (variant) {
    assert(!r.folds && v[6].op == AIR_VGET && v[6].imm == 2);
  } else {
    assert(r.folds == 1 && v[6].op == AIR_VGET && v[6].imm == v[1].imm);
  }
  free(a.last); free(a.reg); free(a.spill);
}

static void check_loop(int different) {
  AirValue v[] = {
    {.op=AIR_IMM,.imm=7}, {.op=AIR_VSET,.a=0},
    {.op=AIR_ARG}, {.op=AIR_VGET}, {.op=AIR_VSET,.a=3,.imm=1},
    {.op=AIR_IMM,.imm=7}, {.op=AIR_VSET,.a=5},
    {.op=AIR_VGET},
  };
  AirBlock b[] = {
    {.end=2,.exit=AIR_NEXT},
    {.start=2,.end=5,.exit=AIR_JNZ,.result=2,.target=3},
    {.start=5,.end=7,.exit=AIR_JMP,.target=1},
    {.start=7,.end=8,.exit=AIR_RET,.result=7},
  };
  AirVar slots[2] = {{0}};
  AirFunction f = {.v=v,.nv=8,.block=b,.nb=4,.vars=slots,.nvars=2,.argc=1};
  if (different) v[5].imm = 9;
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a));
  AirSsaStats r = air_global_ssa(&f, &a);
  assert(r.phis == 1 && air_valid(&f));
  if (different) assert(!r.folds && !r.dead && v[7].op == AIR_VGET);
  else {
    /* Local DCE already removed the write of v[3] to unread slot 1. */
    assert(v[4].op == AIR_NOP && !a.last[3]);
    assert(r.folds == 1 && r.dead == 2 && v[7].op == AIR_IMM && v[7].imm == 7);
  }
  free(a.last); free(a.reg); free(a.spill);
}

/* Each earlier fold can change the source of a later slot's store,
 * but not which instructions access that later slot. Constants 1/2
 * deliberately coincide with slot IDs. */
static void check_slot_chain(int unknown) {
  AirValue v[] = {
    {.op=AIR_IMM,.imm=1}, {.op=AIR_VSET,.a=0},
    {.op=AIR_VGET}, {.op=AIR_VSET,.a=2,.imm=1},
    {.op=AIR_VGET,.imm=1}, {.op=AIR_IMM,.imm=2},
    {.op=AIR_ADD,.a=4,.b=5}, {.op=AIR_VSET,.a=6,.imm=2},
    {.op=AIR_VGET,.imm=2},
  };
  if (unknown) v[0]=(AirValue){.op=AIR_ARG};
  else v[7].a=4; /* Carry the newly folded immediate through all three slots. */
  AirBlock b[] = {
    {.end=2,.exit=AIR_NEXT},
    {.start=2,.end=4,.exit=AIR_NEXT},
    {.start=4,.end=8,.exit=AIR_NEXT},
    {.start=8,.end=9,.exit=AIR_RET,.result=8},
  };
  AirVar slots[3] = {{0}};
  AirFunction f={.v=v,.nv=9,.block=b,.nb=4,.vars=slots,.nvars=3,.argc=1};
  unsigned last[9]; int spill[9];
  AirAllocation a={.last=last,.spill=spill,.cap=9};
  assert(air_valid(&f));
  for (unsigned k=0;k<f.nb;k++) air_liveness_block(&f,&a,&b[k]);
  AirSsaStats r=air_global_ssa(&f,&a);
  assert(air_valid(&f) && r.slots==3);
  if (unknown) {
    assert(!r.folds && !r.dead && f.nvars==3);
    assert(v[2].op==AIR_VGET && v[4].op==AIR_VGET && v[8].op==AIR_VGET);
  } else {
    assert(r.folds==3 && r.dead==3 && f.nvars==0);
    assert(v[2].op==AIR_IMM && v[4].op==AIR_IMM && v[8].op==AIR_IMM && v[8].imm==1);
  }
}

static void check_frame(int escape) {
  AirValue v[] = {
    {.op=AIR_IMM,.imm=37}, {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8},
    {.op=AIR_STORE,.a=1,.b=0,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}, {.op=AIR_LOAD,.a=3,.aux=8},
  };
  if (escape) v[2].b = 1; /* Storing the address can expose this frame. */
  AirBlock b[] = {
    {.end=3,.exit=AIR_NEXT},
    {.start=3,.end=5,.exit=AIR_RET,.result=4},
  };
  AirFunction f = {.v=v,.nv=5,.block=b,.nb=2,.frame_size=8};
  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a));
  AirSsaStats r = air_global_ssa(&f, &a);
  assert(air_valid(&f) && v[2].op == (escape ? AIR_STORE : AIR_NOP));
  if (!escape) assert(r.folds == 1 && v[4].op == AIR_IMM && v[4].imm == 37);
  else assert(!r.folds && v[4].op == AIR_LOAD);
  free(a.last); free(a.reg); free(a.spill);
}

/* Equal symbolic roots can meet through a phi. The symbol id, byte offset
 * and address space all participate. ARG deliberately isn't a remat root. */
static void check_address_phi(int variant) {
  AirValue v[] = {
    {.op=AIR_ARG},
    {.op=AIR_DATA_ADDR,.aux=3,.imm=24}, {.op=AIR_VSET,.a=1},
    {.op=AIR_DATA_ADDR,.aux=3,.imm=24}, {.op=AIR_VSET,.a=3},
    {.op=AIR_VGET,.line=42}, {.op=AIR_LOAD,.aux=8,.a=5}
  };
  if (variant == 1) v[3].aux++;
  if (variant == 2) v[3].imm++;
  if (variant == 3) v[3].op=AIR_FRAME_ADDR;
  if (variant >= 4 && variant != 5) {
    v[1]=v[3]=(AirValue){.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8};
  }
  if (variant == 5) v[1]=v[3]=(AirValue){.op=AIR_ARG};
  AirBlock b[] = {
    {.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=3,.exit=AIR_JMP,.target=3},
    {.start=3,.end=5,.exit=AIR_NEXT},
    {.start=5,.end=6,.exit=AIR_RET,.result=5}
  };
  AirVar slots[1]={{0}};
  if (variant==6) { b[3].end=7; b[3].result=6; }
  AirFunction f={.v=v,.nv=b[3].end,.block=b,.nb=4,.vars=slots,.nvars=1,.argc=1,.frame_size=8};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirSsaStats r=air_global_ssa(&f,&a);
  if (!variant) {
    assert(r.folds==1 && r.dead==2 && !f.nvars);
    assert(v[5].op==v[1].op && v[5].aux==v[1].aux && v[5].imm==v[1].imm && v[5].line==42);
  } else assert(!r.folds && !r.dead && v[5].op==AIR_VGET);
  free(a.last); free(a.reg); free(a.spill);
}

/* A store isn't dead just because one successor overwrites it; incoming
 * homes, escaped frames, calls and an overlapping partial access are fences. */
static void check_frame_dse(int variant) {
  int64_t ofs=variant==2 ? 16 : -8;
  AirValue v[]={
    {.op=AIR_ARG},{.op=AIR_FRAME_ADDR,.imm=(uint64_t)ofs},
    {.op=AIR_STORE,.a=1,.b=0,.aux=8},
    {.op=AIR_IMM,.imm=7},{.op=AIR_FRAME_ADDR,.imm=(uint64_t)ofs},
    {.op=AIR_STORE,.a=4,.b=3,.aux=8},
    {.op=AIR_FRAME_ADDR,.imm=(uint64_t)ofs},{.op=AIR_LOAD,.a=6,.aux=8}
  };
  AirBlock b[]={
    {.end=3,.exit=AIR_NEXT}, {.start=3,.end=6,.exit=AIR_NEXT},
    {.start=6,.end=8,.exit=AIR_RET,.result=7}
  };
  AirCall call={.is_short=1};
  if (variant==1) b[0]=(AirBlock){.end=3,.exit=AIR_JNZ,.result=0,.target=2};
  if (variant==3) v[5].aux=4;
  if (variant==4) v[5].b=4;
  if (variant==5) {
    v[3]=(AirValue){.op=AIR_CALL};
    v[5]=(AirValue){.op=AIR_NOP};
  }
  if (variant==6) {
    v[4]=(AirValue){.op=AIR_WASM_LONGJMP,.a=3};
    v[3]=(AirValue){.op=AIR_IMM,.imm=7};
    v[5]=(AirValue){.op=AIR_NOP};
  }
  AirFunction f={.v=v,.nv=8,.block=b,.nb=3,.argc=1,.frame_size=8,.neg_span=16,
                 .calls=&call,.ncalls=variant==5};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a));
  AirSsaStats r=air_global_ssa(&f,&a);
  assert(air_valid(&f));
  if (!variant) {
    assert(r.dead==2 && v[2].op==AIR_NOP && v[5].op==AIR_NOP && v[7].op==AIR_IMM);
  } else {
    assert(v[2].op==AIR_STORE);
    if (variant==2) assert(v[5].op==AIR_STORE);
  }
  free(a.last); free(a.reg); free(a.spill);
}

static unsigned rng=991;
static unsigned pick(unsigned m) {
  rng^=rng<<13; rng^=rng>>17; rng^=rng<<5;
  return rng%m;
}
static uint64_t eval_frame(const AirFunction *f,uint64_t arg,int *terminated) {
  uint64_t slot=0x5ca1ab1e,frame=0x9999,vals[64]={0};
  unsigned k=0;
  *terminated=0;
  for(unsigned steps=0;steps<48;steps++) {
    const AirBlock *b=&f->block[k];
    for(unsigned i=b->start;i<b->end;i++) {
      const AirValue *x=&f->v[i];
      switch(x->op) {
        case AIR_NOP: break;
        case AIR_ARG: vals[i]=arg; break;
        case AIR_IMM: vals[i]=x->imm; break;
        case AIR_FRAME_ADDR: vals[i]=1000+x->imm; break;
        case AIR_STORE: assert(vals[x->a]==992);frame=vals[x->b];break;
        case AIR_LOAD: assert(vals[x->a]==992);vals[i]=frame;break;
        case AIR_VGET: vals[i]=slot;break;
        case AIR_VSET: slot=vals[x->a];break;
        case AIR_ICMP: vals[i]=vals[x->a]==vals[x->b];break;
        default: abort();
      }
    }
    if(b->exit==AIR_RET) { *terminated=1;return vals[b->result]; }
    if(b->exit==AIR_JMP || (b->exit==AIR_JNZ && vals[b->result])) k=b->target;
    else k++;
  }
  return 0;
}
static void check_random_cfgs(int wide) {
  unsigned nfold=0,ndead=0;
  for(unsigned trial=0;trial<2000;trial++) {
    AirValue v[64]={0},old[64]; AirBlock b[8]={0}; AirVar var={0};
    for(unsigned k=0;k<8;k++) {
      unsigned i=8*k;
      v[i]=(AirValue){.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8};
      v[i+1]=(AirValue){.op=AIR_LOAD,.a=i,.aux=8};
      v[i+2]=(AirValue){.op=AIR_VGET};
      v[i+3]=(AirValue){.op=pick(3)?AIR_IMM:AIR_ARG,.imm=0};
      if(v[i+3].op==AIR_IMM) v[i+3].imm=pick(4);
      v[i+4]=(AirValue){.op=pick(3)?AIR_STORE:AIR_NOP,.a=i,.b=i+2+pick(2),.aux=8};
      v[i+5]=(AirValue){.op=pick(3)?AIR_VSET:AIR_NOP,.a=i+pick(4)};
      v[i+6]=(AirValue){.op=AIR_ICMP,.a=i+1,.b=i+3,.aux=AIR_CC_EQ};
      AirExit exit=k==7?AIR_RET:(AirExit[]){AIR_RET,AIR_JNZ,AIR_JMP,AIR_NEXT}[pick(4)];
      b[k]=(AirBlock){.start=i,.end=i+8,.exit=exit,.target=pick(8),.result=exit==AIR_JNZ?i+6:i+1+pick(3)};
    }
    AirFunction f={.v=v,.nv=64,.block=b,.nb=8,.vars=&var,.nvars=1,.argc=1,.frame_size=8};
    AirFunction orig=f;memcpy(old,v,sizeof old);orig.v=old;
    unsigned last[64];int spill[64]; AirAllocation a={.last=last,.spill=spill,.cap=64};
    assert(air_valid(&f));
    for(unsigned k=0;k<8;k++) air_liveness_block(&f,&a,&b[k]);
    AirSsaStats r=wide ? air_global_ssa_wide(&f,&a) : air_global_ssa(&f,&a);
    nfold+=r.folds;ndead+=r.dead;
    assert(air_valid(&f));
    for(unsigned arg=0;arg<8;arg++) {
      int old_end,new_end;
      assert(eval_frame(&orig,arg,&old_end)==eval_frame(&f,arg,&new_end));
      assert(old_end==new_end);
    }
  }
  assert(nfold && ndead);
}

/* A valid 32768-block function with ordinary direct slots, including the
 * upper compact-index element. Both the known and conflicting joins run. */
static void check_wide(int disagree) {
  unsigned n=32768, m=2*n, ns=65536;
  AirValue *v=calloc(m,sizeof *v); AirBlock *b=calloc(n,sizeof *b);
  AirVar *vars=calloc(ns,sizeof *vars); unsigned *last=calloc(m,sizeof *last);
  int *spill=calloc(m,sizeof *spill); assert(v&&b&&vars&&last&&spill);
  for(unsigned k=0;k<n;k++) {
    unsigned i=2*k;
    v[i]=(AirValue){.op=AIR_IMM,.imm=21};
    v[i+1]=(AirValue){.op=AIR_VSET,.a=i,.imm=ns-1};
    b[k]=(AirBlock){.start=i,.end=i+2,.exit=AIR_NEXT};
  }
  v[0]=(AirValue){.op=AIR_ARG};v[1].op=AIR_NOP;
  b[0].exit=AIR_JNZ;b[0].target=2;b[0].result=0;
  b[1].exit=AIR_JMP;b[1].target=3;
  if(disagree)v[4].imm=22;
  v[6]=(AirValue){.op=AIR_VGET,.imm=ns-1};v[7].op=AIR_NOP;
  /* Keep the long fallthrough route reachable in the CFG after the join. */
  b[3].exit=AIR_JNZ;b[3].target=n-1;b[3].result=6;
  b[n-1].exit=AIR_RET;b[n-1].result=m-2;
  AirFunction f={.v=v,.nv=m,.block=b,.nb=n,.vars=vars,.nvars=ns,.argc=1};
  AirAllocation a={.last=last,.spill=spill,.cap=m};
  assert(air_valid(&f));for(unsigned k=0;k<n;k++) air_liveness_block(&f,&a,&b[k]);
  AirSsaStats r=air_global_ssa(&f,&a);assert(air_valid(&f));
  assert(r.slots==1);if(disagree)assert(v[6].op==AIR_VGET);
  else assert(v[6].op==AIR_IMM&&v[6].imm==21&&r.folds==1);
  free(v);free(b);free(vars);free(last);free(spill);
}

/* A closed finite SELECT of two labels needs both incoming edges; unknown
 * pointers must not admit SSA merely because LADDR values happen to exist. */
static void check_indirect_ssa(int opaque,int wide) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=21},
    {.op=AIR_VSET,.type=AIR_U64,.a=1},
    {.op=AIR_LADDR,.type=AIR_U64,.aux=1},
    {.op=AIR_LADDR,.type=AIR_U64,.aux=2},
    {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=3,.c=4},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_VGET,.type=AIR_U64},
  };
  AirBlock b[]={
    {.end=6,.exit=AIR_JMPI,.result=5},
    {.start=6,.end=7,.exit=AIR_RET,.result=6},
    {.start=7,.end=8,.exit=AIR_RET,.result=7},
  };
  if(opaque)b[0].result=0;
  AirVar slots[1]={{.type=AIR_U64}};
  AirFunction f={.v=v,.nv=8,.block=b,.nb=3,.vars=slots,.nvars=1,.argc=1};
  unsigned last[8]={0};int spill[8]={0};AirAllocation a={.last=last,.spill=spill,.cap=8};
  assert(air_valid(&f));for(unsigned k=0;k<f.nb;k++)air_liveness_block(&f,&a,&b[k]);
  AirSsaStats r=wide?air_global_ssa_wide(&f,&a):air_global_ssa(&f,&a);
  assert(air_valid(&f));
  if(opaque)assert(!r.folds&&!r.dead&&f.nvars==1&&v[6].op==AIR_VGET&&v[7].op==AIR_VGET);
  else assert(r.folds==2&&r.dead==1&&!f.nvars&&v[6].op==AIR_IMM&&v[6].imm==21&&v[7].op==AIR_IMM&&v[7].imm==21);
}

/* A producer-attested ELF table may name block-leading marks through an
 * opaque runtime pointer. A lookalike without a closed mark is not proof. */
static void check_marked_indirect_ssa(int bad,int wide) {
  AirRawAsm asms[2]={{.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1},
                     {.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1,.reloc_start=1}};
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=42},
    {.op=AIR_VSET,.type=AIR_U64,.a=1},
    {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK,.aux=1},
    {.op=AIR_VGET,.type=AIR_U64},
  };
  AirBlock b[]={
    {.end=3,.exit=AIR_JMPI,.result=0},
    {.start=3,.end=5,.exit=AIR_RET,.result=4},
    {.start=5,.end=7,.exit=AIR_RET,.result=6},
  };
  if(bad)v[5].imm=AIR_X64_GRAPH_LABEL_MARK;
  AirVar slots[1]={{.type=AIR_U64}};
  AirFunction f={.v=v,.nv=7,.block=b,.nb=3,.vars=slots,.nvars=1,.argc=1,.asms=asms,.nasms=2,.is_aot=1};
  unsigned last[7]={0};int spill[7]={0};AirAllocation a={.last=last,.spill=spill,.cap=7};
  assert(air_valid(&f));for(unsigned k=0;k<f.nb;k++)air_liveness_block(&f,&a,&b[k]);
  AirSsaStats r=wide?air_global_ssa_wide(&f,&a):air_global_ssa(&f,&a);
  assert(air_valid(&f));
  if(bad)assert(!r.folds&&!r.dead&&f.nvars==1&&v[4].op==AIR_VGET&&v[6].op==AIR_VGET);
  else assert(r.folds==2&&r.dead==1&&!f.nvars&&v[4].op==AIR_IMM&&v[4].imm==42&&v[6].op==AIR_IMM&&v[6].imm==42);
}

/* Two different constants initialize a high slot after entry. Neither
 * value can be propagated, but agreement on the extension projection may
 * cross the full finite target union. A skipped store, wide high bits,
 * unproved dispatch operand or absent feature keeps both extensions. */
static void check_dispatch_extension_after_entry(int bad){
  enum { S=614 };
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7},{.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=S},
    {.op=AIR_IMM,.type=AIR_U64,.imm=11},{.op=AIR_VSET,.type=AIR_U64,.a=3,.imm=S},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_LADDR,.type=AIR_U64,.aux=4},{.op=AIR_LADDR,.type=AIR_U64,.aux=5},
    {.op=AIR_SELECT,.type=AIR_U64,.a=5,.b=6,.c=7},
    {.op=AIR_VGET,.type=AIR_U64,.imm=S},{.op=AIR_SEXT,.type=AIR_I64,.a=9,.aux=4,.debug_location=123},
    {.op=AIR_VGET,.type=AIR_U64,.imm=S},{.op=AIR_ZEXT,.type=AIR_U64,.a=11,.aux=1,.debug_location=124},
  };
  AirBlock b[]={
    {.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=3,.exit=AIR_JMP,.target=3},
    {.start=3,.end=5,.exit=AIR_NEXT},
    {.start=5,.end=9,.exit=AIR_JMPI,.result=8},
    {.start=9,.end=11,.exit=AIR_RET,.result=10},
    {.start=11,.end=13,.exit=AIR_RET,.result=12},
  };
  if(bad==1)v[3].imm=UINT64_C(0x100000080);
  if(bad==2)air_make_nop(&v[4]);
  if(bad==3)b[3].result=5;
  AirVar slots[S+1];memset(slots,0,sizeof slots);for(unsigned i=0;i<=S;i++)slots[i].type=AIR_U64;
  AirFunction f={.v=v,.nv=13,.block=b,.nb=6,.vars=slots,.nvars=S+1,.argc=1,.is_aot=1};
  AirFeatures feat={0};air_features_set(&feat,AIR_OPT_FEATURE_WIDE_FLOW,bad!=4);air_function_set_features(&f,feat);
  unsigned last[13]={0};int spill[13]={0};AirAllocation a={.last=last,.spill=spill,.cap=13};
  assert(air_valid(&f));for(unsigned k=0;k<6;k++)air_liveness_block(&f,&a,&b[k]);
  AirSsaStats r=air_global_ssa_wide(&f,&a);assert(air_valid(&f));
  assert(v[10].op==(bad?AIR_SEXT:AIR_COPY)&&v[12].op==(bad?AIR_ZEXT:AIR_COPY));
  assert(r.folds==(bad?0u:2u)&&v[10].debug_location==123&&v[12].debug_location==124);
}

/* One non-local read block, two distinct defining blocks and a self edge.
 * If the read block also writes, its own last definition reaches its next
 * iteration, but must never become the first-iteration seed. */
static void check_wide_read_frontier(unsigned variant,unsigned cap){
  enum{N=19};AirBlock b[N]={{0}};AirValue v[N+12]={{0}};AirVar var={.type=AIR_U64};
  unsigned n=0,st=0;
  v[n++]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
  b[0]=(AirBlock){.start=0,.end=n,.exit=AIR_JNZ,.result=0,.target=2};
  for(unsigned k=1;k<=2;k++){
    st=n;v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=21+(k==2&&variant==1)};
    v[n++]=(AirValue){.op=k==2&&variant==2?AIR_NOP:AIR_VSET,.type=AIR_U64,.a=st};
    b[k]=(AirBlock){.start=st,.end=n,.exit=AIR_JMP,.target=3};
  }
  st=n;unsigned read=n;v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_U64};
  v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=variant==3?22:21};
  v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=read+1};
  b[3]=(AirBlock){.start=st,.end=n,.exit=AIR_JNZ,.result=read,.target=3};
  for(unsigned k=4;k<N;k++){
    st=n;v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=k};
    b[k]=(AirBlock){.start=st,.end=n,.exit=k+1==N?AIR_RET:AIR_NEXT,.result=st};
  }
  unsigned last[N+12]={0};int spill[N+12]={0};
  AirAllocation a={.last=last,.spill=spill,.cap=n};
  AirFunction f={.v=v,.nv=n,.block=b,.nb=N,.vars=&var,.nvars=1,.argc=1,.is_aot=1};
  assert(air_valid(&f));for(unsigned k=0;k<N;k++)air_liveness_block(&f,&a,&b[k]);
  AirSsaStats result=air_global_ssa_wide_caps(&f,&a,0,cap);
  assert(air_valid(&f));
  if(!variant&&!cap)assert(v[read].op==AIR_IMM&&v[read].imm==21&&result.folds);
  else assert(v[read].op==AIR_VGET && !result.folds);
}

int main(void) {
  for(unsigned v=0;v<4;v++){ check_wide_read_frontier(v,0);check_wide_read_frontier(v,10); }
  for(int bad=0;bad<5;bad++)check_dispatch_extension_after_entry(bad);
  for (int i = 0; i < 3; i++) check_diamond(i);
  check_diamond_slot(0);
  check_diamond_slot(1);
  check_loop(0);
  check_loop(1);
  check_slot_chain(0);
  check_slot_chain(1);
  check_frame(0);
  check_frame(1);
  for(int i=0;i<7;i++) check_address_phi(i);
  for(int i=0;i<7;i++) check_frame_dse(i);
  check_random_cfgs(0); check_random_cfgs(1);
  check_wide(0); check_wide(1);
  for(int wide=0;wide<2;wide++)for(int bad=0;bad<2;bad++){
    check_indirect_ssa(bad,wide);check_marked_indirect_ssa(bad,wide);
  }
  return 0;
}
