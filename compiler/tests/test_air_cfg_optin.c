/* A real loop that uses two predecessor edges into a shared trampoline. */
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
#include "air/cfg_explicit_rewrite.h"
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

enum { HOT=2, EXIT=3, OTHER=4, HEAD=5, VIA=7, NB=8 };
static const char program[]=
  "air 3\nfn sum u64 u64\nslot u64\nslot u64\n"
  "block 0\n"
  "0 = arg u64 0 0 0 0 0\n"
  "1 = vset u64 0 0 0 0 0\n"
  "2 = imm u64 0 0 0 0 0\n"
  "3 = vset u64 2 0 0 0 1\n"
  "jnz 0 5\n"
  "block 1\n4 = imm u64 0 0 0 0 0\nret 4\n"
  "block 2\n" /* Odd n: may finish at block 3. */
  "5 = vget u64 0 0 0 0 0\n"
  "6 = vget u64 0 0 0 0 1\n"
  "7 = add u64 5 6 0 0 0\n"
  "8 = vset u64 7 0 0 0 1\n"
  "9 = imm u64 0 0 0 0 1\n"
  "10 = sub u64 5 9 0 0 0\n"
  "11 = vset u64 10 0 0 0 0\n"
  "jnz 10 7\n"
  "block 3\n12 = vget u64 0 0 0 0 1\nret 12\n"
  "block 4\n" /* Even n: n-1>0, same trampoline, not the rewritten edge. */
  "13 = vget u64 0 0 0 0 0\n"
  "14 = vget u64 0 0 0 0 1\n"
  "15 = add u64 13 14 0 0 0\n"
  "16 = vset u64 15 0 0 0 1\n"
  "17 = imm u64 0 0 0 0 1\n"
  "18 = sub u64 13 17 0 0 0\n"
  "19 = vset u64 18 0 0 0 0\n"
  "jnz 18 7\n"
  "block 5\n" /* Header alternates the two loop latches. */
  "20 = vget u64 0 0 0 0 0\n"
  "21 = imm u64 0 0 0 0 1\n"
  "22 = and u64 20 21 0 0 0\n"
  "jnz 22 2\n"
  "block 6\njmp 4\n"
  "block 7\njmp 5\n";

static AirTextProgram *fixture(void) {
  AirTextProgram *p=air_text_parse(program,sizeof program-1,NULL);
  assert(p);
  AirFunction *f=air_text_function(p);
  assert(f->nb==NB && air_valid(f));
  /* Make the intentional metadata contract of the fixture explicit. */
  f->block[VIA].line=0;
  f->block[HOT].line=621;
  f->block[EXIT].line=622;
  f->v[f->block[HOT].result].debug_location=123;
  return p;
}

static bool same_block(const AirBlock *a,const AirBlock *b) {
  return a->start==b->start && a->end==b->end && a->result==b->result &&
         a->target==b->target && a->exit==b->exit && a->line==b->line;
}

static void check_positive(void) {
  AirTextProgram *p=fixture();
  AirFunction *f=air_text_function(p);
  AirBlock before[NB]; memcpy(before,f->block,sizeof before);
  unsigned nv=f->nv;
  /* Retargeting must not touch any value or hidden leftover block field. */
  assert(nv==23);
  AirValue values[23]; memcpy(values,f->v,sizeof values);
  AirCfg c;
  assert(air_cfg_analyze(f,&c) && c.headers==air_cfg_bit(HEAD));
  assert((air_cfg_dominator_chain(&c,HOT)&air_cfg_bit(HEAD))!=0);
  assert(f->block[HOT].target==VIA && f->block[OTHER].target==VIA);
  assert(air_rewrite_natural_taken(f,HOT));
  before[HOT].target=HEAD;
  assert(air_valid(f) && f->nb==NB && f->nv==nv);
  for(unsigned k=0;k<NB;k++)assert(same_block(&before[k],&f->block[k]));
  assert(!memcmp(values,f->v,sizeof values));
  assert(!air_rewrite_natural_taken(f,HOT)); /* Named edge no longer points at via. */
  assert(!air_rewrite_natural_taken(f,OTHER)); /* Its false edge already is head. */
  air_text_free(p);
}

static void attach_effect(AirFunction *f) {
  unsigned n=f->nv;
  f->v=realloc(f->v,(n+2)*sizeof *f->v); assert(f->v);
  f->v[n]=(AirValue){.type=AIR_U64,.op=AIR_IMM,.imm=17};
  f->v[n+1]=(AirValue){.type=AIR_U64,.op=AIR_VSET,.a=n,.imm=1};
  f->nv=f->vcap=n+2;
  f->block[VIA].end=n+2;
}

static void debug(void *unused, size_t pc, unsigned source) {
  (void)unused; (void)pc; (void)source;
}
static void check_rejected(void) {
  uint32_t counts[NB]={0};
  uint16_t probabilities[NB]={0};
  for(unsigned variant=0;variant<13;variant++){
    AirTextProgram *p=fixture();
    AirFunction *f=air_text_function(p);
    switch(variant){
    case 0: f->block[VIA].target=1; break; /* Backward layout leads to a return. */
    case 1: f->block[0].target=VIA; break; /* Extra pred bypasses header dominance. */
    case 2: attach_effect(f); break; /* Nonempty slot state transfer. */
    case 3: f->block[VIA].line=337; break;
    case 4: f->block_counts=counts; break;
    case 5: f->branch_prob=probabilities; break;
    case 6: f->x64_debug=debug; break;
    case 7: f->v[2]=(AirValue){.op=AIR_LADDR,.type=AIR_U64,.aux=VIA}; break;
    case 8: f->v[f->block[HOT].result].type=AIR_F64; break;
    case 9: f->block[HOT].target=EXIT; break; /* Both arms lead to its fallthrough. */
    case 10: /* The named source is no longer reachable through the header. */
      f->block[HEAD].exit=AIR_JMP; f->block[HEAD].target=OTHER; break;
    case 11: /* Even a direct frame read is not an empty state transfer. */
      attach_effect(f);
      f->frame_size=8;
      f->v[f->nv-2]=(AirValue){.type=AIR_U64,.op=AIR_FRAME_ADDR,.imm=(uint64_t)-8};
      f->v[f->nv-1]=(AirValue){.type=AIR_U64,.op=AIR_LOAD,.a=f->nv-2,.aux=8};
      break;
    case 12: /* A live call in the latch also invalidates transparency. */
      attach_effect(f);
      assert(!f->calls);
      f->calls=calloc(1,sizeof *f->calls); assert(f->calls);
      f->ncalls=f->callcap=1;
      f->v[f->nv-1]=(AirValue){.type=AIR_U64,.op=AIR_CALL,.a=f->nv-2};
      break;
    }
    assert(air_valid(f));
    AirBlock before[NB]; memcpy(before,f->block,sizeof before);
    assert(!air_rewrite_natural_taken(f,HOT));
    for(unsigned k=0;k<NB;k++)assert(same_block(&before[k],&f->block[k]));
    air_text_free(p);
  }

  AirTextProgram *p=fixture();
  AirFunction *f=air_text_function(p);
  AirCfgTakenEdge saved;
  AirCfg cfg;
  AirCfgEdgeFact incoming,latch,bad;
  unsigned head=0;
  assert(air_cfg_read_named_taken(f,HOT,&saved));
  assert(air_cfg_prepare_transparent_natural_loop(f,&saved,&cfg,&head) && head==HEAD);
  assert(air_cfg_query_edge(f,&cfg,HOT,VIA,&incoming) && incoming.kind==AIR_CFG_EDGE_TAKEN);
  assert(air_cfg_query_edge(f,&cfg,VIA,head,&latch) && latch.kind==AIR_CFG_EDGE_JUMP && latch.backedge);
  AirBlock before[NB]; memcpy(before,f->block,sizeof before);
  /* A real same-target predecessor does not authorize editing HOT. */
  assert(air_cfg_query_edge(f,&cfg,OTHER,VIA,&bad));
  assert(!air_cfg_commit_checked_loop(f,&saved,&bad,&latch));
  bad=latch; bad.backedge=0;
  assert(!air_cfg_commit_checked_loop(f,&saved,&incoming,&bad));
  for(unsigned k=0;k<NB;k++)assert(same_block(&before[k],&f->block[k]));
  f->block[HOT].result=f->block[HOT].start; /* Snapshot now stale. */
  assert(!air_cfg_commit_checked_loop(f,&saved,&incoming,&latch) && f->block[HOT].target==VIA);
  assert(!air_rewrite_natural_taken(f,UINT32_MAX));
  air_text_free(p);
}

static unsigned minimum_fuel(const AirFunction *f,uint64_t n) {
  for(unsigned fuel=0;fuel<100;fuel++){
    uint64_t out=UINT64_MAX;
    AirInterpretStatus s=air_interpret_scalar(f,&n,1,fuel,&out);
    if(s==AIR_INTERPRET_OK){assert(out==n*(n+1)/2);return fuel;}
    assert(s==AIR_INTERPRET_FUEL_EXHAUSTED && out==UINT64_MAX);
  }
  assert(!"small loop must finish");
  return 0;
}

static void check_interpreted(void) {
  AirTextProgram *old=fixture(), *changed=fixture();
  const AirFunction *a=air_text_function(old);
  AirFunction *b=air_text_function(changed);
  assert(air_rewrite_natural_taken(b,HOT));
  for(uint64_t n=0;n<1024;n++){
    uint64_t original=UINT64_MAX, candidate=UINT64_MAX;
    assert(air_interpret_scalar(a,&n,1,20000,&original)==AIR_INTERPRET_OK);
    assert(air_interpret_scalar(b,&n,1,20000,&candidate)==AIR_INTERPRET_OK);
    assert(original==n*(n+1)/2 && candidate==original);
  }
  /* n=2 visits VIA only through OTHER. With n=3, HOT takes the named
   * edge once as well, so bypassing it removes exactly one terminator. */
  assert(minimum_fuel(a,2)==minimum_fuel(b,2));
  assert(minimum_fuel(a,3)==1+minimum_fuel(b,3));
  air_text_free(changed);
  air_text_free(old);
}

#if defined(__linux__) && defined(__x86_64__)
static void check_native(bool try_rewrite,bool effectful) {
  AirTextProgram *p=fixture();
  AirFunction *f=air_text_function(p);
  if(effectful)attach_effect(f);
  if(try_rewrite)assert(air_rewrite_natural_taken(f,HOT)==!effectful);
  AirMachineCode mc={0};
  AirRelocs rel={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,&rel,NULL));
  assert(mc.size>0 && !rel.count);
  void *exec=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(exec!=MAP_FAILED);
  memcpy(exec,mc.bytes,mc.size);
  assert(!mprotect(exec,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t)=exec;
  for(uint64_t n=0;n<1024;n++) {
    /* The latch stores 17 before the last pass; it is not transparent. */
    uint64_t expected=effectful && n>1 ? 18 : n*(n+1)/2;
    assert(fn(n)==expected);
  }
  assert(!munmap(exec,mc.size));
  air_relocs_dispose(&rel);
  air_machine_code_dispose(&mc);
  air_text_free(p);
}
#endif

int main(void) {
  check_positive();
  check_rejected();
  check_interpreted();
#if defined(__linux__) && defined(__x86_64__)
  check_native(false,false);
  check_native(true,false);
  check_native(true,true);
#endif
}
