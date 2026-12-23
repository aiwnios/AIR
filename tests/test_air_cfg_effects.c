/* Production AIR optimizer boundary: optimize a private-slot predicate even
 * with unrelated memory effects, never treat mutable memory as that slot. */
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
#include "air/air.h"
#include "air/block_cfg.h"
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

enum { ENTRY_TEST=1, JOIN=3, FALSE=4, TRUE=5, CAP=25 };
enum Kind { PURE_SLOT, MEMORY_TEST, MAY_ALIAS, CALL_PREFIX, SLOT_OVERWRITE };
enum { EARLY=49153, LATE=49155 };

typedef struct {
  AirValue v[CAP];
  AirBlock b[6];
  AirVar slot;
  AirCall call;
  AirCallArg arg;
  uint8_t param_f64[4];
  AirFunction f;
} Fixture;

static int native_mem_aux(void) {
#if defined(AIR_CFG_TEST_NATIVE)
  return 8 | AIR_MEM_VOLATILE;
#else
  /* Other targets run the untagged structural control only. */
  return 8;
#endif
}

static void init(Fixture *t, enum Kind kind) {
  *t=(Fixture){0};
  AirValue *v=t->v;
  const int mem=native_mem_aux();
  v[0]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
  v[1]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=0};
  v[2]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
  v[3]=(AirValue){.op=AIR_VGET,.type=AIR_U64};
  v[4]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=9};
  v[5]=(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=3,.b=4,.aux=AIR_CC_ULT};
  v[6]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=EARLY};
  v[7]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
  v[8]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=7,.aux=mem,.line=101};
  v[9]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=1};
  v[10]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=8,.b=9};
  v[11]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=7,.b=10,.aux=mem,.line=102};
  v[12]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=7,.aux=mem,.line=103};
  v[13]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=2};
  v[14]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=13,.b=12,.aux=mem,.line=104};
  v[15]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=3};
  v[18]=(AirValue){.op=AIR_VGET,.type=AIR_U64};
  v[19]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=9};
  v[20]=(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=18,.b=19,.aux=AIR_CC_ULT};
  v[21]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=LATE};
  v[22]=(AirValue){.op=AIR_VGET,.type=AIR_U64};

  if(kind==MEMORY_TEST || kind==MAY_ALIAS) {
    v[3]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=2,.aux=mem,.line=100};
    v[18]=(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=7,.aux=mem,.line=105};
  }
  if(kind==MAY_ALIAS) {
    v[11]=(AirValue){0}; /* The only possibly aliasing write now uses q. */
    v[16]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=10};
    v[17]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=13,.b=16,.aux=mem,.line=106};
  } else if(kind==CALL_PREFIX) {
    v[17]=(AirValue){.op=AIR_CALL,.type=AIR_U64,.a=15,.aux=0,.line=107};
  } else if(kind==SLOT_OVERWRITE) {
    v[17]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=15};
  }
  t->b[0]=(AirBlock){.start=0,.end=2,.exit=AIR_NEXT};
  t->b[1]=(AirBlock){.start=2,.end=6,.exit=AIR_JNZ,.result=5,.target=JOIN};
  t->b[2]=(AirBlock){.start=6,.end=7,.exit=AIR_RET,.result=6};
  t->b[JOIN]=(AirBlock){.start=7,.end=21,.exit=AIR_JNZ,.result=20,.target=TRUE};
  t->b[FALSE]=(AirBlock){.start=21,.end=22,.exit=AIR_RET,.result=21};
  t->b[TRUE]=(AirBlock){.start=22,.end=23,.exit=AIR_RET,.result=22};
  /* Stable identity tags: unreachable-block cleanup renumbers blocks. */
  for(unsigned k=0;k<6;k++) t->b[k].line=(int)(100+k);
  t->slot=(AirVar){.type=AIR_U64};
  t->call=(AirCall){.nargs=1};
  t->arg=(AirCallArg){.val=13};
  t->f=(AirFunction){.v=v,.nv=23,.vcap=CAP,.block=t->b,.nb=6,.bcap=6,
                   .vars=&t->slot,.nvars=1,.varcap=1,.argc=4,
                   .param_f64=t->param_f64,.param_cap=4,
                   .calls=&t->call,.call_args=&t->arg,
                   .ncalls=kind==CALL_PREFIX,.ncall_args=kind==CALL_PREFIX,
                   .callcap=1,.call_argcap=1};
  assert(air_valid(&t->f));
}

/* Resolve a fixture block by its tag after the optimizer renumbered blocks. */
static unsigned block_by_line(const AirFunction *f, int line) {
  for(unsigned k=0;k<f->nb;k++) if(f->block[k].line==line) return k;
  return UINT32_MAX;
}

static void memory_sequence(const AirFunction *f, enum Kind kind) {
  static const int plain[]={101,102,103,104,0};
  static const int memory[]={101,102,103,104,105,0};
  static const int alias[]={101,103,104,106,105,0};
  static const int call[]={101,102,103,104,107,0};
  const int *expect=kind==MEMORY_TEST ? memory : kind==MAY_ALIAS ? alias :
                    kind==CALL_PREFIX ? call : plain;
  unsigned join=block_by_line(f,100+JOIN);
  assert(join!=UINT32_MAX);
  const AirBlock *b=&f->block[join];
  for(unsigned i=b->start;i<b->end;i++) {
    const AirValue *v=&f->v[i];
    if(v->op!=AIR_LOAD && v->op!=AIR_STORE && v->op!=AIR_CALL) continue;
    assert(*expect && v->line==*expect++);
    if(v->op==AIR_CALL) continue;
    assert(v->aux==native_mem_aux());
#if defined(AIR_CFG_TEST_NATIVE)
    assert(air_mem_is_volatile(v));
#endif
  }
  assert(!*expect);
}

static void structural(enum Kind kind) {
  Fixture t;
  init(&t,kind);
  AirAllocation al={0};
  /* Same real optimizer used by native encoders, no test matcher/edits. */
  assert(air_optimize(&t.f,&al) && air_valid(&t.f));
  unsigned join=block_by_line(&t.f,100+JOIN);
  unsigned tru=block_by_line(&t.f,100+TRUE);
  unsigned fls=block_by_line(&t.f,100+FALSE);
  unsigned entry=block_by_line(&t.f,100+ENTRY_TEST);
  assert(join!=UINT32_MAX && tru!=UINT32_MAX && entry!=UINT32_MAX);
  AirBlock j=t.f.block[join];
  if(kind==PURE_SLOT) {
    assert(j.exit==AIR_JMP && j.target==tru);
  } else {
    assert(j.exit==AIR_JNZ && j.target==tru);
  }
  memory_sequence(&t.f,kind);
  assert(t.f.block[entry].exit==AIR_JNZ &&
         t.f.block[entry].target==join);
  /* The pure-slot fold makes the false arm unreachable, so cleanup drops it. */
  if(kind==PURE_SLOT) assert(fls==UINT32_MAX);
  else assert(fls!=UINT32_MAX && t.f.block[fls].exit==AIR_RET);
  assert(t.f.block[tru].exit==AIR_RET);
  free(al.last);free(al.reg);free(al.spill);
}

#if defined(AIR_CFG_TEST_NATIVE)
typedef uint64_t (*Run)(uint64_t, uint64_t *, uint64_t *, uintptr_t);
static unsigned called;
static uint64_t checkpoint(uint64_t *q) {
  /* Observe the preceding store, then modify the caller's separate object. */
  assert(*q==9);
  *q=33;
  ++called;
  return 0;
}

static void native(enum Kind kind) {
  Fixture t;
  init(&t,kind);
  AirMachineCode mc={0};
  AirRelocs rel={0};
  AirCompileError error={0};
  if(!air_compile_detailed(AIR_CFG_TEST_NATIVE,&t.f,&mc,&rel,&error)) {
    fprintf(stderr,"native variant %d: %s (%u)\n",kind,error.message,error.line);
    abort();
  }
  assert(mc.size && !rel.count);
  /* The native code path also runs the scheduler; check that each effect
   * appears once and in source order after that pipeline, not just locally. */
  memory_sequence(&t.f,kind);
  air_relocs_dispose(&rel);
  void *p=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,mc.bytes,mc.size);
  __builtin___clear_cache((char *)p,(char *)p+mc.size);
  assert(!mprotect(p,mc.size,PROT_READ|PROT_EXEC));
  Run fn=(Run)p;
  for(unsigned x=0;x<16;x++) {
    for(int alias=0;alias<2;alias++) {
      uint64_t a=8,b=77,*q=alias ? &a : &b;
      uintptr_t arg=kind==CALL_PREFIX ? (uintptr_t)checkpoint : 10;
      called=0;
      uint64_t r=fn(x,&a,q,arg);
      if(kind==MEMORY_TEST) {
        assert(r==LATE && a==9 && *q==9);
      } else if(kind==MAY_ALIAS) {
        assert(r==(alias ? LATE : x) && a==(alias ? 10u : 8u) && *q==10);
      } else if(x>=9) {
        assert(r==EARLY && a==8 && b==77 && !called);
      } else if(kind==SLOT_OVERWRITE) {
        assert(r==LATE && a==9 && *q==9);
      } else if(kind==CALL_PREFIX) {
        assert(r==x && a==(alias ? 33u : 9u) && *q==33 && called==1);
      } else {
        assert(r==x && a==9 && *q==9);
      }
    }
  }
  assert(!munmap(p,mc.size));
  air_machine_code_dispose(&mc);
}
#endif

int main(void) {
  for(enum Kind k=PURE_SLOT;k<=SLOT_OVERWRITE;k++) {
    structural(k);
#if defined(AIR_CFG_TEST_NATIVE)
    native(k);
#endif
  }
  puts("AIR_CFG_EFFECTS_PASS production optimizer, 5 admission/decline shapes");
}
