/* The generated AIR rule must be reachable through the real native compiler,
 * preserve a live two-input slot, and retain unrelated volatile operations. */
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
#include <inttypes.h>
#include <stdio.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif
#include "air/air.h"
#include "air/block_cfg.h"
#include "air/cfg_repeated_test.h"
#include "air/interpret.h"
#include "air/text.h"

enum { XTEST=2, XFALSE=3, YTEST=5, JOIN=6, POISON=7, YFALSE=8, TRUE_BODY=9 };
static const char src[] =
 "air 3\nfn join u64 u64 u64 u64\nslot u64\n"
 "block 0\n0 = arg u64 0 0 0 0 0\njnz 0 4\n"
 "block 1\n1 = arg u64 0 0 0 0 1\n2 = vset u64 1 0 0 0 0\nnext\n"
 "block 2\n3 = vget u64 0 0 0 0 0\n4 = imm u64 0 0 0 0 9\n"
             "5 = icmp bool 3 4 0 6 0\njnz 5 6\n"
 "block 3\n6 = imm u64 0 0 0 0 49153\nret 6\n"
 "block 4\n7 = arg u64 0 0 0 0 2\n8 = vset u64 7 0 0 0 0\nnext\n"
 "block 5\n9 = vget u64 0 0 0 0 0\n10 = imm u64 0 0 0 0 9\n"
             "11 = icmp bool 9 10 0 9 0\njnz 11 8\n"
 "block 6\n12 = vget u64 0 0 0 0 0\n13 = imm u64 0 0 0 0 9\n"
             "14 = icmp bool 12 13 0 6 0\njnz 14 9\n"
 "block 7\n15 = imm u64 0 0 0 0 49155\nret 15\n"
 "block 8\n16 = imm u64 0 0 0 0 49154\nret 16\n"
 "block 9\n17 = vget u64 0 0 0 0 0\nret 17\n";

static AirTextProgram *parse_fixture(const char *text) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(text,strlen(text),&e);
  if (!p) fprintf(stderr,"parse %u: %s\n",e.line,e.message);
  assert(p && air_valid(air_text_function(p)));
  return p;
}
static AirTextProgram *fixture(void) { return parse_fixture(src); }

static uint64_t eval(AirFunction *f, uint64_t a, uint64_t b, uint64_t c) {
  uint64_t args[]={a,b,c}, got=UINT64_MAX;
  assert(air_interpret_scalar(f,args,3,200,&got)==AIR_INTERPRET_OK);
  return got;
}
static uint64_t oracle(uint64_t a,uint64_t b,uint64_t c) {
  return a ? (c<9?c:49154) : (b<9?b:49153);
}
#if defined(__linux__) && defined(__x86_64__)
static uint64_t (*native_image(AirFunction *f, size_t *len))(uint64_t,uint64_t,uint64_t) {
  AirMachineCode mc={0}; AirRelocs rel={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,f,&mc,&rel,NULL));
  assert(mc.size && !rel.count);
  *len=mc.size;
  void *p=mmap(NULL,*len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,mc.bytes,*len);
  assert(!mprotect(p,*len,PROT_READ|PROT_EXEC));
  air_machine_code_dispose(&mc); air_relocs_dispose(&rel);
  return (uint64_t (*)(uint64_t,uint64_t,uint64_t))p;
}

/* Insert unrelated volatile effects into the same join block. All memory
 * addresses belong to live caller-owned test objects; the exact shared
 * predicate still reads only the virtual slot unless subject is true. */
static void add_memory(AirFunction *f,uint64_t *a,uint64_t *b,int subject) {
  const unsigned cut=f->block[JOIN].start, n=8;
  AirValue *v=realloc(f->v,(f->nv+n)*sizeof *v);
  assert(v && cut==12);
  f->v=v;
  memmove(v+cut+n,v+cut,(f->nv-cut)*sizeof *v);
  f->nv=f->vcap=f->nv+n;
  const int m=8|AIR_MEM_VOLATILE;
  v[12]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=(uintptr_t)a};
  v[13]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=12,.aux=m,.line=101};
  v[14]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=1};
  v[15]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=13,.b=14};
  v[16]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=12,.b=15,.aux=m,.line=102};
  v[17]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=12,.aux=m,.line=103};
  v[18]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=(uintptr_t)b};
  v[19]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=18,.b=17,.aux=m,.line=104};
  if(subject) v[20]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=12,.aux=m,.line=105};
  v[22].a+=n;
  v[22].b+=n;
  for(unsigned k=JOIN;k<f->nb;k++){
    AirBlock *blk=&f->block[k];
    if(k!=JOIN) blk->start+=n;
    blk->end+=n;
    blk->result+=n;
  }
  assert(air_valid(f));
}

static int volatile_order(const AirFunction *f) {
  const AirBlock *b=&f->block[JOIN];
  int seen=0;
  for(unsigned i=b->start;i<b->end;i++){
    const AirValue *v=&f->v[i];
    if(v->op!=AIR_LOAD && v->op!=AIR_STORE) continue;
    assert(air_mem_is_volatile(v) && v->line==101+seen++);
  }
  return seen;
}

static void native_volatile(void) {
  for(int subject=0;subject<2;subject++) for(int alias=0;alias<2;alias++){
    AirTextProgram *p=fixture();
    AirFunction *f=air_text_function(p);
    uint64_t a=8,b=77,*out=alias?&a:&b;
    add_memory(f,&a,out,subject);
    AirCfgRepeatedTest proof;
    assert(air_cfg_prove_repeated_test(f,JOIN,&proof)==!subject);
    size_t len;
    uint64_t (*run)(uint64_t,uint64_t,uint64_t)=native_image(f,&len);
    assert(f->block[JOIN].exit==(subject?AIR_JNZ:AIR_JMP));
    assert(volatile_order(f)==4+subject);
    for(unsigned s=0;s<2;s++) for(uint64_t x=0;x<16;x++) for(uint64_t y=0;y<16;y++){
      a=8; b=77;
      const uint64_t selected=s?y:x;
      const uint64_t got=run(s,x,y);
      if(selected>=9) assert(got==oracle(s,x,y) && a==8 && b==77);
      else assert(got==(subject?49155:selected) && a==9 && *out==9);
    }
    assert(!munmap((void*)run,len));
    air_text_free(p);
  }
}
#endif

/* XTEST contributes its taken edge directly, while YTEST's physical
 * false edge travels through a NEXT and a JMP. Generic empty-target
 * forwarding cannot retarget that one physical edge. */
enum { VIA_NEXT=6, VIA_JUMP=7, BR_JOIN=8, BR_TRUE=11 };
static const char bridged_src[] =
 "air 3\nfn join u64 u64 u64 u64\nslot u64\n"
 "block 0\n0 = arg u64 0 0 0 0 0\njnz 0 4\n"
 "block 1\n1 = arg u64 0 0 0 0 1\n2 = vset u64 1 0 0 0 0\nnext\n"
 "block 2\n3 = vget u64 0 0 0 0 0\n4 = imm u64 0 0 0 0 9\n"
             "5 = icmp bool 3 4 0 6 0\njnz 5 8\n"
 "block 3\n6 = imm u64 0 0 0 0 49153\nret 6\n"
 "block 4\n7 = arg u64 0 0 0 0 2\n8 = vset u64 7 0 0 0 0\nnext\n"
 "block 5\n9 = vget u64 0 0 0 0 0\n10 = imm u64 0 0 0 0 9\n"
             "11 = icmp bool 9 10 0 9 0\njnz 11 10\n"
 "block 6\n12 = imm u64 0 0 0 0 99\n13 = copy u64 12 0 0 0 0\nnext\n"
 "block 7\njmp 8\n"
 "block 8\n14 = vget u64 0 0 0 0 0\n15 = imm u64 0 0 0 0 9\n"
             "16 = icmp bool 14 15 0 6 0\njnz 16 11\n"
 "block 9\n17 = imm u64 0 0 0 0 49155\nret 17\n"
 "block 10\n18 = imm u64 0 0 0 0 49154\nret 18\n"
 "block 11\n19 = vget u64 0 0 0 0 0\nret 19\n";

static void bridged_test(void) {
  unsigned last[32];
  AirAllocation a={.last=last,.cap=32};
  for (unsigned mode=0;mode<4;mode++) {
    unsigned invert=mode&1, trusted=mode>>1;
    AirTextProgram *p=parse_fixture(bridged_src);
    AirTextProgram *m=parse_fixture(bridged_src);
    AirFunction *f=air_text_function(p), *machine=air_text_function(m);
    f->skip_verify=machine->skip_verify=trusted;
    if (invert) f->v[16].aux=machine->v[16].aux=AIR_CC_UGE;
    AirCfgRepeatedTest proof;
    assert(air_cfg_prove_repeated_test(f,BR_JOIN,&proof) && proof.truth==!invert);
    assert(proof.incoming==(air_cfg_bit(XTEST)|air_cfg_bit(VIA_JUMP)) &&
           proof.taken==air_cfg_bit(XTEST) && proof.fallthrough==air_cfg_bit(YTEST));
    assert(proof.bridge_prev[VIA_NEXT]==YTEST+1 && proof.bridge_prev[VIA_JUMP]==VIA_NEXT+1);
    AirBlock before[12]; AirValue values[20];
    assert(f->nb==12 && f->nv==20);
    memcpy(before,f->block,sizeof before);
    memcpy(values,f->v,sizeof values);
    assert(air_rewrite_repeated_test_join(f,&a,BR_JOIN) && air_valid(f));
    assert(f->block[BR_JOIN].exit==(invert?AIR_NEXT:AIR_JMP) &&
           f->block[BR_JOIN].target==(invert?0:BR_TRUE));
    for (unsigned k=0;k<f->nb;k++)
      if (k!=BR_JOIN) assert(!memcmp(&before[k],&f->block[k],sizeof before[k]));
    assert(!memcmp(values,f->v,sizeof values));
#if defined(__linux__) && defined(__x86_64__)
    size_t len;
    uint64_t (*run)(uint64_t,uint64_t,uint64_t)=native_image(machine,&len);
    assert(machine->block[BR_JOIN].exit==(invert?AIR_NEXT:AIR_JMP));
#endif
    const uint64_t cases[]={0,1,7,8,9,10,UINT64_MAX};
    for (unsigned s=0;s<2;s++) for (unsigned i=0;i<sizeof cases/sizeof *cases;i++)
      for (unsigned j=0;j<sizeof cases/sizeof *cases;j++) {
        uint64_t x=cases[i], y=cases[j], selected=s?y:x;
        uint64_t expected=invert && selected<9?49155:oracle(s,x,y);
        assert(eval(f,s,x,y)==expected);
#if defined(__linux__) && defined(__x86_64__)
        assert(run(s,x,y)==expected);
#endif
      }
#if defined(__linux__) && defined(__x86_64__)
    assert(!munmap((void*)run,len));
#endif
    air_text_free(p); air_text_free(m);
  }
  for (unsigned i=0;i<5;i++) {
    AirTextProgram *p=parse_fixture(bridged_src);
    AirFunction *f=air_text_function(p);
    AirCfgRepeatedTest proof;
    assert(air_cfg_prove_repeated_test(f,BR_JOIN,&proof));
    uint64_t memory=0;
    switch (i) {
    case 0: /* New entry midway through the chain; join inputs unchanged. */
      f->block[XFALSE].exit=AIR_JMP;
      f->block[XFALSE].result=0;
      f->block[XFALSE].target=VIA_NEXT;
      break;
    case 1: /* 99 overwrites the subject after taking the proved edge. */
      f->v[13].op=AIR_VSET;
      break;
    case 2: /* Even an unrelated, valid volatile write is not transparent. */
      f->v[12].imm=(uintptr_t)&memory;
      f->v[13]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=12,.b=12,.aux=8|AIR_MEM_VOLATILE};
      break;
    case 3: /* Both arms hit the same destination; no definite polarity. */
      f->block[YTEST].target=VIA_NEXT;
      break;
    case 4: /* Reachable cycle, even though its edge does not enter the join. */
      f->block[XFALSE].exit=AIR_JMP;
      f->block[XFALSE].result=0;
      f->block[XFALSE].target=1;
      break;
    }
    assert(air_valid(f));
    assert(!air_cfg_commit_repeated_test(f,&a,&proof));
    assert(!air_rewrite_repeated_test_join(f,&a,BR_JOIN));
    assert(f->block[BR_JOIN].exit==AIR_JNZ);
    air_text_free(p);
  }
  for (unsigned extra=AIR_CFG_REPEATED_BRIDGE_HOPS-2;
       extra<=AIR_CFG_REPEATED_BRIDGE_HOPS-1;extra++) {
    AirTextProgram *p=parse_fixture(bridged_src);
    AirFunction *f=air_text_function(p);
    AirBlock *b=realloc(f->block,(f->nb+extra)*sizeof *b);
    assert(b);
    f->block=b;
    memmove(b+BR_JOIN+extra,b+BR_JOIN,(f->nb-BR_JOIN)*sizeof *b);
    f->nb+=extra;
    f->bcap=f->nb;
    for (unsigned k=0;k<f->nb;k++) {
      if (k>=BR_JOIN && k<BR_JOIN+extra) {
        unsigned at=b[BR_JOIN+extra].start;
        b[k]=(AirBlock){.start=at,.end=at,.exit=AIR_NEXT};
      } else if (k!=VIA_JUMP && (b[k].exit==AIR_JMP || b[k].exit==AIR_JNZ) &&
                 b[k].target>=BR_JOIN) {
        b[k].target+=extra;
      }
    }
    AirCfgRepeatedTest proof;
    assert(air_valid(f));
    assert(air_cfg_prove_repeated_test(f,BR_JOIN+extra,&proof)==
           (extra+2==AIR_CFG_REPEATED_BRIDGE_HOPS));
    air_text_free(p);
  }
}

int main(void) {
  AirTextProgram *a=fixture(),*b=fixture(),*opt=fixture(),*nc1=fixture(),*nc2=fixture();
  AirFunction *base=air_text_function(a),*gold=air_text_function(b),*o=air_text_function(opt);
  AirCfg cfg; AirCfgEdgeFact x,y;
  assert(air_cfg_analyze(base,&cfg) && !cfg.headers);
  assert(air_cfg_query_edge(base,&cfg,XTEST,JOIN,&x) && x.kind==AIR_CFG_EDGE_TAKEN);
  assert(air_cfg_query_edge(base,&cfg,YTEST,JOIN,&y) && y.kind==AIR_CFG_EDGE_NOT_TAKEN);
  AirAllocation al={0};
  assert(air_optimize(o,&al) && o->block[JOIN].exit==AIR_JNZ);
  free(al.last);free(al.reg);free(al.spill);
  puts("Exact default optimizer leaves the multipredecessor JOIN conditional");
  AirCfgRepeatedTest proof;
  unsigned last[32];
  AirAllocation proof_alloc={.last=last,.cap=32};
  assert(air_cfg_prove_repeated_test(gold,JOIN,&proof));
  assert(proof.truth==1 && proof.taken==air_cfg_bit(XTEST) &&
         proof.fallthrough==air_cfg_bit(YTEST));
  assert(air_rewrite_repeated_test_join(gold,&proof_alloc,JOIN));
  assert(air_valid(gold) && gold->block[JOIN].exit==AIR_JMP &&
         gold->block[JOIN].target==TRUE_BODY);
#if defined(__linux__) && defined(__x86_64__)
  AirFunction *n1=air_text_function(nc1),*n2=air_text_function(nc2);
  assert(n1->block[JOIN].exit==AIR_JNZ);
  n2->block[JOIN]=gold->block[JOIN];
  /* Stable identity tags: unreachable-block cleanup renumbers blocks. */
  for(unsigned k=0;k<n1->nb;k++) n1->block[k].line=(int)(1000+k);
  size_t l1,l2;
  uint64_t (*f1)(uint64_t,uint64_t,uint64_t)=native_image(n1,&l1);
  uint64_t (*f2)(uint64_t,uint64_t,uint64_t)=native_image(n2,&l2);
  /* f1 was neither hand-edited nor passed to the explicit adapter: the
   * generated rule must actually fire during default native compilation. */
  unsigned join=UINT32_MAX, truth=UINT32_MAX;
  for(unsigned k=0;k<n1->nb;k++) {
    if(n1->block[k].line==(int)(1000+JOIN)) join=k;
    if(n1->block[k].line==(int)(1000+TRUE_BODY)) truth=k;
  }
  assert(join!=UINT32_MAX && truth!=UINT32_MAX &&
         n1->block[join].exit==AIR_JMP && n1->block[join].target==truth);
#endif
  unsigned vectors=0;
  const uint64_t v[]={0,1,2,7,8,9,10,11,UINT64_C(0x7fffffffffffffff),
                      UINT64_C(0x8000000000000000),UINT64_MAX};
  for(unsigned s=0;s<2;s++)
    for(unsigned i=0;i<sizeof v/sizeof *v;i++)
      for(unsigned j=0;j<sizeof v/sizeof *v;j++){
        uint64_t expected=oracle(s,v[i],v[j]);
        assert(eval(base,s,v[i],v[j])==expected && eval(gold,s,v[i],v[j])==expected);
#if defined(__linux__) && defined(__x86_64__)
        assert(f1(s,v[i],v[j])==expected && f2(s,v[i],v[j])==expected);
#endif
        vectors++;
      }
  for(uint64_t i=0;i<4096;i++){
    uint64_t x=(i&1)?i&15:i*UINT64_C(0x5deece66d);
    uint64_t y=(i&2)?(i>>2)&15:~(i*UINT64_C(0x9e3779b97f4a7c15));
    assert(eval(base,i&1,x,y)==oracle(i&1,x,y) && eval(gold,i&1,x,y)==oracle(i&1,x,y));
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap((void*)f1,l1)&&!munmap((void*)f2,l2));
  native_volatile();
#endif

  /* Original named edge facts remain queryable after a third route is added:
   * that proves merely rechecking the two visible edges is insufficient. */
  assert(air_cfg_prove_repeated_test(base,JOIN,&proof));
  base->block[XFALSE].exit=AIR_JMP;
  base->block[XFALSE].result=0;
  base->block[XFALSE].target=JOIN;
  assert(air_valid(base));
  assert(air_cfg_query_edge(base,&cfg,XTEST,JOIN,&x) &&
         air_cfg_query_edge(base,&cfg,YTEST,JOIN,&y)); /* Stale snapshot accepted. */
  assert(!air_cfg_commit_repeated_test(base,&proof_alloc,&proof));
  assert(base->block[JOIN].exit==AIR_JNZ && eval(base,0,9,0)==49155);
  AirTextProgram *mixed=fixture();
  AirFunction *mf=air_text_function(mixed);
  mf->v[5].aux=AIR_CC_SLT; /* Signed edge may admit unsigned-varying input. */
  assert(air_valid(mf) && !air_cfg_prove_repeated_test(mf,JOIN,&proof));
  assert(eval(mf,0,UINT64_MAX,0)==49155);
  air_text_free(mixed);
  bridged_test();
  printf("AIR_CFG_REPEATED_JOIN_PASS oracle_vectors=%u plus 4096 seeded; stale and signed mismatch declined\n",
         vectors);
  air_text_free(a);air_text_free(b);air_text_free(opt);air_text_free(nc1);air_text_free(nc2);
}
