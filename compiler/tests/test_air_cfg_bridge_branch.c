#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include "air/air.h"
#include "air/interpret.h"
#include "air/text.h"
#include "air/cfg_bridge_branch.h"
#if defined(__linux__) && defined(__x86_64__)
#define AIR_CFG_TEST_NATIVE AIR_TARGET_X64_SYSV
#elif defined(__linux__) && defined(__riscv) && __riscv_xlen==64
#define AIR_CFG_TEST_NATIVE AIR_TARGET_RV64
#elif defined(__linux__) && defined(__aarch64__)
#define AIR_CFG_TEST_NATIVE AIR_TARGET_AARCH64
#endif

#if defined(AIR_CFG_TEST_NATIVE)
#include <sys/mman.h>
#endif

enum {
  SOURCE=0, LEFT=1, LEFT_TEST=2, LEFT_RET=3, RIGHT=4, DEAD=5, RIGHT_TEST=6,
  RIGHT_BAD=7, RIGHT_RET=8, LEFT_BAD=9, NB=10, NV=36,
  SOURCE_LIT=3, SOURCE_CMP=4, LEFT_SET=8, RIGHT_SET=19,
  RIGHT_BEFORE=22, RIGHT_READ=23, RIGHT_LIMIT=24, RIGHT_AFTER=26
};
static const char program[]=
  "air 3\nfn bridge u64 u64\nslot u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = vget u64 0 0 0 0 0\n"
  "3 = imm u64 0 0 0 0 10\n"
  "4 = icmp bool 2 3 0 6 0\n"
  "jnz 4 4\n"
  "block 1\n" /* !(x < 10): nonempty NEXT bridge. */
  "5 = vget u64 0 0 0 0 0\n"
  "6 = imm u64 0 0 0 0 200\n"
  "7 = add u64 5 6 0 0 0\n"
  "8 = vset u64 7 0 0 0 1\n"
  "next\n"
  "block 2\n"
  "9 = vget u64 0 0 0 0 0\n"
  "10 = imm u64 0 0 0 0 10\n"
  "11 = icmp bool 9 10 0 6 0\n"
  "12 = nop u64 0 0 0 0 0\n"
  "jnz 11 9\n"
  "block 3\n"
  "13 = vget u64 0 0 0 0 1\n"
  "14 = imm u64 0 0 0 0 2000\n"
  "15 = add u64 13 14 0 0 0\n"
  "ret 15\n"
  "block 4\n" /* x < 10: nonempty JMP bridge, not laid out next to its target. */
  "16 = vget u64 0 0 0 0 0\n"
  "17 = imm u64 0 0 0 0 100\n"
  "18 = add u64 16 17 0 0 0\n"
  "19 = vset u64 18 0 0 0 1\n"
  "jmp 6\n"
  "block 5\n20 = imm u64 0 0 0 0 501\nret 20\n"
  "block 6\n" /* A different comparison bound is implied by x < 10. */
  "21 = imm u64 0 0 0 0 25\n"
  "22 = nop u64 0 0 0 0 0\n"
  "23 = vget u64 0 0 0 0 0\n"
  "24 = imm u64 0 0 0 0 20\n"
  "25 = icmp bool 23 24 0 6 0\n"
  "26 = nop u64 0 0 0 0 0\n"
  "jnz 25 8\n"
  "block 7\n"
  "27 = vget u64 0 0 0 0 1\n"
  "28 = imm u64 0 0 0 0 4000\n"
  "29 = add u64 27 28 0 0 0\n"
  "ret 29\n"
  "block 8\n"
  "30 = vget u64 0 0 0 0 1\n"
  "31 = imm u64 0 0 0 0 1000\n"
  "32 = add u64 30 31 0 0 0\n"
  "ret 32\n"
  "block 9\n"
  "33 = vget u64 0 0 0 0 1\n"
  "34 = imm u64 0 0 0 0 8000\n"
  "35 = add u64 33 34 0 0 0\n"
  "ret 35\n";

static AirTextProgram *fixture(void) {
  AirTextProgram *p=air_text_parse(program,sizeof program-1,NULL);
  assert(p);
  AirFunction *f=air_text_function(p);
  assert(f->nb==NB && f->nv==NV && air_valid(f));
  return p;
}

static uint64_t oracle(uint64_t x) {
  if (x<10) {
    uint64_t side=x+100;
    return side+(x<20?1000:4000);
  }
  uint64_t side=x+200;
  return side+(x<10?8000:2000);
}

static uint64_t shared_oracle(uint64_t x) {
  if (x<10) return x+1100;
  if (x<40) return x+200+(x<20?1000:4000);
  return x+2200;
}

static uint64_t interpreted(const AirFunction *f,uint64_t x) {
  uint64_t got=UINT64_MAX;
  assert(air_interpret_scalar(f,&x,1,100,&got)==AIR_INTERPRET_OK);
  return got;
}

static uint64_t input(unsigned i) {
  return i<512?i:UINT64_MAX-(i-512);
}

#if defined(AIR_CFG_TEST_NATIVE)
static void native(const AirFunction *f,uint64_t (*expect)(uint64_t)) {
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_CFG_TEST_NATIVE,f,&mc) && mc.size);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t)=exec;
  for (unsigned i=0;i<1024;i++) assert(fn(input(i))==expect(input(i)));
  assert(!munmap(exec,mc.size));
  air_machine_code_dispose(&mc);
}

static uint64_t (*native_image(AirFunction *f,size_t *size))(uint64_t) {
  AirMachineCode mc={0};
  assert(air_compile_detailed(AIR_CFG_TEST_NATIVE,f,&mc,NULL,NULL) && mc.size);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  __builtin___clear_cache((char *)exec,(char *)exec+mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  *size=mc.size;
  air_machine_code_dispose(&mc);
  return (uint64_t (*)(uint64_t))exec;
}

static void insert_values(AirFunction *f,unsigned block,unsigned cut,const AirValue *added,unsigned n) {
  assert(cut>=f->block[block].start && cut<=f->block[block].end);
  AirValue *v=realloc(f->v,(f->nv+n)*sizeof *v);
  assert(v);
  f->v=v;
  memmove(v+cut+n,v+cut,(f->nv-cut)*sizeof *v);
  memcpy(v+cut,added,n*sizeof *v);
  f->nv=f->vcap=f->nv+n;
  for(unsigned i=cut+n;i<f->nv;i++) {
    unsigned arity=air_arity(v[i].op);
    if(arity>=1 && v[i].a>=cut) v[i].a+=n;
    if(arity>=2 && v[i].b>=cut) v[i].b+=n;
    if(arity>=3 && v[i].c>=cut) v[i].c+=n;
  }
  for(unsigned k=block;k<f->nb;k++){
    AirBlock *blk=&f->block[k];
    if(k!=block) blk->start+=n;
    blk->end+=n;
    if(air_exit_has_value(blk->exit) && blk->result>=cut) blk->result+=n;
  }
  assert(air_valid(f));
}

/* Insert unrelated accesses into the live bridge or its later branch. All
 * addresses name caller-owned objects; the exact tested slot is unchanged. */
static void add_volatile(AirFunction *f,unsigned block,uint64_t *a,uint64_t *b) {
  unsigned cut=f->block[block].start;
  int mode=8|AIR_MEM_VOLATILE;
  AirValue added[]={
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uintptr_t)a},
    {.op=AIR_LOAD,.type=AIR_U64,.a=cut,.aux=mode,.line=201},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_ADD,.type=AIR_U64,.a=cut+1,.b=cut+2},
    {.op=AIR_STORE,.type=AIR_U64,.a=cut,.b=cut+3,.aux=mode,.line=202},
    {.op=AIR_LOAD,.type=AIR_U64,.a=cut,.aux=mode,.line=203},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uintptr_t)b},
    {.op=AIR_STORE,.type=AIR_U64,.a=cut+6,.b=cut+5,.aux=mode,.line=204},
  };
  insert_values(f,block,cut,added,AIR_ARRAY_COUNT(added));
}

/* Keep the initial VSET in its own entry block. Otherwise the ordinary
 * optimizer forwards the same-block VGET to the original ARG and this
 * deliberately narrower virtual-slot rule has no candidate. */
static AirTextProgram *production_fixture(void) {
  AirTextProgram *p=fixture();
  AirFunction *f=air_text_function(p);
  AirBlock *blocks=realloc(f->block,(NB+1)*sizeof *blocks);
  assert(blocks);
  f->block=blocks;
  f->nb=f->bcap=NB+1;
  memmove(blocks+1,blocks,NB*sizeof *blocks);
  for(unsigned i=1;i<f->nb;i++)
    if(blocks[i].exit==AIR_JMP || blocks[i].exit==AIR_JNZ) blocks[i].target++;
  blocks[0]=(AirBlock){.start=0,.end=2,.exit=AIR_NEXT};
  blocks[1].start=2;
  /* Stable identity tags: unreachable-block cleanup renumbers blocks. */
  for(unsigned i=0;i<f->nb;i++) blocks[i].line=(int)(1000+i);
  assert(air_valid(f));
  return p;
}

static unsigned tagged_block(const AirFunction *f, unsigned tag) {
  for(unsigned k=0;k<f->nb;k++) if(f->block[k].line==(int)tag) return k;
  return UINT32_MAX;
}

enum { PROD_SOURCE=SOURCE+1, PROD_LEFT_TEST=LEFT_TEST+1, PROD_RIGHT=RIGHT+1,
       PROD_RIGHT_TEST=RIGHT_TEST+1, PROD_RIGHT_RET=RIGHT_RET+1 };

static void check_production(void) {
  AirTextProgram *p=production_fixture(),*q=production_fixture(),*pre=production_fixture(),*w=production_fixture();
  AirFunction *f=air_text_function(p),*orig=air_text_function(q);
  AirFunction *baseline=air_text_function(pre),*win=air_text_function(w);
  AirAllocation baseline_alloc={0};
  assert(air_optimize(baseline,&baseline_alloc));
  unsigned br=tagged_block(baseline,1000+PROD_RIGHT_TEST), bl=tagged_block(baseline,1000+PROD_LEFT_TEST);
  assert(br!=UINT32_MAX && bl!=UINT32_MAX);
  assert(baseline->block[br].exit==AIR_JNZ && baseline->block[bl].exit==AIR_JNZ);
  free(baseline_alloc.last);free(baseline_alloc.reg);free(baseline_alloc.spill);
  unsigned fr=tagged_block(f,1000+PROD_RIGHT_TEST), fl=tagged_block(f,1000+PROD_LEFT_TEST);
  assert(fr!=UINT32_MAX && fl!=UINT32_MAX);
  assert(f->block[fr].exit==AIR_JNZ && f->block[fl].exit==AIR_JNZ);
  size_t size;
  uint64_t (*run)(uint64_t)=native_image(f,&size);
  fr=tagged_block(f,1000+PROD_RIGHT_TEST); fl=tagged_block(f,1000+PROD_LEFT_TEST);
  unsigned fret=tagged_block(f,1000+PROD_RIGHT_RET);
  assert(fr!=UINT32_MAX && fl!=UINT32_MAX && fret!=UINT32_MAX);
  assert(f->block[fr].exit==AIR_JMP && f->block[fr].target==fret);
  assert(f->block[fl].exit==AIR_JNZ); /* One attempt, not both arms. */
  for(unsigned i=0;i<1024;i++) {
    uint64_t x=input(i);
    assert(interpreted(orig,x)==oracle(x) && interpreted(f,x)==oracle(x));
    assert(run(x)==oracle(x));
  }
  assert(!munmap((void*)run,size));
  AirMachineCode wm={0};
  assert(air_compile_detailed(AIR_TARGET_X64_WIN64,win,&wm,NULL,NULL) && wm.size);
  unsigned wr=tagged_block(win,1000+PROD_RIGHT_TEST), wl=tagged_block(win,1000+PROD_LEFT_TEST);
  assert(wr!=UINT32_MAX && wl!=UINT32_MAX);
  assert(win->block[wr].exit==AIR_JMP && win->block[wl].exit==AIR_JNZ);
  air_machine_code_dispose(&wm);
  air_text_free(w);air_text_free(pre);air_text_free(q);air_text_free(p);

  for(unsigned place=0;place<2;place++) for(unsigned alias=0;alias<2;alias++){
    p=production_fixture();
    f=air_text_function(p);
    uint64_t a=17,b=77,*out=alias?&a:&b;
    unsigned block=place?PROD_RIGHT_TEST:PROD_RIGHT;
    add_volatile(f,block,&a,out);
    AirCfgSlotJoinGraph strict;
    assert(!air_cfg_open_slot_join_graph(f,&strict)); /* Old strict user is unchanged. */
    run=native_image(f,&size);
    unsigned nr=tagged_block(f,1000+PROD_RIGHT_TEST), nl=tagged_block(f,1000+PROD_LEFT_TEST);
    unsigned bodyk=tagged_block(f,1000+block);
    assert(nr!=UINT32_MAX && nl!=UINT32_MAX && bodyk!=UINT32_MAX);
    assert(f->block[nr].exit==AIR_JMP && f->block[nl].exit==AIR_JNZ);
    const AirBlock *body=&f->block[bodyk];
    unsigned seen=0;
    for(unsigned i=body->start;i<body->end;i++)
      if(air_is_scalar_memory(f->v[i].op))
        assert(air_mem_is_volatile(&f->v[i]) && f->v[i].line==201+seen++);
    assert(seen==4);
    for(unsigned i=0;i<1024;i++){
      uint64_t x=input(i);
      a=17;b=77;
      assert(run(x)==oracle(x));
      assert(a==(x<10?18:17) && b==(!alias && x<10?18:77));
    }
    assert(!munmap((void*)run,size));
    air_text_free(p);
  }

  /* These routes still reach earlier in the actual native pipeline; a
   * failed first candidate may not spend the budget on the other arm. */
  for(unsigned variant=0;variant<3;variant++){
    p=production_fixture();f=air_text_function(p);
    if(variant==0) {
      /* A dynamic overwrite cannot be independently folded by the ordinary
       * local pass. It changes the selected comparison for real inputs. */
      AirValue overwrite={.op=AIR_VSET,.type=AIR_U64,.a=RIGHT_SET-1};
      insert_values(f,PROD_RIGHT,f->block[PROD_RIGHT].end,&overwrite,1);
    } else if(variant==1){ f->block[PROD_LEFT_TEST].target=PROD_RIGHT_TEST;f->v[10].imm=40; }
    else { f->block[PROD_RIGHT_RET].exit=AIR_JMP;f->block[PROD_RIGHT_RET].target=PROD_SOURCE; }
    assert(air_valid(f));
    run=native_image(f,&size);
    unsigned vr=tagged_block(f,1000+PROD_RIGHT_TEST), vl=tagged_block(f,1000+PROD_LEFT_TEST);
    assert(vr!=UINT32_MAX && vl!=UINT32_MAX);
    assert(f->block[vr].exit==AIR_JNZ && f->block[vl].exit==AIR_JNZ);
    if(variant==0) assert(run(3)==4103);
    if(variant==1) assert(run(30)==shared_oracle(30));
    /* For the cyclic arm, only run the exiting input. */
    if(variant==2) assert(run(11)==oracle(11));
    assert(!munmap((void*)run,size));
    air_text_free(p);
  }
}
#endif

static void check_positive(void) {
  AirTextProgram *a=fixture(), *b=fixture(), *c=fixture();
  AirFunction *orig=air_text_function(a), *edit=air_text_function(b), *legacy=air_text_function(c);
  unsigned last[NV], predecessors[NB];
  AirAllocation alloc={.last=last};
  for (unsigned k=0;k<NB;k++) air_liveness_block(legacy,&alloc,&legacy->block[k]);
  air_fold_edge_branches(legacy,&alloc,predecessors);
  assert(legacy->block[LEFT_TEST].exit==AIR_JNZ && legacy->block[RIGHT_TEST].exit==AIR_JNZ);
  /* The other literal-threading path cannot skip a live bridge store either. */
  assert(last[LEFT_SET] && last[RIGHT_SET]);

  AirCfgSlotJoinGraph g;
  AirCfgBridgeBranch p;
  assert(air_cfg_open_slot_join_graph(edit,&g));
  assert(air_cfg_prove_bridge_branch(&g,SOURCE,AIR_CFG_EDGE_TAKEN,&p));
  assert(p.first.to==RIGHT && p.through.to==RIGHT_TEST && p.through.kind==AIR_CFG_EDGE_JUMP &&
         p.chosen.kind==AIR_CFG_EDGE_TAKEN && p.chosen.to==RIGHT_RET && p.slot==0 && p.type==AIR_U64);
  assert(!air_cfg_commit_bridge_branch(orig,&p)); /* Foreign clone. */
  assert(air_cfg_commit_bridge_branch(edit,&p));
  assert(!air_cfg_commit_bridge_branch(edit,&p));
  assert(air_cfg_open_slot_join_graph(edit,&g));
  assert(air_cfg_prove_bridge_branch(&g,SOURCE,AIR_CFG_EDGE_NOT_TAKEN,&p));
  assert(p.first.to==LEFT && p.through.to==LEFT_TEST && p.through.kind==AIR_CFG_EDGE_NEXT &&
         p.chosen.kind==AIR_CFG_EDGE_NOT_TAKEN && p.chosen.to==LEFT_RET);
  assert(air_cfg_commit_bridge_branch(edit,&p) && air_valid(edit));
  assert(!memcmp(edit->v,orig->v,NV*sizeof *edit->v));
  for (unsigned k=0;k<NB;k++) {
    AirBlock before=orig->block[k], after=edit->block[k];
    if (k==RIGHT_TEST) { before.exit=AIR_JMP; before.result=0; }
    if (k==LEFT_TEST) { before.exit=AIR_NEXT; before.target=before.result=0; }
    assert(before.exit==after.exit && before.target==after.target && before.result==after.result &&
           before.start==after.start && before.end==after.end && before.line==after.line);
  }
  for (unsigned i=0;i<1024;i++) {
    uint64_t n=input(i);
    assert(interpreted(orig,n)==oracle(n) && interpreted(edit,n)==oracle(n));
  }
#if defined(AIR_CFG_TEST_NATIVE)
  native(orig,oracle);
  native(edit,oracle);
#endif
  air_text_free(c);
  air_text_free(b);
  air_text_free(a);
}

static void check_negative(void) {
  for (unsigned variant=0;variant<19;variant++) {
    AirTextProgram *p=fixture();
    AirFunction *f=air_text_function(p);
    AirCfgSlotJoinGraph g;
    AirCfgBridgeBranch old;
    assert(air_cfg_open_slot_join_graph(f,&g));
    assert(air_cfg_prove_bridge_branch(&g,SOURCE,AIR_CFG_EDGE_TAKEN,&old));
    switch (variant) {
    case 0: f->block[LEFT].exit=AIR_JMP; f->block[LEFT].target=RIGHT; break; /* Shared bridge. */
    case 1: f->block[LEFT_TEST].target=RIGHT_TEST; f->v[10].imm=40; break; /* Shared later JNZ. */
    case 2: f->v[RIGHT_SET].imm=0; break; /* Clobbers x, leaves the other slot unwritten on this path. */
    case 3: f->v[RIGHT_BEFORE]=(AirValue){.type=AIR_U64,.op=AIR_VSET,.a=21}; break;
    case 4: f->v[RIGHT_READ].imm=1; break; /* Different tested slot. */
    case 5: f->v[RIGHT_READ].type=AIR_I64; break; /* Different typed slot. */
    case 6: /* Clobber between source read and source exit. */
      f->v[SOURCE_CMP]=(AirValue){.type=AIR_U64,.op=AIR_VSET,.a=SOURCE_LIT};
      f->block[SOURCE].result=2; /* Prior direct slot-read is the actual branch condition. */
      break;
    case 7: f->block[RIGHT_RET].exit=AIR_JMP; f->block[RIGHT_RET].target=SOURCE; break;
    case 8: f->v[RIGHT_LIMIT].imm=7; break; /* x < 10 does not imply x < 7. */
    case 9: f->v[RIGHT_LIMIT].imm=19; break; /* Fresh proof still valid, stale query. */
    case 10: f->v[SOURCE_LIT].imm=11; break; /* Fresh proof still valid, stale fact. */
    case 11: f->v[RIGHT_BEFORE]=(AirValue){.type=AIR_U64,.op=AIR_LOAD,.a=21,.aux=8}; break;
    case 12: f->v[RIGHT_AFTER]=(AirValue){.type=AIR_U64,.op=AIR_STORE,.a=21,.b=21,.aux=8}; break;
    case 13:
      f->calls=calloc(1,sizeof *f->calls); assert(f->calls);
      f->ncalls=f->callcap=1; f->v[RIGHT_AFTER]=(AirValue){.type=AIR_U64,.op=AIR_CALL,.a=21};
      break;
    case 14:
      f->frame_size=8;
      f->v[18]=(AirValue){.type=AIR_U64,.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8}; break;
    case 15: f->v[RIGHT_BEFORE].debug_location=42; break;
    case 16: f->v[RIGHT_SET].op=AIR_NOP; break; /* Do not count empty/pure-only forwarding. */
    case 17: f->block[SOURCE].target=LEFT; break; /* Duplicate physical incoming arms. */
    case 18: f->block[RIGHT_TEST].target=LEFT_BAD; break; /* Stale edge, still provable. */
    }
    assert(air_valid(f));
    AirBlock blocks[NB]; memcpy(blocks,f->block,sizeof blocks);
    AirValue values[NV]; memcpy(values,f->v,sizeof values);
    AirCfgBridgeBranch attempt={0};
    bool reproved=air_cfg_open_slot_join_graph(f,&g) &&
      air_cfg_prove_bridge_branch(&g,SOURCE,AIR_CFG_EDGE_TAKEN,&attempt);
    assert(reproved==(variant==9 || variant==10 || variant==18));
    assert((attempt.owner!=NULL)==reproved);
    assert(!air_cfg_commit_bridge_branch(f,&old));
    assert(!memcmp(blocks,f->block,sizeof blocks) && !memcmp(values,f->v,sizeof values));
    if (variant==1) { /* Shared entry actually needs the false arm. */
      for (unsigned i=0;i<64;i++) assert(interpreted(f,i)==shared_oracle(i));
#if defined(AIR_CFG_TEST_NATIVE)
      native(f,shared_oracle);
#endif
      f->block[RIGHT_TEST].exit=AIR_JMP;
      f->block[RIGHT_TEST].result=0;
      assert(interpreted(f,30)==1230 && shared_oracle(30)==4230);
    }
    if (variant==3) assert(interpreted(f,3)==4103); /* The local write changes the outcome. */
    if (variant==8) assert(interpreted(f,9)==4109); /* A non-implied value hits the false arm. */
    air_text_free(p);
  }
}

int main(void) {
  check_positive();
  check_negative();
#if defined(AIR_CFG_TEST_NATIVE)
  check_production();
#endif
}
