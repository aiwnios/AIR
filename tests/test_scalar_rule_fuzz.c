/* Bounded deterministic differential fuzz for AIRRules scalar proofs.
 *
 * Two layers:
 *   1. every generated proof fragment is compared with the mathematical
 *      identity it claims: whenever the fragment admits, the identity must
 *      hold on random words of that exact width (8/16/32/64). Rejection is
 *      allowed to be conservative.
 *   2. the real block combiner runs on random 64-bit expression DAGs; the
 *      rewritten function must interpret exactly like the original and like
 *      the ordinary C reference below.
 *
 * The reference evaluators are plain unsigned C. On GCC they are forced to
 * -O0 so the comparison is against the semantics GCC emits without
 * optimization, not against this test's own optimized code.
 */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include "air/air.h"
#include "air/block_ir.h"
#include "air/interpret.h"

#if defined(__GNUC__) && !defined(__clang__)
#define FUZZ_REFERENCE_O0 __attribute__((optimize("O0")))
#else
#define FUZZ_REFERENCE_O0
#endif

/* Fixed seed: every run and every host sees the same word stream. */
static uint64_t fuzz_state = UINT64_C(0x9e3779b97f4a7c15);

static uint64_t fuzz_next(void) {
  uint64_t x=fuzz_state;
  x^=x<<13;
  x^=x>>7;
  x^=x<<17;
  return fuzz_state=x;
}

static uint64_t width_mask(unsigned width) {
  return width==64?UINT64_MAX:(UINT64_C(1)<<width)-1;
}

/* Random word with the same high-bit mix as a real operand. */
static uint64_t fuzz_word(unsigned width) {
  return fuzz_next()&width_mask(width);
}

/* Half the masks stay in the compact immediate range so admission is not a
 * once-in-2^64 event; the other half keeps the full-width boundaries. */
static uint64_t fuzz_mask(unsigned width) {
  uint64_t m=fuzz_next()&width_mask(width);
  return (fuzz_next()&1)?(m&0xff):m;
}

/* Admission counters prove the differential run is not vacuous. */
static unsigned fuzz_admitted[16];

static void fuzz_note(unsigned family, int admitted) {
  assert(family<AIR_ARRAY_COUNT(fuzz_admitted));
  fuzz_admitted[family]+=(unsigned)(admitted!=0);
}

static int fuzz_icmp(AirCc cc, uint64_t x, uint64_t y) {
  switch (cc) {
  case AIR_CC_EQ: return x==y;
  case AIR_CC_NE: return x!=y;
  default: assert(!"only equality is admitted here"); return 0;
  }
}

/* 1. Generated proof fragments against their own identities. */
static void fuzz_mask_proofs(unsigned width, unsigned rounds) {
  const uint64_t all=width_mask(width);
  for (unsigned round=0;round<rounds;round++) {
    AirCc cc=(fuzz_next()&1)?AIR_CC_EQ:AIR_CC_NE;
    unsigned count=(unsigned)(fuzz_next()%width);
    uint64_t mask=fuzz_mask(width), literal=fuzz_mask(width)&mask;

    uint64_t adjusted=0;
    uint64_t key=fuzz_mask(width);
    if (air_local_xor_literal_compare(width,cc,key,literal,&adjusted)) {
      fuzz_note(0,1);
      assert(adjusted==((key^literal)&all));
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(fuzz_icmp(cc,(x^key)&all,literal)==
               fuzz_icmp(cc,x,adjusted));
      }
    }

    uint64_t lm=fuzz_mask(width), lv=fuzz_mask(width);
    uint64_t rm=fuzz_mask(width), rv=fuzz_mask(width), mask_out=0, expect=0;
    if (air_local_merge_mask_equalities(width,lm,lv,rm,rv,&mask_out,&expect)) {
      fuzz_note(1,1);
      assert(mask_out==(lm|rm) && expect==(lv|rv));
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        int old=((x&lm)==lv)&&((x&rm)==rv);
        int moved=((x&mask_out)==expect);
        assert(old==moved);
      }
    }

    uint64_t keep=fuzz_mask(width), forced=fuzz_mask(width);
    if (air_local_or_covers_word(width,keep,forced)) {
      fuzz_note(2,1);
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(((x&keep)|forced)==(x|forced));
      }
    }

    lm=fuzz_mask(width); rm=fuzz_mask(width);
    uint64_t combined=0;
    if (air_local_compact_mask_union(width,lm,rm,&combined)) {
      fuzz_note(3,1);
      assert(combined==(lm|rm));
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(((x&lm)|(x&rm))==(x&combined));
      }
    }
    if (air_local_compact_mask_xor(width,lm,rm,&combined)) {
      fuzz_note(4,1);
      assert(combined==(lm^rm));
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(((x&lm)^(x&rm))==(x&combined));
      }
    }

    uint64_t shifted_mask=0, shifted_literal=0;
    if (air_local_compact_shifted_mask(width,cc,count,mask,literal,
                                       &shifted_mask,&shifted_literal)) {
      fuzz_note(5,1);
      assert(shifted_mask==(mask<<count) && shifted_literal==(literal<<count));
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(fuzz_icmp(cc,(x>>count)&mask,literal)==
               fuzz_icmp(cc,x&shifted_mask,shifted_literal));
      }
    }
    shifted_mask=0;
    if (air_local_compact_truth_shifted_mask(width,count,mask,&shifted_mask)) {
      fuzz_note(6,1);
      assert(shifted_mask==(mask<<count));
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(((((x>>count)&mask)!=0))==((x&shifted_mask)!=0));
      }
    }

    AirCc normalized=AIR_CC_UGT;
    uint64_t bit=fuzz_mask(width);
    if (fuzz_next()&1) bit=UINT64_C(1)<<(fuzz_next()%width);
    uint64_t one_literal=(fuzz_next()&1)?bit:fuzz_mask(width);
    if (air_local_one_hot_predicate(width,cc,bit,one_literal,&normalized)) {
      fuzz_note(7,1);
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        int old=cc==AIR_CC_EQ?((x&bit)==one_literal):((x&bit)!=one_literal);
        int moved=normalized==AIR_CC_EQ?((x&bit)==0):((x&bit)!=0);
        assert(old==moved);
      }
    }

    uint64_t yes=UINT64_C(1)<<(fuzz_next()%width);
    uint64_t no=UINT64_C(1)<<(fuzz_next()%width);
    unsigned yes_count=0, no_count=0;
    if (air_local_selected_power_shifts(width,yes,no,&yes_count,&no_count)) {
      fuzz_note(8,1);
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        for (unsigned pick=0;pick<2;pick++) {
          uint64_t divisor=pick?yes:no;
          unsigned shift=pick?yes_count:no_count;
          assert((x/divisor)==(x>>shift));
        }
      }
    }

    /* Truth-only and select/compare canonicalization. */
    uint64_t neg_adjusted=0;
    if (air_local_negate_literal_compare(width,cc,literal,&neg_adjusted)) {
      fuzz_note(9,1);
      assert(neg_adjusted==((UINT64_C(0)-literal)&all));
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width), neg=(UINT64_C(0)-x)&all;
        assert(fuzz_icmp(cc,neg,literal)==fuzz_icmp(cc,x,neg_adjusted));
      }
    }
    uint64_t all_bits=0;
    if (air_local_not_zero_compare(width,cc,0,&all_bits)) {
      fuzz_note(10,1);
      assert(all_bits==all);
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(fuzz_icmp(cc,~x&all,0)==fuzz_icmp(cc,x,all_bits));
      }
    }
    AirCc bool_cc=(fuzz_next()&1)?AIR_CC_EQ:AIR_CC_NE;
    uint64_t bool_lit=(fuzz_next()&1)?1:fuzz_mask(width);
    if (air_local_boolean_one_predicate(width,bool_cc,bool_lit)) {
      fuzz_note(11,1);
      assert(bool_cc==AIR_CC_EQ && bool_lit==1);
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_next()&1;
        assert((x==1)==x);
      }
    }
    if (air_local_select_zero_one(width,0,1)) {
      fuzz_note(12,1);
      for (unsigned j=0;j<8;j++) {
        uint64_t c=fuzz_word(width);
        assert((c?0:1)==!c);
      }
    }
    AirCc select_cc=AIR_CC_UGT;
    if (air_local_select_one_zero(width,1,0,&select_cc)) {
      fuzz_note(13,1);
      assert(select_cc==AIR_CC_NE);
      for (unsigned j=0;j<8;j++) {
        uint64_t c=fuzz_word(width);
        assert((c?1:0)==(c!=0));
      }
    }
    if (air_local_boolean_xor_mask(width,1)) {
      fuzz_note(14,1);
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_next()&1;
        assert((x^1)==!x);
      }
    }
    if (air_local_mask_one_nonzero_predicate(width,AIR_CC_NE,1)) {
      fuzz_note(15,1);
      for (unsigned j=0;j<8;j++) {
        uint64_t x=fuzz_word(width);
        assert(((x&1)!=0)==(x&1));
      }
    }
  }
}

/* Ordinary C evaluation of the original expression DAG. */
static FUZZ_REFERENCE_O0 uint64_t reference_expr(const AirValue *v, unsigned nv,
                                                 const uint64_t *args) {
  uint64_t word[64];
  assert(nv<=AIR_ARRAY_COUNT(word));
  for (unsigned i=0;i<nv;i++) {
    switch (v[i].op) {
    case AIR_ARG: word[i]=args[v[i].imm]; break;
    case AIR_IMM: word[i]=v[i].imm; break;
    case AIR_AND: word[i]=word[v[i].a]&word[v[i].b]; break;
    case AIR_OR:  word[i]=word[v[i].a]|word[v[i].b]; break;
    case AIR_XOR: word[i]=word[v[i].a]^word[v[i].b]; break;
    case AIR_ADD: word[i]=word[v[i].a]+word[v[i].b]; break;
    case AIR_MUL: word[i]=word[v[i].a]*word[v[i].b]; break;
    case AIR_SUB: word[i]=word[v[i].a]-word[v[i].b]; break;
    case AIR_SHR: word[i]=word[v[i].a]>>(word[v[i].b]&63); break;
    case AIR_SHL: word[i]=word[v[i].a]<<(word[v[i].b]&63); break;
    case AIR_BNOT: word[i]=~word[v[i].a]; break;
    case AIR_NEG: word[i]=(uint64_t)(0-word[v[i].a]); break;
    case AIR_ZERO: word[i]=!word[v[i].a]; break;
    case AIR_ICMP: word[i]=air_fold_icmp((AirCc)v[i].aux,word[v[i].a],word[v[i].b]); break;
    case AIR_SELECT: word[i]=word[v[i].a]?word[v[i].b]:word[v[i].c]; break;
    default: assert(!"generated expression used an unwritten opcode"); word[i]=0; break;
    }
  }
  return word[nv-1];
}

/* 2. The real combiner on a random 64-bit DAG. Returns the edit count. */
static unsigned fuzz_combiner_64(unsigned rounds) {
  static const AirOp ops[]={AIR_AND,AIR_OR,AIR_XOR,AIR_ADD,AIR_SUB,
                            AIR_SHR,AIR_SHL,AIR_BNOT};
  unsigned edits=0;
  for (unsigned round=0;round<rounds;round++) {
    enum { NV=12, ARGC=4 };
    AirValue v[NV]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_ARG,.type=AIR_U64,.imm=2},
      {.op=AIR_ARG,.type=AIR_U64,.imm=3},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=63},
      {.op=AIR_IMM,.type=AIR_U64,.imm=7},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0}
    };
    for (unsigned i=8;i<NV;) {
      unsigned a=(unsigned)(fuzz_next()%i), b=(unsigned)(fuzz_next()%i);
      unsigned room=NV-i, pick=fuzz_next()%13;
      if (pick==0 && room>=2) { /* x & ~x */
        v[i]=(AirValue){.op=AIR_BNOT,.type=AIR_U64,.a=a};
        v[i+1]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=i};
        i+=2;
      } else if (pick==1 && room>=2) { /* x | (x & y) */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=b};
        v[i+1]=(AirValue){.op=AIR_OR,.type=AIR_U64,.a=a,.b=i};
        i+=2;
      } else if (pick==2 && room>=2) { /* (x ^ y) ^ y */
        v[i]=(AirValue){.op=AIR_XOR,.type=AIR_U64,.a=a,.b=b};
        v[i+1]=(AirValue){.op=AIR_XOR,.type=AIR_U64,.a=i,.b=b};
        i+=2;
      } else if (pick==3 && room>=3) { /* (x | y) ^ (x & y) */
        v[i]=(AirValue){.op=AIR_OR,.type=AIR_U64,.a=a,.b=b};
        v[i+1]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=b};
        v[i+2]=(AirValue){.op=AIR_XOR,.type=AIR_U64,.a=i,.b=i+1};
        i+=3;
      } else if (pick==4 && room>=3) { /* truth t and its inverse t ^ 1 */
        v[i]=(AirValue){.op=AIR_ICMP,.type=AIR_U64,.a=a,.b=b,.aux=AIR_CC_EQ};
        v[i+1]=(AirValue){.op=AIR_XOR,.type=AIR_U64,.a=i,.b=4};
        v[i+2]=(AirValue){.op=AIR_XOR,.type=AIR_U64,.a=i,.b=i+1};
        i+=3;
      } else if (pick==5 && room>=3) { /* (x & 1) * (x == y): 0/1 product */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_ICMP,.type=AIR_U64,.a=a,.b=b,.aux=AIR_CC_EQ};
        v[i+2]=(AirValue){.op=AIR_MUL,.type=AIR_U64,.a=i,.b=i+1};
        i+=3;
      } else if (pick==6 && room>=2) { /* (x & 1) == 1: zero-one compare */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_ICMP,.type=AIR_U64,.a=i,.b=4,.aux=AIR_CC_EQ};
        i+=2;
      } else if (pick==7 && room>=3) { /* (z + 1) == 2: add-one compare */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=i,.b=4};
        v[i+2]=(AirValue){.op=AIR_ICMP,.type=AIR_U64,.a=i+1,.b=4,.aux=AIR_CC_NE};
        i+=3;
      } else if (pick==8 && room>=4) { /* (z1 + z2) - z1*z2: or-sum */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_ICMP,.type=AIR_U64,.a=a,.b=b,.aux=AIR_CC_EQ};
        v[i+2]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=i,.b=i+1};
        v[i+3]=(AirValue){.op=AIR_MUL,.type=AIR_U64,.a=i,.b=i+1};
        i+=4;
      } else if (pick==9 && room>=2) { /* select(z, 1, 0) */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_SELECT,.type=AIR_U64,.a=i,.b=4,.c=7};
        i+=2;
      } else if (pick==10 && room>=2) { /* z ^ 1 */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_XOR,.type=AIR_U64,.a=i,.b=4};
        i+=2;
      } else if (pick==11 && room>=2) { /* 1 - z */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_SUB,.type=AIR_U64,.a=4,.b=i};
        i+=2;
      } else if (pick==12 && room>=2) { /* z | 1 */
        v[i]=(AirValue){.op=AIR_AND,.type=AIR_U64,.a=a,.b=4};
        v[i+1]=(AirValue){.op=AIR_OR,.type=AIR_U64,.a=i,.b=4};
        i+=2;
      } else {
        AirOp op=ops[fuzz_next()%AIR_ARRAY_COUNT(ops)];
        unsigned c;
        if (op==AIR_SHR || op==AIR_SHL) c=(fuzz_next()&1)?4:5;
        else if (op==AIR_BNOT) c=0;
        else c=(unsigned)(fuzz_next()%i);
        v[i]=(AirValue){.op=op,.type=AIR_U64,.a=a,.b=c};
        i++;
      }
    }
    AirBlock b={.end=NV,.exit=AIR_RET,.result=NV-1};
    uint8_t param_f64[ARGC]={0};
    AirFunction f={.v=v,.nv=NV,.vcap=NV,.block=&b,.nb=1,.bcap=1,
                   .argc=ARGC,.param_f64=param_f64};
    assert(air_valid(&f));
    AirValue original[NV];
    memcpy(original,v,sizeof v);
    int refs[NV+1];
    AirLocalUses local={.user=refs,.start=0,.end=NV};
    unsigned source[NV];
    for (unsigned i=0;i<NV;i++) source[i]=i;
    for (unsigned i=0;i<NV;i++) {
      AirValue *value=&f.v[i];
      if (value->op==AIR_SELECT ||
          (air_mode_arity(value->op, value->aux)==2 &&
           air_local_candidate(value->op,f.v[value->a].op,f.v[value->b].op)))
        source[i]=air_local_combine(&f,&b,&local,i);
      edits+=source[i]!=i;
    }
    b.result=source[b.result];
    assert(air_valid(&f));
    AirBlock old_block={.end=NV,.exit=AIR_RET,.result=NV-1};
    AirFunction old_f={.v=original,.nv=NV,.vcap=NV,.block=&old_block,.nb=1,.bcap=1,
                       .argc=ARGC,.param_f64=param_f64};
    for (unsigned j=0;j<32;j++) {
      uint64_t args[ARGC];
      for (unsigned k=0;k<ARGC;k++) args[k]=fuzz_next();
      uint64_t want=reference_expr(original,NV,args);
      uint64_t old=123, moved=456;
      assert(air_interpret_scalar(&old_f,args,ARGC,1000,&old)==AIR_INTERPRET_OK);
      assert(air_interpret_scalar(&f,args,ARGC,1000,&moved)==AIR_INTERPRET_OK);
      assert(old==want && moved==want);
    }
  }
  return edits;
}

int main(void) {
  static const unsigned widths[]={8,16,32,64};
  for (unsigned i=0;i<AIR_ARRAY_COUNT(widths);i++)
    fuzz_mask_proofs(widths[i],2000);
  for (unsigned family=0;family<AIR_ARRAY_COUNT(fuzz_admitted);family++)
    assert(fuzz_admitted[family] && "a proof family never admitted in the fuzz");
  assert(fuzz_combiner_64(400) && "the combiner never edited a fuzz DAG");
  return 0;
}
