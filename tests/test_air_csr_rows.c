/* Shared finalized CSR row placement: independent fixedpoint and typed caller oracles. */
#undef NDEBUG
#include "air/ssa_csr_rows.h"
#include <assert.h>
#include <stdio.h>
static uint64_t rng=0x5ca1ab1eULL;
static uint32_t next(void){rng^=rng<<13;rng^=rng>>7;rng^=rng<<17;return (uint32_t)rng;}
enum{MAXN=80,MAXE=MAXN*MAXN,MAXW=4};
static void one(unsigned n,unsigned s,int reject){
  unsigned nw=(s+63u)/64,words=n*nw;
  uint8_t adj[MAXN][MAXN]={0},dfm[MAXN][MAXN]={0};
  uint32_t off[MAXN+1]={0},roff[MAXN+1]={0},to[MAXE],from[MAXE],front[MAXN]={0},queue[MAXN];
  uint8_t reachable[MAXN],queued[MAXN]={0};
  AirPlacementDfLink df[MAXE+1];unsigned used=0,nt=0,nr=0;
  for(unsigned b=0;b<n;b++)reachable[b]=b==0||next()%7!=0;
  for(unsigned b=0;b<n;b++)for(unsigned t=0;t<n;t++){
    if(reachable[b]&&!reachable[t])continue;
    adj[b][t]=next()%11==0;
    dfm[b][t]=reachable[b]&&reachable[t]&&next()%13==0;
    if(dfm[b][t]){df[++used]=(AirPlacementDfLink){t,front[b]};front[b]=used;}
  }
  for(unsigned b=0;b<n;b++){off[b]=nt;roff[b]=nr;for(unsigned t=0;t<n;t++){
    if(adj[b][t])to[nt++]=t;
    if(adj[t][b])from[nr++]=t;
  }}off[n]=nt;roff[n]=nr;
  AirFlow g={.n=n,.off=off,.roff=roff,.to=to,.from=from,.queue=queue,.queued=queued,.reachable=reachable};
  AirFunction f={.nb=n,.nvars=s,.is_aot=1};
  AirCsrPlacementRows r={0};assert(air_csr_rows_open(&r,&f,&g,front,df,UINT32_MAX));
  uint64_t def[MAXN*MAXW]={0},gen[MAXN*MAXW]={0},live[MAXN*MAXW]={0},phi[MAXN*MAXW]={0};
  for(unsigned b=0;b<n;b++)if(reachable[b])for(unsigned a=0;a<s;a++){
    unsigned i=b*nw+(a>>6);uint64_t bit=UINT64_C(1)<<(a&63);
    if(next()%21==0)def[i]|=bit;
    if(next()%17==0)gen[i]|=bit;
  }
  memcpy(r.def,def,words*8);memcpy(r.live,gen,words*8);memcpy(live,gen,words*8);
  int change;do{change=0;for(unsigned b=0;b<n;b++)if(reachable[b])for(unsigned t=0;t<n;t++)
    if(adj[b][t])for(unsigned w=0;w<nw;w++){unsigned i=b*nw+w,j=t*nw+w;
      uint64_t v=live[i]|(live[j]&~def[i]);change|=v!=live[i];live[i]=v;
    }}while(change);
  uint64_t rejected[MAXW]={0};
  if(reject){memcpy(rejected,live,nw*8);for(unsigned i=0;i<words;i++){live[i]&=~rejected[i%nw];def[i]&=~rejected[i%nw];}}
  do{change=0;for(unsigned b=0;b<n;b++)for(unsigned t=0;t<n;t++)if(dfm[b][t])for(unsigned w=0;w<nw;w++){
    unsigned i=b*nw+w,j=t*nw+w;uint64_t v=phi[j]|((def[i]|phi[i])&live[j]);change|=v!=phi[j];phi[j]=v;
  }}while(change);
  assert(air_csr_rows_solve(&r,reject));
  assert(!memcmp(r.live,live,words*8));assert(!memcmp(r.phi,phi,words*8));assert(!memcmp(r.rejected,rejected,nw*8));
  for(unsigned b=0;b<n;b++)assert(!queued[b]);
  air_csr_rows_close(&r);
  assert(air_csr_rows_open(&r,&f,&g,front,df,0));memcpy(r.live,gen,words*8);r.live[0]|=1;
  assert(!air_csr_rows_solve(&r,reject));for(unsigned b=0;b<n;b++)assert(!queued[b]);air_csr_rows_close(&r);
}

#include "air/block_ssa_ir.h"
#include "air/block_cross_ssa.h"
#include <assert.h>
#include <stdio.h>
enum { MAXS=128, MAXB=64, MAXV=30000 };
static unsigned add(AirFunction*f,AirOp op,AirType type,unsigned a,unsigned b,uint64_t imm){
 unsigned i=f->nv++;assert(i<MAXV);f->v[i]=(AirValue){.op=op,.type=type,.a=a,.b=b,.imm=imm};return i;
}
static void build(AirFunction*f,unsigned s,unsigned diamonds,int entry,int direct){
 static uint8_t pf[1];
 *f=(AirFunction){.v=calloc(MAXV,sizeof(AirValue)),.vcap=MAXV,.block=calloc(MAXB,sizeof(AirBlock)),.bcap=MAXB,.vars=calloc(MAXS,sizeof(AirVar)),.varcap=MAXS,.nvars=s,.argc=1,.param_f64=pf,.is_aot=1};
 assert(f->v&&f->block&&f->vars);
 for(unsigned a=0;a<s;++a)f->vars[a]=(AirVar){.type=AIR_U64,.uses=64};
 unsigned arg=add(f,AIR_ARG,AIR_U64,0,0,0);
 if(entry)add(f,AIR_VGET,AIR_U64,0,0,s-1);
 for(unsigned a=0;a<s;++a){
  unsigned c=add(f,AIR_IMM,AIR_U64,0,0,a+1),v=add(f,AIR_ADD,AIR_U64,arg,c,0);
  add(f,AIR_VSET,AIR_U64,v,0,a);
 }
 f->block[0]=(AirBlock){.start=0,.end=f->nv,.exit=AIR_NEXT};f->nb=1;
 for(unsigned d=0;d<diamonds;d++){
  unsigned b=f->nb,st=f->nv;
  unsigned v=add(f,AIR_VGET,AIR_U64,0,0,d%s);
  unsigned c=add(f,AIR_IMM,AIR_U64,0,0,1ULL<<(d%32));
  unsigned r=add(f,AIR_AND,AIR_U64,v,c,0);
  f->block[b]=(AirBlock){.start=st,.end=f->nv,.exit=AIR_JNZ,.result=r,.target=b+2};
  for(unsigned side=0;side<2;side++){
   unsigned t=b+1+side;st=f->nv;
   for(unsigned a=0;a<s-(direct?4u:0u);a++){
    unsigned q=add(f,AIR_VGET,AIR_U64,0,0,a);
    unsigned k=add(f,AIR_IMM,AIR_U64,0,0,(a+1)*3u+side+d);
    unsigned p=add(f,side?AIR_XOR:AIR_ADD,AIR_U64,q,k,0);
    add(f,AIR_VSET,AIR_U64,p,0,a);
   }
   f->block[t]=(AirBlock){.start=st,.end=f->nv,.exit=AIR_JMP,.target=b+3};
  }
  f->nb+=3;
 }
 unsigned st=f->nv,v=add(f,AIR_VGET,AIR_U64,0,0,0);
 for(unsigned a=1;a<s;a++)v=add(f,AIR_XOR,AIR_U64,v,add(f,AIR_VGET,AIR_U64,0,0,a),0);
 f->block[f->nb++]=(AirBlock){.start=st,.end=f->nv,.exit=AIR_RET,.result=v};
 assert(air_valid(f));
}
static void closef(AirFunction*f){free(f->v);free(f->block);free(f->vars);}
/* Direct SSA APIs snapshot the legacy setting once, even if a caller
 * changes it before consuming a pending build. Subsequent requests see the
 * new value; no process-global first-use cache. */
static void request_flags_oracle(void) {
  unsetenv("AIR_NATIVE_CSR_ROWS");unsetenv("AIR_NATIVE_CSR_ROWS_TRACE");
  unsetenv("AIR_NATIVE_TRUE_COHORT");unsetenv("AIR_NATIVE_TRUE_COHORT_TRACE");
  unsetenv("AIR_NATIVE_CSR_ROWS_PHASE");
  assert(air_csr_request_flags()==0);
  setenv("AIR_NATIVE_CSR_ROWS","1",1);setenv("AIR_NATIVE_CSR_ROWS_TRACE","",1);
  setenv("AIR_NATIVE_TRUE_COHORT","1",1);setenv("AIR_NATIVE_TRUE_COHORT_TRACE","0",1);
  setenv("AIR_NATIVE_CSR_ROWS_PHASE","",1);
  AirCsrRequestFlags expected=AIR_CSR_CANONICAL|AIR_CSR_TRACE|AIR_CSR_TRUE_COHORT|AIR_CSR_COHORT_TRACE;
#ifdef AIR_CSR_PHASE_TRACE
  expected|=AIR_CSR_PHASE;
#endif
  assert(air_csr_request_flags()==expected);
  AirFunction f;build(&f,24,6,0,0);
  AirSsa ssa;AirSsaBuildPending pending;
  assert(air_ssa_build_prepare(&f,NULL,&ssa,&pending));
  assert(pending.csr_flags==expected);
  setenv("AIR_NATIVE_CSR_ROWS","2",1);unsetenv("AIR_NATIVE_CSR_ROWS_TRACE");
  unsetenv("AIR_NATIVE_TRUE_COHORT");unsetenv("AIR_NATIVE_TRUE_COHORT_TRACE");
  unsetenv("AIR_NATIVE_CSR_ROWS_PHASE");
  assert(air_csr_request_flags()==(AIR_CSR_CANONICAL|AIR_CSR_CROSS));
  assert(pending.csr_flags==expected && air_ssa_build_finish(&pending,NULL));
  assert(air_ssa_verify(&ssa));air_ssa_free(&ssa);closef(&f);
  setenv("AIR_NATIVE_CSR_ROWS","11",1);assert(!air_csr_request_flags());
  unsetenv("AIR_NATIVE_CSR_ROWS");assert(!air_csr_request_flags());
}
static void compare(unsigned s,unsigned d,int entry,int direct){
 AirFunction f;build(&f,s,d,entry,direct);
 uint8_t cm[3][MAXB][MAXS]={0},xm[3][MAXB][MAXS]={0};
 unsigned cp[3],xp[3];uint8_t ce[3][MAXS]={0},xe[3][MAXS]={0};
 for(int mode=0;mode<3;mode++){
  setenv("AIR_NATIVE_CSR_ROWS",mode==2?"2":mode==1?"1":"0",1);
  AirSsa a={0};assert(air_ssa_build(&f,&a));assert(air_ssa_verify(&a));
  cp[mode]=a.promoted_slots;for(unsigned i=0;i<s;i++)ce[mode][i]=a.eligible[i];
  for(unsigned b=0;b<f.nb;b++)for(unsigned id=a.blocks[b].first_phi;id;id=a.vals[id].next)
   if(!a.vals[id].dead)cm[mode][b][a.vals[id].orig_slot]=1;
  air_ssa_free(&a);
  AirCrossSource source[MAXS]={0};for(unsigned k=0;k<s;k++)source[k]=(AirCrossSource){.cir=k+1,.apter=k+1,.type=AIR_U64,.local=!(direct&&k>=s-4),.bits=64,.is_unsigned=1};
  AirCrossRequest req={.source=source,.count=s,.native_scalar_residency=1,.use_direct_exports=direct};
  AirCross x={0};assert(air_cross_build(&x,&f,&req));xp[mode]=req.promoted;
  for(unsigned i=0;i<s;i++)xe[mode][i]=x.eligible[i];
  for(unsigned i=1;i<=x.np;i++)if(x.live[x.phi[i].id])xm[mode][x.phi[i].block][x.phi[i].slot]=1;
  air_cross_free(&x);
 }
 for(unsigned mode=1;mode<3;++mode){
  assert(cp[0]==cp[mode]&&xp[0]==xp[mode]);
  assert(!memcmp(cm[0],cm[mode],sizeof cm[0]));
  assert(!memcmp(xm[0],xm[mode],sizeof xm[0]));
  assert(!memcmp(ce[0],ce[mode],MAXS));
  assert(!memcmp(xe[0],xe[mode],MAXS));
 }
 closef(&f);
}

static void seed_order(void){
  AirFunction f={.nb=16,.nvars=80,.is_aot=1};
  AirValue val[5]={
    {.op=AIR_VGET},{.op=AIR_VSET},{.op=AIR_VGET},{.op=AIR_VSET},{.op=AIR_VGET}
  };
  uint32_t blocks[]={0,0,0,1,1},link[]={2,3,4,5,0};
  uint8_t reachable[16]={1,1};
  AirFlow g={.n=16,.block=blocks,.reachable=reachable};
  f.v=val;f.nv=5;
  AirCsrPlacementRows rows={0};
  assert(air_csr_rows_open(&rows,&f,&g,0,0,100));
  air_csr_rows_add_slot(&rows,67,1,link);
  assert(air_csr_rows_has(rows.live,rows.nw,0,67));
  assert(air_csr_rows_has(rows.def,rows.nw,0,67));
  assert(!air_csr_rows_has(rows.live,rows.nw,1,67));
  assert(air_csr_rows_has(rows.def,rows.nw,1,67));
  air_csr_rows_close(&rows);
  f.nb=17;assert(!air_csr_rows_open(&rows,&f,&g,0,0,1));f.nb=16;
  f.nvars=257;assert(!air_csr_rows_open(&rows,&f,&g,0,0,1));f.nvars=16;
  f.is_aot=0;assert(!air_csr_rows_open(&rows,&f,&g,0,0,1));
}
/* Four real finalized independent graphs use one row slab and one task/block
 * FIFO; one declines on budget, one receives a deliberate wrong lease. */
static void cohort_oracle(void){
  enum { COUNT=4 };
  AirFunction f[COUNT];AirSsa built[COUNT],reference[COUNT];AirSsaBuildPending pending[COUNT];
  AirCsrPlacementRows rows[COUNT],*tasks[COUNT];
  AirFlow borrowed[COUNT]={0};
  size_t words=0;unsigned blocks=0;
  setenv("AIR_NATIVE_CSR_ROWS","1",1);
  for(unsigned i=0;i<COUNT;++i){
    unsigned shape=i==3?2:i;
    build(&f[i],20+shape*4,5+shape,0,0);
    assert(air_ssa_build(&f[i],&reference[i]));
    assert(air_flow_build(&f[i],&borrowed[i],NULL,0)&&air_flow_index(&borrowed[i]));
    assert(air_ssa_build_prepare(&f[i],&borrowed[i],&built[i],&pending[i]));
    assert(air_ssa_pending_active(&pending[i])>=16);
    words+=air_csr_rows_words(&f[i],&built[i].flow);blocks+=f[i].nb;
  }
  uint64_t *slab=calloc(1,3u*words*sizeof *slab+(size_t)blocks*sizeof(uint32_t));
  assert(slab);
  size_t off=0;
  for(unsigned i=0;i<COUNT;++i){
    uint32_t *front=pending[i].buf+f[i].nb,*link=pending[i].buf+6u*f[i].nb,*access=link+f[i].nv;
    assert(air_csr_rows_bind(&rows[i],&f[i],&built[i].flow,front,pending[i].df,
                              built[i].budget,slab+off,&pending[i],0));
    off+=3u*rows[i].words;tasks[i]=&rows[i];
    for(unsigned a=0;a<f[i].nvars;++a)if(built[i].eligible[a]&&access[a])
      air_csr_rows_add_slot(&rows[i],a,access[a],link);
  }
  assert(off==3u*words);
  rows[1].budget=0;
  AirCsrRowQueue q={.ids=(uint32_t*)(slab+off),.cap=blocks,.fifo=1};
  air_csr_rows_solve_tasks(tasks,COUNT,&q,1);
  assert(!rows[0].failed&&rows[1].failed&&!rows[2].failed&&!rows[3].failed);
  rows[2].lease=&pending[3]; /* equal shape is not the owner identity */
  for(unsigned i=0;i<COUNT;++i){
    assert(air_ssa_build_finish(&pending[i],&rows[i]));
    assert(air_ssa_verify(&built[i]));
    assert(built[i].promoted_slots==reference[i].promoted_slots);
    assert(!memcmp(built[i].eligible,reference[i].eligible,f[i].nvars));
    for(unsigned b=0;b<f[i].nb;++b){
      uint8_t x[MAXS]={0},y[MAXS]={0};
      for(unsigned id=built[i].blocks[b].first_phi;id;id=built[i].vals[id].next)
        if(!built[i].vals[id].dead)x[built[i].vals[id].orig_slot]=1;
      for(unsigned id=reference[i].blocks[b].first_phi;id;id=reference[i].vals[id].next)
        if(!reference[i].vals[id].dead)y[reference[i].vals[id].orig_slot]=1;
      assert(!memcmp(x,y,MAXS));
    }
    assert(!pending[i].ssa);
    air_ssa_free(&built[i]);air_ssa_free(&reference[i]);air_flow_free(&borrowed[i]);closef(&f[i]);
  }
  free(slab);
}

#if defined(__x86_64__) && defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
/* An actual synchronous observer can change process configuration, but a
 * running native batch still owns its original policy snapshot. */
static void mutate_request_env(void *ctx,size_t off,int reg,int delta) {
  (void)off;(void)reg;(void)delta;
  ++*(unsigned *)ctx;
  unsetenv("AIR_NATIVE_CSR_ROWS");
  unsetenv("AIR_NATIVE_CSR_ROWS_TRACE");
}
static void batch_snapshot_oracle(void) {
  AirFunction f[2];AirFunction *ptrs[2]={&f[0],&f[1]};
  AirBatchNativeRequest native[2]={0};
  AirMachineCode codes[2]={0};AirRelocs relocs[2]={0};AirCompileError errors[2]={0};
  build(&f[0],24,6,0,0);build(&f[1],24,6,0,0);
  unsigned calls=0;
  f[0].x64_cfi=mutate_request_env;f[0].x64_cfi_context=&calls;
  setenv("AIR_NATIVE_CSR_ROWS","1",1);setenv("AIR_NATIVE_CSR_ROWS_TRACE","1",1);
  FILE *log=tmpfile();assert(log);
  fflush(stderr);int saved=dup(fileno(stderr));assert(saved>=0);
  assert(dup2(fileno(log),fileno(stderr))>=0);
  int ok=air_compile_batch(AIR_TARGET_X64_SYSV,ptrs,native,codes,relocs,errors,2);
  fflush(stderr);assert(dup2(saved,fileno(stderr))>=0);close(saved);
  rewind(log);char trace[4096]={0};assert(fread(trace,1,sizeof trace-1,log)>0);fclose(log);
  assert(ok && calls && !air_csr_request_flags());
  assert(strstr(trace,"CSR_ROWS canonical blocks=20 slots=24 active=24"));
  for(unsigned i=0;i<2;++i){
    assert(codes[i].size&&!errors[i].message);
    air_machine_code_dispose(&codes[i]);air_relocs_dispose(&relocs[i]);closef(&f[i]);
  }
}

static uint64_t cohort_reference(uint64_t in,unsigned n,unsigned d){
  uint64_t x[MAXS];
  for(unsigned i=0;i<n;++i)x[i]=in+i+1u;
  for(unsigned j=0;j<d;++j){
    int side=!!(x[j%n]&(UINT64_C(1)<<(j%32)));
    for(unsigned a=0;a<n;++a){
      uint64_t k=(a+1u)*3u+side+j;
      x[a]=side?x[a]^k:x[a]+k;
    }
  }
  uint64_t r=0;for(unsigned i=0;i<n;++i)r^=x[i];return r;
}
static void actual_cohort(void){
  enum{COUNT=4};AirMachineCode serial[COUNT]={0},actual[COUNT]={0};
  AirRelocs sr[COUNT]={0},ar[COUNT]={0};
  for(unsigned mode=0;mode<2;++mode){
    AirFunction f[COUNT],*ptrs[COUNT];
    AirBatchNativeRequest native[COUNT]={0};
    AirCrossSource source[COUNT][MAXS]={0};AirCrossRequest req[COUNT]={0};
    AirCompileError errors[COUNT]={0};
    for(unsigned i=0;i<COUNT;++i){
      build(&f[i],20+i*4,5+i,0,0);ptrs[i]=&f[i];
      for(unsigned a=0;a<f[i].nvars;++a)source[i][a]=(AirCrossSource){
        .cir=a+1,.apter=a+1,.type=AIR_U64,.local=1,.bits=64,.is_unsigned=1};
      req[i]=(AirCrossRequest){.source=source[i],.count=f[i].nvars,.native_scalar_residency=1,.allocate=1};
      native[i]=(AirBatchNativeRequest){.cross=i&1?&req[i]:NULL,.ready_cohort=1};
    }
    setenv("AIR_NATIVE_CSR_ROWS","1",1);setenv("AIR_NATIVE_TRUE_COHORT",mode?"1":"0",1);
    AirMachineCode *codes=mode?actual:serial;AirRelocs *rels=mode?ar:sr;
    assert(air_compile_batch(AIR_TARGET_X64_SYSV,ptrs,native,codes,rels,errors,COUNT));
    for(unsigned i=0;i<COUNT;++i){
      assert(!errors[i].message&&codes[i].bytes&&codes[i].size&&rels[i].count==0);
      if(mode)assert(serial[i].size==actual[i].size&&!memcmp(serial[i].bytes,actual[i].bytes,actual[i].size));
      size_t size=(codes[i].size+4095u)&~(size_t)4095u;
      void *mem=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(mem!=MAP_FAILED);memcpy(mem,codes[i].bytes,codes[i].size);
      assert(!mprotect(mem,size,PROT_READ|PROT_EXEC));
      uint64_t(*fn)(uint64_t)=mem;
      for(unsigned r=0;r<1024;++r){uint64_t in=((uint64_t)r+1)*UINT64_C(1640531527);assert(fn(in)==cohort_reference(in,20+i*4,5+i));}
      munmap(mem,size);closef(&f[i]);
    }
  }
  for(unsigned i=0;i<COUNT;++i){
    air_machine_code_dispose(&serial[i]);air_machine_code_dispose(&actual[i]);
    air_relocs_dispose(&sr[i]);air_relocs_dispose(&ar[i]);
  }
  unsetenv("AIR_NATIVE_TRUE_COHORT");
}
/* A recursive integer legalization trial is a hard barrier: two later
 * independent finalized functions can still form a genuine cohort. */
static void actual_trial_barrier(void){
  AirMachineCode ref[4]={0},cohort[4]={0};AirRelocs rr[4]={0},cr[4]={0};
  for(unsigned arm=0;arm<2;++arm){
    AirFunction f[4],*ptrs[4];AirBatchNativeRequest native[4]={0};
    static uint8_t pf[1];
    AirValue narrow_values[]={{.op=AIR_ARG,.type=AIR_U8},
      {.op=AIR_IMM,.type=AIR_U8,.imm=7},
      {.op=AIR_ADD,.type=AIR_U8,.a=0,.b=1}};
    AirBlock narrow_block={.start=0,.end=3,.exit=AIR_RET,.result=2};
    for(unsigned i=0;i<4;++i){
      if(i==1)f[i]=(AirFunction){.v=narrow_values,.nv=3,.vcap=3,.block=&narrow_block,.nb=1,.bcap=1,
                        .argc=1,.param_f64=pf,.is_aot=1};
      else build(&f[i],24,6,0,0);
      ptrs[i]=&f[i];native[i].ready_cohort=1;
    }
    setenv("AIR_NATIVE_CSR_ROWS","1",1);setenv("AIR_NATIVE_TRUE_COHORT",arm?"1":"0",1);
    AirCompileError errors[4]={0};
    AirMachineCode *codes=arm?cohort:ref;AirRelocs *relocs=arm?cr:rr;
    assert(air_compile_batch(AIR_TARGET_X64_SYSV,ptrs,native,codes,relocs,errors,4));
    for(unsigned i=0;i<4;++i){
      assert(!errors[i].message&&codes[i].size&&relocs[i].count==0);
      if(arm)assert(ref[i].size==cohort[i].size&&!memcmp(ref[i].bytes,cohort[i].bytes,cohort[i].size));
      if(i!=1)closef(&f[i]);
    }
  }
  for(unsigned i=0;i<4;++i){
    air_machine_code_dispose(&ref[i]);air_machine_code_dispose(&cohort[i]);
    air_relocs_dispose(&rr[i]);air_relocs_dispose(&cr[i]);
  }
  unsetenv("AIR_NATIVE_TRUE_COHORT");
}
#endif
int main(void){
  setenv("AIR_CUDA_COPROC","0",1);
  request_flags_oracle();
  seed_order();
  cohort_oracle();
#if defined(__x86_64__) && defined(__linux__)
  batch_snapshot_oracle();
  actual_cohort();
  actual_trial_barrier();
#endif
  for(unsigned i=0;i<1200;i++)one(16+next()%64,16+next()%241,i&1);
  for(unsigned s=16;s<=100;s+=7)for(unsigned d=5;d<=12;d+=3)
    for(unsigned e=0;e<2;e++)for(unsigned dr=0;dr<2;dr++)compare(s,d,e,dr);
  puts("CSR placement: independent mathematical + actual typed SSA oracles passed");
}
