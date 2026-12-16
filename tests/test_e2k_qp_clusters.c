/* Physical-code calibration, not a proof about arbitrary program pointers.
 * The scheduler graph sees disjoint 128-bit lanes only when the harness
 * proves complete writable and readable spans nonoverlap (or same base).
 * Test buffers are resident and no QP word crosses a label or ABI edge. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../src/e2k_bridge.h"
#include "../src/e2k_decode.h"
#include "../src/e2k_sched.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__e2k__) || defined(__e2k)
#define GUEST 1
#include <sys/mman.h>
#include <time.h>
#else
#define GUEST 0
#endif

#define VERIFY(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define R(x) air_e2k_r(x)
#define I(x) air_e2k_imm(x)
#define O(x) air_e2k_reg(R(x))

enum { DATA=2080*16, CODE=16384, CLOCK_PAIRS=7 };
typedef enum { ORDERED, INDEPENDENT, PINNED } Mode;
typedef struct {
  uint8_t bytes[CODE];
  unsigned n, residue, body, body_packets, body_cycles, body_als;
  unsigned alu_a, alu_b, double_alu, max_ld, max_st, wd;
#if GUEST
  uint8_t *map, *entry;
#endif
} Code;
static const unsigned factors[]={2,4,8,16,32}, banks[]={1,2,4};
static const AirE2kOpcode packed[]={
  AIR_E2K_QPADDB,AIR_E2K_QPADDH,AIR_E2K_QPADDW,AIR_E2K_QPADDD,
  AIR_E2K_QPSUBB,AIR_E2K_QPSUBH,AIR_E2K_QPSUBW,AIR_E2K_QPSUBD
};

static void put(Code *c,const AirE2kBundle *b) {
  size_t n=air_e2k_pack(b,c->bytes+c->n,sizeof c->bytes-c->n);
  VERIFY(n);
  c->n+=(unsigned)n;
}
static void label(Code *c) {
  size_t n=air_e2k_target_padding(c->residue+c->n);
  VERIFY(n<=sizeof c->bytes-c->n);
  if(n) VERIFY(air_e2k_pad(c->bytes+c->n,n));
  c->n+=(unsigned)n;
}
static void patch(Code *c,unsigned pc,unsigned dest) {
  VERIFY(!air_e2k_target_padding(c->residue+dest));
  VERIFY(air_e2k_patch_disp(c->bytes+pc,c->n-pc,(int64_t)dest-pc));
}
static AirE2kInsn alu(AirE2kOpcode op,unsigned dst,unsigned src,AirE2kOperand o) {
  const unsigned d=(op==AIR_E2K_CMPBDB || op==AIR_E2K_CMPEDB)?dst:R(dst);
  return (AirE2kInsn){.op=op,.dst=d,.src1=R(src),.src2=o};
}
static AirE2kInsn jump(unsigned cond) {
  return (AirE2kInsn){.control=AIR_E2K_IBRANCH,.condition=cond,.src2=I(0)};
}
static unsigned schedule(Code *c,AirE2kInsn *ins,unsigned n,int body) {
  AirE2kSchedule s={0};
  VERIFY(air_e2k_schedule(ins,n,5,&s));
  unsigned branch=UINT32_MAX;
  for(unsigned k=0;k<s.count;++k) {
    AirE2kPacket *p=s.packets+k;
    if(p->transfer!=AIR_E2K_NO_OP) branch=c->n;
    if(body) {
      unsigned aq=0,bq=0,ld=0,st=0;
      for(unsigned ch=0;ch<6;++ch) {
        unsigned i=p->channel_to_op[ch];
        if(i==AIR_E2K_NO_OP)continue;
        ++c->body_als;
        if(ins[i].op>=AIR_E2K_QPADDB && ins[i].op<=AIR_E2K_QPSUBD) {
          VERIFY(ch==0 || ch==3);
          aq|=ch==0;bq|=ch==3;
        }
        ld+=ins[i].op==AIR_E2K_LDQP;st+=ins[i].op==AIR_E2K_STQP;
      }
      c->alu_a+=aq;c->alu_b+=bq;c->double_alu+=aq&&bq;
      if(ld>c->max_ld)c->max_ld=ld;
      if(st>c->max_st)c->max_st=st;
    }
    put(c,&p->bundle);
  }
  if(body){c->body_packets+=s.count;c->body_cycles+=s.cycles;}
  air_e2k_schedule_dispose(&s);
  return branch;
}
static unsigned kernel(Code *c,unsigned fact,unsigned live,unsigned width,int sub,Mode mode,int bulk) {
  AirE2kInsn ins[4*32+5];
  unsigned n=0;
  for(unsigned i=0;i<fact;++i) {
    unsigned x=16+2*(i%live), y=x+1, off=16*i;
    unsigned split=mode==PINNED;
    unsigned a=i&1?3:0, s=i&1?5:2;
    /* Distinct ids are legal only for the proved no-overlap calibration
     * arm. Reusing an id for both sources and its own store is conservative. */
    unsigned id=(mode==ORDERED)?0:i+1;
    ins[n]=alu(AIR_E2K_LDQP,x,1,I(off));
    ins[n].memory=id;ins[n++].channels=split?1u<<a:0;
    ins[n]=alu(AIR_E2K_LDQP,y,2,I(off));
    ins[n].memory=id;ins[n++].channels=split?1u<<s:0;
    ins[n]=alu(packed[width+4*(sub!=0)],x,x,O(y));
    ins[n++].channels=split?1u<<a:0;
    ins[n]=alu(AIR_E2K_STQP,x,0,I(off));
    ins[n].memory=id;ins[n++].channels=split?1u<<s:0;
  }
  ins[n++]=alu(AIR_E2K_ADDD,0,0,I(16*fact));
  ins[n++]=alu(AIR_E2K_ADDD,1,1,I(16*fact));
  ins[n++]=alu(AIR_E2K_ADDD,2,2,I(16*fact));
  ins[n++]=alu(AIR_E2K_SUBD,3,3,I(fact));
  ins[n++]=alu(AIR_E2K_CMPBDB,0,3,I(fact));
  /* Keep the tail's branch safely scalar. This separate packet still
   * sees the producer's predicted gather latency, via schedule() nops. */
  VERIFY(n==4*fact+5);
  AirE2kInsn joined[4*32+6];
  memcpy(joined,ins,n*sizeof *ins);
  joined[n++]=jump(air_e2k_pred(0,1));
  return schedule(c,joined,n,bulk);
}
static void build(Code *c,unsigned fact,unsigned live,unsigned width,int sub,Mode mode) {
  c->wd=16+2*live;
  AirE2kBundle start={0};
  VERIFY(air_e2k_setwd(&start,c->wd/2,0,1));
  put(c,&start);
  AirE2kInsn pre[]={
    alu(AIR_E2K_ADDD,4,3,I(0)), alu(AIR_E2K_CMPBDB,0,3,I(fact)),
    jump(air_e2k_pred(0,0))
  };
  unsigned tail=schedule(c,pre,3,0);
  label(c);
  c->body=c->n;
  unsigned back=kernel(c,fact,live,width,sub,mode,1);
  patch(c,back,c->body);
  label(c);
  patch(c,tail,c->n);
  AirE2kInsn empty[]={alu(AIR_E2K_CMPEDB,0,3,I(0)),jump(air_e2k_pred(0,0))};
  unsigned exit_site=schedule(c,empty,2,0);
  label(c);
  unsigned one=c->n;
  back=kernel(c,1,1,width,sub,ORDERED,0);
  patch(c,back,one);
  label(c);
  patch(c,exit_site,c->n);
  AirE2kInsn ret[]={
    alu(AIR_E2K_ADDD,0,4,I(0)),
    {.control=AIR_E2K_PREP_MOVTD,.dst=3,.src2=O(AIR_E2K_LINK)},
    {.control=AIR_E2K_CT,.dst=3,.condition=AIR_E2K_ALWAYS}
  };
  schedule(c,ret,3,0);
  VERIFY(c->alu_a+c->alu_b==fact);
  VERIFY(c->max_ld<=4 && c->max_st<=2);
}
static void audit(const Code *c) {
  uint8_t seen[CODE]={0};
  unsigned wd=0;
  for(unsigned at=0;at<c->n;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    unsigned n=(unsigned)air_e2k_decode(c->bytes+at,c->n-at,d);
    VERIFY(n && n<=c->n-at);
    const uint64_t fl=d[AIR_E2K_DEC_FLAGS];
    VERIFY(!(fl&(AIR_E2K_D_CALL|AIR_E2K_D_RETURN|AIR_E2K_D_SDISP|AIR_E2K_D_UNKNOWN)));
    seen[at]|=1;
    if(fl&AIR_E2K_D_IBRANCH) {
      unsigned dest=at+(unsigned)d[AIR_E2K_DEC_DELTA];
      VERIFY(dest<c->n && !air_e2k_target_padding(c->residue+dest));
      seen[dest]|=2;
    }
    if(fl&AIR_E2K_D_WD){VERIFY(!(d[AIR_E2K_DEC_WD]&16u));++wd;}
    at+=n;
  }
  VERIFY(wd==1);
  for(unsigned at=0;at<c->n;++at)VERIFY(seen[at]!=2);
}

#if GUEST
static void install(Code *c) {
  c->map=mmap(NULL,c->residue+c->n,PROT_READ|PROT_WRITE|PROT_EXEC,
              MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  VERIFY(c->map!=MAP_FAILED);
  c->entry=c->map+c->residue;
  memcpy(c->entry,c->bytes,c->n);
  __builtin___clear_cache((char*)c->entry,(char*)c->entry+c->n);
}
static void drop(Code *c){VERIFY(!munmap(c->map,c->residue+c->n));}
static uint64_t run(const Code *c,uint8_t *d,const uint8_t *a,const uint8_t *b,unsigned n) {
  static _Alignas(16) uint8_t stack[1<<18];
  int64_t bits[]={(intptr_t)d,(intptr_t)a,(intptr_t)b,n};
  AirE2kEntry e;
  VERIFY(air_e2k_entry_begin(&e,air_e2k_thread(),(uintptr_t)c->entry,
    (uintptr_t)(stack+sizeof stack),0,(uintptr_t)air_e2k_guest_leave,4,bits));
  uint64_t ret=(uint64_t)air_e2k_gateway(&e);
  VERIFY(air_e2k_entry_end(&e)==AIR_E2K_ENTRY_DONE);
  return ret;
}
static void oracle(uint8_t *d,const uint8_t *a,const uint8_t *b,unsigned n,unsigned w,int sub) {
  for(unsigned i=0;i<n;++i) {
    uint8_t x[16],y[16];
    memcpy(x,a+i*16,16);memcpy(y,b+i*16,16);
    for(unsigned j=0;j<16;j+=w) {
      uint64_t l=0,r=0;
      for(unsigned k=0;k<w;++k){l|=(uint64_t)x[j+k]<<(k*8);r|=(uint64_t)y[j+k]<<(k*8);}
      uint64_t v=sub?l-r:l+r;
      for(unsigned k=0;k<w;++k)d[i*16+j+k]=(uint8_t)(v>>(k*8));
    }
  }
}
static int safe(const uint8_t *a,const uint8_t *b,unsigned n) {
  /* This guard is for already resident test objects. No arbitrary
   * executable is being trusted to make the nonfaulting promise. */
  uintptr_t x=(uintptr_t)a,y=(uintptr_t)b;
  unsigned bytes=n*16;
  return !(15&(x|y)) && (x==y || (x>y?x-y:y-x)>=bytes);
}
static unsigned checks;
static void check_guest(const Code *c,unsigned width,int sub,Mode mode,unsigned n) {
  static _Alignas(256) uint8_t got[3*DATA], want[3*DATA];
  for(unsigned v=0;v<(mode==ORDERED?5u:3u);++v) {
    for(unsigned j=0;j<sizeof got;++j)got[j]=want[j]=(uint8_t)(j*83u+j/127u+n*47u+v*37u);
    unsigned a=DATA,b=2*DATA,d=0;
    if(v==1)d=a;
    if(v==2)d=b;
    if(v==3)d=a+16;
    if(v==4)d=b-16;
    if(mode!=ORDERED)VERIFY(safe(got+d,got+a,n)&&safe(got+d,got+b,n));
    oracle(want+d,want+a,want+b,n,1u<<width,sub);
    VERIFY(run(c,n?got+d:NULL,n?got+a:NULL,n?got+b:NULL,n)==n);
    VERIFY(!memcmp(got,want,sizeof got));
    ++checks;
  }
}
static uint64_t now(void) {
  struct timespec t;
  VERIFY(!clock_gettime(CLOCK_MONOTONIC_RAW,&t));
  return UINT64_C(1000000000)*(uint64_t)t.tv_sec+(uint64_t)t.tv_nsec;
}
static uint64_t ticks(void){
  uint64_t n;__asm__ volatile ("rrd %%clkr, %0":"=r"(n)::"memory");return n;
}
static void bench(void) {
  static _Alignas(256) uint8_t d[DATA],a[DATA],b[DATA];
  const unsigned n[]={0,1,4,16,40,256,2048};
  puts("factor,banks,lane,n,pair,mode,repeats,tick,compile_ns,bytes,body_packets,body_cycles,body_als,wd,qp0,qp3,dual,peak_ld,peak_st");
  for(unsigned f=0;f<5;++f)for(unsigned bank=0;bank<3;++bank)for(unsigned width=0;width<4;width+=2) {
    Code c[3]={{0}};
    for(unsigned mode=0;mode<3;++mode){build(c+mode,factors[f],banks[bank],width,0,(Mode)mode);audit(c+mode);install(c+mode);}
    for(unsigned j=0;j<sizeof n/sizeof n[0];++j)for(unsigned pair=0;pair<CLOCK_PAIRS;++pair)
      for(unsigned arm=0;arm<3;++arm) {
        unsigned mode=(arm+pair)%3,reps=2048/(n[j]<16?16:n[j]);
        Code *im=c+mode;
        VERIFY(run(im,d,a,b,n[j])==n[j]);
        uint64_t t=ticks(),sum=0;
        for(unsigned r=0;r<reps;++r)sum+=run(im,d,a,b,n[j]);
        uint64_t dt=ticks()-t;
        VERIFY(sum==reps*n[j]);
        Code cold={0};t=now();
        build(&cold,factors[f],banks[bank],width,0,(Mode)mode);
        uint64_t ct=now()-t;
        printf("%u,%u,%u,%u,%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
               factors[f],banks[bank],1u<<width,n[j],pair,mode,reps,dt,ct,im->n,im->body_packets,
               im->body_cycles,im->body_als,im->wd,im->alu_a,im->alu_b,im->double_alu,im->max_ld,im->max_st);
      }
    for(unsigned mode=0;mode<3;++mode)drop(c+mode);
  }
}
#endif

int main(int argc,char **argv) {
#if GUEST
  if(argc>1 && !strcmp(argv[1],"--bench")) {bench();return 0;}
#else
  (void)argc;(void)argv;
#endif
  unsigned images=0,dual=0,dld=0,dst=0,max_dual=0;
  for(unsigned f=0;f<5;++f)for(unsigned b=0;b<3;++b)for(unsigned m=0;m<3;++m)
    for(unsigned w=0;w<4;++w)for(unsigned sub=0;sub<2;++sub) {
      Code c={.residue=128*((f+b+m)%3)};
      build(&c,factors[f],banks[b],w,(int)sub,(Mode)m);
      audit(&c);++images;
      if(m!=ORDERED){dual+=c.double_alu;dld+=c.max_ld==4;dst+=c.max_st==2;if(c.double_alu>max_dual)max_dual=c.double_alu;}
#if GUEST
      install(&c);
      const unsigned n[]={0,1,3,7,17,31,32,33,65,123};
      for(unsigned j=0;j<sizeof n/sizeof n[0];++j)check_guest(&c,w,(int)sub,(Mode)m,n[j]);
      drop(&c);
#endif
    }
  VERIFY(dual && dld && dst && max_dual);
  printf("QP_CLUSTERS_PASS images=%u native_calls=%u dual=%u four_load_images=%u two_store_images=%u max_dual=%u\n",images,
#if GUEST
    checks,
#else
    0u,
#endif
    dual,dld,dst,max_dual);
  return 0;
}
