/* Native raw producers keep their historical integer result in the absence
 * of the explicit per-function proof. Test admission and exhaustive narrow
 * value uses without relying on an optimizer to retain our negative shapes. */
#undef NDEBUG
#include <assert.h>
#include <string.h>
#include "air/air.h"
#include "air/tier.h"
#include "air/block_ir.h"
#include "air/x64_layout.h"

/* 32-bit MOVZX destinations zero-extend to 64 bits. All register pairs,
 * and all encodable memory address registers, retain their true low-byte
 * selection and address bits without requiring REX.W. */
static void zero_extend_encodings(void) {
  uint8_t bytes[32];
  for (unsigned w=1;w<=2;w++) for(unsigned d=0;d<16;d++) for(unsigned r=0;r<16;r++) {
    X64Stream s={.bytes=bytes,.cap=sizeof bytes};
    unsigned rex=0x40+(d>=8)*4+(r>=8), prefix=rex!=0x40||(w==1&&r>=4);
    x64_zext(&s,d,r,w);
    assert(!s.failed && s.len==3+prefix);
    if(prefix)assert(bytes[0]==rex);
    assert(bytes[prefix]==0x0f && bytes[prefix+1]==(w==1?0xb6:0xb7));
    assert(bytes[prefix+2]==(0xc0|((d&7)<<3)|(r&7)));
    if(d==r && w==1) {
      s.len=0; x64_setcc(&s,4,d);
      unsigned first=d>=4;
      assert(s.len==3+first+3+prefix);
      if(first)assert(bytes[0]==(0x40|(d>=8)));
      assert(bytes[first]==0x0f && bytes[first+1]==0x94 && bytes[first+2]==(0xc0|(d&7)));
      if(prefix)assert(bytes[first+3]==rex);
    }
    if(w==1) {
      s.len=0; x64_load_byte_low(&s,d,r,0);
      unsigned tie=d>=4&&d<8&&r<8;
      unsigned lp=rex!=0x40||(d>=4&&!tie);
      if(lp)assert(bytes[0]==rex);
      assert(bytes[lp]==(tie?0x0f:0x8a));
      unsigned pos=lp+(tie?2:1), mod=(r&7)==5?0x40:0;
      assert(bytes[pos]==(mod|((d&7)<<3)|(r&7)));
      assert(s.len==pos+1+((r&7)==4||mod!=0));
      for(unsigned i=0;i<16;i++)if(i!=4)for(unsigned scale=0;scale<4;scale++) {
        s.len=0;x64_load_byte_low_scaled(&s,d,r,i,scale,-128);
        tie=d>=4&&d<8&&r<8&&i<8;
        unsigned lr=rex+(i>=8)*2;lp=lr!=0x40||(d>=4&&!tie);
        if(lp)assert(bytes[0]==lr);
        assert(bytes[lp]==(tie?0x0f:0x8a));
        pos=lp+(tie?2:1);
        assert(bytes[pos]==(0x44|((d&7)<<3)));
        assert(bytes[pos+1]==((scale<<6)|((i&7)<<3)|(r&7)) && bytes[pos+2]==128);
        assert(!s.failed&&s.len==pos+3);
      }
    }
    for (unsigned sign=0;sign<=1;sign++) {
      s.len=0; x64_load_mem(&s,d,r,0,w,sign);
      unsigned mr=rex+(sign?8:0), mp=mr!=0x40;
      if(mp)assert(bytes[0]==mr);
      assert(bytes[mp]==0x0f && bytes[mp+1]==(w==1?(sign?0xbe:0xb6):(sign?0xbf:0xb7)));
      unsigned mod=(r&7)==5?0x40:0;
      assert(bytes[mp+2]==(mod|((d&7)<<3)|(r&7)));
      assert(s.len==mp+3+((r&7)==4||mod!=0));
      for(unsigned i=0;i<16;i++)if(i!=4)for(unsigned scale=0;scale<4;scale++) {
        s.len=0; x64_load_scaled_disp(&s,d,r,i,scale,w,sign,-128);
        mr=rex+(sign?8:0)+(i>=8)*2;mp=mr!=0x40;
        if(mp)assert(bytes[0]==mr);
        assert(!s.failed && s.len==mp+5);
        assert(bytes[mp]==0x0f && bytes[mp+1]==(w==1?(sign?0xbe:0xb6):(sign?0xbf:0xb7)));
        assert(bytes[mp+2]==(0x44|((d&7)<<3)));
        assert(bytes[mp+3]==((scale<<6)|((i&7)<<3)|(r&7)) && bytes[mp+4]==128);
      }
    }
  }
}

static void uses(void) {
  AirValue v[66]={{.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_LOAD,.type=AIR_I64,.aux=20,.a=0},
    {.op=AIR_NOP},
    {.op=AIR_STORE,.type=AIR_U64,.aux=4,.a=1,.b=2},
    {.op=AIR_IMM,.type=AIR_U64}};
  AirBlock b={.start=0,.end=6,.exit=AIR_RET,.result=5};
  X64Layout L={0}; AirFunction f={.v=v,.nv=66,.block=&b,.nb=1};
  assert(x64_store_only_loads(&f,&L,&b).load32==4);
  /* Integrated direct-local lowering leaves dead SEXTs after redirecting
   * the two stores. A single real use of the normalized value vetoes. */
  v[3]=(AirValue){.op=AIR_SEXT,.type=AIR_I64,.aux=4,.a=2};assert(x64_store_only_loads(&f,&L,&b).load32==4);
  b.result=3;assert(!x64_store_only_loads(&f,&L,&b).load32);b.result=5;
  v[4].b=3;assert(!x64_store_only_loads(&f,&L,&b).load32);v[4].b=2;
  v[5]=(AirValue){.op=AIR_COPY,.type=AIR_I64,.a=3};b.exit=AIR_NEXT;
  assert(!x64_store_only_loads(&f,&L,&b).load32); /* even a dead consumer must reject */
  v[5]=(AirValue){.op=AIR_IMM,.type=AIR_U64};b.exit=AIR_RET;
  v[3].aux=2;assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[3]=(AirValue){.op=AIR_COPY,.type=AIR_I64,.a=2};assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[3]=(AirValue){.op=AIR_SEXT,.type=AIR_I64,.aux=4,.a=5};assert(!x64_store_only_loads(&f,&L,&b).load32);
  /* Ignored fields/absent operands do not become false references to v0. */
  v[3]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=2,.b=1};assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[3]=v[4];assert(x64_store_only_loads(&f,&L,&b).load32==4); /* two low stores */
  v[3]=(AirValue){.op=AIR_SELECT,.a=1,.b=1,.c=2};assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[3]=(AirValue){.op=AIR_CALL};assert(!x64_store_only_loads(&f,&L,&b).load32); /* opaque descriptor */
  v[3]=(AirValue){.op=AIR_RAW_ASM};assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[3]=(AirValue){.op=AIR_PIN_GET};assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[3]=(AirValue){.op=AIR_NOP};v[4].a=2;assert(!x64_store_only_loads(&f,&L,&b).load32); /* address */
  v[4].a=1; v[4].aux=8;assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[4].aux=4|AIR_MEM_VOLATILE;assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[4].aux=4;v[2].aux=20|AIR_MEM_VOLATILE;assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[2].aux=20;v[2].op=AIR_X64_ATOMIC_LOAD;assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[2].op=AIR_LOAD;v[2].type=AIR_F64;assert(!x64_store_only_loads(&f,&L,&b).load32);
  v[2].type=AIR_I64;b.result=2;assert(!x64_store_only_loads(&f,&L,&b).load32);
  b.result=5;b.end=64;assert(x64_store_only_loads(&f,&L,&b).load32==4);
  b.end=65;assert(!x64_store_only_loads(&f,&L,&b).load32);
  assert(x64_block_use_bit(&b,63)==(UINT64_C(1)<<63) && !x64_block_use_bit(&b,64));
}

static void width_uses(void) {
  AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_LOAD,.type=AIR_I64,.a=0},{.op=AIR_STORE,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_STORE,.type=AIR_U64,.a=1,.b=2},{.op=AIR_IMM,.type=AIR_U64}};
  AirBlock b={.end=6,.exit=AIR_RET,.result=5}; X64Layout L={0}; AirFunction f={.v=v,.nv=6,.block=&b,.nb=1};
  for(unsigned width=1;width<=4;width*=2)for(unsigned sign=0;sign<2;sign++)
    for(unsigned a=1;a<=8;a*=2)for(unsigned z=1;z<=8;z*=2){
      v[2].aux=width|(sign?16:0);v[3].aux=a;v[4].aux=z;
      X64LowStoreSinks p=x64_store_only_loads(&f,&L,&b);
      assert(p.load8==((width==1&&a<=1&&z<=1)?4:0));
      assert(p.load16==((width==2&&sign&&a<=2&&z<=2)?4:0));
      assert(p.load32==((width==4&&sign&&a<=4&&z<=4)?4:0));
      assert(!p.cmp8);
      b.result=2;p=x64_store_only_loads(&f,&L,&b);assert(!(p.load8|p.load16|p.load32));b.result=5;
    }
  v[2]=(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.aux=AIR_CC_EQ,.a=0,.b=1};
  v[3].aux=v[4].aux=1;assert(x64_store_only_loads(&f,&L,&b).cmp8==4);
  v[4].aux=2;assert(!x64_store_only_loads(&f,&L,&b).cmp8);
  v[4].aux=1|AIR_MEM_VOLATILE;assert(!x64_store_only_loads(&f,&L,&b).cmp8);
  v[4].aux=1;b.result=2;assert(!x64_store_only_loads(&f,&L,&b).cmp8);
  b.result=5;v[4].a=2;assert(!x64_store_only_loads(&f,&L,&b).cmp8);
}

static AirMachineCode compile(AirTarget t,int aot,int aggr,int marked,int mask,int nonzero,int proof) {
  AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_LOAD,.type=AIR_I64,.aux=20,.a=0},
    {.op=AIR_STORE,.type=AIR_U64,.aux=4,.a=1,.b=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)nonzero}};
  AirBlock b={.end=5,.exit=AIR_RET,.result=4};uint8_t params[2]={0};
  AirFunction f={.v=v,.nv=5,.vcap=5,.block=&b,.nb=1,.bcap=1,.argc=2,.param_cap=2,
                 .param_f64=params,.is_aot=(uint8_t)aot};
  f.c_void_result=(uint8_t)proof;
  if(aggr)f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;
  AirFeatures features={0};
  air_features_set(&features,AIR_OPT_FEATURE_VOID_RETURN,(mask&1)!=0);
  air_features_set(&features,AIR_OPT_FEATURE_NARROW_STORE_LOAD,(mask&2)!=0);
  if(marked)air_function_set_features(&f,features);
  else f.features=features; /* unmarked record may contain padding/legacy bytes */
  AirMachineCode mc={0}; AirRelocs rel={0};
  assert(air_compile_detailed(t,&f,&mc,&rel,NULL));assert(!rel.count);air_relocs_dispose(&rel);return mc;
}
static int same(const AirMachineCode*a,const AirMachineCode*b){return a->size==b->size&&!memcmp(a->bytes,b->bytes,a->size);}
/* Pin the post-allocation legality proof independently of frontend scheduling.
 * A register-only FP copy may separate the load from its sole use. */
static void scalar_fp_operands(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_F32,.imm=1},
    {.op=AIR_LOAD,.type=AIR_F32,.aux=36,.a=0},
    {.op=AIR_COPY,.type=AIR_F32,.a=1},
    {.op=AIR_FSUB,.type=AIR_F32,.a=3,.b=2}
  };
  AirBlock b = {.end=5,.exit=AIR_RET,.result=4};
  AirFunction f = {.v=v,.nv=5,.block=&b,.nb=1};
  unsigned last[] = {3,4,5,5,6}, offsets[6]={0};
  int reg[] = {7,1,2,3,3}, spill[] = {-1,-1,-1,-1,-1};
  AirAllocation a = {.last=last,.reg=reg,.spill=spill,.slots=2,.move_off=offsets};
  X64Layout l = {.tmp0=0,.tmp1=10,.tmp2=11};
  X64MemOpnd mo;
  assert(x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo) && mo.base_reg==7);
  /* Preserve actual machine compare operand order, including LT/LE swaps. */
  v[4].op=AIR_FCMP; v[4].type=AIR_I32; v[4].aux=AIR_CC_SGT;
  assert(x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  v[4].aux=AIR_CC_SLT;
  assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  v[4].a=2; v[4].b=3;
  assert(x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  v[4].op=AIR_FSUB; v[4].type=AIR_F32; v[4].aux=0; v[4].a=3; v[4].b=2;
  const AirOp barriers[] = {AIR_STORE,AIR_LOAD,AIR_VSET,AIR_CALL,AIR_RAW_ASM,
                           AIR_FDIV,AIR_FCMP,AIR_FCONVERT,AIR_BOUNDS_CHECK};
  for (unsigned j=0;j<AIR_ARRAY_COUNT(barriers);++j) {
    v[3].op=barriers[j];
    assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  }
  v[3].op=AIR_COPY;
  v[3].a=2; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo)); /* second use */
  v[3].a=1;
  reg[3]=-1; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo)); /* copy would store */
  reg[3]=3;
  reg[0]=-1; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo)); /* scratch address */
  reg[0]=7;
  v[2].aux=36|AIR_MEM_VOLATILE; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  v[2].aux=36|128; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  v[2].aux=40; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  v[2].aux=36;
  a.nmoves=1;
  offsets[5]=1; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  offsets[4]=1; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  a.nmoves=0;
  b.end=4; assert(!x64_scalar_mem_rhs(&f,&a,&l,&b,2,&mo));
  b.end=5;
  /* The consumer sees the second segment, even though the definition
   * lives in xmm2. Reject invalid slots and rematerialization markers. */
  AirSegment seg[] = {{2,4,2,-1},{4,5,-1,1}};
  unsigned off[] = {0,0,0,2,2,2};
  a.segments=seg; a.seg_off=off;
  assert(x64_scalar_spill_rhs(&f,&a,&l,4,2,&mo) && mo.disp==x64_spill_disp(&l,1));
  seg[1].spill=2; assert(!x64_scalar_spill_rhs(&f,&a,&l,4,2,&mo));
  seg[1].spill=X64_REMAT; assert(!x64_scalar_spill_rhs(&f,&a,&l,4,2,&mo));
  /* RIP-relative pool: exact bytes, deduplication, and relocation readback. */
  a.segments=NULL; a.seg_off=NULL; reg[2]=-1;
  v[2].op=AIR_IMM; v[2].imm=UINT32_C(0x3f200000);
  uint8_t bytes[128]; X64Stream st={.bytes=bytes,.cap=sizeof bytes,.value_pos=4};
  X64FpPool pool={0};
  assert(!x64_fp_literal(&st,&pool,&f,&a,2,0x58,3,3,1));
  f.c_fp_literals=1;
  assert(x64_fp_literal(&st,&pool,&f,&a,2,0x58,3,3,1));
  assert(x64_fp_literal(&st,&pool,&f,&a,2,0x2e,3,3,1));
  assert(pool.count==1 && pool.refs==2 && x64_fp_pool_finish(&st,&pool));
  uint32_t bits; memcpy(&bits,bytes+pool.offset[0],4);
  assert(bits==UINT32_C(0x3f200000));
  for (unsigned j=0;j<pool.refs;j++) {
    int32_t d; memcpy(&d,bytes+pool.site[j],4);
    assert((int64_t)pool.site[j]+4+d==pool.offset[0]);
  }
}

int main(void){
  scalar_fp_operands();
  zero_extend_encodings();
  uses();
  width_uses();
  for(int target=AIR_TARGET_X64_SYSV;target<=AIR_TARGET_X64_WIN64;target++)
    for(int aot=0;aot<=1;aot++)for(int aggr=0;aggr<=1;aggr++)for(int marked=0;marked<=1;marked++){
      AirMachineCode base=compile(target,aot,aggr,marked,0,0,1);
      for(int mask=1;mask<4;mask++){
        AirMachineCode mc=compile(target,aot,aggr,marked,mask,0,1);
        assert(same(&mc,&base)==!(target==AIR_TARGET_X64_SYSV&&aot&&aggr&&marked));
        air_machine_code_dispose(&mc);
      }
      air_machine_code_dispose(&base);
    }
  /* Neither ordinary return-zero nor a generic mask supplies a C result type. */
  for(int proof=0;proof<=255;proof++)if(proof!=1){
    AirMachineCode a=compile(AIR_TARGET_X64_SYSV,1,1,1,0,0,proof),b=compile(AIR_TARGET_X64_SYSV,1,1,1,1,0,proof);
    assert(same(&a,&b));air_machine_code_dispose(&a);air_machine_code_dispose(&b);
  }
  AirMachineCode n=compile(AIR_TARGET_X64_SYSV,1,1,1,0,42,1),v=compile(AIR_TARGET_X64_SYSV,1,1,1,1,42,1);
  assert(same(&n,&v));air_machine_code_dispose(&n);air_machine_code_dispose(&v);
}
