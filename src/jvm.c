#include "air/jvm.h"
#include "air/sort.h"
#include "private.h"
#include <stdio.h>
#include <string.h>

/* Classfile version 49: the JVM infers verifier types at joins, so no
 * StackMapTable is needed. Scalar methods have no external dependencies
 * beyond Java 8; native operations use the explicit Unsafe runtime profile.
 * The JVM operand stack is empty at each AIR block boundary. Variables occupy
 * stable slots. A single-use SSA result can feed the next operation directly;
 * remaining temporaries reuse a fresh local area in each block. */
enum {
  J_LONG = 'J', J_FLOAT = 'F', J_DOUBLE = 'D', J_VOID = 'V',
  NOP = 0x00, ICONST_M1 = 0x02, ICONST_0 = 0x03, LCONST_0 = 0x09,
  FCONST_0 = 0x0b, DCONST_0 = 0x0e, BIPUSH = 0x10, SIPUSH = 0x11,
  LDC_W = 0x13, LDC2_W = 0x14, LLOAD = 0x16, FLOAD = 0x17, DLOAD = 0x18,
  LSTORE = 0x37, FSTORE = 0x38, DSTORE = 0x39, LASTORE = 0x50,
  POP = 0x57, POP2 = 0x58, DUP = 0x59, DUP2 = 0x5c,
  LADD = 0x61, FADD = 0x62, DADD = 0x63, LSUB = 0x65, DSUB = 0x67, LMUL = 0x69,
  LDIV = 0x6d, LREM = 0x71, LNEG = 0x75, FNEG = 0x76, DNEG = 0x77,
  LSHL = 0x79, LSHR = 0x7b, LUSHR = 0x7d, LAND = 0x7f, LOR = 0x81,
  LXOR = 0x83, I2L = 0x85, L2I = 0x88, L2F = 0x89, L2D = 0x8a,
  F2L = 0x8c, F2D = 0x8d, D2L = 0x8f, D2F = 0x90, I2B = 0x91,
  I2S = 0x93, LCMP = 0x94, FCMPL = 0x95, FCMPG = 0x96,
  DCMPL = 0x97, DCMPG = 0x98, IFEQ = 0x99, IFNE = 0x9a, IFLT = 0x9b,
  IFGE = 0x9c, IFGT = 0x9d, IFLE = 0x9e, GOTO = 0xa7,
  IRETURN = 0xac, LRETURN = 0xad, FRETURN = 0xae, DRETURN = 0xaf, RETURN = 0xb1,
  GETSTATIC = 0xb2, PUTSTATIC = 0xb3, INVOKESPECIAL = 0xb7,
  INVOKESTATIC = 0xb8, NEW = 0xbb, NEWARRAY = 0xbc, ATHROW = 0xbf, WIDE = 0xc4, GOTO_W = 0xc8
};

typedef struct {
  uint8_t *p;
  size_t n, cap, limit;
  int bad;
} Bytes;

static void append(Bytes *b, const void *p, size_t n) {
  if (b->bad || n > b->limit - b->n) { b->bad = 1; return; }
  if (n > b->cap - b->n) {
    size_t cap = b->cap > b->limit/2 ? b->limit : b->cap ? 2*b->cap : 256;
    if (cap < b->n+n) cap = b->n+n;
    if (cap > b->limit) cap = b->limit;
    void *q = realloc(b->p, cap);
    if (!q) { b->bad = 1; return; }
    b->p = q; b->cap = cap;
  }
  if (n) memcpy(b->p+b->n,p,n);
  b->n += n;
}
static void u1(Bytes *b, unsigned v) { uint8_t p = (uint8_t)v; append(b,&p,1); }
static void u2(Bytes *b, unsigned v) {
  uint8_t p[] = {(uint8_t)(v>>8),(uint8_t)v}; append(b,p,sizeof p);
}
static void u4(Bytes *b, uint32_t v) { u2(b,v>>16); u2(b,v); }
static unsigned kind(AirType t) { return t==AIR_F32 ? J_FLOAT : t==AIR_F64 ? J_DOUBLE : J_LONG; }

typedef enum { DIVU, REMU, CMPU, SQRT, ABSF, ABSD, F_FROM_BITS, D_FROM_BITS,
               F_BITS, D_BITS, TRAP_INIT, DIV_INIT,
               LOAD_I8, LOAD_U8, LOAD_I16, LOAD_U16, LOAD_I32, LOAD_U32, LOAD_64,
               LOAD_F32, LOAD_F64, STORE_8, STORE_16, STORE_32, STORE_64, STORE_F32, STORE_F64,
               FRAME_ALLOC, FRAME_FREE, ALIGNED_LOAD_64, ALIGNED_STORE_64,
               NON_NULL_ADDRESS, MEM_COPY, MEM_SET, MEM_CMP, VEC_MEM,
               MEM_BITOP, FRAME_BITOP, FRAME_FAIL, NATIVE_CALL, MANAGED_CALL,
               SEGMENT_LOAD, MODULE_BLOB, PACK_FRAME_ARGS,
               FRAME_WORD_RAW, FRAME_WORD_STORE_RAW, FRAME_WORD_EXTRACT, FRAME_WORD_MERGE,
               HELPER_COUNT } Helper;
static const struct { const char *owner, *name, *desc; } helpers[] = {
  [DIVU]={"java/lang/Long","divideUnsigned","(JJ)J"},
  [REMU]={"java/lang/Long","remainderUnsigned","(JJ)J"},
  [CMPU]={"java/lang/Long","compareUnsigned","(JJ)I"},
  [SQRT]={"java/lang/Math","sqrt","(D)D"},
  [ABSF]={"java/lang/Math","abs","(F)F"}, [ABSD]={"java/lang/Math","abs","(D)D"},
  [F_FROM_BITS]={"java/lang/Float","intBitsToFloat","(I)F"},
  [D_FROM_BITS]={"java/lang/Double","longBitsToDouble","(J)D"},
  [F_BITS]={"java/lang/Float","floatToRawIntBits","(F)I"},
  [D_BITS]={"java/lang/Double","doubleToRawLongBits","(D)J"},
  [TRAP_INIT]={"java/lang/IllegalStateException","<init>","()V"},
  [DIV_INIT]={"java/lang/ArithmeticException","<init>","()V"},
  [MODULE_BLOB]={"air/runtime/ModuleBlobs","address","(Ljava/lang/Class;ILjava/lang/String;I)J"},
  [SEGMENT_LOAD]={"air/runtime/TaskContext","load","(IJ)J"},
  [LOAD_I8]={"air/runtime/NativeMemory","loadI8","(J)J"},
  [LOAD_U8]={"air/runtime/NativeMemory","loadU8","(J)J"},
  [LOAD_I16]={"air/runtime/NativeMemory","loadI16","(J)J"},
  [LOAD_U16]={"air/runtime/NativeMemory","loadU16","(J)J"},
  [LOAD_I32]={"air/runtime/NativeMemory","loadI32","(J)J"},
  [LOAD_U32]={"air/runtime/NativeMemory","loadU32","(J)J"},
  [LOAD_64]={"air/runtime/NativeMemory","load64","(J)J"},
  [LOAD_F32]={"air/runtime/NativeMemory","loadF32","(J)F"},
  [LOAD_F64]={"air/runtime/NativeMemory","loadF64","(J)D"},
  [STORE_8]={"air/runtime/NativeMemory","store8","(JJ)V"},
  [STORE_16]={"air/runtime/NativeMemory","store16","(JJ)V"},
  [STORE_32]={"air/runtime/NativeMemory","store32","(JJ)V"},
  [STORE_64]={"air/runtime/NativeMemory","store64","(JJ)V"},
  [STORE_F32]={"air/runtime/NativeMemory","storeF32","(JF)V"},
  [STORE_F64]={"air/runtime/NativeMemory","storeF64","(JD)V"},
  [FRAME_WORD_RAW]={"air/runtime/NativeMemory","frameWordRaw","(J)J"},
  [FRAME_WORD_STORE_RAW]={"air/runtime/NativeMemory","storeFrameWordRaw","(JJ)V"},
  [FRAME_WORD_EXTRACT]={"air/runtime/NativeMemory","frameWordExtract","(JII)J"},
  [FRAME_WORD_MERGE]={"air/runtime/NativeMemory","frameWordMerge","(JJII)J"},
  [ALIGNED_LOAD_64]={"air/runtime/NativeMemory","loadAligned64","(J)J"},
  [ALIGNED_STORE_64]={"air/runtime/NativeMemory","storeAligned64","(JJ)V"},
  [FRAME_ALLOC]={"air/runtime/NativeMemory","allocateFrame","(JJ)J"},
  [FRAME_FREE]={"air/runtime/NativeMemory","freeFrame","(J)V"},
  [NON_NULL_ADDRESS]={"air/runtime/NativeMemory","nonNullAddress","(J)J"},
  [MEM_COPY]={"air/runtime/NativeMemory","copySmall","(JJI)V"},
  [MEM_SET]={"air/runtime/NativeMemory","setSmall","(JII)V"},
  [MEM_CMP]={"air/runtime/NativeMemory","compareSmall","(JJI)J"},
  [VEC_MEM]={"air/runtime/NativeMemory","vectorBits","(JJJI)J"},
  [MEM_BITOP]={"air/runtime/NativeMemory","bitOp","(JJI)J"},
  [FRAME_BITOP]={"air/runtime/NativeMemory","bitOpFrame","(JJIJJ)J"},
  [PACK_FRAME_ARGS]={"air/runtime/NativeMemory","copyFrameArgs","(JJJJ)[J"},
  [FRAME_FAIL]={"java/lang/IndexOutOfBoundsException","<init>","()V"},
  [NATIVE_CALL]={"air/runtime/NativeCalls","invoke","(J[JLjava/lang/String;)J"},
  [MANAGED_CALL]={"air/runtime/NativeCalls","invokeManaged","(J[JLjava/lang/String;)J"}
};
typedef struct { unsigned pos, block, cc, removed; } Fixup;
typedef struct {
  unsigned name, sig, ref, arg_slots, result_kind, packed;
  uint64_t frame_borrow_args;
  char desc[259];
} MethodRef;
typedef struct { unsigned name, ref; } GlobalRef;
enum { JVM_SHADOW_WORDS=31 };
typedef struct { unsigned word,slot; } FrameWord;
typedef struct {
  Bytes cp, body;
  const char *checked_memory; /* Memory helper owner, NULL for ordinary classes. */
  int standalone_native_memory;
  unsigned cp_count, method[HELPER_COUNT], owner[HELPER_COUNT];
  unsigned *slots, *var, *labels, args[255];
  unsigned *call_binding, *global_binding, *address_binding, *blob_binding;
  unsigned self, *blob_strings;
  const AirJvmBlob *module_blobs;
  uint8_t *symbolic_callee, *managed_call;
  const MethodRef *module_targets;
  const GlobalRef *module_globals;
  unsigned max_stack;
  unsigned scratch, maxlocals, regions, region_budget;
  uint8_t *frame_ref; /* value IDs followed by virtual variable IDs */
  FrameWord shadow[JVM_SHADOW_WORDS]; unsigned nshadow; int frame_elided;
  unsigned frame_size, frame_padding, frame_raw_slot, frame_low_slot, ret_slot;
  Fixup *fix;
  size_t nfix, fixcap;
  const AirFunction *f;
} Jvm;

/* The second slot of a Long or Double constant is unusable by definition. */
static unsigned pool(Jvm *j, unsigned tag) {
  unsigned n = (tag==5 || tag==6) ? 2 : 1, index = j->cp_count;
  if (n > 65535-index) { j->cp.bad=1; return 0; }
  j->cp_count+=n; u1(&j->cp,tag); return index;
}
static unsigned utf(Jvm *j,const char *s) {
  unsigned id=pool(j,1); size_t n=strlen(s);
  if (!n || n>65535) { j->cp.bad=1; return 0; }
  u2(&j->cp,(unsigned)n); append(&j->cp,s,n); return id;
}
static unsigned cls(Jvm *j,const char *name) {
  unsigned name_id=utf(j,name), id=pool(j,7);
  u2(&j->cp,name_id); return id;
}
enum { JVM_BLOB_MAX_SIZE = 32767, JVM_BLOB_BUDGET = 64 << 20 };
static unsigned blob_string(Jvm *j,const AirJvmBlob *blob) {
  /* Classfile UTF8 entries cannot contain raw NUL. Hex is ASCII and bit exact. */
  static const char hex[]="0123456789abcdef";
  unsigned payload=pool(j,1);
  u2(&j->cp,(unsigned)(blob->size*2));
  for (size_t i=0;i<blob->size && !j->cp.bad;i++) {
    unsigned byte=blob->bytes[i];
    u1(&j->cp,(unsigned)hex[byte>>4]);
    u1(&j->cp,(unsigned)hex[byte&15]);
  }
  unsigned str=pool(j,8);
  u2(&j->cp,payload);
  return str;
}
static unsigned member_ref(Jvm *j,unsigned tag,unsigned owner,unsigned name,unsigned desc) {
  unsigned nt=pool(j,12);
  u2(&j->cp,name); u2(&j->cp,desc);
  unsigned ref=pool(j,tag);
  u2(&j->cp,owner); u2(&j->cp,nt);
  return ref;
}
static unsigned method(Jvm *j,Helper h) {
  if (!j->method[h]) {
    const char *owner=helpers[h].owner;
    if (j->checked_memory && h>=LOAD_I8 && h<=FRAME_FREE) owner=j->checked_memory;
    j->owner[h]=cls(j,owner);
    unsigned n=utf(j,helpers[h].name), d=utf(j,helpers[h].desc);
    j->method[h]=member_ref(j,10,j->owner[h],n,d);
  }
  return j->method[h];
}
static void op(Jvm *j,unsigned byte) { u1(&j->body,byte); }
static void ins2(Jvm *j,unsigned byte,unsigned arg) { op(j,byte); u2(&j->body,arg); }
static void invoke(Jvm *j,Helper h) { ins2(j,INVOKESTATIC,method(j,h)); }
static void raise_exception(Jvm *j,Helper h) {
  unsigned init=method(j,h);
  ins2(j,NEW,j->owner[h]); op(j,DUP); ins2(j,INVOKESPECIAL,init); op(j,ATHROW);
}
static void constant(Jvm *j,unsigned k,uint64_t bits) {
  if (k==J_LONG && bits<=1) { op(j,LCONST_0+(unsigned)bits); return; }
  if (k==J_FLOAT && (bits==0 || bits==0x3f800000u || bits==0x40000000u)) {
    op(j, FCONST_0+(bits==0 ? 0 : bits==0x3f800000u ? 1 : 2)); return;
  }
  if (k==J_DOUBLE && (bits==0 || bits==UINT64_C(0x3ff0000000000000))) {
    op(j,DCONST_0+(bits!=0)); return;
  }
  if (k==J_LONG && (bits<=32767 || bits>=UINT64_MAX-32767)) {
    if (bits==UINT64_MAX || bits<=5) op(j,(ICONST_0+(unsigned)bits)&255);
    else if (bits<=127 || bits>=UINT64_MAX-127) { op(j,BIPUSH); op(j,(unsigned)bits); }
    else ins2(j,SIPUSH,(unsigned)bits);
    op(j,I2L); return;
  }
  unsigned id=pool(j,k==J_LONG?5:k==J_FLOAT?4:6);
  if (k!=J_FLOAT) u4(&j->cp,(uint32_t)(bits>>32));
  u4(&j->cp,(uint32_t)bits); ins2(j,k==J_FLOAT?LDC_W:LDC2_W,id);
}
static void local(Jvm *j,unsigned k,unsigned slot,int store) {
  unsigned byte=(k==J_LONG?LLOAD:k==J_FLOAT?FLOAD:DLOAD)+(store ? LSTORE-LLOAD:0);
  if (slot<=3) {
    unsigned short_base=k==J_LONG?0x1e:k==J_FLOAT?0x22:0x26; /* lload_0, fload_0, dload_0 */
    op(j,short_base+slot+(store?0x21:0));
  } else if (slot<=255) { op(j,byte); op(j,slot); }
  else { op(j,WIDE); ins2(j,byte,slot); }
}

#define JVM_INLINE_IMM (UINT_MAX-1)
#define JVM_INLINE_FRAME (UINT_MAX-2)
#define JVM_ON_STACK (UINT_MAX-3)
static void save_result(Jvm *j,unsigned id) {
  if (j->slots[id]!=JVM_ON_STACK) local(j,kind(j->f->v[id].type),j->slots[id],1);
}
static void get(Jvm *j,unsigned id) {
  const AirValue *v=&j->f->v[id];
  unsigned slot=j->slots[id];
  if (slot==JVM_ON_STACK) return;
  if (slot==JVM_INLINE_FRAME) {
    if (j->frame_elided) {
      op(j,LCONST_0);
    } else {
      uint64_t offset=v->imm+(unsigned)j->f->frame_size;
      local(j,J_LONG,j->frame_low_slot,0);
      if (offset) { constant(j,J_LONG,offset); op(j,LADD); }
    }
  } else if (slot==JVM_INLINE_IMM) {
    unsigned width=air_int_width(v->type);
    uint64_t bits=width && width<64 ? v->imm&((UINT64_C(1)<<width)-1) : v->imm;
    constant(j,kind(v->type),bits);
  } else local(j,kind(v->type),slot,0);
}
static void extend(Jvm *j,unsigned width,int sign) {
  if (!width || width>=64) return;
  if (!sign) { constant(j,J_LONG,(UINT64_C(1)<<width)-1); op(j,LAND); }
  else {
    op(j,L2I);
    if (width==8 || width==16) op(j,width==8?I2B:I2S);
    op(j,I2L);
  }
}
static void signed_get(Jvm *j,unsigned id) {
  get(j,id); extend(j,air_int_width(j->f->v[id].type),1);
}

/* Intra-instruction branches are short forward jumps. Reserve wide edges
 * across blocks, then compact conditional guards once layout is known. */
static unsigned jump_short(Jvm *j,unsigned byte) {
  unsigned pos=(unsigned)j->body.n; ins2(j,byte,0); return pos;
}
static void here(Jvm *j,unsigned pos) {
  unsigned off=(unsigned)j->body.n-pos;
  if (j->body.bad || off>32767 || pos+3>j->body.n) { j->body.bad=1; return; }
  j->body.p[pos+1]=(uint8_t)(off>>8); j->body.p[pos+2]=(uint8_t)off;
}
static void go_block(Jvm *j,unsigned block) {
  if (j->body.bad) return;
  if (j->nfix==j->fixcap) {
    size_t n=j->fixcap?2*j->fixcap:16;
    Fixup *p=realloc(j->fix,n*sizeof *p);
    if (!p) { j->body.bad=1; return; }
    j->fix=p; j->fixcap=n;
  }
  j->fix[j->nfix++]=(Fixup){(unsigned)j->body.n,block,0,0};
  op(j,GOTO_W); u4(&j->body,0);
}
/* ifeq/ifne, iflt/ifge, ifgt/ifle are adjacent pairs starting at 0x99. */
static unsigned inverse(unsigned cc) { return IFEQ+((cc-IFEQ)^1u); }

static void branch_if(Jvm *j,unsigned cc,unsigned block) {
  ins2(j,inverse(cc),8);
  go_block(j,block);
  if (!j->body.bad) j->fix[j->nfix-1].cc=cc;
}
static void boolean(Jvm *j,unsigned cc) {
  unsigned yes=jump_short(j,cc); op(j,LCONST_0);
  unsigned end=jump_short(j,GOTO); here(j,yes); op(j,LCONST_0+1); here(j,end);
}
static int identifier(const char *s,int internal) {
  if (!s || !*s) return 0;
  int first=1;
  for (;*s;s++) {
    unsigned char c=(unsigned char)*s;
    if (internal && c=='/' && !first) { first=1; continue; }
    if (!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'||c=='$'||
          (!first&&c>='0'&&c<='9'))) return 0;
    first=0;
  }
  return !first;
}

static void half(Jvm *j,unsigned id,int high) {
  get(j,id);
  if (high) { op(j,BIPUSH); op(j,32); op(j,LUSHR); }
  else extend(j,32,0);
}
static void high_half(Jvm *j) { op(j,BIPUSH); op(j,32); op(j,LUSHR); }

/* Unsigned high product in four 32-bit limbs, without requiring Java 9
 * Math.multiplyHigh. The cross-products are combined before they overflow. */
static void umulhi(Jvm *j,unsigned a,unsigned b) {
  half(j,a,0); half(j,b,0); op(j,LMUL); high_half(j);
  half(j,a,1); half(j,b,0); op(j,LMUL); op(j,LADD);
  local(j,J_LONG,j->scratch,1);                 /* t = x1*y0 + high(x0*y0) */
  local(j,J_LONG,j->scratch,0); extend(j,32,0);
  half(j,a,0); half(j,b,1); op(j,LMUL); op(j,LADD); high_half(j);
  local(j,J_LONG,j->scratch,0); high_half(j); op(j,LADD);
  half(j,a,1); half(j,b,1); op(j,LMUL); op(j,LADD);
}

/* Java's signed conversion is already round-to-nearest-even. When the sign
 * bit is set, halve with a sticky low bit, then multiply by two exactly. */
static void unsigned_to_float(Jvm *j,unsigned a,unsigned tk) {
  unsigned cvt=tk==J_FLOAT?L2F:L2D;
  get(j,a); op(j,LCONST_0); op(j,LCMP); unsigned small=jump_short(j,IFGE);
  get(j,a); op(j,ICONST_0+1); op(j,LUSHR);
  get(j,a); op(j,LCONST_0+1); op(j,LAND); op(j,LOR); op(j,cvt);
  op(j,tk==J_FLOAT?DUP:DUP2);
  op(j,tk==J_FLOAT?FADD:DADD);
  unsigned end=jump_short(j,GOTO); here(j,small); get(j,a); op(j,cvt); here(j,end);
}
static void as_double(Jvm *j,unsigned a) {
  get(j,a); if (kind(j->f->v[a].type)==J_FLOAT) op(j,F2D);
}
static void float_to_unsigned(Jvm *j,unsigned a) {
  as_double(j,a); op(j,DCONST_0); op(j,DCMPL);
  unsigned zero=jump_short(j,IFLT); /* includes unordered */
  as_double(j,a); constant(j,J_DOUBLE,UINT64_C(0x43e0000000000000)); /* 2^63 */
  op(j,DCMPL); unsigned small=jump_short(j,IFLT);
  as_double(j,a); constant(j,J_DOUBLE,UINT64_C(0x43e0000000000000));
  op(j,DSUB); op(j,D2L); constant(j,J_LONG,UINT64_C(1)<<63); op(j,LXOR);
  unsigned end=jump_short(j,GOTO); here(j,zero); op(j,LCONST_0);
  unsigned end2=jump_short(j,GOTO); here(j,small); as_double(j,a); op(j,D2L);
  here(j,end); here(j,end2);
}

/* Width, sign extension and carrier are known at emission time. Keep invalid
 * modes out of the bytecode rather than passing a mode to every memory call. */
static Helper memory_helper(unsigned mode,unsigned value_kind,int store) {
  if (value_kind==J_FLOAT)
    return mode==(32|4) ? (store ? STORE_F32 : LOAD_F32) : HELPER_COUNT;
  if (value_kind==J_DOUBLE)
    return mode==(32|8) ? (store ? STORE_F64 : LOAD_F64) : HELPER_COUNT;
  if (mode & ~(store ? 15u : 31u)) return HELPER_COUNT;
  switch (mode & 15u) {
  case 1: return store ? STORE_8 : (mode&16) ? LOAD_I8 : LOAD_U8;
  case 2: return store ? STORE_16 : (mode&16) ? LOAD_I16 : LOAD_U16;
  case 4: return store ? STORE_32 : (mode&16) ? LOAD_I32 : LOAD_U32;
  case 8: return store ? STORE_64 : LOAD_64;
  default: return HELPER_COUNT;
  }
}
/* Keep the signature and the FFM downcall bounded. J means a native
 * 64-bit integer carrier, not a dereferenced pointer or Java reference. The
 * Java host is responsible for registering a symbol of this exact ABI. */
enum { NATIVE_CALL_MAX_ARGS = 64 };

static int native_carrier(AirType t) {
  return air_int_width(t)==64 || air_is_float_type(t);
}

static void small_int(Jvm *j,unsigned value) {
  if (value<=5) op(j,ICONST_0+value);
  else if (value<=127) { op(j,BIPUSH); op(j,value); }
  else ins2(j,SIPUSH,value); /* caller limits to 0..255 */
}

static const char *emit_indirect_call(Jvm *j,const AirValue *v,int managed) {
  const AirFunction *f=j->f;
  const AirCall *call=&f->calls[v->aux];
  if (call->is_short || call->is_vararg || call->has_vargc_val || call->vargc_imm)
    return managed ? "JVM managed calls require a fixed indirect call" :
                     "JVM native calls require a fixed, non-short C ABI";
  if (call->nargs>NATIVE_CALL_MAX_ARGS)
    return managed ? "JVM managed call exceeds 64 arguments" : "JVM native call exceeds 64 arguments";
  if (air_int_width(f->v[v->a].type)!=64 || j->slots[v->a]==UINT_MAX)
    return managed ? "JVM managed call target must be an available 64-bit integer" :
                     "JVM native call target must be an available 64-bit integer";
  if (!native_carrier(v->type) || !!call->ret_f64!=air_is_float_type(v->type))
    return managed ? "invalid JVM managed call result carrier" : "invalid JVM native call result carrier";

  /* air_valid has checked that target/arg indices refer to earlier values
   * inside this block; reject result-less operands in addition. */
  char signature[NATIVE_CALL_MAX_ARGS+3];
  for (unsigned n=0;n<call->nargs;n++) {
    const AirCallArg *arg=&f->call_args[call->arg_start+n];
    AirType t=f->v[arg->val].type;
    if (!native_carrier(t) || !!arg->is_f64!=air_is_float_type(t) ||
        j->slots[arg->val]==UINT_MAX)
      return managed ? "invalid JVM managed call argument carrier" : "invalid JVM native call argument carrier";
    signature[n]=(char)kind(t);
  }
  signature[call->nargs]=':';
  signature[call->nargs+1]=(char)kind(v->type);
  signature[call->nargs+2]=0;

  get(j,v->a);
  small_int(j,call->nargs); op(j,NEWARRAY); op(j,11); /* T_LONG */
  for (unsigned n=0;n<call->nargs;n++) {
    unsigned src=f->call_args[call->arg_start+n].val;
    op(j,DUP); small_int(j,n); get(j,src);
    if (signature[n]==J_FLOAT) { invoke(j,F_BITS); op(j,I2L); extend(j,32,0); }
    else if (signature[n]==J_DOUBLE) invoke(j,D_BITS);
    op(j,LASTORE);
  }
  unsigned utf_id=utf(j,signature), string_id=pool(j,8); /* CONSTANT_String */
  u2(&j->cp,utf_id); ins2(j,LDC_W,string_id);
  invoke(j,managed?MANAGED_CALL:NATIVE_CALL);
  if (v->type==AIR_F32) { op(j,L2I); invoke(j,F_FROM_BITS); }
  else if (v->type==AIR_F64) invoke(j,D_FROM_BITS);
  return NULL;
}
static int symbolic_addr(AirOp op) { return op==AIR_DATA_ADDR || op==AIR_SHORT_ADDR; }

static const char *emit_module_call(Jvm *j,const AirValue *v,unsigned binding) {
  const AirFunction *f=j->f;
  const AirCall *call=&f->calls[v->aux];
  const MethodRef *target=&j->module_targets[binding-1];
  // The final [J of a trusted managed import is a checked value-copy of
  // the actual HolyC (argc, argv) pair; it never exposes our private frame.
  unsigned argc=(unsigned)strlen(target->desc)-3-(target->packed?2:0);
  if (target->packed) {
    if (!call->is_vararg || call->nargs!=argc+2 || !j->frame_ref)
      return "packed JVM import requires a private argument vector";
    unsigned count=f->call_args[call->arg_start+argc].val;
    unsigned ptr=f->call_args[call->arg_start+argc+1].val;
    if ((call->has_vargc_val && call->vargc_val!=count) ||
        (!call->has_vargc_val && (f->v[count].op!=AIR_IMM ||
         f->v[count].imm!=(uint64_t)call->vargc_imm || call->vargc_imm<0 || call->vargc_imm>256)))
      return "packed JVM import count disagrees with AIR vararg metadata";
    if (f->call_args[call->arg_start+argc].is_f64 || f->call_args[call->arg_start+argc+1].is_f64 ||
        air_int_width(f->v[count].type)!=64 || air_int_width(f->v[ptr].type)!=64 ||
        j->frame_ref[count] || !j->frame_ref[ptr] || j->slots[count]==UINT_MAX || j->slots[ptr]==UINT_MAX)
      return "packed JVM import requires an integer count and a private argv address";
  } else if (call->is_vararg || call->has_vargc_val || call->vargc_imm || call->nargs!=argc)
    return "incompatible JVM module call signature";
  if (kind(v->type)!=(target->result_kind==J_VOID?J_LONG:target->result_kind) ||
      !!call->ret_f64!=air_is_float_type(v->type))
    return "incompatible JVM module call signature";
  for (unsigned n=0;n<argc;n++) {
    const AirCallArg *arg=&f->call_args[call->arg_start+n];
    AirType t=f->v[arg->val].type;
    if (kind(t)!=(unsigned)target->desc[n+1] ||
        !!arg->is_f64!=air_is_float_type(t) || j->slots[arg->val]==UINT_MAX)
      return "incompatible JVM module call argument";
    get(j,arg->val);
  }
  if (target->packed) {
    get(j,f->call_args[call->arg_start+argc].val);
    get(j,f->call_args[call->arg_start+argc+1].val);
    local(j,J_LONG,j->frame_low_slot,0);
    constant(j,J_LONG,j->frame_size);
    invoke(j,PACK_FRAME_ARGS);
    if (target->arg_slots+7>j->max_stack) j->max_stack=target->arg_slots+7;
  }
  if (target->arg_slots>j->max_stack) j->max_stack=target->arg_slots;
  ins2(j,INVOKESTATIC,target->ref);
  return NULL;
}
static int is_void_call(const Jvm *j,unsigned id) {
  unsigned binding=j->call_binding ? j->call_binding[id] : 0;
  return binding && j->module_targets[binding-1].result_kind==J_VOID;
}
static unsigned provided_address(const Jvm *j,unsigned id) {
  return j->address_binding ? j->address_binding[id] : 0;
}
static unsigned provided_blob(const Jvm *j,unsigned id) {
  return j->blob_binding ? j->blob_binding[id] : 0;
}
static void emit_blob(Jvm *j,unsigned index) {
  const AirJvmBlob *blob=&j->module_blobs[index];
  if (!j->blob_strings[index]) j->blob_strings[index]=blob_string(j,blob);
  ins2(j,LDC_W,j->self);
  constant(j,J_LONG,index);
  op(j,L2I);
  ins2(j,LDC_W,j->blob_strings[index]);
  op(j,BIPUSH); op(j,blob->alignment);
  invoke(j,MODULE_BLOB);
}
static int has_result(const Jvm *j,unsigned id) {
  AirOp op=j->f->v[id].op;
  return op!=AIR_NOP && op!=AIR_VSET && op!=AIR_STORE &&
         op!=AIR_MEMCPY_SMALL && op!=AIR_MEMSET_SMALL &&
         (!symbolic_addr(op) || provided_address(j,id) || provided_blob(j,id)) && !is_void_call(j,id);
}

/* JVM memory deliberately uses native addresses only at the last step. The
 * verifier below makes every use of a derived frame address visible, and the
 * access here checks the entire byte interval before touching memory.
 * Return true only if the interval is statically known to be in bounds. */
static int frame_access(Jvm *j,unsigned address,unsigned width) {
  if (width>j->frame_size) { raise_exception(j,FRAME_FAIL); return 0; }
  /* frame_validate has proved this address relative to the aligned frame.
   * Check the complete, non-wrapping access interval at emission time. */
  const AirValue *v=&j->f->v[address];
  if (v->op==AIR_FRAME_ADDR && v->imm+(unsigned)j->f->frame_size<=j->frame_size-width)
    return 1;
  get(j,address); local(j,J_LONG,j->frame_low_slot,0); op(j,LSUB);
  constant(j,J_LONG,j->frame_size-width);
  invoke(j,CMPU);
  unsigned ok=jump_short(j,IFLE); raise_exception(j,FRAME_FAIL); here(j,ok);
  return 0;
}
static void free_frame(Jvm *j) {
  local(j,J_LONG,j->frame_raw_slot,0); invoke(j,FRAME_FREE);
}

/* Whole-function scalar replacement for small, statically addressed words
 * of the private AIR frame. Offset is relative to frame_low, whose native
 * alignment includes frame_padding. Never move an ordinary guest address
 * into this namespace. Each shadow initially contains the original bytes. */
static int shadow_const_i64(const AirFunction *f,unsigned id,uint64_t *out,unsigned depth) {
  if (depth>=8 || id>=f->nv) return 0;
  const AirValue *v=&f->v[id];
  if (v->op==AIR_IMM) { *out=v->imm; return 1; }
  if (v->op==AIR_COPY) return shadow_const_i64(f,v->a,out,depth+1);
  if (v->op==AIR_ADD || v->op==AIR_SUB || v->op==AIR_MUL || v->op==AIR_SHL) {
    uint64_t a=0, b=0;
    if (!shadow_const_i64(f,v->a,&a,depth+1) || !shadow_const_i64(f,v->b,&b,depth+1))
      return 0;
    if (v->op==AIR_ADD) *out=a+b;
    else if (v->op==AIR_SUB) *out=a-b;
    else if (v->op==AIR_MUL) *out=a*b;
    else *out=a<<(b&63u);
    return 1;
  }
  return 0;
}

static int shadow_offset(const Jvm *j,unsigned address,uint64_t *offset) {
  const AirFunction *f=j->f;
  uint64_t delta=0;
  for (unsigned depth=0;depth<8;depth++) {
    const AirValue *v=&f->v[address];
    if (air_int_width(v->type)!=64) return 0;
    if (v->op==AIR_FRAME_ADDR) {
      *offset=v->imm+delta;
      return 1;
    }
    if (v->op==AIR_COPY) { address=v->a; continue; }
    if (v->op!=AIR_ADD && v->op!=AIR_SUB) return 0;
    unsigned src=v->a;
    uint64_t cval=0;
    if (shadow_const_i64(f,v->b,&cval,0)) {
      src=v->a;
    } else if (v->op==AIR_ADD && shadow_const_i64(f,v->a,&cval,0)) {
      src=v->b;
    } else {
      return 0;
    }
    delta+=v->op==AIR_ADD?cval:0-cval;
    address=src;
  }
  return 0;
}

static int shadow_access(const Jvm *j,unsigned address,unsigned width,unsigned *word,unsigned *at) {
  uint64_t address_offset;
  if (!width || width>8 || j->frame_size<8 || !shadow_offset(j,address,&address_offset)) return 0;
  unsigned offset=(unsigned)(address_offset&7);
  uint64_t base=(address_offset&~UINT64_C(7))+(unsigned)j->f->frame_size;
  if (base>j->frame_size-8 || offset+width>8) return 0;
  *word=(unsigned)base; *at=offset;
  return 1;
}

static unsigned shadow_find(const Jvm *j,unsigned word) {
  for (unsigned i=0;i<j->nshadow;i++) if (j->shadow[i].word==word) return i;
  return UINT_MAX;
}

static void shadow_load_native(Jvm *j,unsigned i) {
  local(j,J_LONG,j->frame_low_slot,0);
  if (j->shadow[i].word) { constant(j,J_LONG,j->shadow[i].word); op(j,LADD); }
  invoke(j,FRAME_WORD_RAW);
  local(j,J_LONG,j->shadow[i].slot,1);
}

static void shadow_store_native(Jvm *j,unsigned i) {
  local(j,J_LONG,j->frame_low_slot,0);
  if (j->shadow[i].word) { constant(j,J_LONG,j->shadow[i].word); op(j,LADD); }
  local(j,J_LONG,j->shadow[i].slot,0);
  invoke(j,FRAME_WORD_STORE_RAW);
}

static unsigned shadow_intersection(const Jvm *j,unsigned address,unsigned width) {
  if (!j->frame_ref || !j->frame_ref[address]) return 0;
  unsigned all=(1u<<j->nshadow)-1u;
  uint64_t off;
  if (!shadow_offset(j,address,&off)) return all;
  off+=(unsigned)j->f->frame_size;
  if (!width || width>j->frame_size || off>j->frame_size-width) return all;
  unsigned mask=0;
  for (unsigned i=0;i<j->nshadow;i++) {
    unsigned word=j->shadow[i].word;
    if (off<word+8 && word<off+width) mask|=1u<<i;
  }
  return mask;
}

static unsigned shadow_barrier(const Jvm *j,const AirValue *v,unsigned *writes) {
  *writes=0;
  if (!j->nshadow) return 0;
  unsigned mask=0;
  switch (v->op) {
  case AIR_LOAD: case AIR_STORE: {
    unsigned width=(unsigned)v->aux&15u,word,at;
    if (shadow_access(j,v->a,width,&word,&at) && shadow_find(j,word)!=UINT_MAX) return 0;
    mask=shadow_intersection(j,v->a,width);
    if (v->op==AIR_STORE) *writes=mask;
    return mask;
  }
  case AIR_BITOP:
    if (j->frame_ref[v->a]) mask=(1u<<j->nshadow)-1u;
    if (v->aux>>1) *writes=mask;
    return mask;
  case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL:
  case AIR_MEMCMP_SMALL: case AIR_V128_BIN_MEM: {
    int arity=air_arity(v->op);
    unsigned width=v->op==AIR_V128_BIN_MEM?16:(unsigned)v->imm;
    unsigned args[]={v->a,v->b,v->c};
    for (int i=0;i<arity;i++) {
      unsigned m=shadow_intersection(j,args[i],width);
      mask|=m;
      if (!i && v->op!=AIR_MEMCMP_SMALL) *writes=m;
    }
    return mask;
  }
  case AIR_CALL: {
    const AirCall *call=&j->f->calls[v->aux];
    for (unsigned i=0;i<call->nargs;i++)
      if (j->frame_ref[j->f->call_args[call->arg_start+i].val]) {
        /* Borrow annotations prove nonescape, not a fixed byte count or
         * a readonly call. Materialize all shadows for this unknown alias. */
        *writes=(1u<<j->nshadow)-1u;
        return *writes;
      }
    return 0;
  }
  default: return 0;
  }
}

static void shadow_memory(Jvm *j,const AirValue *v,unsigned id,unsigned i,unsigned at) {
  int store=v->op==AIR_STORE;
  unsigned type=kind(store?j->f->v[v->b].type:v->type),mode=(unsigned)v->aux,width=mode&15u;
  unsigned slot=j->shadow[i].slot;
  if (!store || width<8) local(j,J_LONG,slot,0);
  if (!store) {
    if (width<8) { small_int(j,at); small_int(j,mode&31u); invoke(j,FRAME_WORD_EXTRACT); }
    if (type==J_FLOAT) { op(j,L2I); invoke(j,F_FROM_BITS); }
    if (type==J_DOUBLE) invoke(j,D_FROM_BITS);
    extend(j,air_int_width(v->type),0);
    save_result(j,id);
  } else {
    get(j,v->b);
    if (type==J_FLOAT) { invoke(j,F_BITS); op(j,I2L); }
    if (type==J_DOUBLE) invoke(j,D_BITS);
    if (width<8) { small_int(j,at); small_int(j,width); invoke(j,FRAME_WORD_MERGE); }
    local(j,J_LONG,slot,1);
  }
}

static unsigned shadow_def(const Jvm *j,const AirValue *v) {
  unsigned word,at;
  if (!j->nshadow || v->op!=AIR_STORE ||
      !shadow_access(j,v->a,(unsigned)v->aux&15u,&word,&at)) return 0;
  unsigned i=shadow_find(j,word);
  return i==UINT_MAX ? 0 : 1u<<i;
}

static int shadow_edge(unsigned *in,unsigned to,unsigned mask) {
  unsigned old=in[to];
  in[to]|=mask;
  return in[to]!=old;
}

/* Track words that may differ from the physical frame. A single uniform
 * writeback at a barrier is enough at a merge: all incoming paths keep
 * their exact current bits in their JVM local, clean or dirty. */
static void shadow_flow(const Jvm *j,unsigned *in) {
  const AirFunction *f=j->f;
  unsigned all=(1u<<j->nshadow)-1u;
  for (unsigned pass=0;pass<32;pass++) {
    int changed=0;
    for (unsigned k=0;k<f->nb;k++) {
      const AirBlock *b=&f->block[k];
      unsigned dirty=in[k];
      for (unsigned i=b->start;i<b->end;i++) {
        unsigned writes;
        dirty&=~shadow_barrier(j,&f->v[i],&writes);
        dirty|=shadow_def(j,&f->v[i]);
      }
      switch (b->exit) {
      case AIR_SWITCH: {
        const AirSwitch *sw=&f->switches[b->target];
        changed|=shadow_edge(in,sw->default_block,dirty);
        for (unsigned i=0;i<sw->count;i++)
          changed|=shadow_edge(in,f->switch_cases[sw->start+i].block,dirty);
        break;
      }
      case AIR_JNZ:
        changed|=shadow_edge(in,k+1,dirty);
        /* fall through */
      case AIR_JMP: changed|=shadow_edge(in,b->target,dirty); break;
      case AIR_NEXT: changed|=shadow_edge(in,k+1,dirty); break;
      default: break;
      }
    }
    if (!changed) return;
  }
  for (unsigned k=0;k<f->nb;k++) in[k]=all;
}

static void shadow_select_words(Jvm *j) {
  const AirFunction *f=j->f;
  enum { SHADOW_CANDIDATES = 64 };
  struct Score { unsigned word, n, reads, writes; } scores[SHADOW_CANDIDATES];
  unsigned count=0;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    int store=v->op==AIR_STORE;
    if (!store && v->op!=AIR_LOAD) continue;
    unsigned word,at,mode=(unsigned)v->aux;
    if (!shadow_access(j,v->a,mode&15u,&word,&at) ||
        memory_helper(mode,kind(store?f->v[v->b].type:v->type),store)==HELPER_COUNT) continue;
    unsigned k;
    for (k=0;k<count;k++) if (scores[k].word==word) break;
    if (k==count) {
      if (count==SHADOW_CANDIDATES) continue;
      scores[count++]=(struct Score){.word=word};
    }
    scores[k].n++;
    if (store) scores[k].writes++; else scores[k].reads++;
  }
  /* Pick up to JVM_SHADOW_WORDS hottest words (all of them if count <= JVM_SHADOW_WORDS). */
  for (unsigned i=0;i<count;i++) {
    unsigned best=i;
    for (unsigned k=i+1;k<count;k++)
      if (scores[k].n>scores[best].n) best=k;
    if (best!=i) { struct Score t=scores[i]; scores[i]=scores[best]; scores[best]=t; }
  }
  j->nshadow=0;
  for (unsigned i=0;i<count && j->nshadow<JVM_SHADOW_WORDS;i++) {
    j->shadow[j->nshadow++]=(FrameWord){scores[i].word,0};
  }
}

static int shadow_can_elide_frame(const Jvm *j) {
  const AirFunction *f=j->f;
  if (!j->nshadow || !j->frame_ref) return 0;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    switch (v->op) {
    case AIR_LOAD: case AIR_STORE: {
      if (v->op==AIR_STORE && j->frame_ref[v->b]) return 0;
      if (!j->frame_ref[v->a]) break;
      unsigned word,at;
      if (!shadow_access(j,v->a,(unsigned)v->aux&15u,&word,&at) ||
          shadow_find(j,word)==UINT_MAX) return 0;
      break;
    }
    case AIR_BITOP:
      if (j->frame_ref[v->a]) return 0;
      break;
    case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL:
    case AIR_MEMCMP_SMALL: case AIR_V128_BIN_MEM: {
      int arity=air_arity(v->op);
      unsigned args[]={v->a,v->b,v->c};
      for (int k=0;k<arity;k++) if (j->frame_ref[args[k]]) return 0;
      break;
    }
    case AIR_CALL: {
      const AirCall *call=&f->calls[v->aux];
      for (unsigned k=0;k<call->nargs;k++)
        if (j->frame_ref[f->call_args[call->arg_start+k].val]) return 0;
      break;
    }
    case AIR_VSET:
      if (j->frame_ref[v->a]) return 0;
      break;
    case AIR_SELECT:
      if (j->frame_ref[v->b] || j->frame_ref[v->c]) return 0;
      break;
    case AIR_FRAME_ADDR: case AIR_ADD: case AIR_SUB: case AIR_COPY:
      break;
    default: {
      int arity=air_arity(v->op);
      unsigned args[]={v->a,v->b,v->c};
      for (int k=0;k<arity;k++) if (j->frame_ref[args[k]]) return 0;
      break;
    }
    }
  }
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if ((b->exit==AIR_RET || b->exit==AIR_JNZ || b->exit==AIR_SWITCH) &&
        b->result!=UINT_MAX && b->result<f->nv && j->frame_ref[b->result]) return 0;
  }
  return 1;
}

static const char *emit_value(Jvm *j,const AirValue *v,unsigned id,unsigned *branch_cc) {
  const AirFunction *f=j->f;
  unsigned a=v->a,b=v->b,c=v->c,tk=kind(v->type);
  int arity=air_arity(v->op);
  unsigned ak=arity>=1?kind(f->v[a].type):0, bk=arity>=2?kind(f->v[b].type):0;
  static const char mismatch[]="inconsistent JVM operand or result type";
  if (symbolic_addr(v->op)) {
    unsigned provider=provided_address(j,id);
    unsigned blob=provided_blob(j,id);
    if (provider || blob) {
      if (blob) emit_blob(j,blob-1);
      else ins2(j,INVOKESTATIC,j->module_targets[provider-1].ref);
      if (v->imm) { constant(j,J_LONG,v->imm); op(j,LADD); }
      save_result(j,id);
    }
    return NULL; /* Address providers materialize a value; other symbols don't. */
  }
  unsigned global=j->global_binding && arity>=1 ? j->global_binding[a] : 0;
  if (global && (v->op==AIR_LOAD || v->op==AIR_STORE)) {
    unsigned ref=j->module_globals[global-1].ref;
    if (v->op==AIR_STORE) {
      if (j->slots[b]==UINT_MAX) return "JVM global store operand has no value";
      get(j,b); ins2(j,PUTSTATIC,ref);
      return NULL;
    }
    ins2(j,GETSTATIC,ref); save_result(j,id);
    return NULL;
  }
  if ((arity>=1 && j->slots[a]==UINT_MAX) || (arity>=2 && j->slots[b]==UINT_MAX) ||
      (arity>=3 && j->slots[c]==UINT_MAX)) return "JVM operand has no value";
  /* Input ranges are checked by air_valid before reaching here. */
  static const uint8_t intop[AIR_OP_COUNT]={
    [AIR_ADD]=LADD,[AIR_SUB]=LSUB,[AIR_MUL]=LMUL,[AIR_AND]=LAND,
    [AIR_OR]=LOR,[AIR_XOR]=LXOR,[AIR_SHL]=LSHL,[AIR_SHR]=LUSHR,[AIR_SAR]=LSHR
  };
  if (intop[v->op]) {
    if (ak!=J_LONG || bk!=J_LONG || tk!=J_LONG) return mismatch;
    if (v->op==AIR_SAR) signed_get(j,a); else get(j,a);
    if (v->op==AIR_SHL || v->op==AIR_SHR || v->op==AIR_SAR) {
      /* Long shifts consume an int and mask the distance to six bits. */
      if (j->slots[b]==JVM_INLINE_IMM) small_int(j,(unsigned)f->v[b].imm&63u);
      else { get(j,b); op(j,L2I); }
    } else get(j,b);
    op(j,intop[v->op]);
  } else switch (v->op) {
  case AIR_NOP: return NULL;
  case AIR_ARG: local(j,tk,j->args[v->imm],0); break;
  case AIR_SEG_LOAD:
    if ((unsigned)v->aux>1 || air_int_width(v->type)!=64)
      return "invalid JVM segment selector or result type";
    small_int(j,(unsigned)v->aux); constant(j,J_LONG,v->imm); invoke(j,SEGMENT_LOAD);
    break;
  case AIR_IMM: constant(j,tk,v->imm); break;
  case AIR_VGET:
    if (kind(f->vars[v->imm].type)!=tk) return mismatch;
    local(j,tk,j->var[v->imm],0); break;
  case AIR_VSET: {
    AirType vt=f->vars[v->imm].type;
    if (kind(vt)!=ak) return mismatch;
    if (j->var[v->imm]!=UINT_MAX) {
      get(j,a); extend(j,air_int_width(vt),0); local(j,ak,j->var[v->imm],1);
    }
    return NULL;
  }
  case AIR_COPY:
    if (ak!=tk) return mismatch;
    get(j,a);
    if (air_int_signed(f->v[a].type) && air_int_width(v->type)>air_int_width(f->v[a].type))
      extend(j,air_int_width(f->v[a].type),1);
    break;
  case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
    if (ak!=J_LONG || tk!=J_LONG) return mismatch;
    get(j,a);
    if (v->op==AIR_ZERO) {
      op(j,LCONST_0); op(j,LCMP);
      if (branch_cc) { *branch_cc=IFEQ; return NULL; }
      boolean(j,IFEQ);
    } else if (v->op==AIR_NEG) op(j,LNEG);
    else if (v->op==AIR_BNOT) { constant(j,J_LONG,UINT64_MAX); op(j,LXOR); }
    else {
      if (v->aux!=1 && v->aux!=2 && v->aux!=4) return "invalid JVM integer extension width";
      extend(j,(unsigned)v->aux*8,v->op==AIR_SEXT);
    }
    break;
  case AIR_UDIV: case AIR_UMOD: case AIR_SDIV: case AIR_SMOD: case AIR_UMULHI:
    if (ak!=J_LONG || bk!=J_LONG || tk!=J_LONG) return mismatch;
    if (v->op==AIR_UMULHI) { umulhi(j,a,b); break; }
    if (v->op==AIR_UDIV || v->op==AIR_UMOD) {
      get(j,a); get(j,b); invoke(j,v->op==AIR_UDIV?DIVU:REMU);
    } else {
      /* Match trapping WebAssembly sdiv for the one overflowing i64 pair.
       * ldiv itself wraps; narrow inputs are already widened and cannot
       * overflow ldiv. lrem produces the required zero for MIN % -1. */
      if (v->op==AIR_SDIV && (air_int_width(f->v[a].type)==64 || f->v[a].type==AIR_BOOL)) {
        get(j,a); constant(j,J_LONG,UINT64_C(1)<<63); op(j,LCMP);
        unsigned ok1=jump_short(j,IFNE);
        signed_get(j,b); constant(j,J_LONG,UINT64_MAX); op(j,LCMP);
        unsigned ok2=jump_short(j,IFNE);
        raise_exception(j,DIV_INIT); here(j,ok1); here(j,ok2);
      }
      signed_get(j,a); signed_get(j,b); op(j,v->op==AIR_SDIV?LDIV:LREM);
    }
    break;
  case AIR_ICMP: case AIR_FCMP: {
    static const uint8_t cmp[]={IFEQ,IFNE,IFLT,IFLE,IFGT,IFGE,IFLT,IFLE,IFGT,IFGE};
    if (tk!=J_LONG || ak!=bk || (v->op==AIR_ICMP)!=(ak==J_LONG)) return mismatch;
    if (v->op==AIR_ICMP) {
      int sign=v->aux>=AIR_CC_SLT && v->aux<=AIR_CC_SGE;
      if (sign) { signed_get(j,a); signed_get(j,b); } else { get(j,a); get(j,b); }
      if (v->aux>=AIR_CC_ULT) invoke(j,CMPU); else op(j,LCMP);
    } else {
      int g=v->aux==AIR_CC_SLT || v->aux==AIR_CC_SLE; /* unordered is false */
      get(j,a); get(j,b); op(j,ak==J_FLOAT?(g?FCMPG:FCMPL):(g?DCMPG:DCMPL));
    }
    if (branch_cc) { *branch_cc=cmp[v->aux]; return NULL; }
    boolean(j,cmp[v->aux]); break;
  }
  case AIR_SELECT: {
    if (ak!=J_LONG || bk!=tk || kind(f->v[c].type)!=tk) return mismatch;
    get(j,a); op(j,LCONST_0); op(j,LCMP); unsigned no=jump_short(j,IFEQ);
    get(j,b); unsigned end=jump_short(j,GOTO); here(j,no); get(j,c); here(j,end);
    break;
  }
  case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    if (tk==J_LONG || ak!=tk || bk!=tk) return mismatch;
    get(j,a); get(j,b); op(j,(tk==J_FLOAT?FADD:DADD)+4*(v->op-AIR_FADD)); break;
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT:
    if (tk==J_LONG || ak!=tk) return mismatch;
    get(j,a);
    if (v->op==AIR_FNEG) op(j,tk==J_FLOAT?FNEG:DNEG);
    else if (v->op==AIR_FABS) invoke(j,tk==J_FLOAT?ABSF:ABSD);
    else { if (tk==J_FLOAT) op(j,F2D); invoke(j,SQRT); if (tk==J_FLOAT) op(j,D2F); }
    break;
  case AIR_FCONVERT:
    if (ak==tk || ak==J_LONG || tk==J_LONG) return mismatch;
    get(j,a); op(j,tk==J_FLOAT?D2F:F2D); break;
  case AIR_I2F: case AIR_U2F:
    if (ak!=J_LONG || tk==J_LONG) return mismatch;
    if (v->op==AIR_I2F) { signed_get(j,a); op(j,tk==J_FLOAT?L2F:L2D); }
    else unsigned_to_float(j,a,tk);
    break;
  case AIR_F2I: case AIR_F2U:
    if (ak==J_LONG || tk!=J_LONG) return mismatch;
    if (v->op==AIR_F2I) { get(j,a); op(j,ak==J_FLOAT?F2L:D2L); }
    else float_to_unsigned(j,a);
    break;
  case AIR_FRAME_ADDR:
    if (j->frame_elided) {
      op(j,LCONST_0);
    } else {
      local(j,J_LONG,j->frame_low_slot,0);
      constant(j,J_LONG,v->imm+(unsigned)f->frame_size);
      op(j,LADD);
    }
    break;
  case AIR_CALL: {
    unsigned binding=j->call_binding ? j->call_binding[id] : 0;
    int managed=j->managed_call && j->managed_call[id];
    const char *why=binding ? emit_module_call(j,v,binding) : emit_indirect_call(j,v,managed);
    if (why || is_void_call(j,id)) return why;
    break;
  }
  case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL:
  case AIR_MEMCMP_SMALL: case AIR_V128_BIN_MEM: {
    int vec=v->op==AIR_V128_BIN_MEM, fill=v->op==AIR_MEMSET_SMALL;
    if (!vec && (!v->imm || v->imm>128)) return "invalid JVM small memory size";
    if (fill && (unsigned)v->aux>255) return "invalid JVM small memory fill byte";
    if (v->op==AIR_MEMCMP_SMALL && tk!=J_LONG) return mismatch;
    unsigned width=vec ? 16 : (unsigned)v->imm, addr[]={a,b,c};
    for (int n=0;n<arity;n++) {
      if (air_int_width(f->v[addr[n]].type)!=64)
        return "JVM native memory address must be a 64-bit integer";
      if (j->frame_ref && j->frame_ref[addr[n]]) frame_access(j,addr[n],width);
    }
    for (int n=0;n<arity;n++) get(j,addr[n]);
    if (fill) small_int(j,(unsigned)v->aux);
    small_int(j,vec ? (unsigned)v->aux : width);
    invoke(j,vec ? VEC_MEM : fill ? MEM_SET : v->op==AIR_MEMCMP_SMALL ? MEM_CMP : MEM_COPY);
    if (fill || v->op==AIR_MEMCPY_SMALL) return NULL;
    break;
  }
  case AIR_BITOP:
    if (air_int_width(f->v[a].type)!=64 || air_int_width(f->v[b].type)!=64 || tk!=J_LONG ||
        (unsigned)v->aux>7)
      return "invalid JVM bit operation mode or operand type";
    get(j,a); get(j,b); small_int(j,(unsigned)v->aux);
    if (j->frame_ref && j->frame_ref[a]) {
      local(j,J_LONG,j->frame_low_slot,0);
      constant(j,J_LONG,j->frame_size);
      invoke(j,FRAME_BITOP);
    } else invoke(j,MEM_BITOP);
    break;
  case AIR_LOAD: case AIR_STORE: {
    int store=v->op==AIR_STORE;
    unsigned mode=(unsigned)v->aux;
    if (air_int_width(f->v[a].type)!=64)
      return "JVM native memory address must be a 64-bit integer";
    Helper helper=memory_helper(mode,store?bk:tk,store);
    if (helper==HELPER_COUNT)
      return "invalid JVM native memory width, flags, or value type";
    if (j->nshadow) {
      unsigned word,at;
      if (shadow_access(j,a,mode&15,&word,&at)) {
        unsigned i=shadow_find(j,word);
        if (i!=UINT_MAX) { shadow_memory(j,v,id,i,at); return NULL; }
      }
    }
    if (j->frame_ref && j->frame_ref[a]) {
      int fixed=frame_access(j,a,mode&15);
      /* frame_padding + f->frame_size is a multiple of 16. The immediate
       * therefore decides alignment. Never change a checked owner's ABI. */
      if (fixed && !j->checked_memory && !(f->v[a].imm&7) &&
          (helper==LOAD_64 || helper==STORE_64))
        helper=store ? ALIGNED_STORE_64 : ALIGNED_LOAD_64;
    }
    get(j,a);
    /* Standalone jvm-unsafe owns its native-pointer diagnostic. Modules
     * depend only on the typed memory ABI, which embeddings may rebind. */
    if (j->standalone_native_memory && (!j->frame_ref || !j->frame_ref[a]))
      invoke(j,NON_NULL_ADDRESS);
    if (store) get(j,b);
    invoke(j,helper);
    if (store) return NULL;
    break;
  }
  case AIR_BITCAST_I2F:
    if (ak!=J_LONG || tk==J_LONG) return mismatch;
    get(j,a); if (tk==J_FLOAT) op(j,L2I); invoke(j,tk==J_FLOAT?F_FROM_BITS:D_FROM_BITS); break;
  case AIR_BITCAST_F2I:
    if (ak==J_LONG || tk!=J_LONG) return mismatch;
    get(j,a); invoke(j,ak==J_FLOAT?F_BITS:D_BITS);
    if (ak==J_FLOAT) { op(j,I2L); extend(j,32,0); }
    break;
  default: return "JVM does not support this AIR operation";
  }
  extend(j,air_int_width(v->type),0);
  save_result(j,id);
  return NULL;
}

static unsigned return_op(unsigned rt) {
  return rt==J_VOID?RETURN:rt==J_LONG?LRETURN:rt==J_FLOAT?FRETURN:DRETURN;
}
/* Find a tail like (predicate != 0) == 0 used only by JNZ. Each step
 * consumes the preceding result once. Only skip operations known to emit
 * no code. A live VSET, another use or any instruction gap stops fusion.
 * Invert the branch, not the floating compare: unordered stays unordered. */
static unsigned branch_predicate(const Jvm *j,const AirBlock *b,int *negated) {
  const AirFunction *f=j->f;
  if (b->exit!=AIR_JNZ) return UINT_MAX;
  unsigned id=b->result, first=UINT_MAX;
  int flip=0;
  for (unsigned i=b->end;i>b->start;) {
    const AirValue *v=&f->v[--i];
    if (v->op==AIR_IMM || v->op==AIR_NOP) continue;
    /* Frontends may flush dead virtual variables before the exit. Preserve
     * the operand and type checks even when no JVM local backs the slot. */
    if (v->op==AIR_VSET && j->var[v->imm]==UINT_MAX && has_result(j,v->a) &&
        kind(f->v[v->a].type)==kind(f->vars[v->imm].type)) continue;
    if (i!=id || kind(v->type)!=J_LONG ||
        (v->op!=AIR_ICMP && v->op!=AIR_FCMP && v->op!=AIR_ZERO)) break;
    first=i; *negated=flip;
    if (v->op==AIR_ZERO) { id=v->a; flip^=1; }
    else if (v->op==AIR_ICMP && (v->aux==AIR_CC_EQ || v->aux==AIR_CC_NE)) {
      const AirValue *a=&f->v[v->a], *r=&f->v[v->b];
      if (r->op==AIR_IMM && !r->imm && kind(r->type)==J_LONG) id=v->a;
      else if (a->op==AIR_IMM && !a->imm && kind(a->type)==J_LONG) id=v->b;
      else break;
      flip^=v->aux==AIR_CC_EQ;
    } else break;
  }
  return first;
}

static const char *emit_exit(Jvm *j,const AirBlock *b,unsigned rt,unsigned cc) {
  const AirFunction *f=j->f;
  int returns_void=b->exit==AIR_RET && rt==J_VOID;
  if (!cc && !returns_void && air_exit_has_value(b->exit) && j->slots[b->result]==UINT_MAX)
    return "JVM block result has no value";
  switch (b->exit) {
  case AIR_NEXT: return NULL;
  case AIR_JMP: go_block(j,b->target); return NULL;
  case AIR_JNZ:
    if (kind(f->v[b->result].type)!=J_LONG) return "JVM branch needs an integer condition";
    if (!cc) { get(j,b->result); op(j,LCONST_0); op(j,LCMP); cc=IFNE; }
    branch_if(j,cc,b->target); return NULL;
  case AIR_RET: {
    if (!returns_void) {
      AirType t=f->v[b->result].type;
      get(j,b->result);
      if (air_int_signed(t)) extend(j,air_int_width(t),1);
    }
    if (j->frame_ref && !j->frame_elided) {
      if (!returns_void) local(j,rt,j->ret_slot,1);
      go_block(j,f->nb); /* common epilogue, outside the protected body */
    } else op(j,return_op(rt));
    return NULL;
  }
  case AIR_TRAP: raise_exception(j,TRAP_INIT); return NULL;
  case AIR_SWITCH: {
    const AirSwitch *sw=&f->switches[b->target];
    for (unsigned i=0;i<sw->count;i++) {
      const AirSwitchCase *c=&f->switch_cases[sw->start+i];
      get(j,b->result); constant(j,J_LONG,c->key); op(j,LCMP);
      if (!c->span) { ins2(j,IFNE,8); go_block(j,c->block); }
      else {
        unsigned miss=jump_short(j,IFLT);
        get(j,b->result); constant(j,J_LONG,c->key+c->span); op(j,LCMP);
        ins2(j,IFGT,8); go_block(j,c->block); here(j,miss);
      }
    }
    go_block(j,sw->default_block); return NULL;
  }
  default: return "JVM does not support indirect jumps";
  }
}
static const char *unsupported(AirOp x,int native_memory,int module) {
  if ((unsigned)x<=AIR_VSET || (x>=AIR_ZERO && x<=AIR_BITCAST_F2I) || x==AIR_FCONVERT ||
      (native_memory && (x==AIR_LOAD || x==AIR_STORE || x==AIR_FRAME_ADDR || x==AIR_CALL ||
                         x==AIR_MEMCPY_SMALL || x==AIR_MEMSET_SMALL ||
                         x==AIR_MEMCMP_SMALL || x==AIR_V128_BIN_MEM || x==AIR_SEG_LOAD ||
                         x==AIR_BITOP)) ||
      (module && (x==AIR_CALL || x==AIR_LOAD || x==AIR_STORE || symbolic_addr(x))))
    return NULL;
  switch (x) {
#define AIR_OPCODE(symbol,name) case symbol: return "JVM does not support AIR " #name;
#include "air/opcodes.def"
#undef AIR_OPCODE
  default: return "invalid AIR opcode";
  }
}

typedef struct { unsigned dst, next; } FrameEdge;

static uint64_t align_to(uint64_t n, unsigned align) {
  return (n + align - 1u) & ~(uint64_t)(align - 1u);
}
static void frame_edge(unsigned *head,FrameEdge *edge,unsigned *count,unsigned src,unsigned dst) {
  edge[*count]=(FrameEdge){dst,head[src]};
  head[src]=(*count)++;
}

/* Block-local SSA means all ordinary dataflow goes forward, but VGET/VSET
 * form cycles through virtual variables. A linear worklist finds every
 * potentially frame-derived value regardless of block order. Each such value
 * is then restricted to 64-bit pointer arithmetic, homogeneous selects, a
 * dedicated virtual slot or a checked memory address. In particular a frame
 * pointer cannot be stored even into a frame (that would require tracking
 * address aliases), or returned as an integer, or mixed with a native pointer. */
static const char *frame_validate(Jvm *j,unsigned *line) {
  const AirFunction *f=j->f;
  enum { FRAME_LIMIT = 1024*1024 };
  static const char escape[]="unsupported JVM frame address use or escape";
  if (f->frame_size<0 || f->neg_span<0 || f->extra_frame<0)
    return "invalid JVM private frame size";
  unsigned lower=(unsigned)f->frame_size;
  unsigned frame_align = 16;
  {
    AirAbiProfile abi;
    if (air_abi_resolve_for_function(f, &abi) &&
        abi.stack_align >= 8 && abi.stack_align <= 256)
      frame_align = abi.stack_align;
  }
  uint64_t upper=align_to((uint64_t)f->neg_span+16, frame_align)+align_to((uint64_t)f->extra_frame, frame_align);
  if (align_to(lower, frame_align)+upper+15>FRAME_LIMIT) return "oversized JVM private frame";
  j->frame_padding=(unsigned)align_to(lower, frame_align)-lower;
  j->frame_size=lower+(unsigned)upper;
  unsigned n=f->nv+f->nvars, added=0, done=0, count=0;
  unsigned *head=malloc((size_t)n*sizeof *head), *queue=malloc((size_t)n*sizeof *queue);
  FrameEdge *edge=malloc((size_t)2*f->nv*sizeof *edge);
  j->frame_ref=calloc(n,1);
  if (!head || !queue || !edge || !j->frame_ref) {
    free(head); free(queue); free(edge);
    return "cannot allocate JVM frame address analysis";
  }
  for (unsigned i=0;i<n;i++) head[i]=UINT_MAX;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    switch (v->op) {
    case AIR_FRAME_ADDR: queue[added++]=i; j->frame_ref[i]=1; break;
    case AIR_ADD: case AIR_SUB:
      frame_edge(head,edge,&count,v->b,i); /* fall through */
    case AIR_COPY: case AIR_V128_BIN_MEM: /* vector returns its destination */
      frame_edge(head,edge,&count,v->a,i); break;
    case AIR_SELECT:
      frame_edge(head,edge,&count,v->b,i);
      frame_edge(head,edge,&count,v->c,i); break;
    case AIR_VGET:
      frame_edge(head,edge,&count,f->nv+(unsigned)v->imm,i); break;
    case AIR_VSET:
      frame_edge(head,edge,&count,v->a,f->nv+(unsigned)v->imm); break;
    default: break;
    }
  }
  while (done<added) for (unsigned q=head[queue[done++]];q!=UINT_MAX;q=edge[q].next) {
    unsigned dst=edge[q].dst;
    if (!j->frame_ref[dst]) { j->frame_ref[dst]=1; queue[added++]=dst; }
  }
  free(head); free(queue); free(edge);

  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    int arity=air_arity(v->op);
    int ap=arity>=1 && j->frame_ref[v->a], bp=arity>=2 && j->frame_ref[v->b],
        cp=arity>=3 && j->frame_ref[v->c], own=j->frame_ref[i];
    *line=(unsigned)v->line;
    if (v->op==AIR_FRAME_ADDR &&
        (v->aux || v->imm+lower>j->frame_size))
      return "JVM frame address is outside the private frame or is not lowered";
    if (own && air_int_width(v->type)!=64) return escape;
    if (v->op==AIR_VSET && j->frame_ref[f->nv+v->imm]) {
      if (!ap || air_int_width(f->vars[v->imm].type)!=64) return escape;
      continue;
    }
    if (v->op==AIR_CALL) {
      /* AIR's dynamic call operands are stored outside its ordinary arity. */
      const AirCall *call=&f->calls[v->aux];
      if (!call->is_short && j->frame_ref[v->a]) return escape;
      const MethodRef *target=j->call_binding && j->call_binding[i]
          ? &j->module_targets[j->call_binding[i]-1] : NULL;
      for (unsigned n=0;n<call->nargs;n++) {
        if (!j->frame_ref[f->call_args[call->arg_start+n].val]) continue;
        if (target && n+1==call->nargs && call->is_vararg && target->packed) continue;
        if (target && n<64 && (target->frame_borrow_args&(UINT64_C(1)<<n))) continue;
        return escape;
      }
    }
    if (!ap && !bp && !cp) continue;
    switch (v->op) {
    case AIR_COPY: case AIR_ADD: if (!ap || !bp) continue; break;
    case AIR_SUB: if (ap && !bp) continue; break;
    case AIR_SELECT: if (!ap && bp && cp) continue; break;
    case AIR_LOAD: case AIR_STORE: case AIR_BITOP: if (ap && !bp) continue; break;
    case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL:
    case AIR_MEMCMP_SMALL: case AIR_V128_BIN_MEM: continue; /* every operand is a checked address */
    default: break;
    }
    return escape;
  }
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if (air_exit_has_value(b->exit) && j->frame_ref[b->result]) {
      *line=(unsigned)b->line; return escape;
    }
  }
  return NULL;
}

static const char *validate_function(const AirFunction *f,int native_memory,int module,int checked,unsigned *line) {
  if (!f || !f->block || (!f->v && f->nv) || (!f->vars && f->nvars) ||
      (!f->param_f64 && f->argc) || (!f->calls && f->ncalls) || (!f->call_args && f->ncall_args))
    return "invalid JVM compile inputs";
  {
    AirAbiProfile abi;
    if (air_abi_resolve_for_function(f, &abi)) {
      const char *why_abi = air_abi_stack_machine_reject(&abi);
      if (why_abi) return why_abi;
    }
  }
  if (f->nv>AIR_MAX_VALUES || !f->nb || f->nb>AIR_MAX_BLOCKS ||
      f->nvars>65535 || f->argc>255)
    return "AIR function exceeds JVM limits";
  int has_context=0;
  for (unsigned i=0;i<f->nv;i++) {
    /* Module mode already permits scalar loads/stores and explicit calls.
     * Frame addresses are the only extra opcode required for checked code.
     * Do not enable native-only helpers (atomics, segment loads, vectors). */
    if (air_mem_is_volatile(&f->v[i]) || air_mem_has_unknown_mode(&f->v[i])) {
      *line=(unsigned)f->v[i].line;
      return "unsupported AIR memory mode on JVM";
    }
    if (checked && f->v[i].op==AIR_FRAME_ADDR) continue;
    if (f->v[i].op==AIR_SEG_LOAD) has_context=1;
    const char *why=unsupported(f->v[i].op,native_memory,module);
    if (why) { *line=(unsigned)f->v[i].line; return why; }
  }
  /* Native frontends can reserve registers for segment loads. A reservation
   * alone is inert on the JVM; pin reads/writes/addresses remain unsupported. */
  if (f->is_vararg || f->nasms || f->npins<0 || f->npins>32 ||
      (f->npins && !has_context) || f->bc_fail_fn)
    return "JVM does not support native ABI, varargs, asm or bounds callbacks";
  /* JVM image producers (e.g. HCRT) carry reserved negative short_data_idx
   * pseudo calls that their class emitter consumes via method->addresses, not
   * via the data table. JVM codegen never indexes short_data_idx directly. */
  if (!air_valid_jvm_image(f)) return "invalid AIR function for JVM";
  return NULL;
}

static const char *signature(const AirJvmMethod *method,MethodRef *m,unsigned *line) {
  const AirFunction *f=method->function;
  unsigned rt=0;
  char *desc=m->desc;
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    if (v->op!=AIR_ARG) continue;
    unsigned t=kind(v->type),a=(unsigned)v->imm+1;
    if ((desc[a] && (unsigned)desc[a]!=t) || ((t!=J_LONG)!=!!f->param_f64[a-1])) {
      *line=(unsigned)v->line; return "inconsistent JVM argument type";
    }
    desc[a]=(char)t;
  }
  desc[0]='(';
  for (unsigned i=0;i<f->argc;i++) {
    if (!desc[i+1] && f->param_f64[i]) return "unused floating JVM argument lacks a type";
    if (!desc[i+1]) desc[i+1]=J_LONG;
    m->arg_slots+=desc[i+1]==J_FLOAT?1:2;
  }
  if (m->arg_slots>255) return "JVM method exceeds 255 argument slots";
  for (unsigned k=0;k<f->nb;k++) if (f->block[k].exit==AIR_RET) {
    const AirBlock *b=&f->block[k]; unsigned t=kind(f->v[b->result].type);
    if ((rt && rt!=t) || ((t!=J_LONG)!=!!f->ret_f64)) {
      *line=(unsigned)b->line; return "inconsistent JVM return type";
    }
    rt=t;
  }
  if (method->returns_void) {
    if (f->ret_f64) return "void JVM method must use integer AIR return placeholders";
    rt=J_VOID;
  }
  if (!rt && f->ret_f64) return "floating JVM result lacks a typed return";
  if (!rt) rt=J_LONG; /* throw-only or infinite-loop function */
  m->result_kind=rt;
  desc[f->argc+1]=')'; desc[f->argc+2]=(char)rt; desc[f->argc+3]=0;
  return NULL;
}

static int import_signature(const char *desc,MethodRef *target) {
  if (!desc || *desc!='(') return 0;
  size_t end=1;
  for (;desc[end]!=')';end++) {
    unsigned kind=(unsigned)desc[end];
    if (kind=='[' && desc[end+1]=='J' && desc[end+2]==')') {
      target->packed=1; ++end;
      if (++target->arg_slots>255) return 0;
      continue;
    }
    if (kind!=J_LONG && kind!=J_FLOAT && kind!=J_DOUBLE) return 0;
    target->arg_slots+=kind==J_FLOAT?1:2;
    if (target->arg_slots>255) return 0;
  }
  unsigned rt=(unsigned)desc[end+1];
  if ((rt!=J_VOID && rt!=J_LONG && rt!=J_FLOAT && rt!=J_DOUBLE) || desc[end+2])
    return 0;
  if (end+3>sizeof target->desc) return 0;
  target->result_kind=rt;
  memcpy(target->desc,desc,end+3);
  return 1;
}

static int bound_symbol(const AirValue *v) {
  return symbolic_addr(v->op) && v->imm==0 && air_int_width(v->type)==64;
}
static int is_symbol(const Jvm *j,unsigned value) {
  return j->global_binding[value] || j->symbolic_callee[value];
}
static const char *bind_method(Jvm *j,const AirJvmMethod *m,size_t nmethods,size_t nimports,
                               size_t nglobals,size_t nblobs,int native_memory,unsigned *line) {
  const AirFunction *f=m->function;
  for(unsigned i=0;i<f->nv;i++)if(f->v[i].op==AIR_C_REG_GUARD||air_is_f80_semantic(f->v[i].op)||air_is_i128_semantic(f->v[i].op))return "semantic C register guard, F80 or i128 requires typed LLVM lowering";
  static const char escape[]="unsupported JVM module symbol use or escape";
  static const char void_use[]="JVM void call result is used as a value";
  if ((!m->calls && m->ncalls) || m->ncalls>f->nv ||
      (!m->globals && m->nglobals) || m->nglobals>f->nv ||
      (!m->addresses && m->naddresses) || m->naddresses>f->nv ||
      (!m->blobs && m->nblobs) || m->nblobs>f->nv ||
      (!m->managed_calls && m->nmanaged_calls) || m->nmanaged_calls>f->nv)
    return "invalid JVM module binding arrays";
  if (m->naddresses && !native_memory)
    return "JVM module address providers require native-memory opt-in";
  if (m->nblobs && !native_memory)
    return "JVM module blobs require native-memory opt-in";
  size_t n=f->nv ? f->nv : 1;
  j->call_binding=calloc(n,sizeof *j->call_binding);
  j->global_binding=calloc(n,sizeof *j->global_binding);
  j->symbolic_callee=calloc(n,1);
  if (m->naddresses) j->address_binding=calloc(n,sizeof *j->address_binding);
  if (m->nblobs) j->blob_binding=calloc(n,sizeof *j->blob_binding);
  if (m->nmanaged_calls) j->managed_call=calloc(n,1);
  if ((m->nblobs && !j->blob_binding) || !j->call_binding || !j->global_binding || !j->symbolic_callee ||
      (m->nmanaged_calls && !j->managed_call) ||
      (m->naddresses && !j->address_binding))
    return "cannot allocate JVM module binding maps";
  for (size_t i=0;i<m->nglobals;i++) {
    AirJvmBinding b=m->globals[i];
    if (b.value>=f->nv || b.index>=nglobals) return "invalid JVM global binding index";
    *line=(unsigned)f->v[b.value].line;
    if (j->global_binding[b.value] || !bound_symbol(&f->v[b.value]))
      return "invalid or duplicate JVM global binding";
    j->global_binding[b.value]=b.index+1;
  }
  for (size_t i=0;i<m->naddresses;i++) {
    AirJvmBinding b=m->addresses[i];
    if (b.value>=f->nv || b.index>=nimports) return "invalid JVM address provider binding index";
    const AirValue *v=&f->v[b.value]; *line=(unsigned)v->line;
    unsigned target=(unsigned)nmethods+b.index;
    if (!symbolic_addr(v->op) || air_int_width(v->type)!=64 ||
        (v->op==AIR_SHORT_ADDR && v->imm))
      return "invalid JVM address provider value";
    if (j->address_binding[b.value] || j->global_binding[b.value])
      return "duplicate or conflicting JVM address provider binding";
    if (strcmp(j->module_targets[target].desc,"()J"))
      return "JVM address provider must have descriptor ()J";
    j->address_binding[b.value]=target+1;
  }
  for (size_t i=0;i<m->nblobs;i++) {
    AirJvmBinding b=m->blobs[i];
    if (b.value>=f->nv || b.index>=nblobs) return "invalid JVM module blob binding index";
    const AirValue *v=&f->v[b.value]; *line=(unsigned)v->line;
    if (v->op!=AIR_DATA_ADDR || air_int_width(v->type)!=64 ||
        v->imm>=j->module_blobs[b.index].size)
      return "invalid JVM module blob address";
    if (provided_blob(j,b.value) || provided_address(j,b.value) || j->global_binding[b.value])
      return "duplicate or conflicting JVM module blob binding";
    j->blob_binding[b.value]=b.index+1;
  }
  for (size_t i=0;i<m->ncalls;i++) {
    AirJvmBinding b=m->calls[i];
    if (b.value>=f->nv || b.index>=nmethods+nimports) return "invalid JVM method binding index";
    const AirValue *v=&f->v[b.value]; *line=(unsigned)v->line;
    if (j->call_binding[b.value] || v->op!=AIR_CALL)
      return "invalid or duplicate JVM method binding";
    j->call_binding[b.value]=b.index+1;
    if (!f->calls[v->aux].is_short) {
      if (provided_address(j,v->a) || provided_blob(j,v->a)) return "JVM address provider conflicts with symbolic callee";
      if (!bound_symbol(&f->v[v->a]) || j->global_binding[v->a]) return "invalid JVM symbolic callee";
      j->symbolic_callee[v->a]=1;
    }
  }
  for (size_t i=0;i<m->nmanaged_calls;i++) {
    unsigned id=m->managed_calls[i];
    if (id>=f->nv) return "invalid JVM managed call value index";
    const AirValue *v=&f->v[id]; *line=(unsigned)v->line;
    if (v->op!=AIR_CALL) return "JVM managed call binding requires AIR_CALL";
    if (j->managed_call[id] || j->call_binding[id])
      return "duplicate or conflicting JVM managed call binding";
    const AirCall *call=&f->calls[v->aux];
    if (call->is_short || call->is_vararg || call->has_vargc_val || call->vargc_imm)
      return "JVM managed calls require a fixed indirect call";
    if (is_symbol(j,v->a) || provided_address(j,v->a) || provided_blob(j,v->a))
      return "JVM managed call target cannot be a symbolic or native address";
    j->managed_call[id]=1;
  }
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i]; *line=(unsigned)v->line;
    int arity=air_arity(v->op), mem=v->op==AIR_LOAD || v->op==AIR_STORE;
    if (symbolic_addr(v->op) && !is_symbol(j,i) && !provided_address(j,i) && !provided_blob(j,i))
      return "unbound JVM module address";
    if (arity>=1 && is_symbol(j,v->a) && (!mem || !j->global_binding[v->a])) return escape;
    if ((arity>=2 && is_symbol(j,v->b)) || (arity>=3 && is_symbol(j,v->c))) return escape;
    if ((arity>=1 && is_void_call(j,v->a)) || (arity>=2 && is_void_call(j,v->b)) ||
        (arity>=3 && is_void_call(j,v->c))) return void_use;
    if (mem) {
      unsigned global=j->global_binding[v->a];
      if (!global && !native_memory && !j->checked_memory) return "JVM module raw memory requires native-memory opt-in";
      if (global && (v->op==AIR_LOAD ?
          ((v->aux!=8 && v->aux!=24) || air_int_width(v->type)!=64) :
          (v->aux!=8 || air_int_width(f->v[v->b].type)!=64)))
        return "JVM module global access must use a 64-bit integer load or store";
    }
    if (v->op==AIR_CALL) {
      if (!j->call_binding[i] && (!j->managed_call || !j->managed_call[i]))
        return "unbound JVM module call";
      const AirCall *call=&f->calls[v->aux];
      for (unsigned k=0;k<call->nargs;k++) {
        unsigned arg=f->call_args[call->arg_start+k].val;
        if (is_symbol(j,arg)) return escape;
        if (is_void_call(j,arg)) return void_use;
      }
    }
  }
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    if (air_exit_has_value(b->exit)) {
      *line=(unsigned)b->line;
      if (is_symbol(j,b->result)) return escape;
      if (is_void_call(j,b->result) && !(b->exit==AIR_RET && m->returns_void))
        return void_use;
    }
  }
  *line=0;
  return NULL;
}

typedef struct { unsigned first, end, handler, type; } ExceptionEntry;

static void write_method_ex(Jvm *j,Bytes *members,unsigned access,unsigned name,unsigned sig,
                         unsigned code_attr,unsigned framed,unsigned try_start,
                         unsigned try_end,unsigned handler,
                         const ExceptionEntry *entries,unsigned count) {
  u2(members,access); u2(members,name); u2(members,sig); u2(members,1);
  u2(members,code_attr); u4(members,(uint32_t)j->body.n+12+8*(framed+count));
  u2(members,j->max_stack); u2(members,j->maxlocals); u4(members,(uint32_t)j->body.n);
  append(members,j->body.p,j->body.n);
  u2(members,framed+count);
  for (unsigned i=0;i<count;i++) {
    u2(members,entries[i].first); u2(members,entries[i].end);
    u2(members,entries[i].handler); u2(members,entries[i].type);
  }
  if (framed) {
    u2(members,try_start); u2(members,try_end); u2(members,handler); u2(members,0); /* catch all */
  }
  u2(members,0);
}

static void write_method(Jvm *j,Bytes *members,unsigned access,unsigned name,unsigned sig,
                         unsigned code_attr,unsigned framed,unsigned try_start,
                         unsigned try_end,unsigned handler) {
  write_method_ex(j,members,access,name,sig,code_attr,framed,try_start,try_end,handler,NULL,0);
}

typedef struct { unsigned last, expires; } LocalLife;

static void local_lifetimes(const AirFunction *f,LocalLife *life,unsigned *end, uint8_t *read_var) {
  for (unsigned i=0;i<f->nv;i++) {
    life[i].last=i;
    end[i]=UINT_MAX;
  }
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    for (unsigned i=b->start;i<b->end;i++) {
      const AirValue *v=&f->v[i];
      if (v->op==AIR_VGET) read_var[v->imm]=1;
      if (v->op==AIR_CALL) {
        const AirCall *call=&f->calls[v->aux];
        if (!call->is_short) life[v->a].last=i;
        for (unsigned a=0;a<call->nargs;a++)
          life[f->call_args[call->arg_start+a].val].last=i;
        if (call->has_vargc_val) life[call->vargc_val].last=i;
      } else {
        int arity=air_arity(v->op);
        if (arity>=1) life[v->a].last=i;
        if (arity>=2) life[v->b].last=i;
        if (arity>=3) life[v->c].last=i;
      }
    }
    if (air_exit_has_value(b->exit)) life[b->result].last=b->end;
    for (unsigned i=b->start;i<b->end;i++) if (life[i].last<b->end) {
      unsigned at=life[i].last;
      life[i].expires=end[at];
      end[at]=i;
    }
  }
}

static void local_aliases(const AirFunction *f,const LocalLife *life,
                          unsigned *next_set,uint8_t *alias) {
  for (unsigned i=0;i<f->nvars;i++) next_set[i]=UINT_MAX;
  for (unsigned i=f->nv;i--;) {
    const AirValue *v=&f->v[i];
    if (v->op==AIR_VSET) next_set[v->imm]=i;
    else if (v->op==AIR_VGET && life[i].last<=next_set[v->imm]) {
      AirType vt=f->vars[v->imm].type;
      /* Narrow variables are normalized when written. Loading the old
       * value as an operand of the next VSET still precedes that write. */
      alias[i]=vt==v->type || (air_int_width(v->type)==64 && kind(vt)==J_LONG);
    }
  }
}

/* Only consumers that read operand a first and exactly once. Keep checked
 * dynamic memory accesses, calls and ops with repeated reads on locals. */
static int stack_consumer(const Jvm *j,unsigned id) {
  const AirValue *next=&j->f->v[id+1];
  if (next->a!=id) return 0;
  switch (next->op) {
  case AIR_COPY: case AIR_ZERO: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_FNEG: case AIR_FABS: case AIR_FSQRT: case AIR_FCONVERT: case AIR_I2F:
  case AIR_F2I: case AIR_BITCAST_F2I: case AIR_BITCAST_I2F: return 1;
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR: case AIR_XOR:
  case AIR_SHL: case AIR_SHR: case AIR_SAR: case AIR_UDIV: case AIR_UMOD:
  case AIR_ICMP: case AIR_FCMP: case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
    return next->b!=id;
  case AIR_LOAD:
    return (!j->frame_ref || !j->frame_ref[id]) && (!j->global_binding || !j->global_binding[id]);
  default: return 0;
  }
}

static void patch_branch(Bytes *body,unsigned pos,unsigned target) {
  uint32_t delta=(uint32_t)target-(uint32_t)pos;
  for (unsigned n=0;n<4;n++) body->p[pos+1+n]=(uint8_t)(delta>>(24-8*n));
}

/* Positions and destinations here are byte offsets in the final (possibly
 * outlined) method. For an in-range conditional, keep just the direct if
 * and discard its goto_w. Shrinking other edges cannot increase a distance.
 * Leave ordinary goto_w alone: switch range guards can jump over one. */
static unsigned link_branches(Bytes *body,Fixup *fix,size_t count) {
  unsigned removed=0;
  for (size_t i=0;i<count;i++) {
    Fixup *e=&fix[i];
    int delta=(int)e->block-(int)e->pos+3;
    if (delta<-32768 || delta>32767) e->cc=0;
    e->removed=removed;
    if (e->cc) removed+=5;
  }
  unsigned at=0;
  for (size_t i=0;i<count;i++) {
    Fixup e=fix[i];
    /* Each destination moves by the number of bytes discarded before it. */
    size_t lo=0,hi=count;
    while (lo<hi) {
      size_t mid=lo+(hi-lo)/2;
      if (fix[mid].pos<e.block) lo=mid+1; else hi=mid;
    }
    unsigned dst=e.block-(lo==count?removed:fix[lo].removed);
    unsigned pos=e.pos-e.removed;
    if (e.removed) memmove(body->p+at-e.removed,body->p+at,e.pos-at);
    if (e.cc) {
      uint16_t delta=(uint16_t)(dst-(pos-3));
      body->p[pos-3]=(uint8_t)e.cc;
      body->p[pos-2]=(uint8_t)(delta>>8);
      body->p[pos-1]=(uint8_t)delta;
    } else {
      body->p[pos]=GOTO_W;
      patch_branch(body,pos,dst);
    }
    at=e.pos+5;
  }
  if (removed) memmove(body->p+at-removed,body->p+at,body->n-at);
  body->n-=removed;
  return removed;
}

typedef struct { unsigned end, first, second; } Region;
typedef struct {
  unsigned low, high;
  int in_loop;
  uint64_t use, def, live;
} Incoming;

static void incoming_edge(Incoming *in,unsigned from,unsigned to) {
  if (in[to].low>from) in[to].low=from;
  in[to].high=from; /* visited in block order */
}

/* A helper receives the original parameters and borrowed frame only. Its JVM
 * local slots are fresh, so neither its entry nor any successor may require
 * a virtual variable from another region. Solve ordinary backward liveness;
 * use the unoutlined method if the local or iteration budget runs out. */
static int region_flow(const Jvm *j,Incoming *in) {
  const AirFunction *f=j->f;
  uint8_t *bit=f->nvars ? malloc(f->nvars) : NULL;
  if (f->nvars && !bit) return 0;
  unsigned vars=0;
  for (unsigned i=0;i<f->nvars;i++) if (j->var[i]!=UINT_MAX) {
    if (vars==64) { free(bit); return 0; }
    bit[i]=(uint8_t)vars++;
  }
  for (unsigned i=0;i<f->nb;i++) in[i].low=UINT_MAX;
  for (unsigned i=0;i<f->nb;i++) {
    const AirBlock *b=&f->block[i];
    if (b->exit==AIR_JMP || b->exit==AIR_JNZ) incoming_edge(in,i,b->target);
    else if (b->exit==AIR_SWITCH) {
      /* Dispatch stays in the caller. Include all edges so no switch case
       * or default can enter the middle of an outlined region. */
      const AirSwitch *sw=&f->switches[b->target];
      incoming_edge(in,i,sw->default_block);
      for (unsigned k=0;k<sw->count;k++)
        incoming_edge(in,i,f->switch_cases[sw->start+k].block);
    }
    for (unsigned k=b->start;k<b->end;k++) {
      const AirValue *v=&f->v[k];
      if ((v->op!=AIR_VGET && v->op!=AIR_VSET) || j->var[v->imm]==UINT_MAX) continue;
      uint64_t mask=UINT64_C(1)<<bit[v->imm];
      if (v->op==AIR_VSET) in[i].def|=mask;
      else in[i].use|=mask&~in[i].def;
    }
  }
  free(bit);
  /* Preserve whole backward-edge intervals, even for overlapping loops.
   * The header itself is a legal entry, not a cut through the loop. */
  unsigned last=0;
  for (unsigned i=0;i<f->nb;i++) {
    in[i].in_loop=i!=0 && i<=last;
    if (in[i].high>last) last=in[i].high;
  }
  if (!vars) return 1;
  for (unsigned pass=0;pass<64;pass++) {
    int changed=0;
    for (unsigned i=f->nb;i--;) {
      const AirBlock *b=&f->block[i];
      uint64_t out=0;
      if (b->exit==AIR_NEXT || b->exit==AIR_JNZ) out=in[i+1].live;
      if (b->exit==AIR_JMP || b->exit==AIR_JNZ) out|=in[b->target].live;
      else if (b->exit==AIR_SWITCH) {
        const AirSwitch *sw=&f->switches[b->target];
        out=in[sw->default_block].live;
        for (unsigned k=0;k<sw->count;k++) out|=in[f->switch_cases[sw->start+k].block].live;
      }
      uint64_t live=in[i].use | (out & ~in[i].def);
      if (live!=in[i].live) { in[i].live=live; changed=1; }
    }
    if (!changed) return 1;
  }
  return 0;
}

/* AIR SSA temporaries never outlive a block. Select a whole region with
 * one entry and at most two exits, never an arbitrary byte cut. Bound the
 * search even for very large runs of empty blocks. */
static Region find_region(const Jvm *j,const Incoming *in,unsigned start) {
  const AirFunction *f=j->f;
  Region best={0};
  if (in[start].live || in[start].in_loop) return best;
  unsigned required=start;
  for (unsigned end=start+1;end<f->nb && end-start<=128;end++) {
    unsigned last=end-1;
    AirExit exit=f->block[last].exit;
    if (exit!=AIR_JMP && exit!=AIR_JNZ && exit!=AIR_NEXT) break;
    unsigned size=j->labels[end]-j->labels[start];
    if (size>7500) break;
    if (last!=start) {
      if (in[last].low<start) break;
      if (required<in[last].high) required=in[last].high;
    }
    if (size<640 || required>=end || in[end].in_loop) continue;
    unsigned a=exit==AIR_JMP?f->block[last].target:end,b=UINT_MAX;
    if (a>=start && a<end) a=UINT_MAX;
    unsigned k;
    for (k=start;k<end;k++) {
      const AirBlock *blk=&f->block[k];
      if (blk->exit==AIR_NEXT) continue;
      unsigned t=blk->target;
      if ((t>=start && t<end) || t==a || t==b) continue;
      if (a==UINT_MAX) a=t;
      else if (b==UINT_MAX) b=t;
      else break;
    }
    if (k==end && a!=UINT_MAX && !in[a].live && (b==UINT_MAX || !in[b].live))
      best=(Region){end,a,b};
  }
  return best;
}

/* HotSpot can leave methods larger than 8,000 bytes in the interpreter.
 * Keep frame lifetime and return paths in the caller. Helpers use identical
 * local indices, borrow the same frame and return an exit selector. There
 * is no recursion, argument array, secondary stack or exception translation. */
static const char *outline_framed(Jvm *j,Bytes *members,unsigned code_attr,const MethodRef *m,
                                  unsigned *try_end,unsigned *handler) {
  const AirFunction *f=j->f;
  if (j->body.n<=8000 || m->arg_slots>251 || f->nb<2) return NULL;

  Incoming *in=calloc(f->nb,sizeof *in);
  Region *plan=calloc(f->nb,sizeof *plan);
  Jvm w={.body={.limit=65535}}, h={.body={.limit=65535},
        .max_stack=j->max_stack,.maxlocals=j->maxlocals};
  w.labels=calloc(f->nb+1,sizeof *w.labels);
  const char *why=NULL;
  if (!in || !plan || !w.labels) goto done; /* optional optimization */
  if (!region_flow(j,in)) goto done;
  unsigned count=0;
  for (unsigned i=0;i<f->nb;) {
    Region r=find_region(j,in,i);
    if (!r.end) { ++i; continue; }
    plan[i]=r; ++count; i=r.end;
  }
  if (!count || count>j->region_budget || 1+count*3>65535-j->cp_count) goto done;

  char desc[259];
  memcpy(desc,m->desc,f->argc+1);
  memcpy(desc+f->argc+1,"JJ)I",5);
  unsigned sig=utf(j,desc);
  append(&w.body,j->body.p,j->labels[0]);
  size_t edge=0;
  for (unsigned i=0;i<f->nb;) {
    Region r=plan[i];
    unsigned next=r.end?r.end:i+1;
    unsigned begin=j->labels[i], end=next==f->nb?*try_end:j->labels[next];
    w.labels[i]=(unsigned)w.body.n;
    if (!r.end) {
      unsigned at=begin;
      while (edge<j->nfix && j->fix[edge].pos<end) {
        Fixup fx=j->fix[edge++];
        append(&w.body,j->body.p+at,fx.pos-at);
        go_block(&w,fx.block);
        if (!w.body.bad) w.fix[w.nfix-1].cc=fx.cc;
        at=fx.pos+5;
      }
      append(&w.body,j->body.p+at,end-at);
    } else {
      h.body.n=0;
      append(&h.body,j->body.p+begin,end-begin);
      op(&h,ICONST_0); op(&h,IRETURN);
      if (r.second!=UINT_MAX) { op(&h,ICONST_0+1); op(&h,IRETURN); }
      if (h.body.bad) { why="cannot allocate JVM outlined region"; goto done; }
      size_t first=edge;
      while (edge<j->nfix && j->fix[edge].pos<end) {
        Fixup *fx=&j->fix[edge++];
        unsigned dst=fx->block==r.first ? end : fx->block==r.second ? end+2 : j->labels[fx->block];
        fx->pos-=begin;
        fx->block=dst-begin;
      }
      if (edge>first) link_branches(&h.body,j->fix+first,edge-first);
      char name[40];
      snprintf(name,sizeof name,"-air-region-%u",j->regions++);
      unsigned id=utf(j,name), ref=member_ref(j,10,j->self,id,sig);
      write_method(&h,members,0x180a,id,sig,code_attr,0,0,0,0);
      for (unsigned a=0;a<f->argc;a++) local(&w,(unsigned)m->desc[a+1],j->args[a],0);
      local(&w,J_LONG,j->frame_raw_slot,0);
      local(&w,J_LONG,j->frame_low_slot,0);
      ins2(&w,INVOKESTATIC,ref);
      if (r.second==UINT_MAX) op(&w,POP);
      else branch_if(&w,IFNE,r.second);
      go_block(&w,r.first);
    }
    i=next;
  }
  w.labels[f->nb]=(unsigned)w.body.n;
  append(&w.body,j->body.p+*try_end,j->body.n-*try_end);
  if (w.body.bad || j->cp.bad || members->bad) { why="JVM outlined method exceeds classfile limits"; goto done; }
  for (size_t i=0;i<w.nfix;i++) w.fix[i].block=w.labels[w.fix[i].block];
  unsigned end=w.labels[f->nb]-link_branches(&w.body,w.fix,w.nfix);
  *handler=end+(*handler-*try_end);
  *try_end=end;
  j->nfix=0; /* The wrapper and its regions have all been linked. */
  j->region_budget-=count;
  if (j->max_stack<m->arg_slots+4) j->max_stack=m->arg_slots+4;
  free(j->body.p); j->body=w.body; w.body.p=NULL;
done:
  free(w.labels); free(w.fix); free(w.body.p); free(h.body.p); free(plan); free(in);
  return why;
}

static unsigned compacted_pc(unsigned pc,const Fixup *fix,size_t count,unsigned removed) {
  size_t lo=0,hi=count;
  while (lo<hi) {
    size_t mid=lo+(hi-lo)/2;
    if (fix[mid].pos<pc) lo=mid+1; else hi=mid;
  }
  return pc-(lo==count?removed:fix[lo].removed);
}

static const char *compile_method_pass(Jvm *j,Bytes *members,unsigned code_attr,const MethodRef *m,
                                       const AirJvmMethod *spec,unsigned *error_line,int allow_shadow) {
  const AirFunction *f=j->f;
  if (spec->nexceptions>65534 || (spec->nexceptions && !spec->exceptions))
    return "invalid JVM exception table";
  ExceptionEntry *entries=NULL;
  if (spec->nexceptions) {
    entries=calloc(spec->nexceptions,sizeof *entries);
    if (!entries) return "cannot allocate JVM exception table";
  }
  const char *why=NULL; unsigned line=0,rt=m->result_kind,base=0;
  int needs_scratch=0, framed=0, has_ret=0;
  unsigned try_start=0,try_end=0,handler=0;
  unsigned *shadow_in=NULL;
  j->nshadow=0; j->frame_elided=0;
  j->body.n=0; j->body.bad=0;
  j->max_stack=12; /* native operations use at most nine slots before a call */
  j->nfix=0;
  size_t nv=f->nv?f->nv:1, nvars=f->nvars?f->nvars:1;
  j->slots=calloc(nv,sizeof *j->slots);
  j->var=calloc(nvars,sizeof *j->var);
  j->labels=calloc((size_t)f->nb+1,sizeof *j->labels);
  LocalLife *life=malloc(nv*sizeof *life);
  unsigned *end=malloc(nv*sizeof *end), *free_one=malloc(nv*sizeof *free_one),
           *free_two=malloc(nv*sizeof *free_two);
  uint8_t *read_var=calloc(nvars,1), *alias=calloc(nv,1);
  if (!j->slots || !j->var || !j->labels || !life || !end || !free_one ||
      !free_two || !read_var || !alias) { why="cannot allocate JVM local layout"; goto done; }
  local_lifetimes(f,life,end,read_var);
  local_aliases(f,life,j->var,alias); /* reuse the var array before allocation */
  for (unsigned i=0;i<f->nv;i++) {
    needs_scratch |= f->v[i].op==AIR_UMULHI;
    framed |= f->v[i].op==AIR_FRAME_ADDR;
  }
  for (unsigned i=0;i<f->argc;i++) {
    j->args[i]=base; base+=m->desc[i+1]==J_FLOAT?1:2;
  }
  for (unsigned k=0;k<f->nb;k++) has_ret |= f->block[k].exit==AIR_RET;
  if (framed) {
    why=frame_validate(j,&line);
    if (why) goto done;
    line=0;
    if (allow_shadow && !spec->nexceptions && !j->checked_memory && f->nv<=4000) {
      shadow_select_words(j);
      if (shadow_can_elide_frame(j)) {
        j->frame_elided=1;
        framed=0;
      }
    }
  }
  if (framed) {
    j->frame_raw_slot=base; base+=2;
    j->frame_low_slot=base; base+=2;
    if (has_ret && rt!=J_VOID) { j->ret_slot=base; base+=rt==J_FLOAT?1:2; }

    /* Align the base of the backing allocation to 16. Keep the unadjusted
     * allocation address for free(); only the usable logical extent is checked.
     * Publish no handler for allocation failures: ownership starts after lstore. */
    constant(j,J_LONG,j->frame_size);
    constant(j,J_LONG,j->frame_padding);
    invoke(j,FRAME_ALLOC); local(j,J_LONG,j->frame_raw_slot,1);
    try_start=(unsigned)j->body.n;
    local(j,J_LONG,j->frame_raw_slot,0);
    constant(j,J_LONG,15); op(j,LADD);
    constant(j,J_LONG,UINT64_MAX-15); op(j,LAND);
    if (j->frame_padding) { constant(j,J_LONG,j->frame_padding); op(j,LADD); }
    local(j,J_LONG,j->frame_low_slot,1);
  }
  if (j->nshadow) {
    unsigned original=base;
    for (unsigned i=0;i<j->nshadow;i++) {
      j->shadow[i].slot=base;
      base+=2;
    }
    if (j->frame_elided) {
      for (unsigned i=0;i<j->nshadow;i++) {
        op(j,LCONST_0);
        local(j,J_LONG,j->shadow[i].slot,1);
      }
    } else {
      shadow_in=calloc(f->nb,sizeof *shadow_in);
      if (!shadow_in) { j->nshadow=0; base=original; }
      else {
        shadow_flow(j,shadow_in);
        for (unsigned i=0;i<j->nshadow;i++) {
          op(j,LCONST_0);
          local(j,J_LONG,j->shadow[i].slot,1);
        }
      }
    }
  }
  for (unsigned i=0;i<f->nvars;i++) {
    if ((unsigned)f->vars[i].type>=AIR_TYPE_COUNT) { why="invalid JVM virtual variable type"; goto done; }
    if (!read_var[i]) { j->var[i]=UINT_MAX; continue; }
    unsigned t=kind(f->vars[i].type);
    j->var[i]=base; base+=t==J_FLOAT?1:2;
    if (base>65535) { why="JVM method exceeds 65535 local slots"; goto done; }
    op(j,t==J_FLOAT?FCONST_0:t==J_DOUBLE?DCONST_0:LCONST_0);
    local(j,t,j->var[i],1);
  }
  j->scratch=base;
  if (needs_scratch) base+=2;
  if (base>65535) { why="JVM method exceeds 65535 local slots"; goto done; }
  j->maxlocals=base;
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    int negated=0;
    unsigned pred=branch_predicate(j,b,&negated), cc=0;
    unsigned slot=base, nfree_one=0, nfree_two=0;
    unsigned dirty=shadow_in ? shadow_in[k] : 0;
    j->labels[k]=(unsigned)j->body.n;
    for (unsigned i=b->start;i<b->end;i++) {
      const AirValue *v=&f->v[i]; line=(unsigned)v->line;
      if (i==pred) {
        why=emit_value(j,v,i,&cc);
        if (why) goto done;
        if (negated) cc=inverse(cc);
        break;
      }
      int emit=1;
      if (!has_result(j,i)) j->slots[i]=UINT_MAX;
      /* Rematerialize a frame address only for its single, adjacent scalar
       * access. Multiple uses, derived pointers and call arguments keep a local. */
      else if (v->op==AIR_FRAME_ADDR && i+1<b->end && life[i].last==i+1 &&
               (f->v[i+1].op==AIR_LOAD || f->v[i+1].op==AIR_STORE) && f->v[i+1].a==i &&
               v->imm+(unsigned)f->frame_size<=j->frame_size-((unsigned)f->v[i+1].aux&15u)) {
        j->slots[i]=JVM_INLINE_FRAME; emit=0;
      }
      else if (v->op==AIR_IMM) { j->slots[i]=JVM_INLINE_IMM; emit=0; }
      else if (v->op==AIR_ARG && (!air_int_width(v->type) || air_int_width(v->type)==64)) {
        j->slots[i]=j->args[v->imm]; emit=0;
      } else if (alias[i]) { j->slots[i]=j->var[v->imm]; emit=0; }
      else if (i+1<b->end && life[i].last==i+1 && stack_consumer(j,i))
        j->slots[i]=JVM_ON_STACK;
      else {
        int single=kind(v->type)==J_FLOAT;
        unsigned *pool=single?free_one:free_two, *count=single?&nfree_one:&nfree_two;
        if (*count) j->slots[i]=pool[--*count];
        else {
          j->slots[i]=slot; slot+=single?1:2;
          if (slot>65535) { why="JVM block exceeds 65535 local slots"; goto done; }
        }
      }
      if (emit) {
        unsigned writes, reads=shadow_barrier(j,v,&writes);
        for (unsigned m=reads&dirty;m;m&=m-1) shadow_store_native(j,(unsigned)__builtin_ctz(m));
        why=emit_value(j,v,i,NULL);
        if (!why) for (unsigned m=writes;m;m&=m-1) shadow_load_native(j,(unsigned)__builtin_ctz(m));
        dirty=(dirty&~reads)|shadow_def(j,v);
      }

      if (why) goto done;
      if (j->body.bad || j->cp.bad) break;
      for (unsigned v_id=end[i];v_id!=UINT_MAX;v_id=life[v_id].expires) {
        unsigned dead=j->slots[v_id];
        if (dead>=base && dead<slot) {
          if (kind(f->v[v_id].type)==J_FLOAT) free_one[nfree_one++]=dead;
          else free_two[nfree_two++]=dead;
        }
      }
    }
    if (j->maxlocals<slot) j->maxlocals=slot;
    if (!j->body.bad && !j->cp.bad) { line=(unsigned)b->line; why=emit_exit(j,b,rt,cc); }
    if (why || j->body.bad || j->cp.bad) break;
  }
  if (why) goto done;
  unsigned count=0;
  if (spec->nexceptions && !j->body.bad && !j->cp.bad) {
    j->labels[f->nb]=(unsigned)j->body.n;
    for (size_t i=0;i<spec->nexceptions;i++) {
      const AirJvmExceptionRegion *e=&spec->exceptions[i];
      if (e->first>=e->end || e->end>f->nb || e->handler>=f->nb ||
          (e->handler>=e->first && e->handler<e->end) ||
          !e->type || !identifier(e->type,1)) {
        why="invalid JVM exception region"; goto done;
      }
      unsigned first=j->labels[e->first],end=j->labels[e->end];
      if (first==end) continue;
      entries[count++]=(ExceptionEntry){first,end,(unsigned)j->body.n,cls(j,e->type)};
      op(j,POP); /* pop exception before entering the AIR block */
      go_block(j,e->handler);
    }
  }
  if (framed && !j->body.bad && !j->cp.bad) {
    try_end=(unsigned)j->body.n;
    if (has_ret) {
      j->labels[f->nb]=try_end;
      free_frame(j);
      if (rt!=J_VOID) local(j,rt,j->ret_slot,0);
      op(j,return_op(rt));
    }
    handler=(unsigned)j->body.n;
    /* The handler starts with the original Throwable on the stack. Free
     * consumes only the long above it; ATHROW rethrows the same object. */
    free_frame(j); op(j,ATHROW);
  }
  if (j->body.bad || j->cp.bad) { why="JVM method or constant pool exceeds classfile limits, or allocation failed"; goto done; }
  if (allow_shadow && j->nshadow && !j->frame_elided && j->body.n>=7800) {
    why="RETRY_NO_SHADOW";
    goto done;
  }
  if (framed && !spec->nexceptions && !j->nshadow) {
    why=outline_framed(j,members,code_attr,m,&try_end,&handler);
    if (why) goto done;
  }
  for (size_t i=0;i<j->nfix;i++) j->fix[i].block=j->labels[j->fix[i].block];
  unsigned removed=link_branches(&j->body,j->fix,j->nfix);
  if (framed) { try_end-=removed; handler-=removed; }
  for (unsigned i=0;i<count;i++) {
    entries[i].first=compacted_pc(entries[i].first,j->fix,j->nfix,removed);
    entries[i].end=compacted_pc(entries[i].end,j->fix,j->nfix,removed);
    entries[i].handler=compacted_pc(entries[i].handler,j->fix,j->nfix,removed);
  }
  write_method_ex(j,members,0x0809,m->name,m->sig,code_attr,(unsigned)framed,
                  try_start,try_end,handler,entries,count);
  if (members->bad) why="cannot allocate JVM class members";
done:
  free(j->slots); free(j->var); free(j->labels); free(j->frame_ref);
  free(entries); free(shadow_in);
  free(life); free(end); free(free_one); free(free_two); free(read_var); free(alias);
  j->slots=NULL; j->var=NULL; j->labels=NULL; j->frame_ref=NULL;
  *error_line=line;
  return why;
}

static const char *compile_method(Jvm *j,Bytes *members,unsigned code_attr,const MethodRef *m,
                                  const AirJvmMethod *spec,unsigned *error_line) {
  const char *why=compile_method_pass(j,members,code_attr,m,spec,error_line,1);
  if (why && strcmp(why,"RETRY_NO_SHADOW")==0)
    why=compile_method_pass(j,members,code_attr,m,spec,error_line,0);
  return why;
}

static inline int jvm_name_less(const char *a, const char *b) {
  return strcmp(a, b) < 0;
}
AIR_DEFINE_SORT(jvm_sort_names, const char *, jvm_name_less)
static int unique_names(const char **names,size_t count) {
  jvm_sort_names(names,count);
  for (size_t i=1;i<count;i++) if (!strcmp(names[i-1],names[i])) return 0;
  return 1;
}

/* One action occupies at most seven bytes (long literal plus PUTSTATIC).
 * One root dispatch occupies three bytes. Hence both the dispatcher and its
 * private chunks are guaranteed to fit their JVM Code attributes. */
enum { INIT_CHUNK_ACTIONS = 4096, INIT_DISPATCH_LIMIT = (65535-1)/3 };

static const char *write_ordered_initializers(Jvm *j,Bytes *members,unsigned self,
                                              unsigned code_attr,const AirJvmGlobal *globals,
                                              size_t nglobals,const unsigned *initializers,
                                              size_t ninitializers,unsigned chunks) {
  unsigned *refs=malloc((size_t)chunks*sizeof *refs);
  if (!refs) return "cannot allocate JVM initializer dispatch";
  unsigned sig=utf(j,"()V");
  j->max_stack=2; j->maxlocals=0;
  size_t g=0, i=0;
  for (unsigned chunk=0;chunk<chunks;chunk++) {
    j->body.n=0;
    unsigned actions=0;
    for (;g<nglobals && actions<INIT_CHUNK_ACTIONS;g++) if (globals[g].initial) {
      constant(j,J_LONG,globals[g].initial);
      ins2(j,PUTSTATIC,j->module_globals[g].ref);
      actions++;
    }
    for (;i<ninitializers && actions<INIT_CHUNK_ACTIONS;i++,actions++) {
      const MethodRef *m=&j->module_targets[initializers[i]];
      ins2(j,INVOKESTATIC,m->ref);
      unsigned carrier=(unsigned)m->desc[2];
      if (carrier!='V') op(j,carrier==J_FLOAT?POP:POP2);
    }
    op(j,RETURN);

    /* JVM unqualified names permit '-', which our input identifiers do not.
     * Synthetic chunk names therefore cannot collide with user methods. */
    char name[32];
    snprintf(name,sizeof name,"-air-init-%u",chunk);
    unsigned id=utf(j,name);
    refs[chunk]=member_ref(j,10,self,id,sig);
    if (j->body.bad || j->cp.bad) break;
    write_method(j,members,0x100a,id,sig,code_attr,0,0,0,0); /* private static synthetic */
    if (members->bad) break;
  }
  if (!j->body.bad && !j->cp.bad && !members->bad) {
    j->body.n=0; j->max_stack=0;
    for (unsigned chunk=0;chunk<chunks;chunk++) ins2(j,INVOKESTATIC,refs[chunk]);
    op(j,RETURN);
    unsigned id=utf(j,"<clinit>");
    write_method(j,members,0x0008,id,sig,code_attr,0,0,0,0);
  }
  free(refs);
  if (j->body.bad || j->cp.bad || members->bad)
    return "JVM ordered initializer exceeds classfile limits or allocation failed";
  return NULL;
}

static int compile_class(const char *class_name,const AirJvmMethod *methods,size_t nmethods,
                         const AirJvmGlobal *globals,size_t nglobals,const unsigned *initializers,
                         size_t ninitializers,const AirJvmImport *imports,size_t nimports,
                         const AirJvmBlob *blobs,size_t nblobs,
                         int native_memory,int module,const char *checked_memory,
                         AirMachineCode *out,AirCompileError *error) {
  if (error) *error=(AirCompileError){0};
  if (!out || out->bytes || out->size || !methods || nmethods==0 || nmethods>65535 ||
      (!globals && nglobals) || nglobals>65535 || (!initializers && ninitializers) ||
      (!imports && nimports) || nimports>65535-nmethods || (!blobs && nblobs) || nblobs>65535)
    return air_compile_fail(error,"invalid JVM class compile inputs",0);
  if (ninitializers>(size_t)INIT_DISPATCH_LIMIT*INIT_CHUNK_ACTIONS)
    return air_compile_fail(error,"JVM initializer list exceeds classfile dispatch limits",0);
  if (nblobs && !native_memory) return air_compile_fail(error,"JVM module blobs require native-memory opt-in",0);
  size_t blob_budget=JVM_BLOB_BUDGET;
  for (size_t i=0;i<nblobs;i++) {
    const AirJvmBlob *b=&blobs[i];
    if (!b->bytes || !b->size || b->size>JVM_BLOB_MAX_SIZE || b->alignment==0 ||
        b->alignment>64 || (b->alignment&(b->alignment-1)))
      return air_compile_fail(error,"invalid JVM module blob extent or alignment",0);
    size_t reserved=b->size+(b->alignment-1);
    if (reserved>blob_budget) return air_compile_fail(error,"JVM module blob budget exceeded",0);
    blob_budget-=reserved;
  }
  if (!identifier(class_name,1)) return air_compile_fail(error,"invalid JVM class name",0);

  Jvm j={.checked_memory=checked_memory,.standalone_native_memory=native_memory && !module,
         .cp={.limit=UINT32_MAX},.body={.limit=65535},.cp_count=1};
  Bytes members={.limit=UINT32_MAX}, file={.limit=UINT32_MAX};
  const char *why=NULL; unsigned line=0, init=0, nonzero=0, chunks=0;
  size_t ntargets=nmethods+nimports;
  MethodRef *m=calloc(ntargets,sizeof *m);
  GlobalRef *g=nglobals?calloc(nglobals,sizeof *g):NULL;
  size_t maxnames=nmethods>nglobals?nmethods:nglobals;
  const char **names=malloc(maxnames*sizeof *names);
  if (nblobs) j.blob_strings=calloc(nblobs,sizeof *j.blob_strings);
  if (!m || (nglobals && !g) || !names || (nblobs && !j.blob_strings)) { why="cannot allocate JVM class layout"; goto done; }
  j.module_targets=m; j.module_globals=g;
  unsigned self=cls(&j,class_name),super=cls(&j,"java/lang/Object"),code_attr=utf(&j,"Code");
  j.self=self; j.module_blobs=blobs;
  for (size_t i=0;i<nmethods;i++) {
    names[i]=methods[i].name;
    if (!identifier(names[i],0)) { why="invalid JVM method name"; goto done; }
    why=validate_function(methods[i].function,native_memory,module,checked_memory!=NULL,&line);
    if (!why && checked_memory && methods[i].nmanaged_calls)
      why="checked JVM memory does not support indirect calls";
    if (!why) why=signature(&methods[i],&m[i],&line);
    if (why) goto done;
    m[i].name=utf(&j,names[i]);
    m[i].sig=utf(&j,m[i].desc);
    if (module) m[i].ref=member_ref(&j,10,self,m[i].name,m[i].sig);
  }
  if (!unique_names(names,nmethods)) { why="duplicate JVM module method name"; goto done; }
  for (size_t i=0;i<nimports;i++) {
    const AirJvmImport *imp=&imports[i];
    MethodRef *target=&m[nmethods+i];
    if (!identifier(imp->class_name,1) || !identifier(imp->method_name,0) ||
        !strcmp(imp->class_name,class_name)) {
      why="invalid JVM import class or method name"; goto done;
    }
    if (!import_signature(imp->descriptor,target)) { why="invalid JVM import descriptor"; goto done; }
    if (imp->frame_borrow_args) {
      uint64_t allowed=0;
      for (unsigned a=0;a<64 && target->desc[a+1]!=')' && target->desc[a+1]!='[';a++)
        if (target->desc[a+1]==J_LONG) allowed|=UINT64_C(1)<<a;
      if (!native_memory || (imp->frame_borrow_args&~allowed)) {
        why="JVM frame borrow requires native-memory and a word argument"; goto done;
      }
      target->frame_borrow_args=imp->frame_borrow_args;
    }
    if (target->packed && !native_memory) { why="packed argv requires native-memory opt-in"; goto done; }
    unsigned owner=cls(&j,imp->class_name);
    target->name=utf(&j,imp->method_name);
    target->sig=utf(&j,target->desc);
    target->ref=member_ref(&j,10,owner,target->name,target->sig);
    if (j.cp.bad) { why="JVM imports exceed constant pool limits"; goto done; }
  }

  unsigned long_sig=nglobals?utf(&j,"J"):0;
  for (size_t i=0;i<nglobals;i++) {
    names[i]=globals[i].name;
    if (!identifier(names[i],0)) { why="invalid JVM global name"; goto done; }
    g[i].name=utf(&j,names[i]);
    g[i].ref=member_ref(&j,9,self,g[i].name,long_sig);
    nonzero+=globals[i].initial!=0;
  }
  if (!unique_names(names,nglobals)) { why="duplicate JVM module global name"; goto done; }
  init=nonzero!=0 || ninitializers!=0;
  if (ninitializers) {
    size_t actions=nonzero+ninitializers;
    chunks=(unsigned)((actions+INIT_CHUNK_ACTIONS-1)/INIT_CHUNK_ACTIONS);
    if (chunks>INIT_DISPATCH_LIMIT) { why="JVM initializer list exceeds classfile dispatch limits"; goto done; }
  }
  if (nmethods+init+chunks>65535 || j.cp.bad) {
    why="JVM class exceeds member or constant pool limits"; goto done;
  }
  j.region_budget=65535-(unsigned)nmethods-init-chunks;
  for (size_t i=0;i<ninitializers;i++) {
    unsigned index=initializers[i];
    if (index>=nmethods) { why="invalid JVM module initializer method index"; goto done; }
    if (m[index].arg_slots) { why="JVM module initializer requires zero parameters"; goto done; }
  }
  for (size_t i=0;i<nmethods;i++) {
    j.f=methods[i].function; line=0;
    if (module) why=bind_method(&j,&methods[i],nmethods,nimports,nglobals,nblobs,native_memory,&line);
    if (!why) why=compile_method(&j,&members,code_attr,&m[i],&methods[i],&line);
    free(j.call_binding); free(j.global_binding); free(j.symbolic_callee); free(j.address_binding); free(j.blob_binding); free(j.managed_call);
    j.call_binding=NULL; j.global_binding=NULL; j.symbolic_callee=NULL; j.address_binding=NULL; j.blob_binding=NULL; j.managed_call=NULL;
    if (why) goto done;
  }
  if (chunks) {
    line=0;
    why=write_ordered_initializers(&j,&members,self,code_attr,globals,nglobals,
                                   initializers,ninitializers,chunks);
    if (why) goto done;
  } else if (init) {
    line=0; j.body.n=0; j.max_stack=2; j.maxlocals=0;
    for (size_t i=0;i<nglobals;i++) if (globals[i].initial) {
      constant(&j,J_LONG,globals[i].initial);
      ins2(&j,PUTSTATIC,g[i].ref);
    }
    op(&j,RETURN);
    if (j.body.bad || j.cp.bad) { why="JVM global initializer exceeds classfile limits"; goto done; }
    unsigned name=utf(&j,"<clinit>"), sig=utf(&j,"()V");
    write_method(&j,&members,0x0008,name,sig,code_attr,0,0,0,0);
  }
  if (j.cp.bad || members.bad) { why="JVM class exceeds limits or allocation failed"; goto done; }

  u4(&file,0xcafebabeu); u2(&file,0); u2(&file,49);
  u2(&file,j.cp_count); append(&file,j.cp.p,j.cp.n);
  u2(&file,0x0031); /* ACC_PUBLIC | ACC_FINAL | ACC_SUPER */
  u2(&file,self); u2(&file,super); u2(&file,0); /* no interfaces */
  u2(&file,(unsigned)nglobals);
  for (size_t i=0;i<nglobals;i++) {
    u2(&file,0x000a); /* ACC_PRIVATE | ACC_STATIC */
    u2(&file,g[i].name); u2(&file,long_sig); u2(&file,0);
  }
  u2(&file,(unsigned)nmethods+init+chunks+j.regions);
  append(&file,members.p,members.n); u2(&file,0); /* no class attributes */
  if (file.bad) { why="cannot allocate JVM classfile"; goto done; }
  out->bytes=file.p; out->size=file.n; file.p=NULL;
done:
  free(m); free(g); free(names); free(j.blob_strings); free(members.p); free(file.p);
  free(j.cp.p); free(j.body.p); free(j.fix);
  return why ? air_compile_fail(error,why,line) : 1;
}

int air_compile_jvm(const AirFunction *f,const char *class_name,const char *method_name,
                    AirMachineCode *out,AirCompileError *error) {
  AirJvmMethod m={.name=method_name,.function=f};
  return compile_class(class_name,&m,1,NULL,0,NULL,0,NULL,0,NULL,0,0,0,NULL,out,error);
}

int air_compile_jvm_unsafe(const AirFunction *f,const char *class_name,const char *method_name,
                           AirMachineCode *out,AirCompileError *error) {
  AirJvmMethod m={.name=method_name,.function=f};
  return compile_class(class_name,&m,1,NULL,0,NULL,0,NULL,0,NULL,0,1,0,NULL,out,error);
}

int air_compile_jvm_module(const char *class_name,
                           const AirJvmMethod *methods,size_t nmethods,
                           const AirJvmGlobal *globals,size_t nglobals,
                           int native_memory,AirMachineCode *out,AirCompileError *error) {
  return compile_class(class_name,methods,nmethods,globals,nglobals,NULL,0,NULL,0,NULL,0,
                       native_memory,1,NULL,out,error);
}


int air_compile_jvm_module_init(const char *class_name,
                                const AirJvmMethod *methods,size_t nmethods,
                                const AirJvmGlobal *globals,size_t nglobals,
                                const unsigned *initializers,size_t ninitializers,
                                int native_memory,AirMachineCode *out,AirCompileError *error) {
  return compile_class(class_name,methods,nmethods,globals,nglobals,initializers,ninitializers,
                       NULL,0,NULL,0,native_memory,1,NULL,out,error);
}

int air_compile_jvm_module_checked(const char *class_name,
                                   const AirJvmMethod *methods,size_t nmethods,
                                   const AirJvmImport *imports,size_t nimports,
                                   const char *memory_class,AirMachineCode *out,AirCompileError *error) {
  if (!identifier(memory_class,1) || !strcmp(memory_class,"air/runtime/NativeMemory") ||
      (class_name && !strcmp(memory_class,class_name)))
    return air_compile_fail(error,"invalid checked JVM memory provider",0);
  return compile_class(class_name,methods,nmethods,NULL,0,NULL,0,imports,nimports,NULL,0,
                       0,1,memory_class,out,error);
}

int air_compile_jvm_module_linked(const char *class_name,
                                  const AirJvmMethod *methods,size_t nmethods,
                                  const AirJvmGlobal *globals,size_t nglobals,
                                  const unsigned *initializers,size_t ninitializers,
                                  const AirJvmImport *imports,size_t nimports,
                                  int native_memory,AirMachineCode *out,AirCompileError *error) {
  return compile_class(class_name,methods,nmethods,globals,nglobals,initializers,ninitializers,
                       imports,nimports,NULL,0,native_memory,1,NULL,out,error);
}

int air_compile_jvm_module_with_data(const char *class_name,
                                     const AirJvmMethod *methods,size_t nmethods,
                                     const AirJvmGlobal *globals,size_t nglobals,
                                     const unsigned *initializers,size_t ninitializers,
                                     const AirJvmImport *imports,size_t nimports,
                                     const AirJvmBlob *blobs,size_t nblobs,
                                     int native_memory,AirMachineCode *out,AirCompileError *error) {
  return compile_class(class_name,methods,nmethods,globals,nglobals,initializers,ninitializers,
                       imports,nimports,blobs,nblobs,native_memory,1,NULL,out,error);
}
