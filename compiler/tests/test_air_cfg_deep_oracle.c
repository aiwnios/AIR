/* Differential oracle for the opt-in rule: execute the actual AIR loop,
 * not a second implementation of its CFG matcher. */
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
#include <stdio.h>
#include <string.h>
#include "air/air.h"
#include "air/cfg_explicit_rewrite.h"
#include "air/cfg_edge_transfer.h"
#include "air/interpret.h"
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

enum {
  ENTRY, HOT, HOT_EXIT, COLD, COLD_EXIT, CHOOSE, TO_COLD, HEAD, EMPTY_EXIT, VIA, EXIT, NB,
  VALUE_CAP=128
};
enum { LEFT, SUM, EDGE, MODE, ADDRESS, NSLOT };
typedef enum {
  PURE, SLOT_WRITE, HOST_MEMORY, HOST_CALL, READ_ONLY, DUPLICATE,
  PHI_SAME, PHI_DIFFERENT, PHI_DUPLICATE
} FixtureKind;
enum { PHI_HOT=37, PHI_COLD=84 };
static bool typed_phi(FixtureKind kind) { return kind>=PHI_SAME; }

typedef struct {
  AirFunction f;
  AirValue v[VALUE_CAP];
  AirBlock b[NB];
  AirVar slots[NSLOT];
  AirCall calls[1];
  AirCallArg args[2];
  uint8_t param_f64[4];
} Fixture;

static uint64_t host_step(uint64_t *cell, uint64_t tag) {
  *cell=(*cell^tag)+7u;
  return *cell+11u;
}

static unsigned emit(Fixture *g, AirOp op, unsigned a, unsigned b,
                     uint64_t imm, unsigned aux) {
  unsigned n=g->f.nv++;
  assert(n<VALUE_CAP);
  g->v[n]=(AirValue){.type=AIR_U64,.op=op,.a=a,.b=b,.imm=imm,.aux=aux};
  return n;
}
static unsigned lit(Fixture *g,uint64_t x) { return emit(g,AIR_IMM,0,0,x,0); }
static unsigned get(Fixture *g,unsigned slot) { return emit(g,AIR_VGET,0,0,slot,0); }
static void set(Fixture *g,unsigned slot,unsigned value) {
  (void)emit(g,AIR_VSET,value,0,slot,0);
}
static unsigned bin(Fixture *g,AirOp op,unsigned a,unsigned b) { return emit(g,op,a,b,0,0); }
static void begin(Fixture *g,unsigned b) { g->b[b].start=g->f.nv; }
static void end(Fixture *g,unsigned b,AirExit exit,unsigned dst,unsigned cond) {
  g->b[b].end=g->f.nv;
  g->b[b].exit=exit;
  g->b[b].target=dst;
  g->b[b].result=cond;
}
static void jump(Fixture *g,unsigned b,unsigned dst) {
  begin(g,b);
  end(g,b,AIR_JMP,dst,0);
}

static void fixture(Fixture *g,FixtureKind kind) {
  memset(g,0,sizeof *g);
  g->f=(AirFunction){.v=g->v,.vcap=VALUE_CAP,.block=g->b,.nb=NB,.bcap=NB,
                     .vars=g->slots,.nvars=NSLOT,.varcap=NSLOT,.argc=4,
                     .param_f64=g->param_f64,.param_cap=4};
  for(unsigned i=0;i<NSLOT;i++)g->slots[i].type=AIR_U64;
  begin(g,ENTRY);
  unsigned left=emit(g,AIR_ARG,0,0,0,0);
  unsigned seed=emit(g,AIR_ARG,0,0,1,0);
  unsigned mode=emit(g,AIR_ARG,0,0,2,0);
  unsigned address=emit(g,AIR_ARG,0,0,3,0);
  set(g,LEFT,left);
  set(g,SUM,seed);
  unsigned salt=lit(g,UINT64_C(0xb1071e01923e7141));
  set(g,EDGE,bin(g,AIR_XOR,seed,salt));
  set(g,MODE,mode);
  set(g,ADDRESS,address);
  end(g,ENTRY,AIR_JMP,HEAD,0);

  begin(g,HOT);
  left=get(g,LEFT);
  unsigned sum=get(g,SUM);
  unsigned tag=get(g,EDGE);
  unsigned one=lit(g,1),two=lit(g,2),three=lit(g,3);
  set(g,SUM,bin(g,AIR_ADD,sum,bin(g,AIR_MUL,left,two)));
  /* Two definitions in HOT, none in COLD: one latest reaching write to
   * carry unchanged across the redirected edge, neither invented nor lost. */
  unsigned scaled=bin(g,AIR_MUL,tag,three);
  set(g,EDGE,scaled);
  if(typed_phi(kind))
    set(g,EDGE,lit(g,kind==PHI_DIFFERENT?PHI_COLD:PHI_HOT));
  else
    set(g,EDGE,bin(g,AIR_ADD,scaled,left));
  unsigned count=bin(g,AIR_SUB,left,one);
  set(g,LEFT,count);
  end(g,HOT,AIR_JNZ,(kind==DUPLICATE||kind==PHI_DUPLICATE)?HOT_EXIT:VIA,count);
  jump(g,HOT_EXIT,EXIT);

  begin(g,COLD);
  left=get(g,LEFT);
  sum=get(g,SUM);
  mode=get(g,MODE);
  unsigned seven=lit(g,7);
  one=lit(g,1);
  unsigned calc=bin(g,AIR_ADD,bin(g,AIR_MUL,left,seven),mode);
  set(g,SUM,bin(g,AIR_XOR,sum,calc));
  if(typed_phi(kind))set(g,EDGE,lit(g,PHI_COLD));
  count=bin(g,AIR_SUB,left,one);
  set(g,LEFT,count);
  end(g,COLD,AIR_JNZ,VIA,count);
  jump(g,COLD_EXIT,EXIT);

  begin(g,CHOOSE);
  left=get(g,LEFT);
  mode=get(g,MODE);
  one=lit(g,1);
  unsigned choice=bin(g,AIR_AND,bin(g,AIR_XOR,left,mode),one);
  end(g,CHOOSE,AIR_JNZ,HOT,choice);
  jump(g,TO_COLD,COLD);

  begin(g,HEAD);
  if(typed_phi(kind)) {
    sum=get(g,SUM);
    tag=get(g,EDGE);
    set(g,SUM,bin(g,AIR_XOR,sum,tag)); /* Observe the incoming slot at every entry. */
  }
  count=get(g,LEFT);
  end(g,HEAD,AIR_JNZ,CHOOSE,count);
  jump(g,EMPTY_EXIT,EXIT);

  begin(g,VIA);
  if(typed_phi(kind)) {
    set(g,EDGE,lit(g,PHI_HOT));
  } else if(kind==SLOT_WRITE) {
    tag=get(g,EDGE);
    unsigned bump=lit(g,13);
    set(g,EDGE,bin(g,AIR_ADD,tag,bump));
  } else if(kind==HOST_MEMORY) {
    unsigned ptr=get(g,ADDRESS);
    unsigned old=emit(g,AIR_LOAD,ptr,0,0,8);
    tag=get(g,EDGE);
    (void)emit(g,AIR_STORE,ptr,bin(g,AIR_ADD,old,tag),0,8);
  } else if(kind==HOST_CALL) {
    g->f.calls=g->calls;
    g->f.ncalls=g->f.callcap=1;
    g->f.call_args=g->args;
    g->f.ncall_args=g->f.call_argcap=2;
    g->calls[0]=(AirCall){.arg_start=0,.nargs=2};
    g->args[0].val=get(g,ADDRESS);
    g->args[1].val=get(g,EDGE);
    unsigned callee=lit(g,(uintptr_t)&host_step);
    tag=emit(g,AIR_CALL,callee,0,0,0);
    set(g,EDGE,tag);
  } else if(kind==READ_ONLY) {
    (void)get(g,EDGE);
  }
  end(g,VIA,AIR_JMP,HEAD,0);

  begin(g,EXIT);
  sum=get(g,SUM);
  tag=get(g,EDGE);
  unsigned finish=lit(g,31);
  end(g,EXIT,AIR_RET,0,bin(g,AIR_XOR,sum,bin(g,AIR_ADD,tag,finish)));

  g->b[HOT].line=111;
  g->b[EXIT].line=112;
  if(kind==PURE)g->v[g->b[HOT].result].debug_location=123;
  assert(air_valid(&g->f));
}

typedef struct { uint64_t result,cell; unsigned hot_edges; } Expected;
static Expected oracle(FixtureKind kind,uint64_t n,uint64_t seed,uint64_t mode,uint64_t cell) {
  uint64_t sum=seed,tag=seed^UINT64_C(0xb1071e01923e7141);
  unsigned hot_edges=0;
  if(!n && typed_phi(kind))sum^=tag;
  while(n) {
    if(typed_phi(kind))sum^=tag;
    bool hot=((n^mode)&1u)!=0;
    if(hot) {
      sum+=2*n;
      tag=typed_phi(kind)?(kind==PHI_DIFFERENT?PHI_COLD:PHI_HOT):3*tag+n;
    } else {
      sum^=7*n+mode;
      if(typed_phi(kind))tag=PHI_COLD;
    }
    --n;
    if(!n || (hot&&(kind==DUPLICATE||kind==PHI_DUPLICATE))) break;
    hot_edges+=hot;
    if(typed_phi(kind))tag=PHI_HOT;
    if(kind==SLOT_WRITE)tag+=13;
    if(kind==HOST_MEMORY)cell+=tag;
    if(kind==HOST_CALL) {
      cell=(cell^tag)+7;
      tag=cell+11;
    }
  }
  return (Expected){sum^(tag+31),cell,hot_edges};
}

static unsigned fuel(const AirFunction *f,const uint64_t args[4],uint64_t result) {
  unsigned lo=0,hi=10000;
  while(lo<hi) {
    unsigned mid=lo+(hi-lo)/2;
    uint64_t got=31;
    AirInterpretStatus s=air_interpret_scalar(f,args,4,mid,&got);
    if(s==AIR_INTERPRET_OK) {
      assert(got==result);
      hi=mid;
    } else {
      assert(s==AIR_INTERPRET_FUEL_EXHAUSTED && got==31);
      lo=mid+1;
    }
  }
  assert(lo<10000);
  return lo;
}

static void compared_scalar(const Fixture *g,FixtureKind kind) {
  for(unsigned n=0;n<65;n++)for(unsigned mode=0;mode<4;mode++) {
    uint64_t args[]={n,UINT64_C(0x81234af00db02224)^n,mode,0};
    uint64_t got=29;
    Expected expect=oracle(kind,args[0],args[1],args[2],0);
    AirInterpretStatus s=air_interpret_scalar(&g->f,args,4,10000,&got);
    if(kind==HOST_MEMORY || kind==HOST_CALL)
      assert(s==AIR_INTERPRET_UNSUPPORTED && got==29);
    else
      assert(s==AIR_INTERPRET_OK && got==expect.result);
  }
}

#if defined(__linux__) && defined(__x86_64__)
typedef uint64_t (*NativeEntry)(uint64_t,uint64_t,uint64_t,uint64_t *);
static void compared_native(const Fixture *g,FixtureKind kind) {
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&g->f,&mc) && mc.size>0);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  NativeEntry native;
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
  for(unsigned n=0;n<65;n++)for(unsigned mode=0;mode<4;mode++) {
    uint64_t seed=UINT64_C(0x81234af00db02224)^n,cell=19;
    Expected expect=oracle(kind,n,seed,mode,cell);
    assert(native(n,seed,mode,&cell)==expect.result && cell==expect.cell);
  }
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
}
#else
static void compared_native(const Fixture *g,FixtureKind kind) { (void)g; (void)kind; }
#endif

static void positive_oracle(void) {
  Fixture old,g,saved;
  fixture(&old,PURE);
  fixture(&g,PURE);
  memcpy(&saved,&g,sizeof g);
  assert(air_rewrite_natural_taken(&g.f,HOT));
  saved.b[HOT].target=HEAD;
  assert(!memcmp(&g,&saved,sizeof g) && air_valid(&g.f));
  assert(g.b[COLD].target==VIA && g.b[HOT_EXIT].target==EXIT &&
         g.b[COLD_EXIT].target==EXIT && g.b[EMPTY_EXIT].target==EXIT);
  assert(!air_rewrite_natural_taken(&g.f,HOT) && !memcmp(&g,&saved,sizeof g));
  compared_scalar(&old,PURE);
  compared_scalar(&g,PURE);
  compared_native(&old,PURE);
  compared_native(&g,PURE);
  for(unsigned n=0;n<33;n++)for(unsigned m=0;m<2;m++) {
    uint64_t args[]={n,UINT64_C(0xa07c025e8b019c04),m,0};
    Expected want=oracle(PURE,n,args[1],m,0);
    assert(fuel(&old.f,args,want.result)==fuel(&g.f,args,want.result)+want.hot_edges);
  }
}

static void rejected_oracle(void) {
  for(FixtureKind kind=SLOT_WRITE;kind<=DUPLICATE;kind++) {
    Fixture g,saved;
    fixture(&g,kind);
    memcpy(&saved,&g,sizeof g);
    assert(!air_rewrite_natural_taken(&g.f,HOT));
    assert(!memcmp(&g,&saved,sizeof g));
    compared_scalar(&g,kind);
    compared_native(&g,kind);
  }
  Fixture g,saved;
  fixture(&g,PURE);
  AirCfgTakenEdge edge;
  AirCfg cfg;
  AirCfgEdgeFact incoming,latch,bad;
  unsigned head=UINT32_MAX;
  assert(air_cfg_read_named_taken(&g.f,HOT,&edge));
  assert(air_cfg_prepare_transparent_natural_loop(&g.f,&edge,&cfg,&head) && head==HEAD);
  assert(air_cfg_query_edge(&g.f,&cfg,HOT,VIA,&incoming) && incoming.kind==AIR_CFG_EDGE_TAKEN);
  assert(air_cfg_query_edge(&g.f,&cfg,VIA,HEAD,&latch) && latch.backedge);
  memcpy(&saved,&g,sizeof g);
  assert(air_cfg_query_edge(&g.f,&cfg,COLD,VIA,&bad));
  assert(!air_cfg_commit_checked_loop(&g.f,&edge,&bad,&latch) && !memcmp(&g,&saved,sizeof g));
  bad=latch; bad.backedge=0;
  assert(!air_cfg_commit_checked_loop(&g.f,&edge,&incoming,&bad) && !memcmp(&g,&saved,sizeof g));
  g.b[HOT].result=g.b[HOT].start; /* A different, still block-local value. */
  assert(air_valid(&g.f));
  memcpy(&saved,&g,sizeof g);
  assert(!air_cfg_commit_checked_loop(&g.f,&edge,&incoming,&latch) && !memcmp(&g,&saved,sizeof g));
}

static void no_slot_input(const Fixture *g,const AirCfg *cfg,unsigned from,
                          unsigned to,unsigned slot) {
  AirCfgSlotInput input,saved;
  memset(&input,0x71,sizeof input);
  memcpy(&saved,&input,sizeof input);
  assert(!air_cfg_query_slot_input(&g->f,cfg,from,to,slot,&input));
  assert(!memcmp(&input,&saved,sizeof input));
}

static void slot_queries(void) {
  Fixture g,saved;
  AirCfg cfg;
  AirCfgSlotInput hot,cold,fallthrough,reset;
  fixture(&g,PHI_SAME);
  memcpy(&saved,&g,sizeof g);
  assert(air_cfg_analyze(&g.f,&cfg));
  assert(air_cfg_query_slot_input(&g.f,&cfg,HOT,VIA,EDGE,&hot));
  assert(air_cfg_query_slot_input(&g.f,&cfg,COLD,VIA,EDGE,&cold));
  assert(air_cfg_query_slot_input(&g.f,&cfg,HOT,HOT_EXIT,EDGE,&fallthrough));
  assert(air_cfg_query_slot_input(&g.f,&cfg,VIA,HEAD,EDGE,&reset));
  assert(hot.edge.from==HOT && hot.edge.to==VIA && hot.edge.kind==AIR_CFG_EDGE_TAKEN &&
         !hot.edge.backedge && hot.slot==EDGE && hot.type==AIR_U64);
  assert(cold.edge.from==COLD && cold.edge.to==VIA && cold.edge.kind==AIR_CFG_EDGE_TAKEN);
  assert(fallthrough.edge.to==HOT_EXIT && fallthrough.edge.kind==AIR_CFG_EDGE_NOT_TAKEN &&
         fallthrough.definition==hot.definition && fallthrough.value==hot.value);
  assert(reset.edge.kind==AIR_CFG_EDGE_JUMP && reset.edge.backedge);
  assert(g.v[hot.definition].op==AIR_VSET && g.v[hot.definition].imm==EDGE &&
         g.v[hot.definition].a==hot.value && g.v[hot.value].op==AIR_IMM &&
         g.v[hot.value].imm==PHI_HOT && g.v[cold.value].imm==PHI_COLD &&
         g.v[reset.value].imm==PHI_HOT);
  no_slot_input(&g,&cfg,HEAD,CHOOSE,EDGE); /* Can't reconstruct a join input. */
  no_slot_input(&g,&cfg,HOT_EXIT,EXIT,EDGE); /* Inherited slot isn't a definition. */
  no_slot_input(&g,&cfg,HOT,HEAD,EDGE); /* Non-edge. */
  no_slot_input(&g,&cfg,HOT,VIA,NSLOT);
  assert(!memcmp(&g,&saved,sizeof g));

  fixture(&g,PHI_DUPLICATE);
  memcpy(&saved,&g,sizeof g);
  assert(air_cfg_analyze(&g.f,&cfg));
  assert(g.b[HOT].target==HOT+1 && (cfg.reachable&air_cfg_bit(HOT_EXIT)));
  no_slot_input(&g,&cfg,HOT,HOT_EXIT,EDGE); /* Two physical arms, no unique fact. */
  assert(!memcmp(&g,&saved,sizeof g));

  for(FixtureKind kind=HOST_MEMORY;kind<=HOST_CALL;kind++) {
    fixture(&g,kind);
    memcpy(&saved,&g,sizeof g);
    assert(air_cfg_analyze(&g.f,&cfg));
    /* A real local input exists at HOT; an unknown effect anywhere in
     * the graph still disqualifies this deliberately conservative query. */
    no_slot_input(&g,&cfg,HOT,VIA,EDGE);
    assert(!memcmp(&g,&saved,sizeof g));
  }
}

static void slot_oracle(void) {
  Fixture old,g,saved;
  AirCfgSlotLatch p;
  fixture(&old,PHI_SAME);
  fixture(&g,PHI_SAME);
  memcpy(&saved,&g,sizeof g);
  assert(!air_rewrite_natural_taken(&g.f,HOT) && !memcmp(&g,&saved,sizeof g));
  assert(air_cfg_prove_same_slot_latch(&g.f,HOT,&p));
  assert(!memcmp(&g,&saved,sizeof g)); /* Proof work did not edit the graph. */
  assert(p.owner==&g.f && p.input.slot==EDGE && p.input.edge.from==HOT &&
         p.input.edge.to==VIA && p.latch.from==VIA && p.latch.to==HEAD &&
         p.bits==PHI_HOT && g.v[p.read].op==AIR_VGET && g.v[p.read].imm==EDGE);
  assert(air_cfg_commit_same_slot_latch(&g.f,&p));
  saved.b[HOT].target=HEAD;
  assert(!memcmp(&g,&saved,sizeof g) && air_valid(&g.f));
  assert(!air_cfg_commit_same_slot_latch(&g.f,&p) && !memcmp(&g,&saved,sizeof g));
  compared_scalar(&old,PHI_SAME);
  compared_scalar(&g,PHI_SAME);
  compared_native(&old,PHI_SAME);
  compared_native(&g,PHI_SAME);
  for(unsigned n=0;n<33;n++)for(unsigned m=0;m<2;m++) {
    uint64_t args[]={n,UINT64_C(0xa07c025e8b019c04),m,0};
    Expected want=oracle(PHI_SAME,n,args[1],m,0);
    /* Two transfer instructions plus jump disappear only for the chosen
     * HOT edge; COLD still needs its distinct slot reset through VIA. */
    assert(fuel(&old.f,args,want.result)==fuel(&g.f,args,want.result)+3*want.hot_edges);
  }
  AirCfg cfg;
  AirCfgSlotInput in;
  assert(air_cfg_analyze(&g.f,&cfg));
  assert(air_cfg_query_slot_input(&g.f,&cfg,HOT,HEAD,EDGE,&in) && in.edge.backedge &&
         g.v[in.value].imm==PHI_HOT);
  assert(air_cfg_query_slot_input(&g.f,&cfg,COLD,VIA,EDGE,&in) && g.v[in.value].imm==PHI_COLD);
  no_slot_input(&g,&cfg,HOT,VIA,EDGE);
  assert(!memcmp(&g,&saved,sizeof g));

  fixture(&g,PHI_DIFFERENT);
  uint64_t args[]={3,4,0,0},before,wrong;
  assert(air_interpret_scalar(&g.f,args,4,10000,&before)==AIR_INTERPRET_OK &&
         before==oracle(PHI_DIFFERENT,3,4,0,0).result);
  memcpy(&saved,&g,sizeof g);
  assert(!air_cfg_prove_same_slot_latch(&g.f,HOT,&p) && !memcmp(&g,&saved,sizeof g));
  /* Deliberate unlocked test-only edit: prove that these inputs actually
   * detect a skipped live reset, not just a different graph shape. */
  g.b[HOT].target=HEAD;
  assert(air_interpret_scalar(&g.f,args,4,10000,&wrong)==AIR_INTERPRET_OK && wrong!=before);
}

static void stale_slot_oracle(void) {
  for(unsigned variant=0;variant<8;variant++) {
    Fixture g,other,saved;
    AirCfgSlotLatch p,fresh;
    fixture(&g,PHI_SAME);
    fixture(&other,PHI_SAME);
    assert(air_cfg_prove_same_slot_latch(&g.f,HOT,&p));
    Fixture *subject=&g;
    switch(variant) {
    case 0:
      g.v[p.input.value].imm++; /* Incoming no longer equals the reset. */
      break;
    case 1:
      g.v[p.input.value].imm++;
      g.v[g.b[VIA].start].imm++; /* Still provable, but bits in p are stale. */
      assert(air_cfg_prove_same_slot_latch(&g.f,HOT,&fresh) && fresh.bits==p.bits+1);
      break;
    case 2: g.v[p.read].imm=MODE; break; /* Header no longer reads EDGE. */
    case 3: g.b[HOT].result=g.b[HOT].start; break;
    case 4: g.v[p.input.value].debug_location=56; break;
    case 5: g.b[HOT].target=HOT_EXIT; break;
    case 6: subject=&other; break; /* Same content, different owning graph. */
    case 7: /* A read exists, but not before the header overwrites the slot. */
      g.v[p.read]=(AirValue){.type=AIR_U64,.op=AIR_VSET,.a=g.b[HEAD].start,.imm=EDGE};
      g.v[p.read+1]=(AirValue){.type=AIR_U64,.op=AIR_VGET,.imm=EDGE};
      assert(!air_cfg_prove_same_slot_latch(&g.f,HOT,&fresh));
      break;
    }
    assert(air_valid(&subject->f));
    memcpy(&saved,subject,sizeof saved);
    assert(!air_cfg_commit_same_slot_latch(&subject->f,&p) &&
           !memcmp(subject,&saved,sizeof saved));
  }

  for(FixtureKind kind=SLOT_WRITE;kind<=PHI_DUPLICATE;kind++) {
    if(kind==PHI_SAME)continue;
    Fixture g,saved;
    AirCfgSlotLatch p,unchanged;
    fixture(&g,kind);
    memset(&p,0x29,sizeof p);
    memcpy(&unchanged,&p,sizeof p);
    memcpy(&saved,&g,sizeof g);
    assert(!air_cfg_prove_same_slot_latch(&g.f,HOT,&p));
    assert(!memcmp(&g,&saved,sizeof g) && !memcmp(&p,&unchanged,sizeof p));
  }
}

int main(void) {
  positive_oracle();
  rejected_oracle();
  slot_queries();
  slot_oracle();
  stale_slot_oracle();
  for(FixtureKind kind=PHI_SAME;kind<=PHI_DUPLICATE;kind++) {
    Fixture g;
    fixture(&g,kind);
    compared_scalar(&g,kind);
    compared_native(&g,kind);
  }
#if defined(__linux__) && defined(__x86_64__)
  puts("deep CFG oracle: interpreter and x64 execution; proof and rejection byte checks");
#else
  puts("deep CFG oracle: interpreter; proof and rejection byte checks (no native x64 execution)");
#endif
  return 0;
}
