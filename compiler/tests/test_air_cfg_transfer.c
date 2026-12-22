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
#include "air/cfg_edge_transfer.h"
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

enum {
  HOT=2, EXIT=3, OTHER=4, HEAD=5, VIA=7, NB=8, SLOT=2, NV=39,
  HOT_LIT=17, HOT_SET=18, OTHER_LIT=27, OTHER_SET=28, HEAD_READ=29,
  VIA_LIT=37, VIA_SET=38
};
static const char program[]=
  "air 3\nfn sample u64 u64\nslot u64\nslot u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = imm u64 0 0 0 0 0\n"
  "3 = vset u64 2 0 0 0 1\n"
  "4 = imm u64 0 0 0 0 17\n"
  "5 = vset u64 4 0 0 0 2\n"
  "jnz 0 5\n"
  "block 1\n6 = imm u64 0 0 0 0 0\nret 6\n"
  "block 2\n" /* Odd n: already carries 17 on either exit. */
  "7 = vget u64 0 0 0 0 0\n"
  "8 = vget u64 0 0 0 0 1\n"
  "9 = add u64 7 8 0 0 0\n"
  "10 = vset u64 9 0 0 0 1\n"
  "11 = imm u64 0 0 0 0 1\n"
  "12 = sub u64 7 11 0 0 0\n"
  "13 = vset u64 12 0 0 0 0\n"
  "14 = imm u64 0 0 0 0 100\n"
  "15 = vset u64 14 0 0 0 2\n"
  "16 = nop u64 0 0 0 0 0\n"
  "17 = imm u64 0 0 0 0 17\n"
  "18 = vset u64 17 0 0 0 2\n"
  "jnz 12 7\n"
  "block 3\n19 = vget u64 0 0 0 0 1\nret 19\n"
  "block 4\n" /* Even n: sets 29 and needs the shared reset. */
  "20 = vget u64 0 0 0 0 0\n"
  "21 = vget u64 0 0 0 0 1\n"
  "22 = add u64 20 21 0 0 0\n"
  "23 = vset u64 22 0 0 0 1\n"
  "24 = imm u64 0 0 0 0 1\n"
  "25 = sub u64 20 24 0 0 0\n"
  "26 = vset u64 25 0 0 0 0\n"
  "27 = imm u64 0 0 0 0 29\n"
  "28 = vset u64 27 0 0 0 2\n"
  "jnz 25 7\n"
  "block 5\n" /* Different incoming values would change the returned sum. */
  "29 = vget u64 0 0 0 0 2\n"
  "30 = vget u64 0 0 0 0 1\n"
  "31 = nop u64 0 0 0 0 0\n"
  "32 = add u64 29 30 0 0 0\n"
  "33 = vset u64 32 0 0 0 1\n"
  "34 = vget u64 0 0 0 0 0\n"
  "35 = imm u64 0 0 0 0 1\n"
  "36 = and u64 34 35 0 0 0\n"
  "jnz 36 2\n"
  "block 6\njmp 4\n"
  "block 7\n"
  "37 = imm u64 0 0 0 0 17\n"
  "38 = vset u64 37 0 0 0 2\n"
  "jmp 5\n";

static AirTextProgram *fixture(void) {
  AirTextProgram *p=air_text_parse(program,sizeof program-1,NULL);
  assert(p);
  AirFunction *f=air_text_function(p);
  assert(f->nb==NB && f->nv==NV && air_valid(f));
  f->block[VIA].line=f->v[VIA_LIT].line=f->v[VIA_SET].line=0;
  return p;
}

static uint64_t expected_with_addend(uint64_t n,uint64_t addend) {
  return n*(n+1)/2+addend*n;
}
static uint64_t expected(uint64_t n) { return expected_with_addend(n,17); }

static unsigned minimum_fuel(const AirFunction *f,uint64_t n) {
  for (unsigned fuel=0;fuel<100;fuel++) {
    uint64_t got=UINT64_MAX;
    AirInterpretStatus s=air_interpret_scalar(f,&n,1,fuel,&got);
    if (s==AIR_INTERPRET_OK) { assert(got==expected(n)); return fuel; }
    assert(s==AIR_INTERPRET_FUEL_EXHAUSTED && got==UINT64_MAX);
  }
  assert(!"small loop must finish");
  return 0;
}

#if defined(__linux__) && defined(__x86_64__)
static void check_native(const AirFunction *f,uint64_t addend) {
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,f,&mc));
  assert(mc.size>0);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t)=exec;
  for (uint64_t n=0;n<1024;n++) assert(fn(n)==expected_with_addend(n,addend));
  assert(!munmap(exec,mc.size));
  air_machine_code_dispose(&mc);
}
#endif

static void check_inputs(AirFunction *f) {
  AirCfg c;
  AirCfgSlotInput input={.slot=UINT32_MAX};
  assert(air_cfg_analyze(f,&c));
  assert(air_cfg_query_slot_input(f,&c,HOT,VIA,SLOT,&input));
  assert(input.edge.kind==AIR_CFG_EDGE_TAKEN && input.slot==SLOT &&
         input.definition==HOT_SET && input.value==HOT_LIT && input.type==AIR_U64);
  assert(air_cfg_query_slot_input(f,&c,HOT,EXIT,SLOT,&input));
  assert(input.edge.kind==AIR_CFG_EDGE_NOT_TAKEN && input.value==HOT_LIT);
  assert(air_cfg_query_slot_input(f,&c,OTHER,VIA,SLOT,&input));
  assert(input.definition==OTHER_SET && input.value==OTHER_LIT);
  /* A distinct predecessor can carry a different slot value to the same
   * block. There is no single claimed value at the destination. */
  assert(f->v[HOT_LIT].imm!=f->v[OTHER_LIT].imm);
  assert(!air_cfg_query_slot_input(f,&c,HEAD,HOT,SLOT,&input)); /* Inherited. */
  assert(!air_cfg_query_slot_input(f,&c,HOT,HEAD,SLOT,&input)); /* No edge. */
  assert(!air_cfg_query_slot_input(f,&c,HOT,VIA,UINT32_MAX,&input));
  assert(input.definition==OTHER_SET && input.value==OTHER_LIT);
  f->v[VIA_LIT].imm=29; /* Header inputs now differ: entry 17, backedge 29. */
  assert(air_cfg_analyze(f,&c));
  assert(air_cfg_query_slot_input(f,&c,VIA,HEAD,SLOT,&input));
  assert(input.edge.backedge && input.definition==VIA_SET && input.value==VIA_LIT);
  assert(!air_cfg_query_slot_input(f,&c,HEAD,HOT,SLOT,&input));
  assert(input.definition==VIA_SET && input.value==VIA_LIT);
  f->v[VIA_LIT].imm=17;
}

static void check_positive(void) {
  AirTextProgram *old=fixture(), *changed=fixture();
  AirFunction *a=air_text_function(old), *b=air_text_function(changed);
  check_inputs(a);
  AirCfgSlotLatch p={0};
  assert(air_cfg_prove_same_slot_latch(b,HOT,&p));
  assert(p.owner==b && p.input.edge.from==HOT && p.input.edge.to==VIA &&
         p.latch.from==VIA && p.latch.to==HEAD && p.latch.backedge &&
         p.input.slot==SLOT && p.input.definition==HOT_SET &&
         p.input.value==HOT_LIT && p.read==HEAD_READ && p.reset==VIA_SET && p.bits==17);
  /* A proof belongs to its original IR. It cannot be used on a clone. */
  assert(!air_cfg_commit_same_slot_latch(a,&p));
  assert(air_cfg_commit_same_slot_latch(b,&p));
  assert(!air_cfg_commit_same_slot_latch(b,&p));
  assert(air_valid(b) && b->nb==a->nb && b->nv==a->nv);
  assert(!memcmp(a->v,b->v,NV*sizeof *a->v));
  for (unsigned k=0;k<NB;k++) {
    const AirBlock *x=&a->block[k], *y=&b->block[k];
    assert(x->start==y->start && x->end==y->end && x->result==y->result &&
           x->exit==y->exit && x->line==y->line && y->target==(k==HOT?HEAD:x->target));
  }
  for (uint64_t n=0;n<1024;n++) {
    uint64_t orig=UINT64_MAX,got=UINT64_MAX;
    assert(air_interpret_scalar(a,&n,1,30000,&orig)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(b,&n,1,30000,&got)==AIR_INTERPRET_OK);
    assert(orig==expected(n) && got==orig);
  }
  /* 2 visits only via OTHER; 3 also uses HOT->VIA once, saving two values
   * plus its jump. The incorrect all-predecessors rewrite changes n=2. */
  assert(minimum_fuel(a,2)==minimum_fuel(b,2));
  assert(minimum_fuel(a,3)==3+minimum_fuel(b,3));
#if defined(__linux__) && defined(__x86_64__)
  check_native(a,17);
  check_native(b,17);
#endif
  b->block[OTHER].target=HEAD;
  uint64_t n=2,wrong=UINT64_MAX;
  assert(air_interpret_scalar(b,&n,1,30000,&wrong)==AIR_INTERPRET_OK);
  assert(wrong==expected(n)+12);
  air_text_free(changed);
  air_text_free(old);
}

/* Keep the same shape but change only the carried slot's type/storage.
 * Signed input bits wrap in the word sum. Bool admits only canonical 0/1
 * and is made observable through a zero-test producing U64. */
static void check_other_type(AirType t,uint64_t a,uint64_t b,uint64_t addend) {
  AirTextProgram *p=fixture();
  AirFunction *f=air_text_function(p);
  f->vars[SLOT].type=t;
  const unsigned matched[]={4, 5, 14, 15, HOT_LIT, HOT_SET, OTHER_LIT,
                            OTHER_SET, HEAD_READ, VIA_LIT, VIA_SET};
  for (unsigned i=0;i<sizeof matched/sizeof matched[0];i++) f->v[matched[i]].type=t;
  f->v[4].imm=f->v[HOT_LIT].imm=f->v[VIA_LIT].imm=a;
  f->v[14].imm=f->v[OTHER_LIT].imm=b;
  if (t==AIR_BOOL) {
    f->v[31]=(AirValue){.type=AIR_U64,.op=AIR_ZERO,.a=HEAD_READ};
    f->v[32].a=31;
  }
  for (unsigned changed=0;changed<2;changed++) {
    for (uint64_t n=0;n<128;n++) {
      uint64_t got=UINT64_MAX;
      assert(air_interpret_scalar(f,&n,1,4000,&got)==AIR_INTERPRET_OK);
      assert(got==expected_with_addend(n,addend));
    }
#if defined(__linux__) && defined(__x86_64__)
    check_native(f,addend);
#endif
    if (!changed) {
      AirCfgSlotLatch proof;
      assert(air_cfg_prove_same_slot_latch(f,HOT,&proof) && proof.input.type==t);
      assert(air_cfg_commit_same_slot_latch(f,&proof));
    }
  }
  air_text_free(p);
}

static void debug(void *unused,size_t pc,unsigned source) {
  (void)unused; (void)pc; (void)source;
}

static void check_refusals(void) {
  for (unsigned test=0;test<22;test++) {
    AirTextProgram *base=fixture();
    AirFunction *f=air_text_function(base);
    AirCfgSlotLatch proof;
    assert(air_cfg_prove_same_slot_latch(f,HOT,&proof));
    switch (test) {
    case 0: f->v[HOT_LIT].imm=18; break; /* incoming value differs */
    case 1: f->v[VIA_LIT].imm=18; break; /* different reset */
    case 2: f->v[HOT_LIT].imm=f->v[VIA_LIT].imm=18; break; /* legal new proof; stale bits */
    case 3: f->v[HOT_SET].imm=1; break; /* earlier write, not the queried value */
    case 4: f->v[HOT_SET].a=14; break; /* same slot id, different input */
    case 5: f->v[HEAD_READ].op=AIR_IMM; break; /* header has no live-in read */
    case 6: f->v[VIA_SET].imm=1; break; /* same bits, different slot */
    case 7: f->v[VIA_SET].line=42; break;
    case 8: f->block[VIA].line=42; break;
    case 9: f->v[VIA_SET].debug_location=42; break;
    case 10: f->x64_debug=debug; break;
    case 11: f->block[HOT].result=7; break; /* new local condition */
    case 12: f->block[HOT].target=EXIT; break; /* duplicated JNZ arm */
    case 13: f->block[HEAD].exit=AIR_JMP; f->block[HEAD].target=OTHER; break;
    case 14: f->v[16]=(AirValue){.type=AIR_U64,.op=AIR_LOAD,.a=7,.aux=8}; break;
    case 15: f->v[16]=(AirValue){.type=AIR_U64,.op=AIR_STORE,.a=7,.b=14,.aux=8}; break;
    case 16:
      f->calls=calloc(1,sizeof *f->calls); assert(f->calls);
      f->ncalls=f->callcap=1;
      f->v[16]=(AirValue){.type=AIR_U64,.op=AIR_CALL,.a=7};
      break;
    case 17:
      f->frame_size=8;
      f->v[17]=(AirValue){.type=AIR_U64,.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8};
      /* The subsequent VSET carries a frame pointer across the edge. */
      break;
    case 18: f->v[16]=(AirValue){.type=AIR_U64,.op=AIR_LADDR,.aux=VIA}; break;
    case 19: f->v[HOT_SET].a=NV; break; /* invalid local operand */
    case 20: f->v[HOT_SET].type=AIR_I64; break; /* valid AIR structurally, invalid slot type */
    case 21: f->block[VIA].target=NB; break; /* invalid destination */
    }
    assert(air_valid(f)==(test!=19 && test!=21));
    AirBlock before[NB]; memcpy(before,f->block,sizeof before);
    AirValue values[NV]; memcpy(values,f->v,sizeof values);
    AirCfgSlotLatch failed={.bits=UINT64_MAX};
    bool reproved=air_cfg_prove_same_slot_latch(f,HOT,&failed);
    assert(reproved==(test==2 || test==11));
    if (!reproved) assert(failed.bits==UINT64_MAX);
    assert(!air_cfg_commit_same_slot_latch(f,&proof));
    assert(!memcmp(before,f->block,sizeof before) && !memcmp(values,f->v,sizeof values));
    air_text_free(base);
  }
}

int main(void) {
  check_positive();
  check_other_type(AIR_I64,UINT64_MAX-8,19,UINT64_MAX-8);
  check_other_type(AIR_BOOL,0,1,1);
  check_refusals();
}
