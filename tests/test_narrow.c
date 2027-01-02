#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include "air/integer_lowering.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif

static AirTextProgram *parse(const char *text) {
  AirTextError e={0};
  AirTextProgram *p=air_text_parse(text,strlen(text),&e);
  if (!p) fprintf(stderr,"parse %u: %s\n%s\n", e.line,e.message,text);
  assert(p);
  return p;
}

static AirMachineCode compile(const char *text, AirTarget target) {
  AirTextProgram *p=parse(text);
  AirMachineCode code={0};
  assert(air_compile_copy(target,air_text_function(p),&code));
  assert(code.size);
  air_text_free(p);
  return code;
}

static void register_parity(const char *suffix, AirType type, AirOp op) {
  char text[320], spelling[8];
  (void)snprintf(spelling,sizeof spelling,"%s",suffix+1);
  if (spelling[0]=='s') spelling[0]='i';
  int n=snprintf(text,sizeof text,"air 3\nfn f %s %s %%a %s %%b\n"
                 ".reg %s %%sum;\nadd%s %%sum, %%a, %%b;\nret %%sum;\n",
                 spelling,spelling,spelling,suffix,suffix);
  assert(n>0 && (size_t)n<sizeof text);
  AirTextProgram *p=parse(text);
  AirFunction *read=air_text_function(p);
  assert(read->nv==3 && read->v[2].op==op && read->v[2].type==type);
  AirValue values[]={{.op=AIR_ARG,.type=type},{.op=AIR_ARG,.type=type,.imm=1},
                     {.op=op,.type=type,.a=0,.b=1}};
  AirBlock block={.start=0,.end=3,.exit=AIR_RET,.result=2};
  AirVar slots[]={{.type=type},{.type=type},{.type=type}};
  int fp=type==AIR_F32 || type==AIR_F64;
  uint8_t abi[]={(uint8_t)fp,(uint8_t)fp};
  AirFunction c={.v=values,.nv=3,.vcap=3,.block=&block,.nb=1,.bcap=1,
                 .vars=slots,.nvars=3,.varcap=3,.argc=2,.param_cap=2,
                 .param_f64=abi,.ret_f64=fp};
  for (unsigned target=AIR_TARGET_X64_SYSV;target<=AIR_TARGET_RV64;target++) {
    AirMachineCode a={0},b={0};
    assert(air_compile_copy(target,read,&a));
    assert(air_compile_copy(target,&c,&b));
    assert(a.size==b.size && !memcmp(a.bytes,b.bytes,a.size));
    air_machine_code_dispose(&a);
    air_machine_code_dispose(&b);
  }
  air_text_free(p);
}

/* Test the actual u32 range observation, not the C source type. The proof
 * is inapplicable to a full word or a sign-extended value. */
static void bounded_u32_reciprocal(void) {
  AirValue vs[]={{.op=AIR_ARG,.type=AIR_U64},
                 {.op=AIR_ZEXT,.type=AIR_U64,.a=0,.aux=4}};
  AirFunction f={.v=vs,.nv=2};
  AirLiteralArith lit={.operand=1,.width=64};
  uint64_t m=0,seed=UINT64_C(0xcc5956);
  unsigned k=0;
  static const uint32_t edge[]={3,5,7,10,31,100,1000,65535,65536,65537,
    0x7fffffffu,0x80000000u,0x80000001u,0xfffffffeu,0xffffffffu};
  for(unsigned j=0;j<8000;j++){
    seed=seed*UINT64_C(6364136223846793005)+1;
    uint32_t d=j<256?j:j-256<AIR_ARRAY_COUNT(edge)?edge[j-256]:(uint32_t)(seed>>32);
    lit.magnitude=d;
    int ok=air_x64_extended_u32_magic(AIR_TARGET_X64_SYSV,&f,&lit,&m,&k);
    if(d==3 || d==10)assert(ok);
    if(d<3 || d==7 || d==31 || (d&(d-1))==0)assert(!ok);
    if(!ok)continue;
    assert(m<=UINT64_C(0x100000000) && k>=32 && k<=63);
    for(unsigned t=0;t<272;t++){
      seed=seed*UINT64_C(6364136223846793005)+1;
      uint32_t x=t<256?t:t==256?UINT32_MAX:t==257?UINT32_MAX-1:
        t==258?d-1:t==259?d:t==260?d+1:(uint32_t)(seed>>32);
      assert((((uint64_t)x*m)>>k)==x/d);
    }
  }
  /* A neighboring / and % share the short estimate regardless of order. */
  for(unsigned rev=0;rev<2;rev++){
    char text[512];
    snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = zext u64 0 0 0 4 0\n"
      "2 = imm u64 0 0 0 0 10\n3 = %s u64 1 2 0 0 0\n"
      "4 = %s u64 1 2 0 0 0\n5 = add u64 3 4 0 0 0\nret 5\n",
      rev?"umod":"udiv",rev?"udiv":"umod");
    AirTextProgram *p=parse(text);AirFunction low;
    assert(air_lower_integer_copy(AIR_TARGET_X64_SYSV,air_text_function(p),&low));
    assert(air_valid(&low));
    unsigned mul=0,mulhi=0,shr=0;
    for(unsigned i=0;i<low.nv;i++){
      mul+=low.v[i].op==AIR_MUL;
      mulhi+=low.v[i].op==AIR_UMULHI;
      shr+=low.v[i].op==AIR_SHR;
    }
    assert(mul==2 && !mulhi && shr==1);
    air_free_integer_copy(&low);air_text_free(p);
  }
  /* Preserve the current pin's decision not to expand a newly exposed,
   * extension-wrapped non-power-of-two divisor. Even a proven zero-extended
   * numerator does not change that policy. */
  {
    const char *ir="air 3\nfn f u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = zext u64 0 0 0 4 0\n"
      "2 = imm u64 0 0 0 0 10\n3 = zext u64 2 0 0 4 0\n"
      "4 = udiv u64 1 3 0 0 0\nret 4\n";
    AirTextProgram *p=parse(ir); AirFunction low;
    assert(air_lower_integer_copy(AIR_TARGET_X64_SYSV,air_text_function(p),&low));
    assert(air_valid(&low));
    assert(low.v[low.block[0].result].op==AIR_UDIV);
    air_free_integer_copy(&low); air_text_free(p);
  }
  lit.magnitude=3;
  for(unsigned t=AIR_TARGET_AARCH64;t<=AIR_TARGET_S390X;t++)
    assert(!air_x64_extended_u32_magic((AirTarget)t,&f,&lit,&m,&k));
  lit.is_signed=1;
  assert(!air_x64_extended_u32_magic(AIR_TARGET_X64_SYSV,&f,&lit,&m,&k));
  lit.is_signed=0;lit.operand=0;
  assert(!air_x64_extended_u32_magic(AIR_TARGET_X64_SYSV,&f,&lit,&m,&k));
  lit.operand=1;vs[1].op=AIR_SEXT;
  assert(!air_x64_extended_u32_magic(AIR_TARGET_X64_SYSV,&f,&lit,&m,&k));
}

/* Count expensive integer products after shared legalization. The tests below
 * also execute the generated code; this independently checks the intended shape. */
static void reciprocal_shape(void) {
  const char *names[]={"udiv","umod","sdiv","smod"};
  for (unsigned j=0;j<4;j++) for (unsigned mode=0;mode<5;mode++) {
    int signed_op=j>=2;
    uint64_t rhs=mode==1 && signed_op ? UINT64_C(0)-7 : mode==2 ? 11 : 7;
    const char *second=names[(j^1u)^(mode==3 ? 2u : 0u)];
    char text[1024]; size_t len=(size_t)snprintf(text,sizeof text,
      "air 3\nfn f u64 u64 u64\nblock 0\n0 = arg u64 0 0 0 0 0\n"
      "1 = arg u64 0 0 0 0 1\n2 = imm u64 0 0 0 0 7\n"
      "3 = %s u64 0 2 0 0 0\n4 = imm u64 0 0 0 0 %llu\n",names[j],(unsigned long long)rhs);
    snprintf(text+len,sizeof text-len,
      "5 = %s u64 %u 4 0 0 0\n6 = xor u64 3 5 0 0 0\nret 6\n",second,mode==4);
    AirTextProgram *p=parse(text);
    AirFunction legalized;
    assert(air_lower_integer_copy(AIR_TARGET_X64_SYSV,air_text_function(p),&legalized));
    assert(air_valid(&legalized));
    unsigned products=0;
    for (unsigned k=0;k<legalized.nv;k++) products+=legalized.v[k].op==AIR_UMULHI;
    assert(products==(mode==0 || mode==1 ? 1u : 2u));
    air_free_integer_copy(&legalized);
    air_text_free(p);
  }
}

#if defined(__linux__) && defined(__x86_64__)
static void *load(const char *text, size_t *size) {
  AirMachineCode code=compile(text,AIR_TARGET_X64_SYSV);
  void *p=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,code.bytes,code.size);
  assert(mprotect(p,code.size,PROT_READ|PROT_EXEC)==0);
  *size=code.size;
  air_machine_code_dispose(&code);
  return p;
}

static uint64_t step(uint64_t *x) {
  *x ^= *x<<13; *x ^= *x>>7; *x ^= *x<<17;
  return *x;
}

static int64_t widen(uint64_t value,unsigned width) {
  uint64_t mask=(UINT64_C(1)<<width)-1, sign=UINT64_C(1)<<(width-1);
  value &= mask;
  return (value&sign)?(int64_t)value-(int64_t)(mask+1):(int64_t)value;
}

static void fuzz(const char *type,unsigned width,int is_signed) {
  char text[1024];
  size_t n;
  uint64_t seed=UINT64_C(123456789), mask=(UINT64_C(1)<<width)-1;
  static const char *names[]={"add","mul","sar","sdiv","smod","udiv","umod"};
  for (unsigned j=0;j<sizeof names/sizeof names[0];j++) {
    snprintf(text,sizeof text,"air 3\nfn f %s %s %s\nblock 0\n"
      "0 = arg %s 0 0 0 0 0\n1 = arg %s 0 0 0 0 1\n2 = %s %s 0 1 0 0 0\nret 2\n",
      type,type,type,type,type,names[j],type);
    uint64_t (*fn)(uint64_t,uint64_t)=load(text,&n);
    for (unsigned k=0;k<2000;k++) {
      uint64_t a=step(&seed), b=step(&seed), a0=a&mask, b0=b&mask, expect;
      int64_t sa=widen(a,width),sb=widen(b,width);
      if (k==0) { a=a0=UINT64_C(1)<<(width-1); sa=widen(a,width); b=b0=mask; sb=-1; }
      if (j==2) b=b0=b0%width;
      if (j>=3 && !b0) b=b0=1,sb=1;
      switch(j) {
      case 0: expect=a0+b0; break;
      case 1: expect=a0*b0; break;
      case 2: expect=(uint64_t)(sa>>b0); break;
      case 3: expect=(uint64_t)(sa/sb); break;
      case 4: expect=(uint64_t)(sa%sb); break;
      case 5: expect=a0/b0; break;
      default: expect=a0%b0; break;
      }
      expect &= mask;
      if (is_signed) expect=(uint64_t)widen(expect,width);
      assert(fn(a,b)==expect);
    }
    munmap((void*)fn,n);
  }
  snprintf(text,sizeof text,"air 3\nfn f i64 %s\nslot %s\nblock 0\n"
    "0 = arg %s 0 0 0 0 0\n1 = vset %s 0 0 0 0 0\nnext\n"
    "block 1\n2 = vget %s 0 0 0 0 0\n3 = copy i64 2 0 0 0 0\nret 3\n",
    type,type,type,type,type);
  uint64_t (*fn)(uint64_t)=load(text,&n);
  assert(fn(UINT64_MAX)==(is_signed?UINT64_MAX:mask));
  munmap((void*)fn,n);
}
/* Compile one function per case and compare its output with an independent
 * low-bits oracle. Passing garbage in high bits exercises the actual ABI. */
static void bounded_word_ops(const char *type,unsigned width,int is_signed) {
  uint64_t mask=UINT64_MAX>>(64-width), seed=4354;
  const char *names[]={"and","or","xor","shr","udiv","umod","select"};
  for (unsigned j=0;j<7;j++) {
    char text[768];
    snprintf(text,sizeof text,"air 3\nfn f %s %s %s u64\nblock 0\n"
      "0 = arg %s 0 0 0 0 0\n1 = arg %s 0 0 0 0 1\n2 = arg u64 0 0 0 0 2\n"
      "3 = %s %s %d %d %d 0 0\nret 3\n",
      type,type,type,type,type,names[j],type,j==6?2:0,j==6?0:1,j==6?1:0);
    size_t size; uint64_t (*fn)(uint64_t,uint64_t,uint64_t)=load(text,&size);
    for (unsigned k=0;k<256;k++) {
      uint64_t a=step(&seed), b=step(&seed), x=a&mask, y=b&mask, z;
      if (j==3) b=y=k%width;
      if ((j==4 || j==5) && !y) b=y=1;
      switch(j) {
      case 0: z=x&y; break; case 1: z=x|y; break; case 2: z=x^y; break;
      case 3: z=x>>y; break; case 4: z=x/y; break; case 5: z=x%y; break;
      default: z=(k&1)?x:y; break;
      }
      if (is_signed && width<64) z=(uint64_t)widen(z,width);
      assert(fn(a,b,k&1)==z);
    }
    munmap((void*)fn,size);
  }
  for (unsigned j=0;j<3;j++) for (unsigned side=0;side<2;side++) {
    const char *bin=(const char*[]){"add","sub","xor"}[j];
    const unsigned eq=side?AIR_CC_EQ:AIR_CC_NE;
    unsigned lhs0=side?2:0, rhs0=side?0:2;
    unsigned lhs1=(side || j!=1)?2:1, rhs1=(side || j!=1)?1:2;
    char text[768];
    snprintf(text,sizeof text,"air 3\nfn f u64 %s %s %s\nblock 0\n"
      "0 = arg %s 0 0 0 0 0\n1 = arg %s 0 0 0 0 1\n2 = arg %s 0 0 0 0 2\n"
      "3 = %s %s %u %u 0 0 0\n4 = %s %s %u %u 0 0 0\n"
      "5 = icmp bool 3 4 0 %u 0\nret 5\n",
      type,type,type,type,type,type,bin,type,lhs0,rhs0,bin,type,lhs1,rhs1,eq);
    size_t size; uint64_t (*fn)(uint64_t,uint64_t,uint64_t)=load(text,&size);
    for (unsigned k=0;k<256;k++) {
      uint64_t a=step(&seed),b=k%2?step(&seed):a^~mask,c=step(&seed);
      assert(fn(a,b,c)==(((a&mask)==(b&mask))==(eq==AIR_CC_EQ)));
    }
    munmap((void*)fn,size);
  }
}

static void extend_loaded_words(void) {
  for (unsigned l=1;l<=4;l*=2) for (unsigned w=1;w<=4;w*=2)
    for (unsigned sl=0;sl<2;sl++) for (unsigned se=0;se<2;se++)
    for (unsigned shared=0;shared<2;shared++) {
      char text[512];
      snprintf(text,sizeof text,"air 3\nfn f u64 u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = load u64 0 0 0 %u 0\n"
        "2 = %s u64 1 0 0 %u 0\n%s",l+16*sl,se?"sext":"zext",w,
        shared?"3 = xor u64 1 2 0 0 0\nret 3\n":"ret 2\n");
      size_t size; uint64_t (*fn)(const void *)=load(text,&size);
      uint64_t seed=55, lmask=UINT64_MAX>>(64-8*l), wmask=UINT64_MAX>>(64-8*w);
      for (unsigned k=0;k<128;k++) {
        uint64_t raw=step(&seed);
        uint64_t input=sl?(uint64_t)widen(raw,8*l):raw&lmask;
        uint64_t out=se?(uint64_t)widen(input,8*w):input&wmask;
        assert(fn(&raw)==(shared?input^out:out));
      }
      munmap((void*)fn,size);
    }
}

static void literal_arithmetic(const char *type,unsigned width,int is_signed) {
  const uint64_t mask=UINT64_MAX>>(64-width), sign=UINT64_C(1)<<(width-1);
  char text[320];
  const char *names[]={"mul","udiv","umod","sdiv","smod"};
  uint64_t seed=UINT64_C(37198271);
  for(unsigned j=0;j<sizeof names/sizeof names[0];j++) {
    if(j>=3 && !is_signed) continue;
    for(unsigned shift=1;shift<width-(j>=3);shift++) {
      uint64_t divisor=UINT64_C(1)<<shift;
      snprintf(text,sizeof text,
        "air 3\nfn f %s %s\nblock 0\n0 = arg %s 0 0 0 0 0\n"
        "1 = imm %s 0 0 0 0 %llu\n2 = %s %s 0 1 0 0 0\nret 2\n",
        type,type,type,type,(unsigned long long)divisor,names[j],type);
      size_t size;
      uint64_t (*fn)(uint64_t)=load(text,&size);
      for(unsigned k=0;k<256;k++) {
        uint64_t arg=width==8?k:step(&seed);
        if(k<6 && width>8)
          arg=(uint64_t[]){0,1,mask,sign,sign-1,sign+1}[k];
        uint64_t x=arg&mask,r;
        if(j==0)r=x*divisor;
        else if(j==1)r=x/divisor;
        else if(j==2)r=x%divisor;
        else {
          int64_t sx=width==64?(int64_t)x:widen(x,width);
          r=j==3 ? (uint64_t)(sx/(int64_t)divisor)
                 : (uint64_t)(sx%(int64_t)divisor);
        }
        r&=mask;
        if(is_signed && width<64) r=(uint64_t)widen(r,width);
        assert(fn(arg)==r);
      }
      munmap((void*)fn,size);
    }
  }
}

/* Exercise all 8-bit divisors, and boundary and random full-width inputs.
 * Signed -1 is deliberately excluded: native MIN / -1 may trap. */
static void general_divrem(const char *type,unsigned width,int is_signed) {
  uint64_t mask=UINT64_MAX>>(64-width), sign=UINT64_C(1)<<(width-1);
  uint64_t seed=UINT64_C(0xe41a7085c1223219);
  unsigned nd=width==8?mask:80;
  for (unsigned j=1;j<=nd;j++) {
    uint64_t d=j;
    if (width>8 && j>16) {
      uint64_t edges[]={sign,sign-1,sign+1,mask-1,mask,7,UINT64_C(0)-7};
      d=(j<24?edges[j-17]:step(&seed))&mask;
    }
    if (!d || (is_signed && d==mask)) continue;
    for (unsigned op=0;op<4;op++) {
      char text[512];
      /* Use both operand orders for the zero comparison. */
      int eq=op==2, predicate=op>=2;
      snprintf(text,sizeof text,
        "air 3\nfn f %s %s\nblock 0\n0 = arg %s 0 0 0 0 0\n"
        "1 = imm %s 0 0 0 0 %llu\n2 = %s %s 0 1 0 0 0\n",
        predicate?"i64":type,type,type,type,(unsigned long long)d,
        is_signed?(op?"smod":"sdiv"):(op?"umod":"udiv"),type);
      size_t len=strlen(text);
      if (predicate)
        snprintf(text+len,sizeof text-len,
          "3 = imm %s 0 0 0 0 0\n4 = icmp bool %u %u 0 %d 0\nret 4\n",
          type,eq?2:3,eq?3:2,eq?AIR_CC_EQ:AIR_CC_NE);
      else
        strcpy(text+len,"ret 2\n");
      size_t size;
      uint64_t (*fn)(uint64_t)=load(text,&size);
      for (unsigned k=0;k<256;k++) {
        uint64_t edges[]={0,1,mask,sign,sign-1,sign+1,d,d-1,d+1,2*d};
        uint64_t x=(width==8?k:k<sizeof edges/sizeof edges[0]?edges[k]:step(&seed))&mask;
        int64_t sx=width==64?(int64_t)x:widen(x,width);
        int64_t sd=width==64?(int64_t)d:widen(d,width);
        uint64_t expect=is_signed?(uint64_t)(op?sx%sd:sx/sd):(op?x%d:x/d);
        if (predicate) expect=(expect==0)==eq;
        else if (is_signed && width<64) expect=(uint64_t)widen(expect,width);
        assert(fn(x)==expect);
      }
      munmap((void*)fn,size);
    }
  }
}

/* Exercise both value orders, distinct constant IDs, and opposite divisor signs.
 * Each checksum uses both the quotient and the remainder. */
static void paired_divrem(const char *type,unsigned width,int is_signed) {
  uint64_t mask=UINT64_MAX>>(64-width), sign=UINT64_C(1)<<(width-1);
  uint64_t seed=UINT64_C(0x5d34a2da99be361);
  for(unsigned rev=0;rev<2;rev++) for(unsigned mode=0;mode<4;mode++) {
    uint64_t d=mode>=2?11:7, dr=mode==3?7:d;
    if (mode==1 && is_signed) dr=(UINT64_C(0)-dr)&mask;
    char text[512];
    snprintf(text,sizeof text,"air 3\nfn f %s %s\nblock 0\n0 = arg %s 0 0 0 0 0\n"
      "1 = imm %s 0 0 0 0 %llu\n2 = %c%s %s 0 1 0 0 0\n"
      "3 = imm %s 0 0 0 0 %llu\n4 = %c%s %s 0 3 0 0 0\n"
      "5 = xor %s 2 4 0 0 0\nret 5\n",type,type,type,
      type,(unsigned long long)(rev?dr:d),is_signed?'s':'u',rev?"mod":"div",type,
      type,(unsigned long long)(rev?d:dr),is_signed?'s':'u',rev?"div":"mod",type,type);
    size_t size; uint64_t (*fn)(uint64_t)=load(text,&size);
    for(unsigned k=0;k<320;k++) {
      uint64_t edges[]={0,1,mask,sign,sign-1,sign+1,d-1,d,d+1,2*d-1,2*d};
      uint64_t x=(width==8?k:k<AIR_ARRAY_COUNT(edges)?edges[k]:step(&seed))&mask;
      int64_t sx=width==64?(int64_t)x:widen(x,width);
      int64_t sr=width==64?(int64_t)dr:widen(dr,width);
      uint64_t got=is_signed ? ((uint64_t)(sx/(int64_t)d)^(uint64_t)(sx%sr)) :
                               ((x/d)^(x%dr));
      got &= mask;
      if (is_signed && width<64) got=(uint64_t)widen(got,width);
      assert(fn(x)==got);
    }
    munmap((void*)fn,size);
  }
}

#endif

/* HolyC promotes expressions. Only low-bit store consumers justify
 * narrowing, and the legalizer must not emit a redundant store mask. */
static void narrow_store_demands(void) {
  const AirType types[]={AIR_U8,AIR_U16,AIR_U32};
  for (unsigned w=0;w<3;w++) {
    char text[512];
    snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n2 = arg u64 0 0 0 0 2\n"
      "3 = add u64 1 2 0 0 0\n4 = store i64 0 3 0 %u 0\nret 2\n",1u<<w);
    AirTextProgram *p=parse(text);
    AirFunction f=*air_text_function(p), lower={0};
    assert(air_valid(&f) && air_narrow_store_values(&f)==1);
    assert(f.v[3].type==types[w] && f.v[4].aux==(int)(1u<<w) && air_valid(&f));
    assert(air_lower_integer_copy(AIR_TARGET_X64_SYSV,&f,&lower));
    unsigned stores=0;
    for (unsigned j=0;j<lower.nv;j++) if (lower.v[j].op==AIR_STORE) {
      stores++;
      assert(lower.v[lower.v[j].b].op==AIR_ADD);
    }
    assert(stores==1);
    air_free_integer_copy(&lower);
    air_text_free(p);
  }
  const char *sources[]={
    "3 = add u64 1 2 0 0 0\n4 = store i64 0 3 0 1 0\nret 3\n",
    "3 = udiv u64 1 2 0 0 0\n4 = store i64 0 3 0 1 0\nret 2\n",
    "3 = shr u64 1 2 0 0 0\n4 = store i64 0 3 0 1 0\nret 2\n",
    "3 = add u64 1 2 0 0 0\n4 = store i64 0 3 0 1 0\n"
      "5 = store i64 0 3 0 2 0\nret 2\n",
    "3 = add u64 1 2 0 0 0\n4 = store i64 0 3 0 8 0\nret 2\n",
  };
  for (unsigned i=0;i<sizeof sources/sizeof *sources;i++) {
    char text[512];
    snprintf(text,sizeof text,"air 3\nfn f u64 u64 u64 u64\nblock 0\n"
       "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n2 = arg u64 0 0 0 0 2\n%s",sources[i]);
    AirTextProgram *p=parse(text);
    AirFunction f=*air_text_function(p);
    assert(air_valid(&f) && air_narrow_store_values(&f)==0 && f.v[3].type==AIR_U64);
    air_text_free(p);
  }
}

static void native_i32_x64(void) {
  assert(air_target_native_i32(AIR_TARGET_X64_SYSV));
  assert(air_target_native_i32(AIR_TARGET_X64_WIN64));
  assert(air_target_native_i32(AIR_TARGET_AARCH64));
  assert(air_target_native_i32(AIR_TARGET_RV64));
  assert(air_target_native_i32(AIR_TARGET_WASM32));
  assert(air_target_native_i32(AIR_TARGET_WASM64));
  assert(air_target_native_i32(AIR_TARGET_WASM64_AUX));
  assert(air_target_native_i32(AIR_TARGET_S390X));
  /* E2K guest lowering still widens i32 before target emission. */
  assert(!air_target_native_i32(AIR_TARGET_E2K));

  /* Pure i32 arithmetic needs NO integer legalization on any native-i32 target. */
  const char *add32 = "air 3\nfn f i32 i32 i32\nblock 0\n"
    "0 = arg i32 0 0 0 0 0\n1 = arg i32 0 0 0 0 1\n2 = add i32 0 1 0 0 0\nret 2\n";
  AirTextProgram *p = parse(add32);
  const AirFunction *fn = air_text_function(p);
  assert(!air_needs_integer_lowering_for(AIR_TARGET_X64_SYSV, fn));
  assert(!air_needs_integer_lowering_for(AIR_TARGET_X64_WIN64, fn));
  assert(!air_needs_integer_lowering_for(AIR_TARGET_AARCH64, fn));
  assert(!air_needs_integer_lowering_for(AIR_TARGET_RV64, fn));
  assert(!air_needs_integer_lowering_for(AIR_TARGET_WASM32, fn));
  assert(!air_needs_integer_lowering_for(AIR_TARGET_WASM64, fn));
  assert(!air_needs_integer_lowering_for(AIR_TARGET_S390X, fn));
  assert(air_needs_integer_lowering_for(AIR_TARGET_E2K, fn));
  /* Verify direct compilation of native i32/u32 ALU + var div + shift + cmp
   * succeeds across all enabled native-i32 backends without integer lowering. */
  {
    const char *mix32 = "air 3\nfn f u32 i32 u32 u32\nblock 0\n"
      "0 = arg i32 0 0 0 0 0\n1 = arg u32 0 0 0 0 1\n2 = arg u32 0 0 0 0 2\n"
      "3 = imm i32 0 0 0 0 7\n4 = imm u32 0 0 0 0 3\n"
      "5 = add i32 0 3 0 0 0\n6 = mul i32 5 0 0 0 0\n"
      "7 = sar i32 6 3 0 0 0\n8 = udiv u32 1 2 0 0 0\n"
      "9 = shr u32 8 4 0 0 0\n10 = copy u32 7 0 0 0 0\n"
      "11 = xor u32 9 10 0 0 0\nret 11\n";
    AirTextProgram *mp = parse(mix32);
    const AirFunction *mf = air_text_function(mp);
    const AirTarget tgts[] = {
      AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64,
      AIR_TARGET_AARCH64, AIR_TARGET_RV64,
      AIR_TARGET_WASM32, AIR_TARGET_WASM64, AIR_TARGET_WASM64_AUX,
      AIR_TARGET_S390X,
#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND
      AIR_TARGET_E2K,
#endif
    };
    for (unsigned ti = 0; ti < sizeof tgts / sizeof *tgts; ti++) {
      assert(!!air_needs_integer_lowering_for(tgts[ti], mf) == (tgts[ti] == AIR_TARGET_E2K));
      AirMachineCode code = compile(mix32, tgts[ti]);
      assert(code.bytes && code.size > 0);
      air_machine_code_dispose(&code);
    }
    air_text_free(mp);
  }
  air_text_free(p);

#if defined(__linux__) && defined(__x86_64__)
  /* 32-bit I2F, U2F (branchless), ZERO, NEG, BNOT, ICMP, JNZ with high-bit garbage. */
  size_t n = 0;
  {
    const char *ir = "air 3\nfn f f64 i32\nblock 0\n"
      "0 = arg i32 0 0 0 0 0\n1 = i2f f64 0 0 0 0 0\nret 1\n";
    double (*f)(uint64_t) = load(ir, &n);
    assert(f(UINT64_C(0xdeadbeef00000000) | (uint32_t)-42) == -42.0);
    assert(f(UINT64_C(0x1234567800000007)) == 7.0);
    munmap((void *)f, n);
  }
  {
    const char *ir = "air 3\nfn f f64 u32\nblock 0\n"
      "0 = arg u32 0 0 0 0 0\n1 = u2f f64 0 0 0 0 0\nret 1\n";
    double (*f)(uint64_t) = load(ir, &n);
    assert(f(UINT64_C(0xdeadbeef80000001)) == 2147483649.0);
    assert(f(UINT64_C(0xffffffff00000000)) == 0.0);
    munmap((void *)f, n);
  }
  {
    const char *ir = "air 3\nfn f i32 i32\nblock 0\n"
      "0 = arg i32 0 0 0 0 0\n1 = zero bool 0 0 0 0 0\n2 = neg i32 0 0 0 0 0\n"
      "3 = bnot i32 2 0 0 0 0\n4 = imm i32 0 0 0 0 99\n"
      "5 = select i32 1 4 3 0 0\nret 5\n";
    int64_t (*f)(uint64_t) = load(ir, &n);
    assert(f(UINT64_C(0xdeadbeef00000000)) == 99);
    assert(f(UINT64_C(0x1234567800000005)) == (int64_t)(int32_t)~(-5));
    munmap((void *)f, n);
  }
  {
    const char *ir = "air 3\nfn f u64 i32 i32\nblock 0\n"
      "0 = arg i32 0 0 0 0 0\n1 = arg i32 0 0 0 0 1\n"
      "2 = icmp bool 0 1 0 2 0\nret 2\n"; /* AIR_CC_SLT */
    uint64_t (*f)(uint64_t, uint64_t) = load(ir, &n);
    assert(f(UINT64_C(0x00000000ffffffff), UINT64_C(0xffffffff00000000)) == 1);
    assert(f(UINT64_C(0xffffffff00000001), UINT64_C(0x00000000ffffffff)) == 0);
    munmap((void *)f, n);
  }
#endif
}

int main(void) {
  native_i32_x64();
  bounded_u32_reciprocal();
  narrow_store_demands();
  reciprocal_shape();
  register_parity(".s8",AIR_I8,AIR_ADD); register_parity(".u8",AIR_U8,AIR_ADD);
  register_parity(".s16",AIR_I16,AIR_ADD); register_parity(".u16",AIR_U16,AIR_ADD);
  register_parity(".s32",AIR_I32,AIR_ADD); register_parity(".u32",AIR_U32,AIR_ADD);
  register_parity(".s64",AIR_I64,AIR_ADD); register_parity(".u64",AIR_U64,AIR_ADD);
  register_parity(".f32",AIR_F32,AIR_FADD); register_parity(".f64",AIR_F64,AIR_FADD);
  const char *too_big="air 3\nfn f u8\nret 256;\n";
  assert(!air_text_parse(too_big,strlen(too_big),NULL));
  const char *mixed="air 3\nfn f i8 i8\nblock 0\n0 = arg i8 0 0 0 0 0\n"
    "1 = imm i8 0 0 0 0 1\n2 = add i8 0 1 0 0 0\nret 2\n";
  for (unsigned target=AIR_TARGET_X64_SYSV;target<=AIR_TARGET_RV64;target++) {
    AirMachineCode code=compile(mixed,target);
    air_machine_code_dispose(&code);
  }
#if defined(__linux__) && defined(__x86_64__)
  extend_loaded_words();
  const char *width_types[]={"i8","u8","i16","u16","i32","u32","i64","u64"};
  for (unsigned j=0;j<8;j++)
    bounded_word_ops(width_types[j],8u<<(j/2),!(j&1));
  paired_divrem("i8",8,1); paired_divrem("u8",8,0);
  paired_divrem("i16",16,1); paired_divrem("u16",16,0);
  paired_divrem("i32",32,1); paired_divrem("u32",32,0);
  paired_divrem("i64",64,1); paired_divrem("u64",64,0);
  fuzz("i8",8,1); fuzz("u8",8,0);
  fuzz("i16",16,1); fuzz("u16",16,0);
  fuzz("i32",32,1); fuzz("u32",32,0);
  literal_arithmetic("i8",8,1); literal_arithmetic("u8",8,0);
  literal_arithmetic("i16",16,1); literal_arithmetic("u16",16,0);
  literal_arithmetic("i32",32,1); literal_arithmetic("u32",32,0);
  literal_arithmetic("i64",64,1); literal_arithmetic("u64",64,0);
  general_divrem("i8",8,1); general_divrem("u8",8,0);
  general_divrem("i16",16,1); general_divrem("u16",16,0);
  general_divrem("i32",32,1); general_divrem("u32",32,0);
  general_divrem("i64",64,1); general_divrem("u64",64,0);
#endif
  return 0;
}
