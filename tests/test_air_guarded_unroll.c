#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_unroll.h"
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
typedef struct {AirFunction f;AirValue v[64];AirBlock b[8];AirVar vars[3];uint8_t abi[3];} Fixture;
static unsigned put(Fixture *t,AirOp op,unsigned a,unsigned b,uint64_t imm,int aux){
 unsigned n=t->f.nv++;
 t->v[n]=(AirValue){.op=op,.type=AIR_U64,.a=a,.b=b,.imm=imm,.aux=aux};
 return n;
}
static void build(Fixture*t,int rotated,int mutable,int zero,int unknown,int effect) {
 memset(t,0,sizeof *t);
 t->f=(AirFunction){.v=t->v,.block=t->b,.vars=t->vars,.vcap=64,.bcap=8,.varcap=3,.nb=6,.nvars=3,
     .argc=3,.param_cap=3,.param_f64=t->abi};
 for(unsigned i=0;i<3;i++)t->vars[i].type=AIR_U64;
 unsigned v=put(t,AIR_ARG,0,0,0,0);put(t,AIR_VSET,v,0,1,0);
 v=put(t,AIR_ARG,0,0,1,0);put(t,AIR_VSET,v,0,2,0);
 v=put(t,AIR_IMM,0,0,zero?8:0,0);put(t,AIR_VSET,v,0,0,0);
 t->b[0]=(AirBlock){.end=t->f.nv,.exit=AIR_JMP,.target=rotated?2:1};
 unsigned st=t->f.nv,a=put(t,AIR_VGET,0,0,0,0),b=put(t,unknown==1?AIR_ARG:AIR_IMM,0,0,unknown==1?1:8,0);
 if(unknown==2)b=put(t,AIR_ZEXT,b,0,0,4);
 v=put(t,AIR_ICMP,a,b,0,AIR_CC_UGE);
 t->b[1]=(AirBlock){.start=st,.end=t->f.nv,.exit=AIR_JNZ,.target=5,.result=v};
 st=t->f.nv;a=put(t,AIR_VGET,0,0,2,0);b=put(t,AIR_IMM,0,0,0,0);v=put(t,AIR_ICMP,a,b,0,AIR_CC_NE);
 t->b[2]=(AirBlock){.start=st,.end=t->f.nv,.exit=AIR_JNZ,.target=4,.result=v};
 st=t->f.nv;
 a=put(t,AIR_VGET,0,0,1,0);b=put(t,AIR_VGET,0,0,0,0);v=put(t,AIR_ADD,a,b,0,0);put(t,AIR_VSET,v,0,1,0);
 a=put(t,AIR_VGET,0,0,0,0);b=put(t,AIR_IMM,0,0,1,0);v=put(t,AIR_ADD,a,b,0,0);put(t,AIR_VSET,v,0,0,0);
 if(effect){unsigned addr=put(t,AIR_ARG,0,0,2,0);put(t,AIR_STORE,addr,v,0,8|AIR_MEM_VOLATILE);}
 if(mutable){v=put(t,AIR_IMM,0,0,1,0);put(t,AIR_VSET,v,0,2,0);}
 t->b[3]=(AirBlock){.start=st,.end=t->f.nv,.exit=AIR_JMP,.target=1};
 st=t->f.nv;t->b[4]=(AirBlock){.start=st,.end=st,.exit=AIR_TRAP};
 v=put(t,AIR_VGET,0,0,1,0);t->b[5]=(AirBlock){.start=st,.end=t->f.nv,.exit=AIR_RET,.result=v};
 assert(air_valid(&t->f));
}
typedef uint64_t (*Fn)(uint64_t,uint64_t,uint64_t*);
static Fn map(const AirFunction*f,AirMachineCode*m){
 assert(air_compile_copy(AIR_TARGET_X64_SYSV,f,m));
 void*p=mmap(NULL,m->size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(p!=MAP_FAILED);
 memcpy(p,m->bytes,m->size);assert(!mprotect(p,m->size,PROT_READ|PROT_EXEC));return p;
}
static void expect_trap(Fn f,uint64_t g,uint64_t *mem) {
 pid_t pid=fork();assert(pid>=0);
 if(!pid){(void)f(17,g,mem);_exit(0);}
 int s;assert(waitpid(pid,&s,0)==pid);assert(WIFSIGNALED(s) && WTERMSIG(s)==SIGILL);
}
static unsigned trap_guards(const AirFunction*f){
 unsigned n=0;for(unsigned i=0;i<f->nb;i++)if(f->block[i].exit==AIR_JNZ &&
    (f->block[f->block[i].target].exit==AIR_TRAP || f->block[i+1].exit==AIR_TRAP))n++;
 return n;
}
static void repeated_test(int mutated,int tier) {
 Fixture t={0};
 t.f=(AirFunction){.v=t.v,.block=t.b,.vars=t.vars,.vcap=64,.bcap=8,.varcap=3,.nb=6,.nvars=1,
    .argc=1,.param_cap=1,.param_f64=t.abi,.is_aot=tier,.x64_opt_flags=tier?AIR_X64_OPT_GLOBAL_REGALLOC:0};
 t.vars[0].type=AIR_U64;
 unsigned v=put(&t,AIR_ARG,0,0,0,0);put(&t,AIR_VSET,v,0,0,0);
 t.b[0]=(AirBlock){.end=t.f.nv,.exit=AIR_JMP,.target=3};
 unsigned st=t.f.nv,a=put(&t,AIR_VGET,0,0,0,0),b=put(&t,AIR_IMM,0,0,8,0);
 v=put(&t,AIR_ICMP,a,b,0,AIR_CC_ULT);
 t.b[1]=(AirBlock){.start=st,.end=t.f.nv,.exit=AIR_JNZ,.target=5,.result=v};
 st=t.f.nv;t.b[2]=(AirBlock){.start=st,.end=st,.exit=AIR_TRAP};
 a=put(&t,AIR_VGET,0,0,0,0);b=put(&t,AIR_IMM,0,0,8,0);v=put(&t,AIR_ICMP,a,b,0,AIR_CC_ULT);
 if(mutated){unsigned m=put(&t,AIR_IMM,0,0,9,0);put(&t,AIR_VSET,m,0,0,0);}
 t.b[3]=(AirBlock){.start=st,.end=t.f.nv,.exit=AIR_JNZ,.target=1,.result=v};
 st=t.f.nv;v=put(&t,AIR_IMM,0,0,2,0);t.b[4]=(AirBlock){.start=st,.end=t.f.nv,.exit=AIR_RET,.result=v};
 st=t.f.nv;v=put(&t,AIR_IMM,0,0,3,0);t.b[5]=(AirBlock){.start=st,.end=t.f.nv,.exit=AIR_RET,.result=v};
 assert(air_valid(&t.f));unsigned last[64]={0},pred[8];AirAllocation aalloc={.last=last,.cap=64};
 air_fold_edge_branches(&t.f,&aalloc,pred);
 assert(t.b[1].exit==(!mutated&&tier?AIR_JMP:AIR_JNZ));
}
int main(void){
 for(int m=0;m<2;m++)for(int t=0;t<2;t++)repeated_test(m,t);
 AirUnrollCaps caps=air_unroll_caps_default();
 for(int rot=0;rot<2;rot++)for(int mut=0;mut<2;mut++){
  Fixture t;build(&t,rot,mut,0,0,0);AirFunction w={0};
  assert(!air_unroll_loop(&t.f,&w,&caps,NULL));
  assert(air_unroll_guarded_rotated(&t.f,&w,&caps,NULL));
  assert(trap_guards(&w)==(mut?8:1));assert(air_valid(&w));
  AirMachineCode a={0},b={0};Fn orig=map(&t.f,&a),now=map(&w,&b);
  if(!mut)for(uint64_t u=0;u<4096;u++){uint64_t x=u*UINT64_C(0x9e3779b97f4a7c15);assert(orig(x,0,NULL)==x+28&&now(x,0,NULL)==x+28);}
  expect_trap(orig,1,NULL);expect_trap(now,1,NULL);if(mut){expect_trap(orig,0,NULL);expect_trap(now,0,NULL);}
  printf("rotated=%d mutable=%d guards=%u\n",rot,mut,trap_guards(&w));
  munmap(orig,a.size);munmap(now,b.size);air_machine_code_dispose(&a);air_machine_code_dispose(&b);free(w.v);free(w.block);
 }
 Fixture t;AirFunction w={0};build(&t,0,0,1,0,0);assert(!air_unroll_guarded_rotated(&t.f,&w,&caps,NULL));
 AirMachineCode m={0};Fn n=map(&t.f,&m);assert(n(17,1,NULL)==17);munmap(n,m.size);air_machine_code_dispose(&m);
 build(&t,0,0,0,1,0);assert(!air_unroll_guarded_rotated(&t.f,&w,&caps,NULL));
 build(&t,0,0,0,2,0);assert(!air_unroll_guarded_rotated(&t.f,&w,&caps,NULL));
 /* A genuine mutable guard fails on the second iteration. Ordered volatile
    writes from the first body must survive; no body write precedes the
    first guard when it fails. MAP_SHARED makes child writes visible. */
 uint64_t *shared=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);assert(shared!=MAP_FAILED);
 for(int rot=0;rot<2;rot++){
   build(&t,rot,1,0,0,1);assert(air_unroll_guarded_rotated(&t.f,&w,&caps,NULL));
   AirMachineCode a={0},b={0};Fn orig=map(&t.f,&a),now=map(&w,&b);
   for(int variant=0;variant<2;variant++){Fn f=variant?now:orig;*shared=999;expect_trap(f,1,shared);assert(*shared==999);
     expect_trap(f,0,shared);assert(*shared==1);}
   munmap(orig,a.size);munmap(now,b.size);air_machine_code_dispose(&a);air_machine_code_dispose(&b);free(w.v);free(w.block);
 }
 munmap(shared,4096);
 puts("guarded canonical/rotated, mutable predicate, explicit trap and zero/unknown trip PASS");
}
