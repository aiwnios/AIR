/* MCST v5 quad-packed emitter, ordered overlapping snapshots and explicit
 * hard unroll factors. Native timing is separate from semantic parity. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "air/memory_ops.h"
#include "air/air.h"
#include "air/e2k.h"
#include "../src/e2k_decode.h"
#include "../src/e2k_encode.h"
#include "../src/e2k_sched.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__e2k__) || defined(__e2k)
#define GUEST 1
#include "../src/e2k_bridge.h"
#include <sys/mman.h>
#else
#define GUEST 0
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define QREG(n) air_e2k_r(n)
#define IMM(n) air_e2k_imm(n)
#define REG(n) air_e2k_reg(n)
enum { NV=192, NB=4, DATA=16*2080 };
typedef enum { SWAR, PACKED_U, PACKED_A } Packed;
typedef struct {
  AirFunction f;
  AirValue v[NV];
  AirBlock b[NB];
  int block_lines[NB];
  AirVar vars[1];
  uint8_t abi[4];
} Builder;
typedef struct {
  AirMachineCode mc;
  AirE2kStats stats;
  uint32_t offsets[NB+1];
  unsigned rx, branches, ctp, qpalc0, qpalc3, body_lsu, body_als;
#if GUEST
  uint8_t *map, *entry;
#endif
} Image;
static unsigned images, checks;

static uint32_t word(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static void equals_gas(const AirE2kBundle *b, const uint32_t *fixture, unsigned n) {
  uint8_t raw[AIR_E2K_BUNDLE_MAX];
  CHECK(air_e2k_pack(b,raw,sizeof raw)==4*n);
  for(unsigned j=0;j<n;++j) CHECK(word(raw+j*4)==fixture[j]);
}
static void encoder_oracle(void) {
  /* MCST gas with .ignore ld_st_style, -mcpu=elbrus-v5. These raw checks
   * are independent of decoding our own encoder's descriptors. */
  AirE2kBundle b={0};
  CHECK(air_e2k_add(&b,0,AIR_E2K_LDQP,QREG(16),QREG(1),IMM(0)));
  CHECK(air_e2k_add(&b,2,AIR_E2K_LDQP,QREG(17),QREG(1),IMM(16)));
  CHECK(air_e2k_add(&b,3,AIR_E2K_LDQP,QREG(18),QREG(2),IMM(0)));
  CHECK(air_e2k_add(&b,5,AIR_E2K_LDQP,QREG(19),QREG(2),IMM(16)));
  CHECK(air_e2k_nop(&b,3));
  const uint32_t ld[]={0xb6d001b5,0x6181c090,0x6181d491,0x6182c092,0x6182d493,
                       0x02c002c0,0x02c002c0,0x00100000};
  equals_gas(&b,ld,8);
  b=(AirE2kBundle){0};
  CHECK(air_e2k_add(&b,2,AIR_E2K_STQP,QREG(20),QREG(0),IMM(0)));
  CHECK(air_e2k_add(&b,5,AIR_E2K_STQP,QREG(21),QREG(0),IMM(16)));
  const uint32_t st[]={0x92400023,0x2180c094,0x2180d495,0x02c002c0,0,0x00100000};
  equals_gas(&b,st,6);
  const unsigned opcodes[]={0x48,0x49,0x4e,0x4f,0x50,0x51,0x56,0x57};
  const char *names[]={"qpaddb","qpaddh","qpaddw","qpaddd","qpsubb","qpsubh","qpsubw","qpsubd"};
  for(unsigned j=0;j<8;++j) {
    AirE2kOpcode op=(AirE2kOpcode)(AIR_E2K_QPADDB+j);
    b=(AirE2kBundle){0};
    CHECK(air_e2k_channels(op)==0x09);
    CHECK(!air_e2k_add(&b,1,op,QREG(20),QREG(16),REG(QREG(18))));
    CHECK(!air_e2k_add(&b,0,op,QREG(20),QREG(16),IMM(0)));
    CHECK(air_e2k_add(&b,0,op,QREG(20),QREG(16),REG(QREG(18))));
    uint8_t raw[AIR_E2K_BUNDLE_MAX];
    CHECK(air_e2k_pack(&b,raw,sizeof raw)==16);
    CHECK(word(raw+4)==(opcodes[j]<<24|0x909294) && word(raw+8)==0x02c00000);
    uint64_t d[AIR_E2K_DEC_WORDS];
    CHECK(air_e2k_decode(raw,sizeof raw,d)==16);
    const uint64_t *a=d+AIR_E2K_DEC_HEADER;
    CHECK(!strcmp((const char *)(uintptr_t)a[AIR_E2K_DEC_NAME],names[j]));
    CHECK((a[AIR_E2K_DEC_ATTR]&(AIR_E2K_D_DST_QP|AIR_E2K_D_SRC1_QP|AIR_E2K_D_SRC2_QP))==
          (AIR_E2K_D_DST_QP|AIR_E2K_D_SRC1_QP|AIR_E2K_D_SRC2_QP));
    AirE2kInsn ins={.op=op,.dst=QREG(20),.src1=QREG(16),.src2=REG(QREG(18))};
    AirE2kSchedule sched={0};
    CHECK(!air_e2k_schedule(&ins,1,3,&sched));
    CHECK(air_e2k_schedule(&ins,1,5,&sched));
    air_e2k_schedule_dispose(&sched);
  }
  /* A mixed front ALES2/5 word precedes CS1, as in the v5 oracle layout. */
  b=(AirE2kBundle){0};
  CHECK(air_e2k_add(&b,2,AIR_E2K_STQP,QREG(20),QREG(0),IMM(0)));
  CHECK(air_e2k_setwd(&b,16,1,1));
  uint8_t raw[AIR_E2K_BUNDLE_MAX];
  uint64_t d[AIR_E2K_DEC_WORDS];
  size_t n=air_e2k_pack(&b,raw,sizeof raw);
  CHECK(n && air_e2k_decode(raw,n,d)==n && d[AIR_E2K_DEC_WD]);
  CHECK(word(raw+8)==0x02c001c0);
}

static unsigned ad(Builder *b, AirValue v) {
  CHECK(b->f.nv<NV);
  unsigned i=b->f.nv++;
  b->v[i]=v;
  b->v[i].line=(int)i+20;
  return i;
}
static unsigned op(Builder *b, AirOp code, unsigned a,unsigned c) {
  return ad(b,(AirValue){.op=code,.type=AIR_U64,.a=a,.b=c});
}
static unsigned lit(Builder *b,uint64_t x) {
  return ad(b,(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=x});
}
static unsigned arg(Builder *b,unsigned i) {
  return ad(b,(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=i});
}
static unsigned idx(Builder *b) {
  return ad(b,(AirValue){.op=AIR_VGET,.type=AIR_U64});
}
static void set(Builder *b,unsigned x) {
  ad(b,(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=x});
}
static unsigned ld(Builder *b,unsigned a) {
  return ad(b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=a,.aux=8});
}
static void st(Builder *b,unsigned a,unsigned x) {
  ad(b,(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=a,.b=x,.aux=8});
}
static unsigned frame(Builder *b,int off) {
  return ad(b,(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)(int64_t)off});
}
static void copy(Builder *b,unsigned dst,unsigned src) {
  ad(b,(AirValue){.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0),.type=AIR_U64,.a=dst,.b=src,.imm=128});
}
static unsigned cmp(Builder *b,AirCc cc,unsigned a,unsigned c) {
  return ad(b,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=a,.b=c,.aux=cc});
}
static void close_block(Builder *b,AirExit how,unsigned t,unsigned r) {
  unsigned k=b->f.nb++;
  CHECK(k<NB);
  b->f.block_lines=b->block_lines;
  b->block_lines[k]=600+(int)k;
  b->b[k]=(AirBlock){.start=k?b->b[k-1].end:0,.end=b->f.nv,
                     .result=r,.target=t,.exit=how};
}

/* Scalar SWAR implements the exact same 16-byte read/read/write snapshot.
 * Masks prevent carry/borrow propagation across lane boundaries. */
static unsigned swar(Builder *b,unsigned a,unsigned c,unsigned width,int sub) {
  if(width==8) return op(b,sub?AIR_SUB:AIR_ADD,a,c);
  uint64_t hi=0;
  for(unsigned k=width*8-1;k<64;k+=width*8) hi|=UINT64_C(1)<<k;
  unsigned top=lit(b,hi), low=lit(b,~hi);
  unsigned y=op(b,AIR_AND,c,low), z=op(b,AIR_XOR,a,c);
  if(sub) z=op(b,AIR_XOR,z,top);
  unsigned x=op(b,sub?AIR_OR:AIR_AND,a,sub?top:low);
  return op(b,AIR_XOR,op(b,sub?AIR_SUB:AIR_ADD,x,y),op(b,AIR_AND,z,top));
}
static void mk(Builder *b,Packed kind,unsigned lane,int sub,unsigned factor,
               unsigned banks,unsigned negative) {
  memset(b,0,sizeof *b);
  b->f=(AirFunction){.v=b->v,.block=b->b,.vars=b->vars,.vcap=NV,.bcap=NB,
    .nvars=1,.varcap=1,.param_f64=b->abi,.argc=4,.param_cap=4,
    .target_features=kind==SWAR?0:AIR_FEATURE_E2K_QP,
    .e2k_packed_banks=(uint8_t)banks,
    .e2k_unroll_factor=(uint8_t)(factor?(AIR_E2K_UNROLL_HARD|factor):0)};
  b->vars[0].type=AIR_U64;
  set(b,lit(b,0));
  close_block(b,AIR_NEXT,0,0);
  close_block(b,AIR_JNZ,3,cmp(b,AIR_CC_UGE,idx(b),arg(b,3)));
  unsigned delta=op(b,AIR_SHL,idx(b),lit(b,4));
  unsigned a=op(b,AIR_ADD,arg(b,0),delta), x=op(b,AIR_ADD,arg(b,1),delta);
  unsigned y=op(b,AIR_ADD,arg(b,2),delta);
  if (kind!=SWAR) {
    ad(b,(AirValue){.op=AIR_V128_ARITH_MEM,.type=AIR_U64,.a=a,.b=x,.c=y,
                    .aux=(int)(lane+(sub?AIR_VEC_SUB8:AIR_VEC_ADD8)),.imm=kind==PACKED_A?16:0});
  } else {
    unsigned eight=lit(b,8);
    unsigned x0=ld(b,x), x1=ld(b,op(b,AIR_ADD,x,eight));
    unsigned y0=ld(b,y), y1=ld(b,op(b,AIR_ADD,y,eight));
    unsigned d0=swar(b,x0,y0,1u<<lane,sub), d1=swar(b,x1,y1,1u<<lane,sub);
    st(b,a,d0); st(b,op(b,AIR_ADD,a,eight),d1);
  }
  if(negative==2)
    ad(b,(AirValue){.op=AIR_SEG_LOAD,.type=AIR_U64});
  set(b,op(b,AIR_ADD,idx(b),lit(b,negative==1?2:1)));
  close_block(b,AIR_JMP,1,0);
  close_block(b,AIR_RET,0,idx(b));
}

static int emit(Image *i,Builder *b) {
  AirE2kBlockMap map={i->offsets,NB};
  AirCompileError detail={0};
  b->f.e2k_stats=&i->stats;
  b->f.e2k_blocks=&map;
  b->f.e2k_code_page_offset=(uint16_t)i->rx;
  int ok=air_compile_detailed(AIR_TARGET_E2K,&b->f,&i->mc,NULL,&detail);
  if (!ok && detail.message) fprintf(stderr,"emitter: %s:%u\n",detail.message,detail.line);
  return ok;
}

static void inspect(Image *i) {
  unsigned qload=0,qstore=0,qp=0;
  uint8_t *packets=calloc(i->mc.size,1);
  CHECK(packets);
  for(size_t pc=0;pc<i->mc.size;) {
    uint64_t d[AIR_E2K_DEC_WORDS];
    size_t n=air_e2k_decode(i->mc.bytes+pc,i->mc.size-pc,d);
    CHECK(n && n<=i->mc.size-pc);
    uint64_t fl=d[AIR_E2K_DEC_FLAGS];
    CHECK(!(fl&(AIR_E2K_D_UNKNOWN|AIR_E2K_D_CALL|AIR_E2K_D_RETURN|AIR_E2K_D_SDISP)));
    if(fl&AIR_E2K_D_WD) {
      /* Every entry or continuation that owns QP full-width scratch
       * keeps NFX=0, whereas canonical scalar code still sets NFX=1. */
      CHECK(!!(d[AIR_E2K_DEC_WD]&16u)==!i->stats.packed_alu);
    }
    packets[pc]|=1;
    if (fl&(AIR_E2K_D_IBRANCH|AIR_E2K_D_DISP)) {
      size_t dst=pc+(size_t)d[AIR_E2K_DEC_DELTA];
      CHECK(dst<i->mc.size && !air_e2k_target_padding(i->rx+dst));
      packets[dst]|=2;
    }
    i->branches+=!!(fl&AIR_E2K_D_IBRANCH);
    i->ctp+=!!(fl&AIR_E2K_D_CT);
    for(unsigned ch=0;ch<6;++ch) {
      const uint64_t *a=d+AIR_E2K_DEC_HEADER+ch*AIR_E2K_DEC_STRIDE;
      if (!(d[AIR_E2K_DEC_CHANNELS]&(1u<<ch))) continue;
      const char *name=(const char *)(uintptr_t)a[AIR_E2K_DEC_NAME];
      CHECK(name);
      uint64_t at=a[AIR_E2K_DEC_ATTR];
      qload+=!!(at&AIR_E2K_D_LOAD) && !!(at&AIR_E2K_D_DST_QP);
      qstore+=!!(at&AIR_E2K_D_STORE) && !!(at&AIR_E2K_D_DST_QP);
      if (at&AIR_E2K_D_SRC1_QP) {
        CHECK(ch==0 || ch==3);
        CHECK(!strncmp(name,"qpadd",5) || !strncmp(name,"qpsub",5));
        ++qp;
        if(ch==0)++i->qpalc0;
        else ++i->qpalc3;
      }
    }
    pc+=n;
  }
  for(size_t j=0;j<i->mc.size;++j)CHECK(packets[j]!=2);
  for (unsigned j=0;j<NB;++j)
    if(i->offsets[j]!=UINT32_MAX)
      CHECK(i->offsets[j]<i->mc.size && packets[i->offsets[j]]&1);
  CHECK(qload==i->stats.packed_quad_loads && qstore==i->stats.packed_quad_stores &&
        qp==i->stats.packed_alu);
  free(packets);
}
static void build(Image *i,Packed kind,unsigned lane,int sub,unsigned factor,
                  unsigned banks,unsigned negative,int audit) {
  Builder b;
  mk(&b,kind,lane,sub,factor,banks,negative);
  CHECK(emit(i,&b));
  if (i->stats.unroll_factor!=(negative?0:factor))
    fprintf(stderr,"kind=%u lane=%u sub=%d factor=%u got=%u\n",
            kind,lane,sub,factor,i->stats.unroll_factor);
  CHECK(i->stats.unroll_factor==(negative?0:factor));
  CHECK(i->stats.packed_banks==(kind==SWAR?0:banks));
  if(audit) inspect(i);
  if(kind) CHECK(i->stats.packed_alu==1+(negative?0:factor));
  ++images;
}

/* Fixture lowered from ordinary scalar frame reads/writes. The actual
 * source vectorizer, not the test, decides whether to introduce QP. */
static void build_private(Image *i,unsigned lane,int sub,int aligned,
                          unsigned hazard,unsigned variant) {
  Builder b={0};
  AirVar slots[2]={{.type=AIR_U64},{.type=AIR_U64}};
  int a=-128+!aligned, c=-96+!aligned;
  int d=hazard==1?a+1:-64+!aligned;
  unsigned w=1u<<lane;
  b.f=(AirFunction){.v=b.v,.block=b.b,.vars=slots,.vcap=NV,.bcap=NB,
    .nvars=2,.varcap=2,.param_f64=b.abi,.argc=3,.param_cap=4,
    .frame_size=128,.is_aot=variant!=1,.use_cfg_analysis=1,
    .target_features=variant?AIR_FEATURE_E2K_QP:0};
  unsigned length=op(&b,AIR_AND,arg(&b,2),lit(&b,32/w-1));
  ad(&b,(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=length,.imm=1});
  copy(&b,frame(&b,-128),arg(&b,0));
  if (hazard==2) st(&b,arg(&b,1),frame(&b,a)); /* Cannot prove nonescape. */
  set(&b,lit(&b,0));
  close_block(&b,AIR_NEXT,0,0);
  unsigned cap=ad(&b,(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=1});
  close_block(&b,AIR_JNZ,3,cmp(&b,AIR_CC_ULT,idx(&b),cap));
  copy(&b,arg(&b,1),frame(&b,-128));
  close_block(&b,AIR_RET,0,idx(&b));
  unsigned offset=idx(&b);
  if (lane) offset=op(&b,AIR_SHL,offset,lit(&b,lane));
  unsigned lhs=op(&b,AIR_ADD,frame(&b,a),offset), rhs=op(&b,AIR_ADD,frame(&b,c),offset);
  unsigned dst=op(&b,AIR_ADD,offset,frame(&b,d));
  unsigned x=ad(&b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=lhs,.aux=(int)w});
  unsigned y=ad(&b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=rhs,.aux=(int)w|16});
  unsigned v=op(&b,sub?AIR_SUB:AIR_ADD,x,y);
  ad(&b,(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=dst,.b=v,.aux=(int)w});
  set(&b,op(&b,AIR_ADD,idx(&b),lit(&b,1)));
  close_block(&b,AIR_JMP,1,0);
  for(unsigned k=0;k<NB;++k)i->offsets[k]=UINT32_MAX;
  b.f.e2k_stats=&i->stats;
  b.f.e2k_code_page_offset=(uint16_t)i->rx;
  if (variant==3) {
    /* A caller requesting original debugger block offsets keeps its CFG. */
    CHECK(emit(i,&b));
  } else CHECK(air_compile(AIR_TARGET_E2K,&b.f,&i->mc));
  unsigned accept=variant==2 && !hazard;
  CHECK(i->stats.packed_alu==accept);
  if(accept)CHECK(i->stats.packed_quad_loads==(aligned?2u:0u));
  inspect(i);
  ++images;
}

enum { BULK_SPAN=544, BULK_FRAME=3*BULK_SPAN };
static unsigned bulk_index(Builder *b,int local) { return local?ld(b,frame(b,local)):idx(b); }
static void bulk_set(Builder *b,int local,unsigned value) {
  if (local) st(b,frame(b,local),value);
  else set(b,value);
}
static void build_bulk(Image *im,unsigned lane,int sub,unsigned factor,unsigned variant) {
  Builder b={0};
  const unsigned w=1u<<lane;
  const unsigned n=(variant==5?16:512)/w+1;
  int off0=-BULK_FRAME,off1=off0+BULK_SPAN,off2=off1+BULK_SPAN;
  int local=(variant==7 || variant==9)?-BULK_FRAME-8:variant==8?off0:0;
  if (variant==1) ++off2;                       /* unaligned fallback */
  if (variant==2) off2=off0+(int)w;             /* partial alias */
  if (variant==3) off2=off0;                    /* exact in-place */
  b.f=(AirFunction){.v=b.v,.block=b.b,.vars=b.vars,.vcap=NV,.bcap=NB,
    .nvars=1,.varcap=1,.argc=2,.param_cap=4,.param_f64=b.abi,.frame_size=BULK_FRAME+((variant==7 || variant==9)?8:0),
    .is_aot=variant!=4,.use_cfg_analysis=1,.target_features=AIR_FEATURE_E2K_QP,
    .e2k_packed_bulk=(uint8_t)factor};
  b.vars[0].type=AIR_U64;
  unsigned arg0=arg(&b,0);
  for(unsigned j=0;j<BULK_FRAME;j+=128) {
    unsigned src=op(&b,AIR_ADD,arg0,lit(&b,j));
    ad(&b,(AirValue){.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0),.type=AIR_U64,.a=frame(&b,off0+(int)j),.b=src,
                    .imm=BULK_FRAME-j<128?BULK_FRAME-j:128});
  }
  bulk_set(&b,local,lit(&b,0));
  close_block(&b,AIR_NEXT,0,0);
  unsigned branch=cmp(&b,variant==9?AIR_CC_UGE:AIR_CC_ULT,bulk_index(&b,local),lit(&b,n));
  if (variant==9) {
    branch=cmp(&b,AIR_CC_NE,branch,lit(&b,0));
    branch=ad(&b,(AirValue){.op=AIR_ZERO,.type=AIR_U64,.a=branch});
  }
  close_block(&b,AIR_JNZ,3,branch);
  unsigned arg1=arg(&b,1);
  for(unsigned j=0;j<BULK_FRAME;j+=128) {
    unsigned dest=op(&b,AIR_ADD,arg1,lit(&b,j));
    ad(&b,(AirValue){.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0),.type=AIR_U64,.a=dest,.b=frame(&b,off0+(int)j),
                    .imm=BULK_FRAME-j<128?BULK_FRAME-j:128});
  }
  close_block(&b,AIR_RET,0,bulk_index(&b,local));
  unsigned scaled=bulk_index(&b,local);
  if(lane)scaled=op(&b,AIR_SHL,scaled,lit(&b,lane));
  unsigned lhs=op(&b,AIR_ADD,scaled,frame(&b,off0));
  unsigned rhs=op(&b,AIR_ADD,scaled,frame(&b,off1));
  unsigned dst=op(&b,AIR_ADD,scaled,frame(&b,off2));
  unsigned x=ad(&b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=lhs,.aux=(int)w});
  unsigned y=ad(&b,(AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=rhs,.aux=(int)w|16});
  ad(&b,(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=dst,.b=op(&b,sub?AIR_SUB:AIR_ADD,x,y),.aux=(int)w});
  bulk_set(&b,local,op(&b,AIR_ADD,bulk_index(&b,local),lit(&b,1)));
  close_block(&b,AIR_JMP,1,0);
  for(unsigned k=0;k<NB;++k)im->offsets[k]=UINT32_MAX;
  b.f.e2k_stats=&im->stats;
  b.f.e2k_code_page_offset=(uint16_t)im->rx;
  if (variant==6) CHECK(emit(im,&b));            /* original source labels */
  else CHECK(air_compile(AIR_TARGET_E2K,&b.f,&im->mc));
  unsigned accepts=(variant==0 || variant==3 || variant==7 || variant==9) && factor!=3;
  CHECK(im->stats.packed_alu==(accepts?factor:0));
  CHECK(im->stats.packed_quad_stores==(accepts?factor:0));
  CHECK(im->stats.packed_quad_loads==(accepts?2*factor:0));
  if (accepts) {
    CHECK(im->stats.packed_banks==2 && im->stats.packed_bulk==factor);
    CHECK(im->stats.packed_dual && im->stats.packed_peak_loads==4 &&
          im->stats.packed_peak_stores==2);
  } else CHECK(!im->stats.packed_bulk);
  inspect(im);
  ++images;
}

#if GUEST
static void install(Image *i){
  i->map=mmap(NULL,i->rx+i->mc.size,PROT_READ|PROT_WRITE|PROT_EXEC,
    MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  CHECK(i->map!=MAP_FAILED);
  i->entry=i->map+i->rx;
  memcpy(i->entry,i->mc.bytes,i->mc.size);
  __builtin___clear_cache((char *)i->entry,(char *)i->entry+i->mc.size);
}
static uint64_t run(const Image *i,const uint64_t input[4]){
  static _Alignas(16) uint8_t stack[1<<18];
  int64_t bits[4];
  memcpy(bits,input,sizeof bits);
  AirE2kEntry e;
  CHECK(air_e2k_entry_begin(&e,air_e2k_thread(),(uintptr_t)i->entry,
    (uintptr_t)(stack+sizeof stack),0,(uintptr_t)air_e2k_guest_leave,4,bits));
  uint64_t r=(uint64_t)air_e2k_gateway(&e);
  CHECK(air_e2k_entry_end(&e)==AIR_E2K_ENTRY_DONE);
  return r;
}
static void oracle(uint8_t *d,const uint8_t *a,const uint8_t *b,unsigned n,unsigned width,int sub,unsigned stride) {
  for(unsigned i=0;i<n;i+=stride) {
    uint8_t x[16],y[16];
    memcpy(x,a+i*16,16);memcpy(y,b+i*16,16);
    for(unsigned j=0;j<16;j+=width) {
      uint64_t u=0,v=0;
      for(unsigned k=0;k<width;++k) {
        u|=(uint64_t)x[j+k]<<(k*8);v|=(uint64_t)y[j+k]<<(k*8);
      }
      uint64_t z=sub?u-v:u+v;
      for(unsigned k=0;k<width;++k)d[i*16+j+k]=(uint8_t)(z>>(k*8));
    }
  }
}
static void trial(const Image *i,Packed kind,unsigned lane,int sub,unsigned n,
                  unsigned variant,unsigned stride) {
  static _Alignas(256) uint8_t r[2*DATA], w[2*DATA];
  for(unsigned j=0;j<2*DATA;++j) r[j]=w[j]=(uint8_t)(j*31+j/127+variant*71+n*3);
  unsigned a=32,b=variant%3?16:0,d=variant%3==1?16:0;
  if(variant%3==2)b=DATA;
  if(kind!=PACKED_A){d+=variant%5;a+=variant%7;b+=(variant*3)%11;}
  oracle(w+d,w+a,w+b,n,1u<<lane,sub,stride);
  uint64_t in[]={n?(uintptr_t)(r+d):0,n?(uintptr_t)(r+a):0,n?(uintptr_t)(r+b):0,n};
  CHECK(run(i,in)==(n+stride-1)/stride*stride);
  CHECK(!memcmp(r,w,sizeof r));
  ++checks;
}
static void trial_private(const Image *image,unsigned lane,int sub,int aligned,unsigned hazard) {
  _Alignas(16) uint8_t input[128], real[128], want[128];
  unsigned width=1u<<lane;
  unsigned a=!aligned,c=32+!aligned,d=hazard==1?a+1:64+!aligned;
  for(unsigned trial=0;trial<34;++trial) {
    for(unsigned j=0;j<128;++j)input[j]=want[j]=(uint8_t)(trial*109+j*73);
    memset(real,0,sizeof real);
    unsigned n=trial&(32/width-1);
    for(unsigned i=0;i<n;++i) {
      unsigned o=i*width;
      uint64_t x=0,y=0;
      for(unsigned j=0;j<width;++j) {
        x|=(uint64_t)want[a+o+j]<<(8*j);
        y|=(uint64_t)want[c+o+j]<<(8*j);
      }
      uint64_t z=sub?x-y:x+y;
      for(unsigned j=0;j<width;++j)want[d+o+j]=(uint8_t)(z>>(8*j));
    }
    uint64_t in[]={(uintptr_t)input,(uintptr_t)real,trial,0};
    CHECK(run(image,in)==n);
    CHECK(!memcmp(real,want,sizeof real));
    ++checks;
  }
}
static void trial_bulk(const Image *im,unsigned lane,int sub,unsigned variant) {
  _Alignas(16) uint8_t input[BULK_FRAME],out[BULK_FRAME],want[BULK_FRAME];
  const unsigned w=1u<<lane,n=(variant==5?16:512)/w+1;
  const unsigned base=variant==1?2*BULK_SPAN+1:variant==2?w:variant==3?0:2*BULK_SPAN;
  for(unsigned seed=0;seed<5;++seed) {
    for(unsigned j=0;j<BULK_FRAME;++j)input[j]=want[j]=(uint8_t)(j*83u+j/127u+seed*37u);
    memset(out,0,sizeof out);
    for(unsigned i=0;i<n;++i) {
      unsigned off=i*w;
      uint64_t x=0,y=0;
      for(unsigned k=0;k<w;++k) {
        x|=(uint64_t)want[off+k]<<(k*8);
        y|=(uint64_t)want[off+k+BULK_SPAN]<<(k*8);
      }
      uint64_t z=sub?x-y:x+y;
      for(unsigned k=0;k<w;++k)want[base+off+k]=(uint8_t)(z>>(k*8));
    }
    const uint64_t args[]={(uintptr_t)input,(uintptr_t)out,0,0};
    CHECK(run(im,args)==n && !memcmp(want,out,sizeof out));
    ++checks;
  }
}

static uint64_t ns(void) {
  struct timespec t;
  CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW,&t));
  return (uint64_t)t.tv_sec*UINT64_C(1000000000)+(uint64_t)t.tv_nsec;
}
static uint64_t cycles(void){
  uint64_t x; __asm__ volatile ("rrd %%clkr, %0":"=r"(x)::"memory");return x;
}
#endif
static void drop(Image *i){
#if GUEST
  if(i->map)CHECK(!munmap(i->map,i->rx+i->mc.size));
#endif
  air_machine_code_dispose(&i->mc);
}

#if GUEST
static void bench(void){
  static _Alignas(256) uint8_t d[DATA],a[DATA],b[DATA];
  const unsigned factors[]={0,2,4,8,16,32}, sizes[]={0,1,4,16,256,2048};
  puts("kind,lane,factor,banks,n,pair,mode,repeats,tick,compile_ns,bytes,packets,als,window,gprs,frame,spills,spill_ld,spill_st,branches,ct,qp0,qp3,body_packets,body_als,body_nops");
  for(unsigned lane=0;lane<4;lane+=2)for(unsigned k=PACKED_U;k<=PACKED_A;++k)
    for(unsigned f=0;f<6;++f)for(unsigned bank=1;bank<=4;bank*=2) {
      Image im[2]={{0},{0}};
      /* Isolate QP vs scalar SWAR at the same requested hard factor. */
      build(im,SWAR,lane,0,factors[f],1,0,1);
      build(im+1,(Packed)k,lane,0,factors[f],bank,0,1);
      install(im);install(im+1);
      for(unsigned q=0;q<6;++q) for(unsigned sample=0;sample<7;++sample) {
        unsigned n=sizes[q], rep=2048/(n<8?8:n);
        uint64_t in[]={(uintptr_t)d,(uintptr_t)a,(uintptr_t)b,n};
        for(unsigned j=0;j<2;++j) {
          unsigned m=j^(sample&1);
          CHECK(run(im+m,in)==n);
          uint64_t t=cycles(), v=0;
          for(unsigned r=0;r<rep;++r)v+=run(im+m,in);
          uint64_t tick=cycles()-t;
          CHECK(v==n*rep);
          t=ns();
          Image fresh={0};
          build(&fresh,m?(Packed)k:SWAR,lane,0,factors[f],m?bank:1,0,0);
          uint64_t compile=ns()-t;
          drop(&fresh);
          const AirE2kStats *s=&im[m].stats;
          printf("%u,%u,%u,%u,%u,%u,%u,%u,%"PRIu64",%"PRIu64
                 ",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
                 k,1u<<lane,factors[f],bank,n,sample,m,rep,tick,compile,
                 s->code_bytes,s->packet_count,s->alu_slots,s->window_gprs,
                 s->gpr_high_water,s->frame_bytes,s->spill_slots,s->spills.loads,s->spills.stores,
                 im[m].branches,im[m].ctp,im[m].qpalc0,im[m].qpalc3,
                 s->unroll_body_packets,s->unroll_body_alu_slots,s->unroll_body_nop_cycles);
        }
      }
      drop(im);drop(im+1);
    }
}
#endif

int main(int argc,char **argv){
  encoder_oracle();
#if GUEST
  if(argc>1 && !strcmp(argv[1],"--bench")) {bench();return 0;}
#else
  (void)argc;(void)argv;
#endif
  const unsigned factors[]={0,2,4,8,16,32};
  for(unsigned lane=0;lane<4;++lane) for(unsigned sub=0;sub<2;++sub)
    for(unsigned j=0;j<6;++j) for(unsigned k=SWAR;k<=PACKED_A;++k) {
      unsigned f=factors[j], banks=k?1u<<(j%3):1;
      Image i={.rx=(j%3)*128};
      build(&i,(Packed)k,lane,(int)sub,f,banks,0,1);
#if GUEST
      install(&i);
      unsigned n[]={0,1,3,7,17,31,32,33,65,123};
      for (unsigned q=0;q<10;++q)
        trial(&i,(Packed)k,lane,(int)sub,n[q],q+j,1);
#endif
      drop(&i);
    }
  Image neg={0};
  build(&neg,PACKED_A,0,0,32,1,1,1);
#if GUEST
  install(&neg);
  trial(&neg,PACKED_A,0,0,35,3,2);
#endif
  drop(&neg);
  neg=(Image){0};
  build(&neg,PACKED_A,1,1,32,1,2,1);
#if GUEST
  install(&neg);
  trial(&neg,PACKED_A,1,1,35,3,1);
#endif
  drop(&neg);
  for(unsigned lane=0;lane<4;++lane) for(unsigned sub=0;sub<2;++sub)
    for(unsigned p=0;p<4;++p) for(unsigned a=0;a<2;++a) for(unsigned h=0;h<3;++h) {
      Image i={0};
      build_private(&i,lane,(int)sub,(int)a,h,p);
#if GUEST
      install(&i);
      trial_private(&i,lane,(int)sub,(int)a,h);
#endif
      drop(&i);
    }
  const unsigned bulk[]={2,4,8,16,32,3};
  for(unsigned k=0;k<sizeof bulk/sizeof bulk[0];++k)
    for(unsigned w=0;w<4;++w)for(unsigned sub=0;sub<2;++sub)
      for(unsigned v=0;v<10;++v) {
        Image im={.rx=(k%3)*128};
        build_bulk(&im,w,(int)sub,bulk[k],v);
#if GUEST
        if(v!=8) {install(&im);trial_bulk(&im,w,(int)sub,v);}
#endif
        drop(&im);
      }
  printf("PACKED_PASS images=%u guest=%u\n",images,checks);
}
