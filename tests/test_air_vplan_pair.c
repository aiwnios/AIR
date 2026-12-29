/* Explicit paired-lane proof, not an affine XOR rewrite. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "air/block_vectorize_counted.h"
#if defined(__x86_64__) && defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

typedef struct { AirFunction f; AirValue v[128]; AirBlock b[8]; AirVar slots[9]; uint8_t abi[5]; } Fx;
static unsigned e(Fx *x,AirOp op,AirType type,unsigned a,unsigned b,int aux,uint64_t imm) {
 unsigned i=x->f.nv++;assert(i<128);x->v[i]=(AirValue){.op=op,.type=type,.a=a,.b=b,.aux=aux,.imm=imm};return i;
}
static unsigned op(Fx *x,AirOp op,unsigned a,unsigned b){return e(x,op,AIR_U64,a,b,0,0);}
static unsigned imm(Fx*x,uint64_t k){return e(x,AIR_IMM,AIR_U64,0,0,0,k);}
static unsigned get(Fx*x){return e(x,AIR_VGET,AIR_U64,0,0,0,0);}
static unsigned arg(Fx*x,unsigned k){return e(x,AIR_ARG,AIR_U64,0,0,0,k);}
static unsigned addr(Fx*x,unsigned k,unsigned i){return op(x,AIR_ADD,arg(x,k),op(x,AIR_MUL,i,imm(x,8)));}
static unsigned ld(Fx*x,unsigned a,int aux){return e(x,AIR_LOAD,AIR_U64,a,0,aux,0);}
static void st(Fx*x,unsigned a,unsigned val){e(x,AIR_STORE,AIR_U64,a,val,8,0);}
static void block(Fx*x,AirExit exit,unsigned result,unsigned target){unsigned k=x->f.nb++; x->b[k]=(AirBlock){.start=k?x->b[k-1].end:0,.end=x->f.nv,.exit=exit,.result=result,.target=target};}
static void begin(Fx*x,int pair){memset(x,0,sizeof *x);x->slots[0].type=x->slots[1].type=AIR_U64;x->f=(AirFunction){.v=x->v,.block=x->b,.vars=x->slots,.nvars=2,.argc=3,.param_f64=x->abi,.loop_vectorize=pair?3:1,.is_aot=1,.use_cfg_analysis=1};}
static void build(Fx*x,unsigned start,unsigned n,int mul,int pair,int bad){
 begin(x,pair);e(x,AIR_VSET,AIR_U64,imm(x,start),0,0,0);block(x,AIR_NEXT,0,0);
 unsigned cmp=e(x,AIR_ICMP,AIR_BOOL,get(x),imm(x,n),AIR_CC_ULT,0);block(x,AIR_JNZ,cmp,3);
 block(x,AIR_RET,get(x),0);
 unsigned i=get(x), a=addr(x,0,i), da=addr(x,0,op(x,AIR_XOR,i,imm(x,bad==1?3:1)));
 unsigned d=ld(x,addr(x,1,i),bad==2?72:8), y=ld(x,addr(x,bad==3?0:2,i),8);
 unsigned val=y;
 if(mul){unsigned key=op(x,AIR_XOR,d,y),hi=op(x,AIR_SHR,key,imm(x,32));val=op(x,AIR_MUL,e(x,AIR_ZEXT,AIR_U64,key,0,4,0),e(x,AIR_ZEXT,AIR_U64,hi,0,4,0));}
 st(x,da,op(x,AIR_ADD,ld(x,da,8),d));
 st(x,a,op(x,AIR_ADD,ld(x,a,8),val));
 if(bad==4){unsigned extra=ld(x,addr(x,2,i),8);st(x,a,extra);}
 e(x,AIR_VSET,AIR_U64,op(x,AIR_ADD,get(x),imm(x,1)),0,0,0);
 block(x,bad==5?AIR_TRAP:AIR_JMP,0,1);assert(air_valid(&x->f));
}
static unsigned paired(const AirFunction *f){unsigned n=0;for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_V128_LANE_MEM&&((unsigned)f->v[i].aux&~AIR_LANE_ACCUMULATE)>=AIR_LANE_PAIR_ADD64)n++;return n;}
static void eligibility(void){
 Fx x;AirFunction w;
 for(int mul=0;mul<2;mul++){
  build(&x,0,64,mul,1,0);assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));assert(air_valid(&w)&&paired(&w));free(w.v);free(w.block);
  build(&x,0,64,mul,0,0);if(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2)){assert(!paired(&w));free(w.v);free(w.block);}
  build(&x,0,64,mul,1,0);
  for(unsigned k=0;k<2;k++){AirTarget t=k?AIR_TARGET_WASM64:AIR_TARGET_AARCH64;if(air_vectorize_counted_loop_features(&x.f,&w,t,k?AIR_CPU_SIMD128:AIR_CPU_ASIMD)){assert(!paired(&w));free(w.v);free(w.block);}}
  for(unsigned k=0;k<9;k++){
   unsigned start=k==0?1:0,n=k==1?0:k==2?63:64;int bad=k>=3?(int)k-2:0;
   if(bad>5)break;
   build(&x,start,n,mul,1,bad);
   if(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2)){assert(!paired(&w));free(w.v);free(w.block);}
  }
 }
}
#if defined(__x86_64__) && defined(__linux__)
typedef uint64_t(*Fn)(void*,void*,void*);
static Fn compile(AirFunction*f,AirMachineCode*m){assert(air_compile_copy(AIR_TARGET_X64_SYSV,f,m)&&m->size);void *p=mmap(NULL,m->size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(p!=MAP_FAILED);memcpy(p,m->bytes,m->size);assert(!mprotect(p,m->size,PROT_READ|PROT_EXEC));return (Fn)p;}
static uint64_t next(uint64_t *s){*s^=*s<<13;*s^=*s>>7;*s^=*s<<17;return *s;}
static void raw_op(void){
 for(unsigned mode=0;mode<2;mode++)for(unsigned aot=0;aot<2;aot++)for(unsigned vex=0;vex<2;vex++){
  if(vex&&!__builtin_cpu_supports("avx"))continue;
  AirMachineCode base={0},legacy={0};
  for(unsigned keep=0;keep<4;keep++){
   Fx x;begin(&x,0);x.f.loop_vectorize=0;x.f.is_aot=aot;x.f.use_avx=vex;
   if(keep)x.f.x64_opt_flags=AIR_X64_OPT_AGGRESSIVE_AOT;
   if(keep==1||keep==3)x.f.x64_select=AIR_X64_SELECT_PAIR_KEEP_X;
   if(keep>=2){
    AirFeatures features={0};
    air_features_set(&features,AIR_OPT_FEATURE_KEEP_X,keep==2);
    air_function_set_features(&x.f,features);
   }
   unsigned d=arg(&x,0),u=arg(&x,1),v=arg(&x,2);
   unsigned r=e(&x,AIR_V128_LANE_MEM,AIR_U64,d,u,(mode?AIR_LANE_PAIR_MUL32:AIR_LANE_PAIR_ADD64)|AIR_LANE_ACCUMULATE,8);
   x.v[r].c=v;block(&x,AIR_RET,r,0);assert(air_valid(&x.f));
   x.v[r].aux&=~AIR_LANE_ACCUMULATE;assert(!air_valid(&x.f));x.v[r].aux|=AIR_LANE_ACCUMULATE;
   x.v[r].imm=4;assert(!air_valid(&x.f));x.v[r].imm=8;
   x.v[r].op=AIR_V256_LANE_MEM;assert(!air_valid(&x.f));x.v[r].op=AIR_V128_LANE_MEM;
   AirMachineCode mc={0};assert(!air_compile_copy(AIR_TARGET_AARCH64,&x.f,&mc));
   assert(!air_compile_copy(AIR_TARGET_WASM64,&x.f,&mc));
   x.f.x64_no_sse=1;assert(!air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&mc));x.f.x64_no_sse=0;
   Fn fn=compile(&x.f,&mc);uint64_t seed=UINT64_C(0xe14b376de9a2c153);
   if(!keep){assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&base));assert(base.size==mc.size&&!memcmp(base.bytes,mc.bytes,mc.size));}
   else if(keep==1||keep==2){
    if(mode&&aot)assert(mc.size<base.size);
    else assert(mc.size==base.size&&!memcmp(mc.bytes,base.bytes,mc.size));
    if(keep==1)assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&legacy));
    else assert(mc.size==legacy.size&&!memcmp(mc.bytes,legacy.bytes,mc.size));
   }else assert(mc.size==base.size&&!memcmp(mc.bytes,base.bytes,mc.size));
   for(unsigned k=0;k<1024;k++){
    unsigned char got[112],want[112];for(unsigned j=0;j<sizeof got;j+=8){uint64_t q=next(&seed);memcpy(got+j,&q,8);}memcpy(want,got,sizeof got);
    /* Independent offsets, with an explicit sweep of adjacent partial
     * overlap and unaligned boundaries, not one correlated modulo cycle. */
    unsigned da=(unsigned)(next(&seed)%97),ua=(unsigned)(next(&seed)%97),va=(unsigned)(next(&seed)%97);
    if(k<128){da=48;ua=48-(k%32)/2+(k%2?16:0);va=48+(k%32)/2-(k%2?16:0);}
    uint64_t D[2],X[2],Y[2];memcpy(D,want+da,16);memcpy(X,want+ua,16);memcpy(Y,want+va,16);
    for(unsigned j=0;j<2;j++){uint64_t key=X[j]^Y[j];D[j]+=X[j^1]+(mode?(uint64_t)(uint32_t)key*(key>>32):Y[j]);}
    memcpy(want+da,D,16);assert(fn(got+da,got+ua,got+va)==(uint64_t)(uintptr_t)(got+da));assert(!memcmp(got,want,sizeof got));
   }
   /* The 16-byte source/destination spans touch protected page edges. */
   long pg=sysconf(_SC_PAGESIZE);assert(pg>=112);
   unsigned char *guard=mmap(NULL,3*(size_t)pg,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(guard!=MAP_FAILED);
   assert(!mprotect(guard+pg,(size_t)pg,PROT_READ|PROT_WRITE));
   for(unsigned k=0;k<8;k++){
    unsigned char *g=guard+pg+(k&1?(size_t)pg-112:0),want[112];
    for(unsigned j=0;j<112;j++)g[j]=(uint8_t)next(&seed);memcpy(want,g,112);
    unsigned da=(k&2)?96:0,ua=(k&4)?96:0,va=(k&2)?1:95;
    uint64_t D[2],X[2],Y[2];memcpy(D,want+da,16);memcpy(X,want+ua,16);memcpy(Y,want+va,16);
    for(unsigned j=0;j<2;j++){uint64_t key=X[j]^Y[j];D[j]+=X[j^1]+(mode?(uint64_t)(uint32_t)key*(key>>32):Y[j]);}
    memcpy(want+da,D,16);assert(fn(g+da,g+ua,g+va)==(uint64_t)(uintptr_t)(g+da));assert(!memcmp(g,want,112));
   }
   assert(!munmap(guard,3*(size_t)pg));
   printf("raw pair mode=%u aot=%u vex=%u keep=%u code=%zu exact=1032\n",mode,aot,vex,keep,mc.size);
   assert(!munmap((void*)fn,mc.size));air_machine_code_dispose(&mc);
  }
  air_machine_code_dispose(&legacy);air_machine_code_dispose(&base);
 }
}
/* Pure register term, combining it with a separately snapshotted D. */
static void raw_rr(void){
 for(unsigned mode=0;mode<2;mode++)for(unsigned same=0;same<2;same++)for(unsigned aot=0;aot<2;aot++){
  Fx x;begin(&x,0);x.f.loop_vectorize=0;x.f.is_aot=aot;
  unsigned d=arg(&x,0),xp=arg(&x,1),yp=arg(&x,2);
  unsigned xv=e(&x,AIR_V128_LOAD,AIR_SVEC,xp,0,0,0);x.v[xv].vec_bytes=16;
  unsigned yv=e(&x,AIR_V128_LOAD,AIR_SVEC,yp,0,0,0);x.v[yv].vec_bytes=16;
  unsigned dv=e(&x,AIR_V128_LOAD,AIR_SVEC,d,0,0,0);x.v[dv].vec_bytes=16;
  unsigned t=e(&x,AIR_V128_LANE_RR,AIR_SVEC,xv,same?xv:yv,mode?AIR_LANE_PAIR_MUL32:AIR_LANE_PAIR_ADD64,8);
  x.v[t].vec_bytes=16;
  unsigned sum=e(&x,AIR_V128_LANE_RR,AIR_SVEC,dv,t,AIR_LANE_ADD,8);x.v[sum].vec_bytes=16;
  e(&x,AIR_V128_STORE,AIR_U64,d,sum,0,0);block(&x,AIR_RET,d,0);
  assert(air_valid(&x.f));x.v[t].imm=4;assert(!air_valid(&x.f));x.v[t].imm=8;
  x.v[t].aux|=AIR_LANE_ACCUMULATE;assert(!air_valid(&x.f));x.v[t].aux&=~AIR_LANE_ACCUMULATE;
  for(unsigned width=32;width<=64;width*=2){
   x.v[xv].vec_bytes=x.v[yv].vec_bytes=x.v[dv].vec_bytes=x.v[t].vec_bytes=x.v[sum].vec_bytes=width;
   assert(!air_valid(&x.f));
  }
  x.v[xv].vec_bytes=x.v[yv].vec_bytes=x.v[dv].vec_bytes=x.v[t].vec_bytes=x.v[sum].vec_bytes=16;
  AirMachineCode mc={0};assert(!air_compile_copy(AIR_TARGET_AARCH64,&x.f,&mc));
  assert(!air_compile_copy(AIR_TARGET_WASM64,&x.f,&mc));
  x.f.x64_no_sse=1;assert(!air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&mc));x.f.x64_no_sse=0;
  Fn fn=compile(&x.f,&mc);uint64_t seed=UINT64_C(0x920e61aec0de81);
  for(unsigned k=0;k<1024;k++){
   unsigned char got[112],want[112];for(unsigned j=0;j<sizeof got;j+=8){uint64_t q=next(&seed);memcpy(got+j,&q,8);}memcpy(want,got,sizeof got);
   unsigned da=k%24,xa=(k*7)%48,ya=(k*13)%72;
   uint64_t D[2],X[2],Y[2];memcpy(D,want+da,16);memcpy(X,want+xa,16);memcpy(Y,want+(same?xa:ya),16);
   for(unsigned j=0;j<2;j++){uint64_t key=X[j]^Y[j];D[j]+=X[j^1]+(mode?(uint64_t)(uint32_t)key*(key>>32):Y[j]);}
   memcpy(want+da,D,16);assert(fn(got+da,got+xa,got+ya)==(uint64_t)(uintptr_t)(got+da));assert(!memcmp(got,want,sizeof got));
  }
  assert(!munmap((void*)fn,mc.size));air_machine_code_dispose(&mc);
 }
}


/* A live typed FP argument/result makes this deliberately conservative loan
 * ineligible; verify that opt-in leaves the exact original native bytes. */
static void keep_x_fp_fallback(void){
 Fx x;begin(&x,0);x.f.loop_vectorize=0;x.f.is_aot=1;x.f.argc=4;x.f.ret_f64=1;x.abi[3]=1;
 unsigned d=arg(&x,0),u=arg(&x,1),v=arg(&x,2),fp=e(&x,AIR_ARG,AIR_F64,0,0,0,3);
 unsigned r=e(&x,AIR_V128_LANE_MEM,AIR_U64,d,u,AIR_LANE_PAIR_MUL32|AIR_LANE_ACCUMULATE,8);x.v[r].c=v;
 block(&x,AIR_RET,fp,0);assert(air_valid(&x.f));
 AirMachineCode a={0},b={0};assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&a));
 x.f.x64_opt_flags=AIR_X64_OPT_AGGRESSIVE_AOT;x.f.x64_select=AIR_X64_SELECT_PAIR_KEEP_X;assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&b));
 assert(a.size==b.size&&!memcmp(a.bytes,b.bytes,a.size));
 void *p=mmap(NULL,b.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(p!=MAP_FAILED);
 memcpy(p,b.bytes,b.size);assert(!mprotect(p,b.size,PROT_READ|PROT_EXEC));
 double (*fn)(void*,void*,void*,double)=p;
 for(unsigned i=0;i<128;i++){uint64_t d0[2]={i,i+7},x0[2]={i+2,i+3},y0[2]={i+4,i+9};double z=i*0.25-9;assert(fn(d0,x0,y0,z)==z);assert(d0[0]==i+x0[1]&&d0[1]==i+7+x0[0]);}
 assert(!munmap(p,b.size));air_machine_code_dispose(&a);air_machine_code_dispose(&b);

}
/* The return and all formal parameters are integer, but a live FP
 * intermediate spans the paired operation and must prevent the loan. */
static void keep_x_scalar_fp_fallback(void){
 Fx x;begin(&x,0);x.f.loop_vectorize=0;x.f.is_aot=1;
 unsigned d=arg(&x,0),u=arg(&x,1),v=arg(&x,2);
 unsigned fp=e(&x,AIR_LOAD,AIR_F64,u,0,8|32,0);
 unsigned r=e(&x,AIR_V128_LANE_MEM,AIR_U64,d,u,AIR_LANE_PAIR_MUL32|AIR_LANE_ACCUMULATE,8);x.v[r].c=v;
 unsigned val=e(&x,AIR_FADD,AIR_F64,fp,fp,0,0);
 e(&x,AIR_STORE,AIR_F64,op(&x,AIR_ADD,d,imm(&x,16)),val,8|32,0);block(&x,AIR_RET,r,0);assert(air_valid(&x.f));
 AirMachineCode a={0},b={0};assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&a));
 x.f.x64_opt_flags=AIR_X64_OPT_AGGRESSIVE_AOT;x.f.x64_select=AIR_X64_SELECT_PAIR_KEEP_X;Fn fn=compile(&x.f,&b);
 assert(a.size==b.size&&!memcmp(a.bytes,b.bytes,a.size));
 for(unsigned i=0;i<128;i++){
  uint64_t dd[3]={i,i+7,0},xx[2]={0,i+3},yy[2]={i+4,i+9};double z=i*0.25-9;memcpy(xx,&z,8);
  uint64_t k0=xx[0]^yy[0],k1=xx[1]^yy[1];
  assert(fn(dd,xx,yy)==(uint64_t)(uintptr_t)dd);
  assert(dd[0]==i+xx[1]+(uint64_t)(uint32_t)k0*(k0>>32));
  assert(dd[1]==i+7+xx[0]+(uint64_t)(uint32_t)k1*(k1>>32));
  double got;memcpy(&got,dd+2,8);assert(got==z*2);
 }
 assert(!munmap((void*)fn,b.size));air_machine_code_dispose(&a);air_machine_code_dispose(&b);

}
/* A nested stripe fixture: all indices/bases are private SSA slots; the
 * external arrays may overlap arbitrarily. bad selects a structural veto. */
static unsigned vs(Fx*x,unsigned s){return e(x,AIR_VGET,AIR_U64,0,0,0,s);}
static void put(Fx*x,unsigned s,unsigned v){e(x,AIR_VSET,AIR_U64,v,0,0,s);}
static unsigned at(Fx*x,unsigned s,unsigned off){return op(x,AIR_ADD,vs(x,s),off);}
static unsigned nest_addr(Fx*x,unsigned s,int swapped){
 unsigned i=vs(x,8);if(swapped)i=op(x,AIR_XOR,i,imm(x,1));
 return at(x,s,op(x,AIR_MUL,i,imm(x,8)));
}
static void nest(Fx*x,int bad){
 begin(x,1);x->f.nvars=9;x->f.argc=4;for(unsigned a=0;a<9;a++)x->slots[a].type=AIR_U64;
 for(unsigned a=0;a<4;a++)put(x,2+a,arg(x,a)); /* D,Xroot,Kroot,N -> 2,3,4,5 */
 put(x,6,vs(x,3));put(x,1,imm(x,0));block(x,AIR_JMP,0,2);
 put(x,6,at(x,3,op(x,AIR_MUL,vs(x,1),imm(x,bad==1?32:64))));
 put(x,7,at(x,4,op(x,AIR_MUL,vs(x,1),imm(x,8))));put(x,0,imm(x,0));block(x,AIR_JMP,0,5);
 unsigned cmp=e(x,AIR_ICMP,AIR_BOOL,vs(x,1),vs(x,5),bad==2?AIR_CC_ULE:AIR_CC_ULT,0);
 block(x,AIR_JNZ,cmp,1);block(x,AIR_RET,vs(x,bad==3?6:1),0);
 /* Use the source lowering's separately materialized indexing expressions,
  * not a pre-CSE synthetic where the legacy pair cost gate intentionally declines. */
 put(x,8,vs(x,0)); /* inlined scalar-round IV alias, proved by the existing pair matcher */
 /* Same dead scalar assert predicates emitted by the frontend after the
  * two pure source assertions; the runtime tile guard cannot rely on them. */
 (void)e(x,AIR_ICMP,AIR_BOOL,vs(x,8),imm(x,8),AIR_CC_ULT,0);
 (void)e(x,AIR_ICMP,AIR_BOOL,op(x,AIR_AND,vs(x,2),imm(x,7)),imm(x,0),AIR_CC_EQ,0);
 unsigned u=ld(x,nest_addr(x,6,0),8),v=ld(x,nest_addr(x,7,0),8),k=op(x,AIR_XOR,u,v);
 unsigned hi=op(x,AIR_SHR,k,imm(x,32));
 unsigned term=op(x,AIR_MUL,e(x,AIR_ZEXT,AIR_U64,k,0,4,0),e(x,AIR_ZEXT,AIR_U64,hi,0,4,0));
 st(x,nest_addr(x,2,1),op(x,AIR_ADD,ld(x,nest_addr(x,2,1),8),u));
 st(x,nest_addr(x,2,0),op(x,AIR_ADD,ld(x,nest_addr(x,2,0),8),term));
 put(x,0,op(x,AIR_ADD,vs(x,0),imm(x,1)));block(x,AIR_JMP,0,5);
 cmp=e(x,AIR_ICMP,AIR_BOOL,vs(x,0),imm(x,8),AIR_CC_ULT,0);block(x,AIR_JNZ,cmp,4);
 put(x,1,op(x,AIR_ADD,vs(x,1),imm(x,bad==4?2:1)));block(x,AIR_JMP,0,2);
 assert(air_valid(&x->f));
}
static unsigned terms(const AirFunction*f){
 unsigned n=0;
 for(unsigned i=0;i<f->nv;i++){
  n+=f->v[i].op==AIR_V128_LANE_RR && f->v[i].aux==AIR_LANE_PAIR_MUL32;
 }
 return n;
}
static void tile_guard(void){
 for(unsigned stripes=2;stripes<=4;stripes+=2){
 Fx x;begin(&x,1);x.f.argc=5;x.f.vcap=128;x.f.loop_vectorize=0;
 unsigned j=arg(&x,0),n=arg(&x,1),d=arg(&x,2),u=arg(&x,3),k=arg(&x,4);
 unsigned bad=air_pt_bad(&x.f,j,n,d,u,k,stripes);block(&x,AIR_RET,bad,0);
 AirMachineCode mc={0};typedef uint64_t(*Guard)(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
 Guard guard=(Guard)compile(&x.f,&mc);unsigned ds=64*stripes,ks=64+8*(stripes-1);
 assert(!guard(0,stripes,512,576,576)); /* exact adjacency; read/read overlap is safe */
 assert(guard(0,stripes,512,513-ds,1024));assert(!guard(0,stripes,512,512-ds,1024));
 assert(guard(0,stripes,512,1024,513-ks));assert(!guard(0,stripes,512,1024,512-ks));
 assert(guard(0,stripes-1,0,128,256));assert(guard(7,3,0,128,256));
 assert(!guard(UINT64_MAX-stripes,UINT64_MAX,0,128,256));
 assert(guard(UINT64_MAX-stripes+1,UINT64_MAX,0,128,256));
 assert(!guard(0,stripes,UINT64_MAX-64,128,256));assert(guard(0,stripes,UINT64_MAX-63,128,256));
 assert(!guard(0,stripes,0,UINT64_MAX-ds,512));assert(guard(0,stripes,0,UINT64_MAX-ds+1,512));
 assert(!guard(0,stripes,0,128,UINT64_MAX-ks));assert(guard(0,stripes,0,128,UINT64_MAX-ks+1));
 assert(!munmap((void*)guard,mc.size));air_machine_code_dispose(&mc);
 }
}
static void tile_test(void){
 Fx x;AirFunction w;AirMachineCode mc={0};
 nest(&x,0);assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));
 assert(!terms(&w));free(w.v);free(w.block);
 /* An unmarked legacy selector cannot opt ordinary O3 in; the policy alone
  * cannot ignore an explicit per-feature opt-out. */
 for(unsigned only=0;only<2;only++){
  nest(&x,0);
  if(only)x.f.x64_select|=AIR_X64_SELECT_PAIR_TILE;
  else x.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;
  assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));
  assert(!terms(&w));free(w.v);free(w.block);
 }
 /* A tier hint on a non-AOT function must not admit this transform. */
 nest(&x,0);x.f.is_aot=0;x.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;x.f.x64_select|=AIR_X64_SELECT_PAIR_TILE;
 if(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2)){
  assert(!terms(&w));free(w.v);free(w.block);
 }
 for(int bad=1;bad<=4;bad++){
  nest(&x,bad);x.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;x.f.x64_select|=AIR_X64_SELECT_PAIR_TILE;
  if(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2)){
   assert(!terms(&w));free(w.v);free(w.block);
  }
 }
 /* Explicit marked policy is authoritative over a stale legacy bit. */
 AirMachineCode off={0},veto={0},legacy={0},typed={0};AirFeatures features={0};
 nest(&x,0);x.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;
 assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&off));
 nest(&x,0);x.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;x.f.x64_select|=AIR_X64_SELECT_PAIR_TILE;
 air_function_set_features(&x.f,features);
 assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));
 assert(!terms(&w));free(w.v);free(w.block);
 assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&veto));
 assert(off.size==veto.size&&!memcmp(off.bytes,veto.bytes,off.size));
 air_machine_code_dispose(&off);air_machine_code_dispose(&veto);
 nest(&x,0);x.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;x.f.x64_select|=AIR_X64_SELECT_PAIR_TILE;
 assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&legacy));
 nest(&x,0);x.f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;
 air_features_set(&features,AIR_OPT_FEATURE_STRIPE_TILE,1);air_function_set_features(&x.f,features);
 assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));
 assert(air_valid(&w)&&terms(&w)==(getenv("AIR_EXPERIMENT_VPLAN_FOUR_WITH_RESIDUE")?24u:getenv("AIR_EXPERIMENT_VPLAN_FOUR_STRIPES")?16u:8u));free(w.v);free(w.block);
 assert(air_compile_copy(AIR_TARGET_X64_SYSV,&x.f,&typed));
 assert(legacy.size==typed.size&&!memcmp(legacy.bytes,typed.bytes,typed.size));
 air_machine_code_dispose(&legacy);air_machine_code_dispose(&typed);
 /* A marked typed producer can admit the ordinary AOT policy independently
  * of unrelated aggressive-tier flags. Execute the guarded 4/2/1 version
  * over the same alias and tail matrix below (the explicit veto was tested
  * above). */
 nest(&x,0);
 air_function_set_features(&x.f,features);
 assert(air_vectorize_counted_loop_features(&x.f,&w,AIR_TARGET_X64_SYSV,AIR_CPU_SSE2));
 assert(air_valid(&w) && terms(&w)==(getenv("AIR_EXPERIMENT_VPLAN_TWO_STRIPES")?8u:24u));
 free(w.v);free(w.block);
 typedef uint64_t(*NestFn)(void*,void*,void*,uint64_t);
 NestFn fn=(NestFn)compile(&x.f,&mc);uint64_t seed=UINT64_C(0xacce551bd920);
 for(unsigned test=0;test<768;test++){
  unsigned char got[2048],want[2048];
  for(unsigned j=0;j<sizeof got;j+=8){uint64_t q=next(&seed);memcpy(got+j,&q,8);}
  memcpy(want,got,sizeof got);
  unsigned d=600+(test%15),u=64,k=1744+(test%13),n=(unsigned[]){0,1,2,3,4,5,6,7,8,15,16,17}[test%12];
  switch(test%13){
  case 8:u=d-128;break;case 9:u=d-192;break; /* overlap only with third/fourth data stripe */
  case 10:k=d-80;break;case 11:k=d-87;break;case 12:u=d-256;break;
  case 1:u=d-64;break; /* D overlaps only the second stripe */
  case 2:k=d-64;break; /* D overlaps only the last 8 newly read secret bytes */
  case 3:u=d+64;break; /* exact adjacent boundary */
  case 4:k=u;break; /* overlapping read-only arrays */
  case 5:u=d+1;break;case 6:k=d+1;break;case 7:u=d-127;break;
  }
  for(unsigned j=0;j<n;j++)for(unsigned i=0;i<8;i++){
   uint64_t a,b,old;memcpy(&a,want+u+64*j+8*i,8);memcpy(&b,want+k+8*j+8*i,8);
   uint64_t key=a^b;memcpy(&old,want+d+8*(i^1),8);old+=a;memcpy(want+d+8*(i^1),&old,8);
   memcpy(&old,want+d+8*i,8);old+=(uint64_t)(uint32_t)key*(key>>32);memcpy(want+d+8*i,&old,8);
  }
  assert(fn(got+d,got+u,got+k,n)==n && !memcmp(got,want,sizeof got));
 }
 assert(!munmap((void*)fn,mc.size));air_machine_code_dispose(&mc);
}
static void run(void){
 for(unsigned aot=0;aot<2;aot++)for(unsigned mul=0;mul<2;mul++)for(unsigned trip=64;trip<=66;trip+=2){
  Fx x;AirMachineCode scalar={0},vector={0};build(&x,0,trip,mul,0,0);x.f.is_aot=aot;Fn a=compile(&x.f,&scalar);
  build(&x,0,trip,mul,1,0);x.f.is_aot=aot;Fn b=compile(&x.f,&vector);
  uint64_t seed=UINT64_C(0xb136078fca968715);
  unsigned char sa[2048],sb[2048];
  for(unsigned k=0;k<2048;k++){
   for(unsigned j=0;j<sizeof sa;j+=8){uint64_t q=next(&seed);memcpy(sa+j,&q,8);}memcpy(sb,sa,sizeof sa);
   unsigned d=0+(k%8), u=560+(k%16),v=1120+(k%16);
   switch(k%8){case 1:u=d;break;case 2:u=d+1;break;case 3:v=d+8;break;case 4:v=u;break;case 5:d=u+8;break;case 6:d=v+1;break;default:break;}
   assert(a(sa+d,sa+u,sa+v)==trip);assert(b(sb+d,sb+u,sb+v)==trip);assert(!memcmp(sa,sb,sizeof sa));
  }
  printf("pair mode=%u aot=%u trip=%u scalar=%zu vector=%zu exact=2048\n",mul,aot,trip,scalar.size,vector.size);
  assert(!munmap((void*)a,scalar.size)&&!munmap((void*)b,vector.size));air_machine_code_dispose(&scalar);air_machine_code_dispose(&vector);
 }
}
#endif
int main(void){eligibility();
#if defined(__x86_64__) && defined(__linux__)
raw_op();raw_rr();tile_guard();tile_test();keep_x_fp_fallback();keep_x_scalar_fp_fallback();run();
#endif
return 0;}
