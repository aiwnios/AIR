#include "air/llvm_emit.h"
#include "air/atomic_rmw.h"
#include "air/block_ir.h"
#include "air/small_copy.h"
#include "air/text.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char *data;
  size_t len, cap;
  int oom;
  int typed_c; /* exact scalar ABI path avoids floating identity arithmetic */
} AirLlvmBuf;

static void lb_printf(AirLlvmBuf *b, const char *fmt, ...) {
  if (b->oom) return;
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need < 0) {
    va_end(ap2);
    b->oom = 1;
    return;
  }
  if (b->len + (size_t)need + 1 > b->cap) {
    size_t nc = b->cap ? b->cap * 2 : 4096;
    while (nc < b->len + (size_t)need + 1) nc *= 2;
    char *p = (char *)realloc(b->data, nc);
    if (!p) {
      va_end(ap2);
      b->oom = 1;
      return;
    }
    b->data = p;
    b->cap = nc;
  }
  vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
  b->len += (size_t)need;
  va_end(ap2);
}

static int llvm_is_f64_type(AirType t) { return t == AIR_F64; }
static int llvm_is_f32_type(AirType t) { return t == AIR_F32; }
static int llvm_is_float_type(AirType t) { return t == AIR_F64 || t == AIR_F32; }

static const char *llvm_val_type(AirType t) {
  if (t == AIR_F64) return "double";
  if (t == AIR_F32) return "float";
  return "i64";
}

static int llvm_valid_ident(const char *s) {
  if (!s || !*s) return 0;
  for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || *p == '_' || *p == '.' || *p == '$'))
      return 0;
  }
  return 1;
}

/* Keep a proved in-frame byte address as a pointer for this memory operation.
 * Treat all other uses of the AIR integer address normally. In particular,
 * this proves nothing about pointer arguments, escaped values or alignment.
 * All arithmetic below is unsigned, like the underlying i64 add/sub. */
static int llvm_const_frame_access(const AirFunction *f, unsigned addr,
                                   uint64_t frame_neg, uint64_t frame_total,
                                   unsigned width, uint64_t *offset) {
  const AirValue *v = &f->v[addr];
  if ((v->op != AIR_ADD && v->op != AIR_SUB) || air_int_width(v->type) != 64)
    return 0;
  const AirValue *base = &f->v[v->a], *delta = &f->v[v->b];
  if (v->op == AIR_ADD && base->op == AIR_IMM) {
    const AirValue *t = base; base = delta; delta = t;
  }
  if (base->op != AIR_FRAME_ADDR || base->aux || air_int_width(base->type) != 64 ||
      delta->op != AIR_IMM || air_int_width(delta->type) != 64 ||
      delta->symbol_kind != AIR_SYMBOL_NONE)
    return 0;
  uint64_t start = frame_neg + base->imm;
  uint64_t end = v->op == AIR_ADD ? start + delta->imm : start - delta->imm;
  if (start >= frame_total || width > frame_total || end > frame_total - width)
    return 0;
  *offset = end;
  return 1;
}

static const char *llvm_icmp_pred(int cc) {
  switch ((AirCc)cc) {
  case AIR_CC_EQ:  return "eq";
  case AIR_CC_NE:  return "ne";
  case AIR_CC_SLT: return "slt";
  case AIR_CC_SLE: return "sle";
  case AIR_CC_SGT: return "sgt";
  case AIR_CC_SGE: return "sge";
  case AIR_CC_ULT: return "ult";
  case AIR_CC_ULE: return "ule";
  case AIR_CC_UGT: return "ugt";
  case AIR_CC_UGE: return "uge";
  default: return NULL;
  }
}

static const char *llvm_fcmp_pred(int cc) {
  switch ((AirCc)cc) {
  case AIR_CC_EQ:  return "oeq";
  case AIR_CC_NE:  return "une";
  case AIR_CC_SLT: return "olt";
  case AIR_CC_SLE: return "ole";
  case AIR_CC_SGT: return "ogt";
  case AIR_CC_SGE: return "oge";
  default: return NULL;
  }
}

static void lb_coerce_to_i64(AirLlvmBuf *b, unsigned dst_tmp, unsigned src_id,
                             AirType src_t) {
  if (src_t == AIR_F64) {
    lb_printf(b, "  %%ci%u = bitcast double %%v%u to i64\n", dst_tmp, src_id);
  } else if (src_t == AIR_F32) {
    lb_printf(b, "  %%cif%u = bitcast float %%v%u to i32\n"
                 "  %%ci%u = zext i32 %%cif%u to i64\n",
              dst_tmp, src_id, dst_tmp, dst_tmp);
  } else {
    lb_printf(b, "  %%ci%u = add i64 %%v%u, 0\n", dst_tmp, src_id);
  }
}

static void lb_coerce_to_f64(AirLlvmBuf *b, unsigned dst_tmp, unsigned src_id,
                             AirType src_t) {
  if (src_t == AIR_F64) {
    if (b->typed_c)
      lb_printf(b, "  %%cf%u = select i1 true, double %%v%u, double %%v%u\n",
                dst_tmp, src_id, src_id);
    else lb_printf(b, "  %%cf%u = fadd double %%v%u, -0.0\n", dst_tmp, src_id);
  } else if (src_t == AIR_F32) {
    lb_printf(b, "  %%cf%u = fpext float %%v%u to double\n", dst_tmp, src_id);
  } else {
    lb_printf(b, "  %%cf%u = bitcast i64 %%v%u to double\n", dst_tmp, src_id);
  }
}

static void lb_coerce_to_f32(AirLlvmBuf *b, unsigned dst_tmp, unsigned src_id,
                             AirType src_t) {
  if (src_t == AIR_F32) {
    if (b->typed_c)
      lb_printf(b, "  %%cf%u = select i1 true, float %%v%u, float %%v%u\n",
                dst_tmp, src_id, src_id);
    else lb_printf(b, "  %%cf%u = fadd float %%v%u, -0.0\n", dst_tmp, src_id);
  } else if (src_t == AIR_F64) {
    lb_printf(b, "  %%cf%u = fptrunc double %%v%u to float\n", dst_tmp, src_id);
  } else {
    lb_printf(b, "  %%cft%u = trunc i64 %%v%u to i32\n"
                 "  %%cf%u = bitcast i32 %%cft%u to float\n",
              dst_tmp, src_id, dst_tmp, dst_tmp);
  }
}

/* Keep C ABI boundary types separate from AIR's normalized word/FP
 * representation. This is intentionally a fixed-scalar SysV x64 profile;
 * a producer must supply an exact source-proven signature, including
 * unused formal parameters and every call site. */
static unsigned llvm_c_int_bits(AirLlvmCType t) {
  switch (t) {
  case AIR_LLVM_C_BOOL: return 1;
  case AIR_LLVM_C_I8: case AIR_LLVM_C_U8: return 8;
  case AIR_LLVM_C_I16: case AIR_LLVM_C_U16: return 16;
  case AIR_LLVM_C_I32: case AIR_LLVM_C_U32: return 32;
  case AIR_LLVM_C_I64: case AIR_LLVM_C_U64: return 64;
  default: return 0;
  }
}
static int llvm_c_signed(AirLlvmCType t) {
  return t == AIR_LLVM_C_I8 || t == AIR_LLVM_C_I16 ||
         t == AIR_LLVM_C_I32 || t == AIR_LLVM_C_I64;
}
static int llvm_c_fp(AirLlvmCType t) {
  if(air_lc_tag(t)==AIR_LC_PIECE){unsigned q=air_lc_piece(t,0);return q>=AIR_LC_V16I8?AIR_ARG_XMM128:q>=AIR_LC_FLOAT?AIR_ARG_F64:0;}
  return t == AIR_LLVM_C_F32 || t == AIR_LLVM_C_F64;
}
static int llvm_c_byval(AirLlvmCType t){return t==AIR_LLVM_C_BYVAL16||t==AIR_LLVM_C_I128_STACK||air_lc_tag(t)==AIR_LC_BYVAL;}
static unsigned llvm_c_mem_size(AirLlvmCType t){return t==AIR_LLVM_C_BYVAL16||t==AIR_LLVM_C_I128_STACK?16:air_lc_size(t);}
static unsigned llvm_c_mem_align(AirLlvmCType t){return t==AIR_LLVM_C_BYVAL16?8:t==AIR_LLVM_C_I128_STACK?16:air_lc_align(t);}
static const char *llvm_c_piece_name(unsigned p){
  static const char *const names[]={NULL,"i8","i16","i24","i32","i40","i48","i56","i64","ptr","float","double","<2 x float>","<16 x i8>","<8 x i16>","<4 x i32>","<2 x i64>","<4 x float>","<2 x double>"};
  return p<sizeof names/sizeof *names?names[p]:NULL;
}
static int llvm_c_reg_valid(AirLlvmCType t){
  unsigned n=air_lc_size(t),a=air_lc_align(t),p=air_lc_piece(t,0),q=air_lc_piece(t,1);
  if(!n||n>16||!a||a>16||(a&(a-1))||!llvm_c_piece_name(p)||t!=air_lc_reg(n,a,p,q))return 0;
  if(p>=AIR_LC_V16I8)return n==16&&!q;
  return a<=8&&air_lc_piece_size(p)<=n&&((n<=8&&!q)||
    (n>8&&q<AIR_LC_V16I8&&llvm_c_piece_name(q)&&air_lc_piece_size(q)<=n-8));
}
static int llvm_c_mem_valid(AirLlvmCType t){
  unsigned n=llvm_c_mem_size(t),a=llvm_c_mem_align(t);
  return n&&n<=AIR_SMALL_COPY_MAX&&a&&a<=16&&!(a&(a-1));
}
const char *air_llvm_c_type_name(AirLlvmCType t) {
  unsigned tag=air_lc_tag(t);
  if(tag==AIR_LC_REG){
    if(!llvm_c_reg_valid(t))return NULL;
    unsigned p=air_lc_piece(t,0),q=air_lc_piece(t,1);
    if(!q)return llvm_c_piece_name(p);
    static _Thread_local char aggregate[80];
    snprintf(aggregate,sizeof aggregate,"{ %s, %s }",llvm_c_piece_name(p),llvm_c_piece_name(q));
    return aggregate;
  }
  if(tag==AIR_LC_MEM||tag==AIR_LC_BYVAL||tag==AIR_LC_SRET)return llvm_c_mem_valid(t)?"ptr":NULL;
  if(tag==AIR_LC_PIECE)return t==(AirLlvmCType)(AIR_LC_PIECE|air_lc_piece(t,0))?llvm_c_piece_name(air_lc_piece(t,0)):NULL;
  switch (t) {
  case AIR_LLVM_C_VOID: return "void";
  case AIR_LLVM_C_BOOL: return "i1";
  case AIR_LLVM_C_I8: case AIR_LLVM_C_U8: return "i8";
  case AIR_LLVM_C_I16: case AIR_LLVM_C_U16: return "i16";
  case AIR_LLVM_C_I32: case AIR_LLVM_C_U32: return "i32";
  case AIR_LLVM_C_I64: case AIR_LLVM_C_U64: return "i64";
  case AIR_LLVM_C_PTR: return "ptr";
  case AIR_LLVM_C_F32: return "float";
  case AIR_LLVM_C_F64: return "double";
  case AIR_LLVM_C_I128:case AIR_LLVM_C_U128:
  case AIR_LLVM_C_PAIR: return "{ i64, i64 }";
  case AIR_LLVM_C_I128_STACK:return "ptr";
  case AIR_LLVM_C_I64_I32: return "{ i64, i32 }";
  case AIR_LLVM_C_PTR_I32: return "{ ptr, i32 }";
  case AIR_LLVM_C_BYVAL16: return "ptr";
  default: return NULL;
  }
}
const char *air_llvm_c_ext_attr(AirLlvmCType t) {
  if(t==AIR_LLVM_C_I128_STACK)return "byval(i128) align 16";
  if(t==AIR_LLVM_C_BYVAL16)return "byval([16 x i8]) align 8";
  if(air_lc_tag(t)==AIR_LC_BYVAL||air_lc_tag(t)==AIR_LC_SRET){
    static _Thread_local char attr[80];unsigned a=llvm_c_mem_align(t);
    if(air_lc_tag(t)==AIR_LC_BYVAL&&a<8)a=8;
    snprintf(attr,sizeof attr,"%s([%u x i8]) align %u",air_lc_tag(t)==AIR_LC_BYVAL?"byval":"sret",llvm_c_mem_size(t),a);
    return attr;
  }
  unsigned n = llvm_c_int_bits(t);
  return n && n < 32 ? (llvm_c_signed(t) ? "signext" : "zeroext") : "";
}
static int llvm_valid_c_ident(const char *s) {
  return llvm_valid_ident(s) && !(s[0] >= '0' && s[0] <= '9') &&
         strncmp(s, "llvm.", 5) != 0;
}
const char *air_llvm_c_visibility_spelling(AirLlvmCVisibility v) {
  switch(v) {
  case AIR_LLVM_C_VIS_DEFAULT:return "";
  case AIR_LLVM_C_VIS_HIDDEN:return "hidden ";
  case AIR_LLVM_C_VIS_PROTECTED:return "protected ";
  default:return NULL;
  }
}
int air_llvm_c_promoted_vararg(AirLlvmCType t) {
  /* Default C argument promotions already occurred in the source frontend.
   * In particular never widen f32 or extend narrow integers at this layer. */
  return t == AIR_LLVM_C_I32 || t == AIR_LLVM_C_U32 ||
         t == AIR_LLVM_C_I64 || t == AIR_LLVM_C_U64 ||
         t == AIR_LLVM_C_PTR || t == AIR_LLVM_C_F64;
}
int air_llvm_c_is_aggregate(AirLlvmCType t) {
  return t==AIR_LLVM_C_PAIR||t==AIR_LLVM_C_I64_I32||t==AIR_LLVM_C_PTR_I32||air_lc_tag(t)==AIR_LC_REG||air_lc_tag(t)==AIR_LC_MEM;
}
int air_llvm_c_is_i128(AirLlvmCType t){return t==AIR_LLVM_C_I128||t==AIR_LLVM_C_U128;}
static int llvm_c_address_return(AirLlvmCType t){return air_llvm_c_is_aggregate(t)||air_llvm_c_is_i128(t);}
static AirLlvmCType llvm_c_piece(AirLlvmCType t,unsigned lane) {
  if(air_lc_tag(t)==AIR_LC_REG)return (AirLlvmCType)(AIR_LC_PIECE|air_lc_piece(t,lane));
  return lane?((t==AIR_LLVM_C_PAIR||air_llvm_c_is_i128(t))?AIR_LLVM_C_U64:AIR_LLVM_C_U32):
    (t==AIR_LLVM_C_PTR_I32?AIR_LLVM_C_PTR:AIR_LLVM_C_U64);
}
static unsigned llvm_c_pieces(AirLlvmCType t){return air_lc_tag(t)==AIR_LC_REG?(air_lc_piece(t,1)?2:1):2;}
static unsigned llvm_c_ret_abi(AirLlvmCType t){
  if(air_lc_tag(t)==AIR_LC_REG){
    unsigned p=air_lc_piece(t,0),q=air_lc_piece(t,1);
    return p>=AIR_LC_V16I8?AIR_ABI_SSE128:air_lc_piece_class(p)|(air_lc_piece_class(q)<<2);
  }
  return llvm_c_address_return(t)?AIR_ABI_INTEGER|(AIR_ABI_INTEGER<<2):0;
}
int air_llvm_c_flatten_signature(const AirLlvmCSignature *s,
    AirLlvmCSignature *flat,AirLlvmCType params[64]) {
  if(!s||!flat||!params||s->argc>64||(s->argc&&!s->params)||
     !air_llvm_c_type_name(s->result)||llvm_c_byval(s->result)||air_lc_tag(s->result)==AIR_LC_SRET||air_lc_tag(s->result)==AIR_LC_PIECE||
     (s->variadic!=0&&s->variadic!=1)||s->fixed_argc>s->argc||(!s->variadic&&s->fixed_argc)||
     ((s->variadic||s->returns_twice)&&llvm_c_address_return(s->result))||
     (s->returns_twice!=0&&s->returns_twice!=1)||(s->returns_twice&&s->variadic))return 0;
  unsigned gp=0,sse=0,n=0;AirLlvmCType result=s->result;
  if(air_lc_tag(result)==AIR_LC_MEM){
    params[n++]=air_lc_memory(AIR_LC_SRET,air_lc_size(result),air_lc_align(result));gp++;
    result=AIR_LLVM_C_VOID;
  }
  for(unsigned j=0;j<s->argc;j++){
    AirLlvmCType t=s->params[j];
    if(!air_llvm_c_type_name(t)||t==AIR_LLVM_C_VOID||llvm_c_byval(t)||air_lc_tag(t)==AIR_LC_SRET||air_lc_tag(t)==AIR_LC_PIECE||n==64)return 0;
    if(air_llvm_c_is_i128(t)){
      if(s->variadic||s->returns_twice)return 0;
      if(gp<=4){if(n>62)return 0;params[n++]=AIR_LLVM_C_U64;params[n++]=AIR_LLVM_C_U64;gp+=2;}
      else params[n++]=AIR_LLVM_C_I128_STACK; /* all-or-stack, preserve leftover GP register */
    }else if(air_llvm_c_is_aggregate(t)){
      if(s->variadic||s->returns_twice)return 0;
      if(air_lc_tag(t)==AIR_LC_MEM){params[n++]=air_lc_memory(AIR_LC_BYVAL,air_lc_size(t),air_lc_align(t));continue;}
      unsigned lanes=llvm_c_pieces(t),ng=0,ns=0;
      for(unsigned k=0;k<lanes;k++){if(llvm_c_fp(llvm_c_piece(t,k)))ns++;else ng++;}
      if(gp+ng<=6&&sse+ns<=8){
        if(n+lanes>64)return 0;
        for(unsigned k=0;k<lanes;k++)params[n++]=llvm_c_piece(t,k);
        gp+=ng;sse+=ns;
      }else if(air_lc_tag(t)==AIR_LC_REG){
        unsigned a=air_lc_align(t);if(air_lc_piece(t,0)>=AIR_LC_V16I8)a=16;
        params[n++]=air_lc_memory(AIR_LC_BYVAL,air_lc_size(t),a);
      }else params[n++]=AIR_LLVM_C_BYVAL16;
    }else{
      params[n++]=t;
      if(llvm_c_fp(t)){if(sse<8)sse++;}else if(gp<6)gp++;
    }
  }
  *flat=*s;flat->result=result;flat->params=params;flat->argc=n;return 1;
}
static int llvm_c_signature_valid(const AirLlvmCSignature *s, unsigned argc) {
  if (!s || s->argc != argc || argc > 64 || (!air_llvm_c_type_name(s->result)||llvm_c_byval(s->result)||air_lc_tag(s->result)==AIR_LC_SRET||air_lc_tag(s->result)==AIR_LC_PIECE||air_lc_tag(s->result)==AIR_LC_MEM) ||
      (argc && !s->params) || (s->variadic != 0 && s->variadic != 1) ||
      s->fixed_argc > argc || (!s->variadic && s->fixed_argc) ||
      ((s->variadic||s->returns_twice)&&llvm_c_address_return(s->result)) ||
      (s->returns_twice != 0 && s->returns_twice != 1) || (s->returns_twice && s->variadic))
    return 0;
  for (unsigned j = 0; j < argc; ++j)
    if (s->params[j] == AIR_LLVM_C_VOID || ((s->returns_twice||s->variadic) && (llvm_c_byval(s->params[j])||air_lc_tag(s->params[j])==AIR_LC_SRET||air_lc_tag(s->params[j])==AIR_LC_PIECE)) || llvm_c_address_return(s->params[j]) || (air_lc_tag(s->params[j])==AIR_LC_SRET&&(j||s->result!=AIR_LLVM_C_VOID)) || !air_llvm_c_type_name(s->params[j]) ||
        (s->variadic && j >= s->fixed_argc && !air_llvm_c_promoted_vararg(s->params[j])))
      return 0;
  return 1;
}
static int llvm_c_carrier_matches(AirLlvmCType t, AirType a) {
  if(t==AIR_LLVM_C_I128_STACK)return air_int_width(a)==64;
  if(air_lc_tag(t)==AIR_LC_PIECE){unsigned fp=llvm_c_fp(t);return fp==AIR_ARG_F64?a==AIR_F64:air_int_width(a)==64;}
  if (t == AIR_LLVM_C_F32) return a == AIR_F32;
  if (t == AIR_LLVM_C_F64) return a == AIR_F64;
  return a == AIR_BOOL || air_int_width(a) != 0;
}
static void lb_c_abi_type(AirLlvmBuf *b, AirLlvmCType t, int result) {
  const char *ext = air_llvm_c_ext_attr(t);
  if (result && *ext) lb_printf(b, "%s ", ext);
  lb_printf(b, "%s", air_llvm_c_type_name(t));
  if (!result && *ext) lb_printf(b, " %s", ext);
}
/* ABI -> AIR: extend narrow integer bits according to the C type, never
 * infer a sign from an incoming register's undefined high part. Pointers
 * become numeric AIR addresses. Identity on FP must not add an extra
 * floating-point operation (which could alter signaling NaN payloads). */
static int lb_c_from_abi(AirLlvmBuf *b, unsigned dst, AirLlvmCType t,
                         AirType carrier, const char *source) {
  if (t == AIR_LLVM_C_VOID || !llvm_c_carrier_matches(t, carrier)) return 0;
  if(air_lc_tag(t)==AIR_LC_PIECE){
    unsigned p=air_lc_piece(t,0),n=air_lc_piece_size(p);const char *ty=llvm_c_piece_name(p);
    if(p>=AIR_LC_V16I8){
      lb_printf(b,"  %%avh%u = alloca %s, align 16\n  store %s %s, ptr %%avh%u, align 16\n  %%v%u = ptrtoint ptr %%avh%u to i64\n",dst,ty,ty,source,dst,dst,dst);
    }else if(p==AIR_LC_PTR)lb_printf(b,"  %%v%u = ptrtoint ptr %s to i64\n",dst,source);
    else if(p==AIR_LC_DOUBLE)lb_printf(b,"  %%v%u = select i1 true, double %s, double %s\n",dst,source,source);
    else if(p==AIR_LC_FLOAT){
      lb_printf(b,"  %%avl%u = bitcast float %s to i32\n  %%avw%u = zext i32 %%avl%u to i64\n  %%v%u = bitcast i64 %%avw%u to double\n",dst,source,dst,dst,dst,dst);
    }else if(p==AIR_LC_V2F32){
      lb_printf(b,"  %%avw%u = bitcast <2 x float> %s to i64\n  %%v%u = bitcast i64 %%avw%u to double\n",dst,source,dst,dst);
    }else if(n==8)lb_printf(b,"  %%v%u = add i64 %s, 0\n",dst,source);
    else lb_printf(b,"  %%v%u = zext %s %s to i64\n",dst,ty,source);
  }else if (llvm_c_fp(t)) {
    const char *ty = air_llvm_c_type_name(t);
    lb_printf(b, "  %%v%u = select i1 true, %s %s, %s %s\n",
              dst, ty, source, ty, source);
  } else if (t == AIR_LLVM_C_PTR || llvm_c_byval(t)||air_lc_tag(t)==AIR_LC_SRET) {
    lb_printf(b, "  %%v%u = ptrtoint ptr %s to i64\n", dst, source);
  } else if (llvm_c_int_bits(t) == 64) {
    lb_printf(b, "  %%v%u = add i64 %s, 0\n", dst, source);
  } else {
    unsigned bits = llvm_c_int_bits(t);
    if (!bits) return 0;
    lb_printf(b, "  %%v%u = %s i%u %s to i64\n", dst,
              llvm_c_signed(t) ? "sext" : "zext", bits, source);
  }
  return 1;
}
/* AIR -> ABI: the frontend already applied the actual C conversion.
 * Re-express the normalized word at the exact ABI width; no new arithmetic
 * conversion or widening from f32 to double is allowed at fixed calls. */
static int lb_c_to_abi(AirLlvmBuf *b, char *out, size_t cap, unsigned tmp,
                       AirLlvmCType t, unsigned src, AirType carrier) {
  if (t == AIR_LLVM_C_VOID || !llvm_c_carrier_matches(t, carrier)) return 0;
  if(air_lc_tag(t)==AIR_LC_PIECE){
    unsigned p=air_lc_piece(t,0),n=air_lc_piece_size(p);const char *ty=llvm_c_piece_name(p);
    if(p>=AIR_LC_V16I8){
      lb_printf(b,"  %%cavp%u = inttoptr i64 %%v%u to ptr\n  %%cab%u = load %s, ptr %%cavp%u, align 1\n",tmp,src,tmp,ty,tmp);
    }else if(p==AIR_LC_PTR)lb_printf(b,"  %%cab%u = inttoptr i64 %%v%u to ptr\n",tmp,src);
    else if(p==AIR_LC_DOUBLE||p==8){snprintf(out,cap,"%%v%u",src);return 1;}
    else if(p==AIR_LC_FLOAT){
      lb_printf(b,"  %%cavw%u = bitcast double %%v%u to i64\n  %%cavl%u = trunc i64 %%cavw%u to i32\n  %%cab%u = bitcast i32 %%cavl%u to float\n",tmp,src,tmp,tmp,tmp,tmp);
    }else if(p==AIR_LC_V2F32){
      lb_printf(b,"  %%cavw%u = bitcast double %%v%u to i64\n  %%cab%u = bitcast i64 %%cavw%u to <2 x float>\n",tmp,src,tmp,tmp);
    }else if(n<8)lb_printf(b,"  %%cab%u = trunc i64 %%v%u to %s\n",tmp,src,ty);
    else return 0;
    snprintf(out,cap,"%%cab%u",tmp);
  }else if (llvm_c_fp(t) || llvm_c_int_bits(t) == 64) {
    snprintf(out, cap, "%%v%u", src);
  } else if (t == AIR_LLVM_C_PTR || llvm_c_byval(t)||air_lc_tag(t)==AIR_LC_SRET) {
    lb_printf(b, "  %%cab%u = inttoptr i64 %%v%u to ptr\n", tmp, src);
    snprintf(out, cap, "%%cab%u", tmp);
  } else {
    unsigned bits = llvm_c_int_bits(t);
    if (!bits) return 0;
    lb_printf(b, "  %%cab%u = trunc i64 %%v%u to i%u\n", tmp, src, bits);
    snprintf(out, cap, "%%cab%u", tmp);
  }
  return 1;
}
static int llvm_c_indirect_target(const AirLlvmCSignature *sig,unsigned block) {
  if(!sig||!sig->indirect_targets)return 0;
  for(unsigned j=0;j<sig->nindirect_targets;j++)if(sig->indirect_targets[j]==block)return 1;
  return 0;
}
static const char *llvm_c_check_fn(const AirFunction *f,
                                   const AirLlvmOptions *opts,
                                   const AirLlvmCSignature *sig) {
  if (!llvm_c_signature_valid(sig, f->argc) ||
      sig->variadic != !!f->is_vararg || (sig->variadic && sig->fixed_argc != f->argc))
    return "typed C LLVM: invalid function signature or variadic prefix";
  if(sig->returns_twice)return "typed C LLVM: unsupported returns-twice definition";
  if(sig->nindirect_targets>f->nb||!!sig->nindirect_targets!=!!sig->indirect_targets)
    return "typed C LLVM: invalid indirect target list";
  for(unsigned j=0;j<sig->nindirect_targets;j++){
    unsigned target=sig->indirect_targets[j];
    if(!target||target>=f->nb||(j&&sig->indirect_targets[j-1]>=target))
      return "typed C LLVM: invalid or duplicate indirect target";
  }
  for(unsigned j=0;j<f->nb;j++)if(f->block[j].exit==AIR_JMPI){
    unsigned v=f->block[j].result;
    if(!sig->nindirect_targets||v>=f->nv||air_int_width(f->v[v].type)!=64)
      return "typed C LLVM: invalid indirect branch source or missing target set";
  }
  if(sig->inline_policy!=AIR_LLVM_C_INLINE_NONE&&
     sig->inline_policy!=AIR_LLVM_C_INLINE_ALWAYS&&
     sig->inline_policy!=AIR_LLVM_C_INLINE_NEVER)
    return "typed C LLVM: invalid function inlining policy";
  if (!air_llvm_c_visibility_spelling(sig->visibility) ||
      (opts->is_internal && sig->visibility != AIR_LLVM_C_VIS_DEFAULT))
    return "typed C LLVM: invalid function visibility";
  if (!llvm_valid_c_ident(opts->fn_name))
    return "typed C LLVM: unsupported function symbol spelling";
  if (opts->win64_cc || opts->tls_fs_segment || opts->tls_aarch64_x28 ||
      f->has_setjmp || f->npins || f->nasms ||
      f->x64_realign_rsp || f->sysv_ret_abi!=llvm_c_ret_abi(sig->result))
    return "typed C LLVM: unsupported function ABI, nonlocal, TLS or asm state";
  if (f->ret_f64 != llvm_c_fp(sig->result))
    return "typed C LLVM: result ABI disagrees with AIR";
  for (unsigned j = 0; j < f->argc; ++j) {
    AirStackArg a=f->param_stack?f->param_stack[j]:(AirStackArg){0};
    bool byval=llvm_c_byval(sig->params[j]);
    if ((f->param_f64 ? f->param_f64[j] : 0) != llvm_c_fp(sig->params[j]) ||
        (byval?(a.size!=llvm_c_mem_size(sig->params[j])||a.align!=llvm_c_mem_align(sig->params[j])):(a.size!=0)))
      return "typed C LLVM: parameter ABI disagrees with AIR";
  }
  int va_checked=0;
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = f->v + i;
    if(!va_checked&&(v->op==AIR_C_REG_GUARD||air_is_f80_semantic(v->op)||air_is_i128_semantic(v->op)||v->op==AIR_VA_ARG||v->op==AIR_VA_COPY||v->op==AIR_VA_END||
                     v->op==AIR_SYSV_VA_START)){
      if(!air_valid(f))return "invalid AIR semantic operation or function";
      va_checked=1;
    }
    if (v->op == AIR_SEG_LOAD || v->op == AIR_RAW_ASM ||
        v->op == AIR_PIN_GET || v->op == AIR_PIN_SET || v->op == AIR_PIN_ADDR ||
        (v->op == AIR_IMM && v->symbol_kind != AIR_SYMBOL_NONE) ||
        (v->op == AIR_FRAME_ADDR && v->aux) || air_mem_has_unknown_mode(v))
      return "typed C LLVM: unsupported machine address/effect";
  }
  return NULL;
}
static const char *llvm_c_emit_call(AirLlvmBuf *b, unsigned *tmp_seq,
    const AirFunction *f, unsigned i, const AirValue *v,
    const AirLlvmCallbacks *cb, AirLlvmCCallSignature sig_cb, void *sig_ctx) {
  if ((unsigned)v->aux >= f->ncalls)
    return "typed C LLVM: call index out of range";
  const AirCall *c = &f->calls[v->aux];
  if (c->is_short > 1 ||
      c->has_vargc_val || c->x64_ms_abi || c->x64_tls_gd)
    return "typed C LLVM: unsupported call ABI";
  if (c->arg_start > f->ncall_args || c->nargs > f->ncall_args - c->arg_start)
    return "typed C LLVM: call arguments out of range";
  const AirLlvmCSignature *sig = sig_cb ? sig_cb(sig_ctx, c, i) : NULL;
  if (!llvm_c_signature_valid(sig, c->nargs)||sig->nindirect_targets||sig->indirect_targets)
    return "typed C LLVM: missing or invalid source call signature";
  if (sig->returns_twice && !c->is_short)
    return "typed C LLVM: unsupported indirect returns-twice call";
  /* This typed signature is the source-proven physical slot plan. */
  if (sig->variadic != c->is_vararg ||
      c->vararg_fixed != (sig->variadic ? sig->fixed_argc : 0))
    return "typed C LLVM: variadic call prefix disagrees with AIR";
  bool aggregate=llvm_c_address_return(sig->result);
  if (c->sysv_ret_abi!=llvm_c_ret_abi(sig->result)||c->ret_f64 != llvm_c_fp(sig->result) ||
      !llvm_c_carrier_matches(sig->result, v->type))
    return "typed C LLVM: call result disagrees with AIR";
  char callee[224], args[64][32];
  int semantic_memmove=0;
  if (c->is_short) {
    char sym[192]={0};
    AirLlvmSymKind kind=cb&&cb->resolve_call?cb->resolve_call(cb->ctx,c,sym,sizeof sym):AIR_LLVM_SYM_NONE;
    if(kind==AIR_LLVM_SYM_C_MEMMOVE){
      /* The producer's distinct resolver kind is the semantic provenance,
       * never just a C symbol called memmove. Validate the exact fixed
       * signature and constant bound again at the shared LLVM boundary. */
      if(strcmp(sym,"memmove")||c->nargs!=3||sig->variadic||
         sig->result!=AIR_LLVM_C_PTR||sig->params[0]!=AIR_LLVM_C_PTR||
         sig->params[1]!=AIR_LLVM_C_PTR||sig->params[2]!=AIR_LLVM_C_U64)
        return "typed C LLVM: invalid synthetic fixed memmove signature";
      unsigned n=f->call_args[c->arg_start+2].val;
      if(n>=i||f->v[n].op!=AIR_IMM||f->v[n].imm<=AIR_SMALL_COPY_MAX||
         f->v[n].imm>AIR_LLVM_C_MEMMOVE_MAX)
        return "typed C LLVM: invalid synthetic fixed memmove size";
      semantic_memmove=1;
    }else{
      if(kind!=AIR_LLVM_SYM_DIRECT||!llvm_valid_c_ident(sym))
        return "typed C LLVM: unresolved or non-direct C call symbol";
      snprintf(callee, sizeof callee, "@%s", sym);
    }
  } else {
    if (v->a >= i || air_int_width(f->v[v->a].type) != 64)
      return "typed C LLVM: invalid indirect callee address";
    lb_printf(b, "  %%cfn%u = inttoptr i64 %%v%u to ptr\n", i, v->a);
    snprintf(callee, sizeof callee, "%%cfn%u", i);
  }
  for (unsigned j = 0; j < c->nargs; ++j) {
    const AirCallArg *a = &f->call_args[c->arg_start + j];
    bool byval=llvm_c_byval(sig->params[j]);
    if ((byval?(a->on_stack.size!=llvm_c_mem_size(sig->params[j])||a->on_stack.align!=llvm_c_mem_align(sig->params[j])):(a->on_stack.size!=0)) ||
        a->val >= i || a->is_f64 != llvm_c_fp(sig->params[j]) ||
        !lb_c_to_abi(b, args[j], sizeof(args[j]), ++*tmp_seq, sig->params[j],
                     a->val, f->v[a->val].type))
      return "typed C LLVM: call argument disagrees with AIR";
    if(byval){
      /* A packed containing object can underalign this address. Materialize
       * private aligned storage before passing a byval align 8 pointer. */
      lb_printf(b,"  call void @llvm.memmove.p0.p0.i64(ptr %%abv%u, ptr %s, i64 %u, i1 false)\n",j,args[j],llvm_c_mem_size(sig->params[j]));
      snprintf(args[j],sizeof args[j],"%%abv%u",j);
    }
  }
  if(semantic_memmove){
    /* Alignment is deliberately not strengthened; LLVM memmove preserves
     * overlap including self copy, and returns no value. Recreate AIR's
     * ordinary memmove destination-pointer result without a library call. */
    unsigned n=f->call_args[c->arg_start+2].val;
    lb_printf(b,"  call void @llvm.memmove.p0.p0.i64(ptr %s, ptr %s, i64 %llu, i1 false)\n",
              args[0],args[1],(unsigned long long)f->v[n].imm);
    if(!lb_c_from_abi(b,i,AIR_LLVM_C_PTR,v->type,args[0]))
      return "typed C LLVM: synthetic memmove result conversion failed";
    return NULL;
  }
  if (sig->result == AIR_LLVM_C_VOID) lb_printf(b, "  call ");
  else lb_printf(b, "  %%cr%u = call ", i);
  lb_c_abi_type(b, sig->result, 1);
  if (sig->variadic) {
    /* The variadic call-site function type is an ABI requirement, e.g.
     * LLVM's x86-64 lowering uses it to set AL for vector arguments. The
     * type has the exact fixed prefix; only the actual operands carry
     * parameter attributes such as signext. */
    lb_printf(b, " (");
    for (unsigned j = 0; j < sig->fixed_argc; ++j)
      lb_printf(b, "%s, ", air_llvm_c_type_name(sig->params[j]));
    lb_printf(b, "...)");
  }
  lb_printf(b, " %s(", callee);
  for (unsigned j = 0; j < c->nargs; ++j) {
    if (j) lb_printf(b, ", ");
    lb_c_abi_type(b, sig->params[j], 0);
    lb_printf(b, " %s", args[j]);
  }
  lb_printf(b, ")%s\n",sig->returns_twice?" returns_twice":"");
  /* Native AIR represents an effect-only void call with a word placeholder;
   * the source signature producer guarantees that C does not read it as
   * an actual return value. Preserve a well-defined AIR placeholder. */
  if (sig->result == AIR_LLVM_C_VOID){
    if(sig->argc&&air_lc_tag(sig->params[0])==AIR_LC_SRET){
      if(!lb_c_from_abi(b,i,AIR_LLVM_C_PTR,v->type,args[0]))return "invalid sret result pointer";
    }else lb_printf(b, "  %%v%u = add i64 0, 0\n", i);
  }
  else if(aggregate){
    int64_t off=(int64_t)f->frame_size+c->sysv_ret_offset;
    if(off<0||off+16>f->frame_size||c->sysv_ret_offset>=0)
      return "typed C LLVM: aggregate call result home out of frame";
    const char *rt=air_llvm_c_type_name(sig->result);
    lb_printf(b,"  %%arh%u = getelementptr i8, ptr %%frame, i64 %lld\n",i,(long long)off);
    unsigned lanes=llvm_c_pieces(sig->result);
    if(lanes==1)lb_printf(b,"  store %s %%cr%u, ptr %%arh%u, align 1\n",rt,i,i);
    else for(unsigned lane=0;lane<lanes;lane++){
      const char *ty=air_llvm_c_type_name(llvm_c_piece(sig->result,lane));
      lb_printf(b,"  %%are%u_%u = extractvalue %s %%cr%u, %u\n"
                  "  %%arp%u_%u = getelementptr i8, ptr %%arh%u, i64 %u\n"
                  "  store %s %%are%u_%u, ptr %%arp%u_%u, align 1\n",
                  i,lane,rt,i,lane,i,lane,i,lane*8,ty,i,lane,i,lane);
    }
    lb_printf(b,"  %%v%u = ptrtoint ptr %%arh%u to i64\n",i,i);
  }else {
    char source[32];
    snprintf(source, sizeof source, "%%cr%u", i);
    if (!lb_c_from_abi(b, i, sig->result, v->type, source))
      return "typed C LLVM: call result conversion failed";
  }
  return NULL;
}

static const char *air_emit_llvm_fn_str_impl(char **out_str, size_t *out_len,
                                 const AirFunction *f,
                                 const AirLlvmOptions *opts,
                                 const AirLlvmCallbacks *cb,
                                 const AirLlvmCSignature *sig,
                                 AirLlvmCCallSignature sig_cb, void *sig_ctx) {
  if (!out_str || !out_len || !f || !opts || !opts->fn_name || !llvm_valid_ident(opts->fn_name))
    return "invalid arguments";
  if (opts->is_internal < 0 || opts->is_internal > 1 ||
      opts->no_red_zone < 0 || opts->no_red_zone > 1 ||
      opts->tls_fs_segment < 0 || opts->tls_fs_segment > 1 ||
      opts->win64_cc < 0 || opts->win64_cc > 1 ||
      opts->tls_aarch64_x28 < 0 || opts->tls_aarch64_x28 > 1)
    return "invalid LLVM option flag (expected 0 or 1)";
  if (!f->nb || !f->nv) return "empty function";
  if (f->npins && f->nasms) return "pinned registers with inline asm";
  if (f->bc_fail_fn) return "bounds check";
  if (!sig&&(f->sysv_ret_abi || f->param_stack)) return "aggregate ABI";
  if (f->argc > 64) return "too many parameters";
  if (sig) {
    const char *why = llvm_c_check_fn(f, opts, sig);
    if (why) return why;
  }

  for (unsigned i = 0; i < f->nvars; ++i) {
    if (f->vars[i].type == AIR_SVEC)
      return "vector virtual slot";
  }
  for (unsigned i = 0; i < f->nv; ++i) {
    if (f->v[i].type == AIR_SVEC)
      return "vector value";
  }

  AirLlvmBuf buf = {.typed_c = sig != NULL};
  const char *err = NULL;
  unsigned tmp_seq = 0;
  unsigned switch_budget=AIR_MAX_VALUES, switch_keys=AIR_MAX_VALUES;

  /* Function header. An externally visible C definition must remain
   * preemptible unless the module contract explicitly says otherwise. */
  if (sig) {
    lb_printf(&buf, "define %s%s", opts->is_internal ? "internal " : "",
              air_llvm_c_visibility_spelling(sig->visibility));
    lb_c_abi_type(&buf, sig->result, 1);
    lb_printf(&buf, " @%s(", opts->fn_name);
    for (unsigned i = 0; i < f->argc; ++i) {
      if (i) lb_printf(&buf, ", ");
      lb_c_abi_type(&buf, sig->params[i], 0);
      lb_printf(&buf, " %%p%u", i);
    }
    if(sig->variadic)lb_printf(&buf, f->argc?", ...":"...");
  } else {
    lb_printf(&buf, "define %s%s%s @%s(",
              opts->is_internal ? "internal " : "dso_local ",
              opts->win64_cc ? "win64cc " : "",
              f->ret_f64 ? "double" : "i64", opts->fn_name);
    for (unsigned i = 0; i < f->argc; ++i) {
      int is_f64 = f->param_f64 && f->param_f64[i];
      lb_printf(&buf, "%s%s %%p%u", i ? ", " : "", is_f64 ? "double" : "i64", i);
    }
  }
  lb_printf(&buf, ") \"frame-pointer\"=\"all\"%s%s%s {\nentry:\n",
            opts->no_red_zone ? " noredzone" : "",
            opts->tls_aarch64_x28 ? " \"target-features\"=\"+reserve-x28\"" : "",
            sig&&sig->inline_policy==AIR_LLVM_C_INLINE_ALWAYS ? " alwaysinline" :
            sig&&sig->inline_policy==AIR_LLVM_C_INLINE_NEVER ? " noinline" : "");

  /* Logical frame alloca: covers [-frame_size .. +neg_span + 16 + extra_frame]. */
  int64_t frame_neg = f->frame_size > 0 ? (int64_t)f->frame_size : 0;
  int64_t frame_pos = (int64_t)(f->neg_span > 0 ? f->neg_span : 0) + 16 +
                      (int64_t)(f->extra_frame > 0 ? f->extra_frame : 0) + 64;
  int64_t frame_total = frame_neg + frame_pos;
  if (frame_total < 16) frame_total = 16;
  lb_printf(&buf, "  %%frame = alloca [%lld x i8], align 16\n",
            (long long)frame_total);

  /* Reusable private byval temporaries, one per physical argument slot.
   * Their lifetime is this C function, not an iteration of a call loop. */
  if(sig){
    unsigned byval_size[64]={0};
    for(unsigned j=0;j<f->ncalls;j++){
      const AirCall *c=&f->calls[j];
      if(c->nargs>64||c->arg_start>f->ncall_args||c->nargs>f->ncall_args-c->arg_start)continue;
      for(unsigned k=0;k<c->nargs;k++)
        if(f->call_args[c->arg_start+k].on_stack.size>byval_size[k])
          byval_size[k]=f->call_args[c->arg_start+k].on_stack.size;
    }
    for(unsigned j=0;j<64;j++)if(byval_size[j]){
      if(byval_size[j]>AIR_SMALL_COPY_MAX){err="oversized byval home";break;}
      lb_printf(&buf,"  %%abv%u = alloca [%u x i8], align 16\n",j,byval_size[j]);
    }
  }
  /* Virtual slot allocas */
  for (unsigned s = 0; s < f->nvars; ++s) {
    const char *st = llvm_val_type(f->vars[s].type);
    lb_printf(&buf, "  %%s%u = alloca %s, align 8\n", s, st);
    if (llvm_is_f64_type(f->vars[s].type))
      lb_printf(&buf, "  store double 0.0, ptr %%s%u, align 8\n", s);
    else if (llvm_is_f32_type(f->vars[s].type))
      lb_printf(&buf, "  store float 0.0, ptr %%s%u, align 4\n", s);
    else
      lb_printf(&buf, "  store i64 0, ptr %%s%u, align 8\n", s);
  }
  /* Pinned-register local allocas (HolyC `reg` variables; promoted to SSA by LLVM). */
  for (int p = 0; p < f->npins; ++p) {
    lb_printf(&buf, "  %%pin%d = alloca i64, align 8\n"
                    "  store i64 0, ptr %%pin%d, align 8\n",
              p, p);
  }
  lb_printf(&buf, "  br label %%b0\n");

  /* Track whether each AIR value has been defined in its block (for sanity). */
  for (unsigned k = 0; k < f->nb && !err && !buf.oom; ++k) {
    const AirBlock *blk = &f->block[k];
    char cur_bb[32];
    snprintf(cur_bb, sizeof cur_bb, "b%u", k);
    lb_printf(&buf, "b%u:\n", k);
    for (unsigned i = blk->start; i < blk->end && !err && !buf.oom; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP) continue;
      AirType vt = v->type;

      switch (v->op) {
      case AIR_LADDR:
        if(!sig||v->type!=AIR_U64||v->a||v->b||v->c||v->imm||v->aux<0||
           !llvm_c_indirect_target(sig,(unsigned)v->aux)){
          err="unproven LLVM label address";break;
        }
        lb_printf(&buf,"  %%v%u = ptrtoint ptr blockaddress(@%s, %%b%u) to i64\n",
                  i,opts->fn_name,(unsigned)v->aux);
        break;
      case AIR_ARG: {
        unsigned idx = (unsigned)v->imm;
        if (idx >= f->argc) { err = "arg index out of range"; break; }
        if (sig) {
          char source[32];
          snprintf(source, sizeof source, "%%p%u", idx);
          if (!lb_c_from_abi(&buf, i, sig->params[idx], vt, source))
            err = "typed C LLVM: parameter carrier disagrees with signature";
          break;
        }
        int param_f64 = f->param_f64 && f->param_f64[idx];
        if (vt == AIR_F64) {
          if (param_f64)
            lb_printf(&buf, "  %%v%u = fadd double %%p%u, -0.0\n", i, idx);
          else
            lb_printf(&buf, "  %%v%u = bitcast i64 %%p%u to double\n", i, idx);
        } else if (vt == AIR_F32) {
          if (param_f64) {
            lb_printf(&buf, "  %%v%u = fptrunc double %%p%u to float\n", i, idx);
          } else {
            lb_printf(&buf, "  %%at%u = trunc i64 %%p%u to i32\n"
                            "  %%v%u = bitcast i32 %%at%u to float\n",
                      i, idx, i, i);
          }
        } else {
          if (param_f64)
            lb_printf(&buf, "  %%v%u = bitcast double %%p%u to i64\n", i, idx);
          else
            lb_printf(&buf, "  %%v%u = add i64 %%p%u, 0\n", i, idx);
        }
        break;
      }
      case AIR_IMM: {
        if (vt == AIR_F64) {
          lb_printf(&buf, "  %%v%u = bitcast i64 %llu to double\n",
                    i, (unsigned long long)v->imm);
        } else if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = bitcast i32 %u to float\n",
                    i, (unsigned)(v->imm & 0xffffffffu));
        } else {
          lb_printf(&buf, "  %%v%u = add i64 0, %llu\n",
                    i, (unsigned long long)v->imm);
        }
        break;
      }
      case AIR_COPY: {
        AirType at = f->v[v->a].type;
        if (sig && vt == at && llvm_is_float_type(vt)) {
          const char *ty = llvm_val_type(vt);
          lb_printf(&buf, "  %%v%u = select i1 true, %s %%v%u, %s %%v%u\n",
                    i, ty, v->a, ty, v->a);
          break;
        }
        if (vt == AIR_F64) {
          if (at == AIR_F64)
            lb_printf(&buf, "  %%v%u = fadd double %%v%u, -0.0\n", i, v->a);
          else if (at == AIR_F32)
            lb_printf(&buf, "  %%v%u = fpext float %%v%u to double\n", i, v->a);
          else
            lb_printf(&buf, "  %%v%u = bitcast i64 %%v%u to double\n", i, v->a);
        } else if (vt == AIR_F32) {
          if (at == AIR_F32)
            lb_printf(&buf, "  %%v%u = fadd float %%v%u, -0.0\n", i, v->a);
          else if (at == AIR_F64)
            lb_printf(&buf, "  %%v%u = fptrunc double %%v%u to float\n", i, v->a);
          else {
            lb_printf(&buf, "  %%ct%u = trunc i64 %%v%u to i32\n"
                            "  %%v%u = bitcast i32 %%ct%u to float\n",
                      i, v->a, i, i);
          }
        } else {
          if (at == AIR_F64)
            lb_printf(&buf, "  %%v%u = bitcast double %%v%u to i64\n", i, v->a);
          else if (at == AIR_F32) {
            lb_printf(&buf, "  %%ct%u = bitcast float %%v%u to i32\n"
                            "  %%v%u = zext i32 %%ct%u to i64\n",
                      i, v->a, i, i);
          } else {
            lb_printf(&buf, "  %%v%u = add i64 %%v%u, 0\n", i, v->a);
          }
        }
        break;
      }
      case AIR_VGET: {
        unsigned s = (unsigned)v->imm;
        if (s >= f->nvars) { err = "vget out of range"; break; }
        AirType st = f->vars[s].type;
        if (vt == st) {
          lb_printf(&buf, "  %%v%u = load %s, ptr %%s%u, align 8\n",
                    i, llvm_val_type(st), s);
        } else if (vt == AIR_F64 && !llvm_is_float_type(st)) {
          lb_printf(&buf, "  %%vg%u = load i64, ptr %%s%u, align 8\n"
                          "  %%v%u = bitcast i64 %%vg%u to double\n",
                    i, s, i, i);
        } else if (!llvm_is_float_type(vt) && st == AIR_F64) {
          lb_printf(&buf, "  %%vg%u = load double, ptr %%s%u, align 8\n"
                          "  %%v%u = bitcast double %%vg%u to i64\n",
                    i, s, i, i);
        } else {
          err = "vget type mismatch";
        }
        break;
      }
      case AIR_VSET: {
        unsigned s = (unsigned)v->imm;
        if (s >= f->nvars) { err = "vset out of range"; break; }
        AirType st = f->vars[s].type;
        AirType at = f->v[v->a].type;
        if (st == at) {
          lb_printf(&buf, "  store %s %%v%u, ptr %%s%u, align 8\n",
                    llvm_val_type(st), v->a, s);
        } else if (st == AIR_F64) {
          unsigned t = ++tmp_seq;
          lb_coerce_to_f64(&buf, t, v->a, at);
          lb_printf(&buf, "  store double %%cf%u, ptr %%s%u, align 8\n", t, s);
        } else if (!llvm_is_float_type(st)) {
          unsigned t = ++tmp_seq;
          lb_coerce_to_i64(&buf, t, v->a, at);
          lb_printf(&buf, "  store i64 %%ci%u, ptr %%s%u, align 8\n", t, s);
        } else {
          err = "vset type mismatch";
        }
        break;
      }
      case AIR_FRAME_ADDR: {
        int64_t off = (int64_t)v->imm + frame_neg;
        if (off < 0 || off >= frame_total) { err = "frame_addr out of range"; break; }
        lb_printf(&buf, "  %%fp%u = getelementptr i8, ptr %%frame, i64 %lld\n"
                        "  %%v%u = ptrtoint ptr %%fp%u to i64\n",
                  i, (long long)off, i, i);
        break;
      }
      case AIR_PIN_GET: {
        int pin_idx = -1;
        for (int p = 0; p < f->npins; ++p) {
          if (f->pin_regs[p] == v->aux) { pin_idx = p; break; }
        }
        if (pin_idx < 0) { err = "pin_get out of range"; break; }
        if (vt == AIR_F64) {
          lb_printf(&buf, "  %%pg%u = load i64, ptr %%pin%d, align 8\n"
                          "  %%v%u = bitcast i64 %%pg%u to double\n",
                    i, pin_idx, i, i);
        } else {
          lb_printf(&buf, "  %%v%u = load i64, ptr %%pin%d, align 8\n", i, pin_idx);
        }
        break;
      }
      case AIR_PIN_SET: {
        int pin_idx = -1;
        for (int p = 0; p < f->npins; ++p) {
          if (f->pin_regs[p] == v->aux) { pin_idx = p; break; }
        }
        if (pin_idx < 0) { err = "pin_set out of range"; break; }
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  store i64 %%ci%u, ptr %%pin%d, align 8\n", ta, pin_idx);
        break;
      }
      case AIR_PIN_ADDR: {
        int pin_idx = v->aux;
        if (pin_idx < 0 || pin_idx >= f->npins) { err = "pin_addr out of range"; break; }
        lb_printf(&buf, "  %%v%u = ptrtoint ptr %%pin%d to i64\n", i, pin_idx);
        break;
      }
      case AIR_DATA_ADDR:
      case AIR_SHORT_ADDR: {
        if (!cb || !cb->resolve_data) { err = "no data resolver"; break; }
        char sym[192];
        AirLlvmSymKind sk = cb->resolve_data(cb->ctx, v->aux,
                                             v->op == AIR_SHORT_ADDR,
                                             sym, sizeof(sym));
        if (sk == AIR_LLVM_SYM_NONE || sk == AIR_LLVM_SYM_C_MEMMOVE || !llvm_valid_ident(sym) ||
            (sig && (!llvm_valid_c_ident(sym) || sk == AIR_LLVM_SYM_SLOT))) {
          err = "unresolved data symbol";
          break;
        }
        if (sk == AIR_LLVM_SYM_SLOT) {
          lb_printf(&buf, "  %%dp%u = load i64, ptr @%s, align 8\n", i, sym);
          if (v->imm)
            lb_printf(&buf, "  %%v%u = add i64 %%dp%u, %llu\n",
                      i, i, (unsigned long long)v->imm);
          else
            lb_printf(&buf, "  %%v%u = add i64 %%dp%u, 0\n", i, i);
        } else {
          if (v->imm) {
            lb_printf(&buf, "  %%dp%u = getelementptr i8, ptr @%s, i64 %lld\n"
                            "  %%v%u = ptrtoint ptr %%dp%u to i64\n",
                      i, sym, (long long)v->imm, i, i);
          } else {
            lb_printf(&buf, "  %%v%u = ptrtoint ptr @%s to i64\n", i, sym);
          }
        }
        break;
      }
      case AIR_ZERO: {
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%z%u = icmp eq i64 %%ci%u, 0\n"
                        "  %%v%u = zext i1 %%z%u to i64\n",
                  i, t, i, i);
        break;
      }
      case AIR_NEG: {
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = sub i64 0, %%ci%u\n", i, t);
        break;
      }
      case AIR_BNOT: {
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = xor i64 %%ci%u, -1\n", i, t);
        break;
      }
      case AIR_SEXT:
      case AIR_ZEXT: {
        unsigned bits = (unsigned)v->aux * 8u;
        if (bits != 8 && bits != 16 && bits != 32) { err = "invalid ext width"; break; }
        unsigned t = ++tmp_seq;
        lb_coerce_to_i64(&buf, t, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%ex%u = trunc i64 %%ci%u to i%u\n"
                        "  %%v%u = %s i%u %%ex%u to i64\n",
                  i, t, bits, i, v->op == AIR_SEXT ? "sext" : "zext", bits, i);
        break;
      }
      case AIR_ADD: case AIR_SUB: case AIR_MUL:
      case AIR_AND: case AIR_OR: case AIR_XOR: {
        const char *op = v->op == AIR_ADD ? "add" :
                         v->op == AIR_SUB ? "sub" :
                         v->op == AIR_MUL ? "mul" :
                         v->op == AIR_AND ? "and" :
                         v->op == AIR_OR  ? "or"  : "xor";
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%v%u = %s i64 %%ci%u, %%ci%u\n", i, op, ta, tb);
        break;
      }
      case AIR_UMULHI: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%ua%u = zext i64 %%ci%u to i128\n"
                        "  %%ub%u = zext i64 %%ci%u to i128\n"
                        "  %%um%u = mul i128 %%ua%u, %%ub%u\n"
                        "  %%us%u = lshr i128 %%um%u, 64\n"
                        "  %%v%u = trunc i128 %%us%u to i64\n",
                  i, ta, i, tb, i, i, i, i, i, i, i);
        break;
      }
      case AIR_SDIV: case AIR_UDIV: case AIR_SMOD: case AIR_UMOD: {
        const char *op = v->op == AIR_SDIV ? "sdiv" :
                         v->op == AIR_UDIV ? "udiv" :
                         v->op == AIR_SMOD ? "srem" : "urem";
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%v%u = %s i64 %%ci%u, %%ci%u\n", i, op, ta, tb);
        break;
      }
      case AIR_SHL: case AIR_SHR: case AIR_SAR: {
        const char *op = v->op == AIR_SHL ? "shl" :
                         v->op == AIR_SHR ? "lshr" : "ashr";
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%sm%u = and i64 %%ci%u, 63\n"
                        "  %%v%u = %s i64 %%ci%u, %%sm%u\n",
                  i, tb, i, op, ta, i);
        break;
      }
      case AIR_ICMP: {
        const char *pred = llvm_icmp_pred(v->aux);
        if (!pred) { err = "invalid icmp predicate"; break; }
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%ic%u = icmp %s i64 %%ci%u, %%ci%u\n"
                        "  %%v%u = zext i1 %%ic%u to i64\n",
                  i, pred, ta, tb, i, i);
        break;
      }
      case AIR_SELECT: {
        unsigned tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, tc, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%sc%u = icmp ne i64 %%ci%u, 0\n", i, tc);
        if (vt == AIR_F64) {
          unsigned tb = ++tmp_seq, td = ++tmp_seq;
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_f64(&buf, td, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = select i1 %%sc%u, double %%cf%u, double %%cf%u\n",
                    i, i, tb, td);
        } else if (vt == AIR_F32) {
          unsigned tb = ++tmp_seq, td = ++tmp_seq;
          lb_coerce_to_f32(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_f32(&buf, td, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = select i1 %%sc%u, float %%cf%u, float %%cf%u\n",
                    i, i, tb, td);
        } else {
          unsigned tb = ++tmp_seq, td = ++tmp_seq;
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_i64(&buf, td, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = select i1 %%sc%u, i64 %%ci%u, i64 %%ci%u\n",
                    i, i, tb, td);
        }
        break;
      }
      case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV: {
        const char *op = v->op == AIR_FADD ? "fadd" :
                         v->op == AIR_FSUB ? "fsub" :
                         v->op == AIR_FMUL ? "fmul" : "fdiv";
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = %s float %%v%u, %%v%u\n", i, op, v->a, v->b);
        } else {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  %%v%u = %s double %%cf%u, %%cf%u\n", i, op, ta, tb);
        }
        break;
      }
      case AIR_FNEG: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = fneg float %%v%u\n", i, v->a);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = fneg double %%cf%u\n", i, ta);
        }
        break;
      }
      case AIR_FABS: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = call float @llvm.fabs.f32(float %%v%u)\n", i, v->a);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = call double @llvm.fabs.f64(double %%cf%u)\n", i, ta);
        }
        break;
      }
      case AIR_FSQRT: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = call float @llvm.sqrt.f32(float %%v%u)\n", i, v->a);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = call double @llvm.sqrt.f64(double %%cf%u)\n", i, ta);
        }
        break;
      }
      case AIR_FCMP: {
        const char *pred = llvm_fcmp_pred(v->aux);
        if (!pred) { err = "invalid fcmp predicate"; break; }
        if (f->v[v->a].type == AIR_F32 && f->v[v->b].type == AIR_F32) {
          lb_printf(&buf, "  %%fc%u = fcmp %s float %%v%u, %%v%u\n"
                          "  %%v%u = zext i1 %%fc%u to i64\n",
                    i, pred, v->a, v->b, i, i);
        } else {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  %%fc%u = fcmp %s double %%cf%u, %%cf%u\n"
                          "  %%v%u = zext i1 %%fc%u to i64\n",
                    i, pred, ta, tb, i, i);
        }
        break;
      }
      case AIR_I2F:
      case AIR_U2F: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = %s i64 %%ci%u to %s\n",
                  i, v->op == AIR_I2F ? "sitofp" : "uitofp", ta,
                  vt == AIR_F32 ? "float" : "double");
        break;
      }
      case AIR_F2I:
      case AIR_F2U: {
        const char *fn = v->op == AIR_F2I ? "llvm.fptosi.sat.i64.f64"
                                          : "llvm.fptoui.sat.i64.f64";
        unsigned ta = ++tmp_seq;
        lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%v%u = call i64 @%s(double %%cf%u)\n", i, fn, ta);
        break;
      }
      case AIR_FCONVERT: {
        AirType at = f->v[v->a].type;
        if (at == AIR_F32 && vt == AIR_F64)
          lb_printf(&buf, "  %%v%u = fpext float %%v%u to double\n", i, v->a);
        else if (at == AIR_F64 && vt == AIR_F32)
          lb_printf(&buf, "  %%v%u = fptrunc double %%v%u to float\n", i, v->a);
        else
          err = "unsupported fconvert";
        break;
      }
      case AIR_BITCAST_I2F: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%bf%u = trunc i64 %%ci%u to i32\n"
                          "  %%v%u = bitcast i32 %%bf%u to float\n",
                    i, ta, i, i);
        } else {
          lb_printf(&buf, "  %%v%u = bitcast i64 %%ci%u to double\n", i, ta);
        }
        break;
      }
      case AIR_BITCAST_F2I: {
        if (f->v[v->a].type == AIR_F32) {
          lb_printf(&buf, "  %%bf%u = bitcast float %%v%u to i32\n"
                          "  %%v%u = zext i32 %%bf%u to i64\n",
                    i, v->a, i, i);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%v%u = bitcast double %%cf%u to i64\n", i, ta);
        }
        break;
      }
      case AIR_C_REG_GUARD: {
        if(!sig||v->a>=i||air_int_width(f->v[v->a].type)!=64||vt!=AIR_U64||
           (v->aux!=32&&v->aux!=64)||v->imm>1||v->b||v->c){
          err="invalid typed LLVM tied register guard";break;
        }
        const char *effect=v->imm?"sideeffect ":"";
        if(v->aux==64)
          lb_printf(&buf,"  %%v%u = call i64 asm %s\"\", \"=r,0,~{dirflag},~{fpsr},~{flags}\"(i64 %%v%u)\n",
                    i,effect,v->a);
        else
          lb_printf(&buf,"  %%rg.in%u = trunc i64 %%v%u to i32\n"
                         "  %%rg.out%u = call i32 asm %s\"\", \"=r,0,~{dirflag},~{fpsr},~{flags}\"(i32 %%rg.in%u)\n"
                         "  %%v%u = zext i32 %%rg.out%u to i64\n",
                    i,v->a,i,effect,i,i,i);
        break;
      }
      case AIR_SYSV_VA_START: case AIR_VA_COPY: case AIR_VA_END: case AIR_VA_ARG: {
        if(!sig || (v->op==AIR_SYSV_VA_START&&!sig->variadic) ||
           v->a>=i || air_int_width(f->v[v->a].type)!=64 || v->imm ||
           (v->op==AIR_VA_COPY && (v->b>=i || air_int_width(f->v[v->b].type)!=64))){
          err="invalid typed C variadic cursor operation";break;
        }
        lb_printf(&buf,"  %%vap%u = inttoptr i64 %%v%u to ptr\n",i,v->a);
        if(v->op==AIR_VA_ARG){
          AirLlvmCType t;
          switch(v->aux){
          case AIR_VA_I32:t=AIR_LLVM_C_I32;break;
          case AIR_VA_U32:t=AIR_LLVM_C_U32;break;
          case AIR_VA_I64:t=AIR_LLVM_C_I64;break;
          case AIR_VA_U64:t=AIR_LLVM_C_U64;break;
          case AIR_VA_PTR:t=AIR_LLVM_C_PTR;break;
          case AIR_VA_F64:t=AIR_LLVM_C_F64;break;
          default:err="unsupported typed scalar va_arg";break;
          }
          if(err)break;
          if(vt!=(t==AIR_LLVM_C_F64?AIR_F64:
                  t==AIR_LLVM_C_I32||t==AIR_LLVM_C_I64?AIR_I64:AIR_U64) || v->b || v->c){
            err="typed va_arg carrier mismatch";break;
          }
          /* LLVM 19 x86 va_arg's custom inserter splits a machine
           * block. At O0 an input produced by a same-block load may otherwise
           * be reloaded from an uninitialized spill in the new blocks.
           * Force the cursor and outstanding values over an explicit IR edge;
           * optimized tiers may merge it after selecting the regular path. */
          lb_printf(&buf,"  br label %%vargsplit%u\nvargsplit%u:\n"
                        "  %%vaa%u = va_arg ptr %%vap%u, %s\n",
                    i,i,i,i,air_llvm_c_type_name(t));
          snprintf(cur_bb,sizeof cur_bb,"vargsplit%u",i);
          char from[32];snprintf(from,sizeof from,"%%vaa%u",i);
          if(!lb_c_from_abi(&buf,i,t,vt,from))err="typed va_arg result mismatch";
        }else{
          if(vt!=AIR_U64||v->aux||v->c||(v->op!=AIR_VA_COPY&&v->b)){
            err="invalid typed variadic cursor effect";break;
          }
          if(v->op==AIR_VA_COPY){
            lb_printf(&buf,"  %%vas%u = inttoptr i64 %%v%u to ptr\n"
                          "  call void @llvm.va_copy.p0(ptr %%vap%u, ptr %%vas%u)\n",i,v->b,i,i);
          }else lb_printf(&buf,"  call void @llvm.va_%s.p0(ptr %%vap%u)\n",
                         v->op==AIR_SYSV_VA_START?"start":"end",i);
          lb_printf(&buf,"  %%v%u = add i64 0, 0\n",i);
        }
        break;
      }
      case AIR_I128_BIN:case AIR_I128_SHIFT:case AIR_I128_FROM:case AIR_I128_TO:case AIR_I128_CMP:{
        if(!sig){err="i128 requires typed C LLVM";break;}
        lb_printf(&buf,"  %%ixap%u = inttoptr i64 %%v%u to ptr\n",i,v->a);
        if(v->op==AIR_I128_FROM){
          const char *op=v->aux==AIR_I128_SIGNED?"sext":v->aux==AIR_I128_UNSIGNED?"zext":
            v->aux==AIR_I128_FP_SIGNED?"fptosi":"fptoui";
          lb_printf(&buf,"  %%ixr%u = %s %s %%v%u to i128\n",i,op,llvm_val_type(f->v[v->b].type),v->b);
        }else if(v->op==AIR_I128_TO){
          lb_printf(&buf,"  %%ixa%u = load i128, ptr %%ixap%u, align 1\n",i,i);
          if(v->aux==AIR_I128_TRUTH)lb_printf(&buf,"  %%ixnz%u = icmp ne i128 %%ixa%u, 0\n  %%v%u = zext i1 %%ixnz%u to i64\n",i,i,i,i);
          else lb_printf(&buf,"  %%v%u = %s i128 %%ixa%u to %s\n",i,v->aux==AIR_I128_TRUNC?"trunc":v->aux==AIR_I128_FP_SIGNED?"sitofp":"uitofp",i,llvm_val_type(vt));
        }else{
          lb_printf(&buf,"  %%ixbp%u = inttoptr i64 %%v%u to ptr\n  %%ixb%u = load i128, ptr %%ixbp%u, align 1\n",i,v->b,i,i);
          if(v->op==AIR_I128_CMP){
            lb_printf(&buf,"  %%ixa%u = load i128, ptr %%ixap%u, align 1\n  %%ixcmp%u = icmp %s i128 %%ixa%u, %%ixb%u\n  %%v%u = zext i1 %%ixcmp%u to i64\n",i,i,i,llvm_icmp_pred(v->aux),i,i,i,i);
          }else if(v->op==AIR_I128_BIN&&v->aux>=AIR_I128_NEG){
            if(v->aux==AIR_I128_NEG)lb_printf(&buf,"  %%ixr%u = sub i128 0, %%ixb%u\n",i,i);
            else lb_printf(&buf,"  %%ixr%u = xor i128 %%ixb%u, -1\n",i,i);
          }else{
            if(v->op==AIR_I128_SHIFT&&(v->aux&AIR_I128_SHIFT_WORD))
              lb_printf(&buf,"  %%ixc%u = zext i64 %%v%u to i128\n",i,v->c);
            else lb_printf(&buf,"  %%ixcp%u = inttoptr i64 %%v%u to ptr\n  %%ixc%u = load i128, ptr %%ixcp%u, align 1\n",i,v->c,i,i);
            const char *bin[]={"add","sub","mul","udiv","sdiv","urem","srem","and","or","xor"};
            const char *shift[]={"shl","lshr","ashr"};
            lb_printf(&buf,"  %%ixr%u = %s i128 %%ixb%u, %%ixc%u\n",i,v->op==AIR_I128_BIN?bin[v->aux]:shift[v->aux&~AIR_I128_SHIFT_WORD],i,i);
          }
        }
        if(v->op!=AIR_I128_TO&&v->op!=AIR_I128_CMP)
          lb_printf(&buf,"  store i128 %%ixr%u, ptr %%ixap%u, align 1\n  %%v%u = add i64 %%v%u, 0\n",i,i,i,v->a);
        break;
      }
      case AIR_F80_LITERAL:case AIR_F80_BIN:case AIR_F80_FROM:case AIR_F80_TO:case AIR_F80_CMP:{
        if(!sig){err="F80 requires typed C LLVM";break;}
        lb_printf(&buf,"  %%exap%u = inttoptr i64 %%v%u to ptr\n",i,v->a);
        if(v->op==AIR_F80_LITERAL)
          lb_printf(&buf,"  store x86_fp80 0xK%04X%016llX, ptr %%exap%u, align 1\n", (unsigned)v->aux,(unsigned long long)v->imm,i);
        else if(v->op==AIR_F80_FROM){
          AirType bt=f->v[v->b].type;
          lb_printf(&buf,"  %%exr%u = %s %s %%v%u to x86_fp80\n",i,v->aux==AIR_F80_FLOAT?"fpext":v->aux==AIR_F80_SIGNED?"sitofp":"uitofp",llvm_val_type(bt),v->b);
          lb_printf(&buf,"  store x86_fp80 %%exr%u, ptr %%exap%u, align 1\n",i,i);
        }else if(v->op==AIR_F80_BIN||v->op==AIR_F80_CMP){
          lb_printf(&buf,"  %%exbp%u = inttoptr i64 %%v%u to ptr\n  %%exb%u = load x86_fp80, ptr %%exbp%u, align 1\n",i,v->b,i,i);
          if(v->op==AIR_F80_CMP){
            const char *pred[]={"oeq","une","olt","ole","ogt","oge"};
            lb_printf(&buf,"  %%exa%u = load x86_fp80, ptr %%exap%u, align 1\n  %%excmp%u = fcmp %s x86_fp80 %%exa%u, %%exb%u\n  %%v%u = zext i1 %%excmp%u to i64\n",i,i,i,pred[v->aux],i,i,i,i);
          }else{
            if(v->aux==AIR_F80_NEG)lb_printf(&buf,"  %%exr%u = fneg x86_fp80 %%exb%u\n",i,i);
            else{
              const char *op[]={"fadd","fsub","fmul","fdiv"};
              lb_printf(&buf,"  %%excp%u = inttoptr i64 %%v%u to ptr\n  %%exc%u = load x86_fp80, ptr %%excp%u, align 1\n  %%exr%u = %s x86_fp80 %%exb%u, %%exc%u\n",i,v->c,i,i,i,op[v->aux],i,i);
            }
            lb_printf(&buf,"  store x86_fp80 %%exr%u, ptr %%exap%u, align 1\n",i,i);
          }
        }else{
          lb_printf(&buf,"  %%exa%u = load x86_fp80, ptr %%exap%u, align 1\n",i,i);
          if(v->aux==AIR_F80_TRUTH)lb_printf(&buf,"  %%excmp%u = fcmp une x86_fp80 %%exa%u, 0xK00000000000000000000\n  %%v%u = zext i1 %%excmp%u to i64\n",i,i,i,i);
          else lb_printf(&buf,"  %%v%u = %s x86_fp80 %%exa%u to %s\n",i,v->aux==AIR_F80_FLOAT?"fptrunc":v->aux==AIR_F80_SIGNED?"fptosi":"fptoui",i,llvm_val_type(vt));
        }
        if(v->op!=AIR_F80_TO&&v->op!=AIR_F80_CMP)lb_printf(&buf,"  %%v%u = add i64 %%v%u, 0\n",i,v->a);
        break;
      }
      case AIR_LOAD: {
        unsigned width = (unsigned)v->aux & 15u;
        int is_signed = ((unsigned)v->aux & 16u) != 0;
        int is_fp = ((unsigned)v->aux & 32u) != 0;
        int is_vol = ((unsigned)v->aux & 64u) != 0;
        if (width != 1 && width != 2 && width != 4 && width != 8) {
          err = "invalid load width";
          break;
        }
        char lp_name[32];
        uint64_t relative;
        int from_frame = 0;
        if (f->v[v->a].op == AIR_FRAME_ADDR) {
          snprintf(lp_name, sizeof lp_name, "%%fp%u", v->a);
          from_frame = 1;
        } else if (f->v[v->a].op == AIR_PIN_ADDR) {
          snprintf(lp_name, sizeof lp_name, "%%pin%u", (unsigned)f->v[v->a].aux);
        } else if (!is_vol && llvm_const_frame_access(f, v->a, (uint64_t)frame_neg,
                                                    (uint64_t)frame_total, width, &relative)) {
          lb_printf(&buf, "  %%lp%u = getelementptr i8, ptr %%frame, i64 %llu\n",
                    i, (unsigned long long)relative);
          snprintf(lp_name, sizeof lp_name, "%%lp%u", i);
          from_frame = 1;
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%lp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
          snprintf(lp_name, sizeof lp_name, "%%lp%u", i);
        }
        const char *vol = is_vol ? "volatile " : "";
        const char *lreg = from_frame ? "lfr" : "v";
        if (is_fp && width == 8) {
          if (vt == AIR_F64)
            lb_printf(&buf, "  %%%s%u = load %sdouble, ptr %s, align 1\n", lreg, i, vol, lp_name);
          else
            lb_printf(&buf, "  %%%s%u = load %si64, ptr %s, align 1\n", lreg, i, vol, lp_name);
        } else if (is_fp && width == 4) {
          if (vt == AIR_F32)
            lb_printf(&buf, "  %%%s%u = load %sfloat, ptr %s, align 1\n", lreg, i, vol, lp_name);
          else if (vt == AIR_F64) {
            lb_printf(&buf, "  %%lf%u = load %sfloat, ptr %s, align 1\n"
                            "  %%%s%u = fpext float %%lf%u to double\n",
                      i, vol, lp_name, lreg, i, i);
          } else {
            lb_printf(&buf, "  %%li%u = load %si32, ptr %s, align 1\n"
                            "  %%%s%u = zext i32 %%li%u to i64\n",
                      i, vol, lp_name, lreg, i, i);
          }
        } else if (width == 8) {
          if (vt == AIR_F64)
            lb_printf(&buf, "  %%%s%u = load %sdouble, ptr %s, align 1\n", lreg, i, vol, lp_name);
          else
            lb_printf(&buf, "  %%%s%u = load %si64, ptr %s, align 1\n", lreg, i, vol, lp_name);
        } else {
          unsigned bits = width * 8u;
          lb_printf(&buf, "  %%lw%u = load %si%u, ptr %s, align 1\n"
                          "  %%%s%u = %s i%u %%lw%u to i64\n",
                    i, vol, bits, lp_name, lreg, i, is_signed ? "sext" : "zext", bits, i);
        }
        if (from_frame) {
          const char *ft = llvm_val_type(vt);
          lb_printf(&buf, "  %%v%u = freeze %s %%lfr%u\n", i, ft, i);
        }
        break;
      }
      case AIR_STORE: {
        unsigned width = (unsigned)v->aux & 15u;
        int is_fp = ((unsigned)v->aux & 32u) != 0;
        int is_vol = ((unsigned)v->aux & 64u) != 0;
        if (width != 1 && width != 2 && width != 4 && width != 8) {
          err = "invalid store width";
          break;
        }
        char sp_name[32];
        uint64_t relative;
        if (f->v[v->a].op == AIR_FRAME_ADDR) {
          snprintf(sp_name, sizeof sp_name, "%%fp%u", v->a);
        } else if (f->v[v->a].op == AIR_PIN_ADDR) {
          snprintf(sp_name, sizeof sp_name, "%%pin%u", (unsigned)f->v[v->a].aux);
        } else if (!is_vol && llvm_const_frame_access(f, v->a, (uint64_t)frame_neg,
                                                    (uint64_t)frame_total, width, &relative)) {
          lb_printf(&buf, "  %%sp%u = getelementptr i8, ptr %%frame, i64 %llu\n",
                    i, (unsigned long long)relative);
          snprintf(sp_name, sizeof sp_name, "%%sp%u", i);
        } else {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%sp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
          snprintf(sp_name, sizeof sp_name, "%%sp%u", i);
        }
        const char *vol = is_vol ? "volatile " : "";
        if (is_fp && width == 8) {
          unsigned tb = ++tmp_seq;
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  store %sdouble %%cf%u, ptr %s, align 1\n", vol, tb, sp_name);
        } else if (is_fp && width == 4) {
          if (f->v[v->b].type == AIR_F32) {
            lb_printf(&buf, "  store %sfloat %%v%u, ptr %s, align 1\n", vol, v->b, sp_name);
          } else if (f->v[v->b].type == AIR_F64) {
            lb_printf(&buf, "  %%sf%u = fptrunc double %%v%u to float\n"
                            "  store %sfloat %%sf%u, ptr %s, align 1\n",
                      i, v->b, vol, i, sp_name);
          } else {
            lb_printf(&buf, "  %%si%u = trunc i64 %%v%u to i32\n"
                            "  store %si32 %%si%u, ptr %s, align 1\n",
                      i, v->b, vol, i, sp_name);
          }
        } else if (width == 8) {
          unsigned tb = ++tmp_seq;
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  store %si64 %%ci%u, ptr %s, align 1\n", vol, tb, sp_name);
        } else {
          unsigned bits = width * 8u;
          unsigned tb = ++tmp_seq;
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  %%sw%u = trunc i64 %%ci%u to i%u\n"
                          "  store %si%u %%sw%u, ptr %s, align 1\n",
                    i, tb, bits, vol, bits, i, sp_name);
        }
        break;
      }
      case AIR_SEG_LOAD: {
        if (opts->tls_aarch64_x28) {
          lb_printf(&buf,
                    "  %%v%u = call i64 asm \"ldr $0, [x28, #$1]\", \"=r,i\"(i64 %llu)\n",
                    i, (unsigned long long)v->imm);
        } else {
          unsigned as = opts->tls_fs_segment ? 257u : 256u;
          lb_printf(&buf, "  %%sg%u = inttoptr i64 %llu to ptr addrspace(%u)\n"
                          "  %%v%u = load i64, ptr addrspace(%u) %%sg%u, align 8\n",
                    i, (unsigned long long)v->imm, as, i, as, i);
        }
        break;
      }
      case AIR_MEMORY: {
        if (!air_memory_fixed_size(v, air_memory_contract(v->op, v->aux))) {
          err = "invalid fixed memory kind or size"; break;
        }
        switch (air_memory_kind(v->op, v->aux)) {
        case AIR_MEM_COPY_SNAPSHOT: {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq;
          lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          lb_printf(&buf, "  %%md%u = inttoptr i64 %%ci%u to ptr\n"
                          "  %%ms%u = inttoptr i64 %%ci%u to ptr\n"
                          "  call void @llvm.memmove.p0.p0.i64(ptr %%md%u, ptr %%ms%u, i64 %llu, i1 false)\n"
                          "  %%v%u = add i64 %%ci%u, 0\n",
                    i, ta, i, tb, i, i, (unsigned long long)v->imm, i, ta);
          break;
        }
        case AIR_MEM_FILL_BYTE: {
          unsigned ta = ++tmp_seq;
          lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%md%u = inttoptr i64 %%ci%u to ptr\n"
                          "  call void @llvm.memset.p0.i64(ptr %%md%u, i8 %u, i64 %llu, i1 false)\n"
                          "  %%v%u = add i64 %%ci%u, 0\n",
                    i, ta, i, (unsigned)(v->aux & 0xff), (unsigned long long)v->imm, i, ta);
          break;
        }
        case AIR_MEM_COMPARE_DIFFERENT: {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq;
          lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
          uint64_t n = v->imm;
          if (n == 0 || n > 128) { err = "invalid memcmp_small size"; break; }
          lb_printf(&buf,
                    "  %%cml%u = inttoptr i64 %%ci%u to ptr\n"
                    "  %%cmr%u = inttoptr i64 %%ci%u to ptr\n"
                    "  br label %%cm_loop%u\n"
                    "cm_loop%u:\n"
                    "  %%cmi%u = phi i64 [ 0, %%%s ], [ %%cmx%u, %%cm_next%u ]\n"
                    "  %%cma%u = getelementptr inbounds i8, ptr %%cml%u, i64 %%cmi%u\n"
                    "  %%cmb%u = getelementptr inbounds i8, ptr %%cmr%u, i64 %%cmi%u\n"
                    "  %%cmva%u = load i8, ptr %%cma%u, align 1\n"
                    "  %%cmvb%u = load i8, ptr %%cmb%u, align 1\n"
                    "  %%cmeq%u = icmp eq i8 %%cmva%u, %%cmvb%u\n"
                    "  br i1 %%cmeq%u, label %%cm_next%u, label %%cm_done%u\n"
                    "cm_next%u:\n"
                    "  %%cmx%u = add i64 %%cmi%u, 1\n"
                    "  %%cmd%u = icmp ult i64 %%cmx%u, %llu\n"
                    "  br i1 %%cmd%u, label %%cm_loop%u, label %%cm_done%u\n"
                    "cm_done%u:\n"
                    "  %%v%u = phi i64 [ 1, %%cm_loop%u ], [ 0, %%cm_next%u ]\n",
                    i, ta, i, tb, i,
                    i, i, cur_bb, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i,
                    i, i, i, i, i, (unsigned long long)n, i, i, i,
                    i, i, i, i);
          snprintf(cur_bb, sizeof cur_bb, "cm_done%u", i);
          break;
        }
        default: err = "invalid memory mode"; break;
        }
        break;
      }

      case AIR_ATOMIC_RMW: {
        AirRmw rmw = air_rmw_decode(v->aux);
        if (!air_rmw_op_valid(rmw.op) || !air_rmw_width_valid(rmw.bytes)) {
          err = "invalid atomic_rmw";
          break;
        }
        const char *aop = rmw.op == AIR_RMW_ADD ? "add" :
                          rmw.op == AIR_RMW_SUB ? "sub" :
                          rmw.op == AIR_RMW_AND ? "and" :
                          rmw.op == AIR_RMW_OR  ? "or"  : "xor";
        unsigned bits = rmw.bytes * 8u;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%ap%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%v%u = atomicrmw %s ptr %%ap%u, i64 %%ci%u seq_cst, align 8\n",
                    i, aop, i, tb);
        } else {
          lb_printf(&buf, "  %%av%u = trunc i64 %%ci%u to i%u\n"
                          "  %%ao%u = atomicrmw %s ptr %%ap%u, i%u %%av%u seq_cst, align %u\n"
                          "  %%v%u = %s i%u %%ao%u to i64\n",
                    i, tb, bits, i, aop, i, bits, i, rmw.bytes,
                    i, rmw.signed_old ? "sext" : "zext", bits, i);
        }
        break;
      }
      case AIR_ATOMIC_CAS: {
        unsigned bytes = (unsigned)v->aux;
        if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) {
          err = "invalid atomic_cas width";
          break;
        }
        unsigned bits = bytes * 8u;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        lb_printf(&buf, "  %%cp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%cr%u = cmpxchg ptr %%cp%u, i64 %%ci%u, i64 %%ci%u seq_cst seq_cst, align 8\n"
                          "  %%v%u = extractvalue { i64, i1 } %%cr%u, 0\n",
                    i, i, tb, tc, i, i);
        } else {
          lb_printf(&buf, "  %%ce%u = trunc i64 %%ci%u to i%u\n"
                          "  %%cn%u = trunc i64 %%ci%u to i%u\n"
                          "  %%cr%u = cmpxchg ptr %%cp%u, i%u %%ce%u, i%u %%cn%u seq_cst seq_cst, align %u\n"
                          "  %%co%u = extractvalue { i%u, i1 } %%cr%u, 0\n"
                          "  %%v%u = zext i%u %%co%u to i64\n",
                    i, tb, bits, i, tc, bits, i, i, bits, i, bits, i, bytes,
                    i, bits, i, i, bits, i);
        }
        break;
      }
      case AIR_X64_ATOMIC_LOAD: {
        unsigned bytes = (unsigned)v->aux & 15u;
        if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) {
          err = "invalid atomic_load width";
          break;
        }
        unsigned bits = bytes * 8u;
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf, "  %%alp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%v%u = load atomic i64, ptr %%alp%u seq_cst, align 8\n", i, i);
        } else {
          lb_printf(&buf, "  %%alv%u = load atomic i%u, ptr %%alp%u seq_cst, align %u\n"
                          "  %%v%u = zext i%u %%alv%u to i64\n",
                    i, bits, i, bytes, i, bits, i);
        }
        break;
      }
      case AIR_X64_ATOMIC_EXCHANGE: {
        unsigned bytes = (unsigned)v->aux & 15u;
        if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8) {
          err = "invalid atomic_xchg width";
          break;
        }
        unsigned bits = bytes * 8u;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%axp%u = inttoptr i64 %%ci%u to ptr\n", i, ta);
        if (bits == 64) {
          lb_printf(&buf, "  %%v%u = atomicrmw xchg ptr %%axp%u, i64 %%ci%u seq_cst, align 8\n",
                    i, i, tb);
        } else {
          lb_printf(&buf, "  %%axv%u = trunc i64 %%ci%u to i%u\n"
                          "  %%axo%u = atomicrmw xchg ptr %%axp%u, i%u %%axv%u seq_cst, align %u\n"
                          "  %%v%u = zext i%u %%axo%u to i64\n",
                    i, tb, bits, i, i, bits, i, bytes, i, bits, i);
        }
        break;
      }
      case AIR_FMA: {
        if (vt == AIR_F32) {
          lb_printf(&buf, "  %%v%u = call float @llvm.fma.f32(float %%v%u, float %%v%u, float %%v%u)\n",
                    i, v->a, v->b, v->c);
        } else {
          unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
          lb_coerce_to_f64(&buf, ta, v->a, f->v[v->a].type);
          lb_coerce_to_f64(&buf, tb, v->b, f->v[v->b].type);
          lb_coerce_to_f64(&buf, tc, v->c, f->v[v->c].type);
          lb_printf(&buf, "  %%v%u = call double @llvm.fma.f64(double %%cf%u, double %%cf%u, double %%cf%u)\n",
                    i, ta, tb, tc);
        }
        break;
      }
      case AIR_BITOP: {
        int bop = (v->aux >> 1) & 3;
        int locked = v->aux & 1;
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf, "  %%bbo%u = ashr i64 %%ci%u, 3\n"
                        "  %%bbp%u = inttoptr i64 %%ci%u to ptr\n"
                        "  %%bp%u = getelementptr i8, ptr %%bbp%u, i64 %%bbo%u\n"
                        "  %%bbi%u = and i64 %%ci%u, 7\n"
                        "  %%bi8_%u = trunc i64 %%bbi%u to i8\n"
                        "  %%bmk%u = shl i8 1, %%bi8_%u\n",
                  i, tb, i, ta, i, i, i, i, tb, i, i, i, i);
        if (bop == 0) {
          if (locked)
            lb_printf(&buf, "  %%bol%u = load atomic i8, ptr %%bp%u seq_cst, align 1\n", i, i);
          else
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n", i, i);
        } else if (bop == 1) {
          if (locked) {
            lb_printf(&buf, "  %%bol%u = atomicrmw or ptr %%bp%u, i8 %%bmk%u seq_cst, align 1\n", i, i, i);
          } else {
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n"
                            "  %%bnw%u = or i8 %%bol%u, %%bmk%u\n"
                            "  store i8 %%bnw%u, ptr %%bp%u, align 1\n",
                      i, i, i, i, i, i, i);
          }
        } else if (bop == 2) {
          lb_printf(&buf, "  %%bnm%u = xor i8 %%bmk%u, -1\n", i, i);
          if (locked) {
            lb_printf(&buf, "  %%bol%u = atomicrmw and ptr %%bp%u, i8 %%bnm%u seq_cst, align 1\n", i, i, i);
          } else {
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n"
                            "  %%bnw%u = and i8 %%bol%u, %%bnm%u\n"
                            "  store i8 %%bnw%u, ptr %%bp%u, align 1\n",
                      i, i, i, i, i, i, i);
          }
        } else {
          if (locked) {
            lb_printf(&buf, "  %%bol%u = atomicrmw xor ptr %%bp%u, i8 %%bmk%u seq_cst, align 1\n", i, i, i);
          } else {
            lb_printf(&buf, "  %%bol%u = load i8, ptr %%bp%u, align 1\n"
                            "  %%bnw%u = xor i8 %%bol%u, %%bmk%u\n"
                            "  store i8 %%bnw%u, ptr %%bp%u, align 1\n",
                      i, i, i, i, i, i, i);
          }
        }
        lb_printf(&buf, "  %%bsh%u = lshr i8 %%bol%u, %%bi8_%u\n"
                        "  %%br1_%u = and i8 %%bsh%u, 1\n"
                        "  %%v%u = zext i8 %%br1_%u to i64\n",
                  i, i, i, i, i, i, i);
        break;
      }
      case AIR_STRLEN: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_printf(&buf,
                  "  %%slp%u = inttoptr i64 %%ci%u to ptr\n"
                  "  br label %%sl_loop%u\n"
                  "sl_loop%u:\n"
                  "  %%sli%u = phi i64 [ 0, %%%s ], [ %%sln%u, %%sl_loop%u ]\n"
                  "  %%slq%u = getelementptr inbounds i8, ptr %%slp%u, i64 %%sli%u\n"
                  "  %%slc%u = load i8, ptr %%slq%u, align 1\n"
                  "  %%slz%u = icmp eq i8 %%slc%u, 0\n"
                  "  %%sln%u = add i64 %%sli%u, 1\n"
                  "  br i1 %%slz%u, label %%sl_done%u, label %%sl_loop%u\n"
                  "sl_done%u:\n"
                  "  %%v%u = add i64 %%sli%u, 0\n",
                  i, ta, i, i, i, cur_bb, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "sl_done%u", i);
        break;
      }
      case AIR_PREFETCH: {
        unsigned ta = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        int rw = (v->aux & 4) ? 1 : 0;
        int loc = v->aux ? (v->aux & 3) : 3;
        lb_printf(&buf,
                  "  %%pfp%u = inttoptr i64 %%ci%u to ptr\n"
                  "  call void @llvm.prefetch.p0(ptr %%pfp%u, i32 %d, i32 %d, i32 1)\n",
                  i, ta, i, rw, loc);
        break;
      }
      case AIR_CLMUL: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf,
                  "  br label %%cm_l%u\n"
                  "cm_l%u:\n"
                  "  %%cmi%u = phi i64 [ 0, %%%s ], [ %%cmn%u, %%cm_l%u ]\n"
                  "  %%cma%u = phi i64 [ 0, %%%s ], [ %%cma2_%u, %%cm_l%u ]\n"
                  "  %%cmb%u = lshr i64 %%ci%u, %%cmi%u\n"
                  "  %%cmc%u = and i64 %%cmb%u, 1\n"
                  "  %%cm1_%u = icmp ne i64 %%cmc%u, 0\n",
                  i, i, i, cur_bb, i, i, i, cur_bb, i, i, i, tb, i, i, i, i, i);
        if (v->aux) {
          lb_printf(&buf,
                    "  %%cmsb%u = sub i64 64, %%cmi%u\n"
                    "  %%cmnz%u = icmp ne i64 %%cmi%u, 0\n"
                    "  %%cmsr%u = lshr i64 %%ci%u, %%cmsb%u\n"
                    "  %%cmsh%u = select i1 %%cmnz%u, i64 %%cmsr%u, i64 0\n",
                    i, i, i, i, i, ta, i, i, i, i);
        } else {
          lb_printf(&buf, "  %%cmsh%u = shl i64 %%ci%u, %%cmi%u\n", i, ta, i);
        }
        lb_printf(&buf,
                  "  %%cmt%u = select i1 %%cm1_%u, i64 %%cmsh%u, i64 0\n"
                  "  %%cma2_%u = xor i64 %%cma%u, %%cmt%u\n"
                  "  %%cmn%u = add i64 %%cmi%u, 1\n"
                  "  %%cmm%u = icmp ult i64 %%cmn%u, 64\n"
                  "  br i1 %%cmm%u, label %%cm_l%u, label %%cm_d%u\n"
                  "cm_d%u:\n"
                  "  %%v%u = add i64 %%cma2_%u, 0\n",
                  i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "cm_d%u", i);
        break;
      }
      case AIR_CUSE: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        unsigned long long need = (unsigned long long)v->imm;
        lb_printf(&buf,
                  "  %%cup1_%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%cup2_%u = inttoptr i64 %%ci%u to ptr\n"
                  "  br label %%cu_l%u\n"
                  "cu_l%u:\n"
                  "  %%cui%u = phi i64 [ 0, %%%s ], [ %%cui2_%u, %%cu_b%u ]\n"
                  "  %%cur%u = phi i64 [ 0, %%%s ], [ %%cur2_%u, %%cu_b%u ]\n"
                  "  %%cuok%u = icmp ult i64 %%cui%u, %%ci%u\n"
                  "  br i1 %%cuok%u, label %%cu_b%u, label %%cu_d%u\n"
                  "cu_b%u:\n"
                  "  %%cuq1_%u = getelementptr inbounds i8, ptr %%cup1_%u, i64 %%cui%u\n"
                  "  %%cuq2_%u = getelementptr inbounds i8, ptr %%cup2_%u, i64 %%cui%u\n"
                  "  %%cuc1_%u = load i8, ptr %%cuq1_%u, align 1\n"
                  "  %%cuc2_%u = load i8, ptr %%cuq2_%u, align 1\n"
                  "  %%cueq%u = icmp eq i8 %%cuc1_%u, %%cuc2_%u\n"
                  "  %%cur1_%u = add i64 %%cur%u, 1\n"
                  "  %%cur2_%u = select i1 %%cueq%u, i64 %%cur1_%u, i64 0\n"
                  "  %%cui2_%u = add i64 %%cui%u, 1\n"
                  "  %%cuh%u = icmp uge i64 %%cur2_%u, %llu\n"
                  "  %%cuhit%u = sub i64 %%cui2_%u, %llu\n"
                  "  br i1 %%cuh%u, label %%cu_d%u, label %%cu_l%u\n"
                  "cu_d%u:\n"
                  "  %%v%u = phi i64 [ %%ci%u, %%cu_l%u ], [ %%cuhit%u, %%cu_b%u ]\n",
                  i, ta, i, tb, i, i, i, cur_bb, i, i, i, cur_bb, i, i,
                  i, i, tc, i, i, i, i, i, i, i, i, i, i, i, i, i, i,
                  i, i, i, i, i, i, i, i, i, i, i, i, need, i, i, need,
                  i, i, i, i, i, tc, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "cu_d%u", i);
        break;
      }
      case AIR_STRCPY: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf,
                  "  %%scp_d%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%scp_s%u = inttoptr i64 %%ci%u to ptr\n"
                  "  br label %%scp_l%u\n"
                  "scp_l%u:\n"
                  "  %%scpi%u = phi i64 [ 0, %%%s ], [ %%scpn%u, %%scp_l%u ]\n"
                  "  %%scpq%u = getelementptr inbounds i8, ptr %%scp_s%u, i64 %%scpi%u\n"
                  "  %%scpp%u = getelementptr inbounds i8, ptr %%scp_d%u, i64 %%scpi%u\n"
                  "  %%scpc%u = load i8, ptr %%scpq%u, align 1\n"
                  "  store i8 %%scpc%u, ptr %%scpp%u, align 1\n"
                  "  %%scpz%u = icmp eq i8 %%scpc%u, 0\n"
                  "  %%scpn%u = add i64 %%scpi%u, 1\n"
                  "  br i1 %%scpz%u, label %%scp_d_%u, label %%scp_l%u\n"
                  "scp_d_%u:\n"
                  "  %%v%u = ptrtoint ptr %%scpp%u to i64\n",
                  i, ta, i, tb, i, i, i, cur_bb, i, i, i, i, i, i, i, i,
                  i, i, i, i, i, i, i, i, i, i, i, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "scp_d_%u", i);
        break;
      }
      case AIR_BLIT_KEY8: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        unsigned key = (unsigned)(v->imm & 0xffu);
        lb_printf(&buf,
                  "  %%bk_d%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%bk_s%u = inttoptr i64 %%ci%u to ptr\n"
                  "  br label %%bk_l%u\n"
                  "bk_l%u:\n"
                  "  %%bki%u = phi i64 [ 0, %%%s ], [ %%bkn%u, %%bk_b%u ]\n"
                  "  %%bko%u = icmp ult i64 %%bki%u, %%ci%u\n"
                  "  br i1 %%bko%u, label %%bk_b%u, label %%bk_e%u\n"
                  "bk_b%u:\n"
                  "  %%bkps%u = getelementptr inbounds i8, ptr %%bk_s%u, i64 %%bki%u\n"
                  "  %%bkpd%u = getelementptr inbounds i8, ptr %%bk_d%u, i64 %%bki%u\n"
                  "  %%bks%u = load i8, ptr %%bkps%u, align 1\n"
                  "  %%bkd%u = load i8, ptr %%bkpd%u, align 1\n"
                  "  %%bkeq%u = icmp eq i8 %%bks%u, %u\n"
                  "  %%bkres%u = select i1 %%bkeq%u, i8 %%bkd%u, i8 %%bks%u\n"
                  "  store i8 %%bkres%u, ptr %%bkpd%u, align 1\n"
                  "  %%bkn%u = add i64 %%bki%u, 1\n"
                  "  br label %%bk_l%u\n"
                  "bk_e%u:\n"
                  "  %%v%u = add i64 %%ci%u, 0\n",
                  i, ta, i, tb, i, i, i, cur_bb, i, i, i, i, tc, i, i, i,
                  i, i, i, i, i, i, i, i, i, i, i, i, i, key, i, i, i, i,
                  i, i, i, i, i, i, i, ta);
        snprintf(cur_bb, sizeof cur_bb, "bk_e%u", i);
        break;
      }
      case AIR_BYTE_SCAN_LUT: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_printf(&buf,
                  "  %%bsp%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%bsl%u = inttoptr i64 %%ci%u to ptr\n"
                  "  br label %%bs_loop%u\n"
                  "bs_loop%u:\n"
                  "  %%bsi%u = phi i64 [ 0, %%%s ], [ %%bsn%u, %%bs_loop%u ]\n"
                  "  %%bsq%u = getelementptr inbounds i8, ptr %%bsp%u, i64 %%bsi%u\n"
                  "  %%bsc%u = load i8, ptr %%bsq%u, align 1\n"
                  "  %%bsz%u = zext i8 %%bsc%u to i64\n"
                  "  %%bst%u = getelementptr inbounds i8, ptr %%bsl%u, i64 %%bsz%u\n"
                  "  %%bsv%u = load i8, ptr %%bst%u, align 1\n"
                  "  %%bsh%u = icmp ne i8 %%bsv%u, 0\n"
                  "  %%bsn%u = add i64 %%bsi%u, 1\n"
                  "  br i1 %%bsh%u, label %%bs_done%u, label %%bs_loop%u\n"
                  "bs_done%u:\n"
                  "  %%v%u = ptrtoint ptr %%bsq%u to i64\n",
                  i, ta, i, tb, i, i, i, cur_bb, i, i, i, i, i, i, i, i, i,
                  i, i, i, i, i, i, i, i, i, i, i, i, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "bs_done%u", i);
        break;
      }
      case AIR_BYTE_XLAT: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        lb_printf(&buf,
                  "  %%bxp%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%bxl%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%bxz%u = icmp eq i64 %%ci%u, 0\n"
                  "  br i1 %%bxz%u, label %%bx_done%u, label %%bx_loop%u\n"
                  "bx_loop%u:\n"
                  "  %%bxi%u = phi i64 [ 0, %%%s ], [ %%bxn%u, %%bx_loop%u ]\n"
                  "  %%bxq%u = getelementptr inbounds i8, ptr %%bxp%u, i64 %%bxi%u\n"
                  "  %%bxc%u = load i8, ptr %%bxq%u, align 1\n"
                  "  %%bxe%u = zext i8 %%bxc%u to i64\n"
                  "  %%bxt%u = getelementptr inbounds i8, ptr %%bxl%u, i64 %%bxe%u\n"
                  "  %%bxv%u = load i8, ptr %%bxt%u, align 1\n"
                  "  store i8 %%bxv%u, ptr %%bxq%u, align 1\n"
                  "  %%bxn%u = add i64 %%bxi%u, 1\n"
                  "  %%bxm%u = icmp ult i64 %%bxn%u, %%ci%u\n"
                  "  br i1 %%bxm%u, label %%bx_loop%u, label %%bx_done%u\n"
                  "bx_done%u:\n"
                  "  %%v%u = add i64 %%ci%u, 0\n",
                  i, ta, i, tc, i, tb, i, i, i, i, i, cur_bb, i, i, i, i, i,
                  i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, tb, i, i, i,
                  i, i, ta);
        snprintf(cur_bb, sizeof cur_bb, "bx_done%u", i);
        break;
      }
      case AIR_GF2P8AFFINE: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        unsigned imm8 = (unsigned)(v->imm & 0xffu);
        lb_printf(&buf,
                  "  br label %%gf_out%u\n"
                  "gf_out%u:\n"
                  "  %%gfk%u = phi i64 [ 0, %%%s ], [ %%gfk_n%u, %%gf_out_end%u ]\n"
                  "  %%gfo%u = phi i64 [ 0, %%%s ], [ %%gfo_n%u, %%gf_out_end%u ]\n"
                  "  %%gfsh%u = shl i64 %%gfk%u, 3\n"
                  "  %%gfx%u = lshr i64 %%ci%u, %%gfsh%u\n"
                  "  %%gfxb%u = and i64 %%gfx%u, 255\n"
                  "  br label %%gf_in%u\n"
                  "gf_in%u:\n"
                  "  %%gfj%u = phi i64 [ 0, %%gf_out%u ], [ %%gfj_n%u, %%gf_in%u ]\n"
                  "  %%gfb%u = phi i64 [ %u, %%gf_out%u ], [ %%gfb_n%u, %%gf_in%u ]\n"
                  "  %%gfjsh%u = shl i64 %%gfj%u, 3\n"
                  "  %%gfm%u = lshr i64 %%ci%u, %%gfjsh%u\n"
                  "  %%gfmb%u = and i64 %%gfm%u, 255\n"
                  "  %%gfa%u = and i64 %%gfxb%u, %%gfmb%u\n"
                  "  %%gfp%u = call i64 @llvm.ctpop.i64(i64 %%gfa%u)\n"
                  "  %%gfp1%u = and i64 %%gfp%u, 1\n"
                  "  %%gfpos%u = sub i64 7, %%gfj%u\n"
                  "  %%gfbit%u = shl i64 %%gfp1%u, %%gfpos%u\n"
                  "  %%gfb_n%u = xor i64 %%gfb%u, %%gfbit%u\n"
                  "  %%gfj_n%u = add i64 %%gfj%u, 1\n"
                  "  %%gfj_c%u = icmp ult i64 %%gfj_n%u, 8\n"
                  "  br i1 %%gfj_c%u, label %%gf_in%u, label %%gf_out_end%u\n"
                  "gf_out_end%u:\n"
                  "  %%gfb_s%u = shl i64 %%gfb_n%u, %%gfsh%u\n"
                  "  %%gfo_n%u = or i64 %%gfo%u, %%gfb_s%u\n"
                  "  %%gfk_n%u = add i64 %%gfk%u, 1\n"
                  "  %%gfk_c%u = icmp ult i64 %%gfk_n%u, 8\n"
                  "  br i1 %%gfk_c%u, label %%gf_out%u, label %%gf_done%u\n"
                  "gf_done%u:\n"
                  "  %%v%u = add i64 %%gfo_n%u, 0\n",
                  i, i,
                  i, cur_bb, i, i,
                  i, cur_bb, i, i,
                  i, i, i, ta, i, i, i, i,
                  i,
                  i, i, i, i,
                  i, imm8, i, i, i,
                  i, i, i, tb, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i,
                  i, i, i, i, i, i, i, i, i, i, i, i, i, i,
                  i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "gf_done%u", i);
        break;
      }
      case AIR_MEMCHR: {
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        lb_printf(&buf,
                  "  %%mcp%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%mcn%u = trunc i64 %%ci%u to i8\n"
                  "  %%mcz%u = icmp sle i64 %%ci%u, 0\n"
                  "  br i1 %%mcz%u, label %%mc_done%u, label %%mc_loop%u\n"
                  "mc_loop%u:\n"
                  "  %%mci%u = phi i64 [ 0, %%%s ], [ %%mcx%u, %%mc_next%u ]\n"
                  "  %%mcq%u = getelementptr inbounds i8, ptr %%mcp%u, i64 %%mci%u\n"
                  "  %%mcc%u = load i8, ptr %%mcq%u, align 1\n"
                  "  %%mcm%u = icmp eq i8 %%mcc%u, %%mcn%u\n"
                  "  br i1 %%mcm%u, label %%mc_hit%u, label %%mc_next%u\n"
                  "mc_next%u:\n"
                  "  %%mcx%u = add i64 %%mci%u, 1\n"
                  "  %%mcd%u = icmp ult i64 %%mcx%u, %%ci%u\n"
                  "  br i1 %%mcd%u, label %%mc_loop%u, label %%mc_done%u\n"
                  "mc_hit%u:\n"
                  "  %%mch%u = ptrtoint ptr %%mcq%u to i64\n"
                  "  br label %%mc_done%u\n"
                  "mc_done%u:\n"
                  "  %%v%u = phi i64 [ 0, %%%s ], [ 0, %%mc_next%u ], [ %%mch%u, %%mc_hit%u ]\n",
                  i, ta, i, tb, i, tc, i, i, i,
                  i, i, cur_bb, i, i, i, i, i, i, i, i, i, i, i, i, i,
                  i, i, i, i, i, tc, i, i, i,
                  i, i, i, i,
                  i, i, cur_bb, i, i, i);
        snprintf(cur_bb, sizeof cur_bb, "mc_done%u", i);
        break;
      }

      case AIR_V128_BIN_MEM: {
        const char *vop = v->aux == 0 ? "and" : v->aux == 1 ? "or" : v->aux == 2 ? "xor" : NULL;
        if (!vop) { err = "invalid v128_bin_mem op"; break; }
        unsigned ta = ++tmp_seq, tb = ++tmp_seq, tc = ++tmp_seq;
        lb_coerce_to_i64(&buf, ta, v->a, f->v[v->a].type);
        lb_coerce_to_i64(&buf, tb, v->b, f->v[v->b].type);
        lb_coerce_to_i64(&buf, tc, v->c, f->v[v->c].type);
        lb_printf(&buf,
                  "  %%vd%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%vl%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%vr%u = inttoptr i64 %%ci%u to ptr\n"
                  "  %%vla%u = load <2 x i64>, ptr %%vl%u, align 1\n"
                  "  %%vrb%u = load <2 x i64>, ptr %%vr%u, align 1\n"
                  "  %%vres%u = %s <2 x i64> %%vla%u, %%vrb%u\n"
                  "  store <2 x i64> %%vres%u, ptr %%vd%u, align 1\n"
                  "  %%v%u = add i64 %%ci%u, 0\n",
                  i, ta, i, tb, i, tc, i, i, i, i, i, vop, i, i, i, i, i, ta);
        break;
      }
      case AIR_WORD_BUILTIN: {
        AirWordBuiltinKind kind=air_word_builtin_kind(v->aux);
        unsigned bytes=air_word_builtin_bytes(v->aux),ta=++tmp_seq;
        lb_coerce_to_i64(&buf,ta,v->a,f->v[v->a].type);
        if(kind==AIR_WORD_OP_ROR){
          unsigned width=bytes*8u,count=air_word_builtin_count(v->aux);
          if(width==32){
            lb_printf(&buf,"  %%rotin%u = trunc i64 %%ci%u to i32\n"
                          "  %%rotr%u = lshr i32 %%rotin%u, %u\n"
                          "  %%rotl%u = shl i32 %%rotin%u, %u\n"
                          "  %%rotout%u = or i32 %%rotr%u, %%rotl%u\n"
                          "  %%v%u = zext i32 %%rotout%u to i64\n",
                         i,ta,i,i,count,i,i,32-count,i,i,i,i,i);
          }else{
            lb_printf(&buf,"  %%rotr%u = lshr i64 %%ci%u, %u\n"
                          "  %%rotl%u = shl i64 %%ci%u, %u\n"
                          "  %%v%u = or i64 %%rotr%u, %%rotl%u\n",
                         i,ta,count,i,ta,64-count,i,i,i);
          }
        }else if(kind==AIR_WORD_OP_CTZ){
          if (bytes == 8) {
            lb_printf(&buf, "  %%v%u = call i64 @llvm.cttz.i64(i64 %%ci%u, i1 false)\n", i, ta);
          } else if (bytes == 4) {
            lb_printf(&buf, "  %%ct%u = trunc i64 %%ci%u to i32\n"
                            "  %%cr%u = call i32 @llvm.cttz.i32(i32 %%ct%u, i1 false)\n"
                            "  %%v%u = zext i32 %%cr%u to i64\n",
                      i, ta, i, i, i, i);
          } else if (bytes == 2) {
            lb_printf(&buf, "  %%ct%u = trunc i64 %%ci%u to i16\n"
                            "  %%cr%u = call i16 @llvm.cttz.i16(i16 %%ct%u, i1 false)\n"
                            "  %%v%u = zext i16 %%cr%u to i64\n",
                      i, ta, i, i, i, i);
          } else {
            err = "invalid ctz width";
          }
        }else if(kind==AIR_WORD_OP_BSR&&bytes==4){
          lb_printf(&buf, "  %%bs%u = trunc i64 %%ci%u to i32\n"
                          "  %%bl%u = call i32 @llvm.ctlz.i32(i32 %%bs%u, i1 true)\n"
                          "  %%br%u = sub i32 31, %%bl%u\n"
                          "  %%v%u = zext i32 %%br%u to i64\n",
                    i, ta, i, i, i, i, i, i);
        }else if(kind==AIR_WORD_OP_BSR&&bytes==8){
          lb_printf(&buf, "  %%bl%u = call i64 @llvm.ctlz.i64(i64 %%ci%u, i1 true)\n"
                          "  %%v%u = sub i64 63, %%bl%u\n",
                    i, ta, i, i);
        }else if(kind==AIR_WORD_OP_POPCNT){
          lb_printf(&buf, "  %%v%u = call i64 @llvm.ctpop.i64(i64 %%ci%u)\n", i, ta);
        }else err="invalid word builtin mode";
        break;
      }
      case AIR_RAW_ASM: {
        if ((unsigned)v->aux >= f->nasms) { err = "raw_asm index out of range"; break; }
        const AirRawAsm *ra = &f->asms[v->aux];
        if (!ra->contract || !ra->bytes || !ra->len || ra->nrelocs ||
            ra->x64_fragment || ra->gpr_inputs || ra->gpr_outputs ||
            ra->gpr_pinned || ra->fpr_pinned) {
          err = "opaque or relocating raw_asm";
          break;
        }
        static const char *const kX64Gpr[16] = {
            "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
            "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
        lb_printf(&buf, "  call void asm sideeffect \".byte ");
        for (unsigned j = 0; j < ra->len; ++j)
          lb_printf(&buf, "%s0x%02x", j ? "," : "", (unsigned)ra->bytes[j]);
        lb_printf(&buf, "\", \"");
        int first_clob = 1;
        for (unsigned r = 0; r < 16; ++r) {
          if (ra->gpr_clobbers & (1u << r)) {
            lb_printf(&buf, "%s~{%s}", first_clob ? "" : ",", kX64Gpr[r]);
            first_clob = 0;
          }
        }
        for (unsigned r = 0; r < 16; ++r) {
          if (ra->fpr_clobbers & (1u << r)) {
            lb_printf(&buf, "%s~{xmm%u}", first_clob ? "" : ",", r);
            first_clob = 0;
          }
        }
        if (ra->flags_written) {
          lb_printf(&buf, "%s~{dirflag},~{fpsr},~{flags}", first_clob ? "" : ",");
          first_clob = 0;
        }
        if (ra->memory) {
          lb_printf(&buf, "%s~{memory}", first_clob ? "" : ",");
          first_clob = 0;
        }
        lb_printf(&buf, "\"()\n");
        break;
      }
      case AIR_X64_PAUSE: {
        lb_printf(&buf, "  call void asm sideeffect \"pause\", \"~{dirflag},~{fpsr},~{flags}\"()\n");
        break;
      }
      case AIR_CALL: {
        if (sig) {
          err = llvm_c_emit_call(&buf, &tmp_seq, f, i, v, cb, sig_cb, sig_ctx);
          break;
        }
        if ((unsigned)v->aux >= f->ncalls) { err = "call index out of range"; break; }
        const AirCall *c = &f->calls[v->aux];
        if (c->sysv_ret_abi || c->x64_ms_abi || c->x64_tls_gd) {
          err = "unsupported call ABI";
          break;
        }
        for (unsigned j = 0; j < c->nargs; ++j) {
          if (f->call_args[c->arg_start + j].on_stack.size) {
            err = "aggregate call argument";
            break;
          }
        }
        if (err) break;

        /* Coerce all call arguments into temporaries before the call. */
        unsigned arg_tmps[64];
        if (c->nargs > 64) { err = "too many call arguments"; break; }
        for (unsigned j = 0; j < c->nargs; ++j) {
          const AirCallArg *a = &f->call_args[c->arg_start + j];
          unsigned t = ++tmp_seq;
          arg_tmps[j] = t;
          if (a->is_f64)
            lb_coerce_to_f64(&buf, t, a->val, f->v[a->val].type);
          else
            lb_coerce_to_i64(&buf, t, a->val, f->v[a->val].type);
        }

        char callee_buf[224];
        if (c->is_short) {
          if (!cb || !cb->resolve_call) { err = "no call resolver"; break; }
          char sym[192];
          AirLlvmSymKind sk = cb->resolve_call(cb->ctx, c, sym, sizeof(sym));
          if (sk == AIR_LLVM_SYM_NONE || sk == AIR_LLVM_SYM_C_MEMMOVE || !llvm_valid_ident(sym)) {
            err = "unresolved call target";
            break;
          }
          if (sk == AIR_LLVM_SYM_SLOT) {
            lb_printf(&buf, "  %%cfn%u = load ptr, ptr @%s, align 8\n", i, sym);
            snprintf(callee_buf, sizeof(callee_buf), "%%cfn%u", i);
          } else {
            snprintf(callee_buf, sizeof(callee_buf), "@%s", sym);
          }
        } else {
          unsigned tf = ++tmp_seq;
          lb_coerce_to_i64(&buf, tf, v->a, f->v[v->a].type);
          lb_printf(&buf, "  %%cfn%u = inttoptr i64 %%ci%u to ptr\n", i, tf);
          snprintf(callee_buf, sizeof(callee_buf), "%%cfn%u", i);
        }

        const char *rt = c->ret_f64 ? "double" : "i64";
        int need_cast = (c->ret_f64 && !llvm_is_f64_type(vt)) ||
                        (!c->ret_f64 && llvm_is_f64_type(vt));
        lb_printf(&buf, "  %%%s%u = call %s%s %s(",
                  need_cast ? "cr" : "v", i,
                  opts->win64_cc ? "win64cc " : "", rt, callee_buf);
        for (unsigned j = 0; j < c->nargs; ++j) {
          const AirCallArg *a = &f->call_args[c->arg_start + j];
          lb_printf(&buf, "%s%s %%%s%u", j ? ", " : "",
                    a->is_f64 ? "double" : "i64",
                    a->is_f64 ? "cf" : "ci", arg_tmps[j]);
        }
        int is_ret_twice = 0;
        if (f->has_setjmp) {
          if (!c->is_short) {
            is_ret_twice = 1;
          } else if (strstr(callee_buf, "SetJmp") || strstr(callee_buf, "setjmp") ||
                     strstr(callee_buf, "getcontext") || strstr(callee_buf, "SysTry")) {
            is_ret_twice = 1;
          }
        }
        lb_printf(&buf, ")%s\n", is_ret_twice ? " #1" : "");
        if (need_cast) {
          if (c->ret_f64)
            lb_printf(&buf, "  %%v%u = bitcast double %%cr%u to i64\n", i, i);
          else
            lb_printf(&buf, "  %%v%u = bitcast i64 %%cr%u to double\n", i, i);
        }
        break;
      }
      default:
        err = air_opcode_name(v->op);
        break;
      }
    }
    if (err || buf.oom) break;

    /* Block terminator */
    switch (blk->exit) {
    case AIR_RET: {
      if (sig) {
        if (sig->result == AIR_LLVM_C_VOID) lb_printf(&buf, "  ret void\n");
        else if(llvm_c_address_return(sig->result)){
          if(blk->result>=f->nv||air_int_width(f->v[blk->result].type)!=64){
            err="typed C LLVM: invalid aggregate return home";break;
          }
          const char *rt=air_llvm_c_type_name(sig->result);
          lb_printf(&buf,"  %%rrh%u = inttoptr i64 %%v%u to ptr\n",k,blk->result);
          unsigned lanes=llvm_c_pieces(sig->result);
          if(lanes==1){
            lb_printf(&buf,"  %%rre%u_0 = load %s, ptr %%rrh%u, align 1\n  ret %s %%rre%u_0\n",k,rt,k,rt,k);
            break;
          }
          for(unsigned lane=0;lane<lanes;lane++){
            const char *ty=air_llvm_c_type_name(llvm_c_piece(sig->result,lane));
            lb_printf(&buf,"  %%rrp%u_%u = getelementptr i8, ptr %%rrh%u, i64 %u\n"
                          "  %%rre%u_%u = load %s, ptr %%rrp%u_%u, align 1\n",
                      k,lane,k,lane*8,k,lane,ty,k,lane);
            if(!lane)lb_printf(&buf,"  %%rrv%u_0 = insertvalue %s poison, %s %%rre%u_0, 0\n",k,rt,ty,k);
            else lb_printf(&buf,"  %%rrv%u_1 = insertvalue %s %%rrv%u_0, %s %%rre%u_1, 1\n",k,rt,k,ty,k);
          }
          lb_printf(&buf,"  ret %s %%rrv%u_1\n",rt,k);
        }else {
          char operand[32];
          if (blk->result >= f->nv ||
              !lb_c_to_abi(&buf, operand, sizeof operand, ++tmp_seq,
                           sig->result, blk->result, f->v[blk->result].type)) {
            err = "typed C LLVM: return carrier disagrees with signature";
            break;
          }
          lb_printf(&buf, "  ret %s %s\n", air_llvm_c_type_name(sig->result), operand);
        }
        break;
      }
      if (f->ret_f64) {
        unsigned tr = ++tmp_seq;
        lb_coerce_to_f64(&buf, tr, blk->result, f->v[blk->result].type);
        lb_printf(&buf, "  ret double %%cf%u\n", tr);
      } else {
        unsigned tr = ++tmp_seq;
        lb_coerce_to_i64(&buf, tr, blk->result, f->v[blk->result].type);
        lb_printf(&buf, "  ret i64 %%ci%u\n", tr);
      }
      break;
    }
    case AIR_JMPI:
      if(!sig||!sig->nindirect_targets||blk->result>=f->nv||
         air_int_width(f->v[blk->result].type)!=64){err="unproven LLVM indirect branch";break;}
      lb_printf(&buf,"  %%jptr%u = inttoptr i64 %%v%u to ptr\n"
                    "  indirectbr ptr %%jptr%u, [",k,blk->result,k);
      for(unsigned j=0;j<sig->nindirect_targets;j++)
        lb_printf(&buf,"%slabel %%b%u",j?", ":"",sig->indirect_targets[j]);
      lb_printf(&buf,"]\n");
      break;
    case AIR_JMP:
      lb_printf(&buf, "  br label %%b%u\n", blk->target);
      break;
    case AIR_NEXT:
      if (k + 1 >= f->nb) { err = "fallthrough past last block"; break; }
      lb_printf(&buf, "  br label %%b%u\n", k + 1);
      break;
    case AIR_JNZ: {
      unsigned tc = ++tmp_seq;
      lb_coerce_to_i64(&buf, tc, blk->result, f->v[blk->result].type);
      lb_printf(&buf, "  %%jc%u = icmp ne i64 %%ci%u, 0\n"
                      "  br i1 %%jc%u, label %%b%u, label %%b%u\n",
                k, tc, k, blk->target, air_jnz_false(blk, k));
      break;
    }
    case AIR_SWITCH: {
      /* Revalidate even generic AIR functions, which need not have passed
       * source CIR checking. Bound the total table and expanded range keys,
       * reject invalid target/key order/overlap before emitting anything. */
      if (blk->result>=f->nv||blk->result<blk->start||blk->result>=blk->end||
          !air_switch_valid(f,blk,&switch_budget)) { err = "invalid or oversized AIR switch"; break; }
      const AirSwitch *sw = &f->switches[blk->target];
      for(unsigned j=0;j<sw->count;j++){
        const AirSwitchCase *sc=&f->switch_cases[sw->start+j];
        if(sc->span>256||sc->span>=switch_keys){err="large switch key expansion";break;}
        switch_keys-=(unsigned)sc->span+1;
      }
      if(err)break;
      unsigned tc = ++tmp_seq;
      lb_coerce_to_i64(&buf, tc, blk->result, f->v[blk->result].type);
      lb_printf(&buf, "  switch i64 %%ci%u, label %%b%u [\n", tc, sw->default_block);
      for (unsigned j = 0; j < sw->count; ++j) {
        const AirSwitchCase *sc = &f->switch_cases[sw->start + j];
        if (sc->span > 256) { err = "large switch case span"; break; }
        for (uint64_t d = 0; d <= sc->span; ++d) {
          lb_printf(&buf, "    i64 %llu, label %%b%u\n",
                    (unsigned long long)(sc->key + d), sc->block);
        }
      }
      lb_printf(&buf, "  ]\n");
      break;
    }
    case AIR_TRAP:
      lb_printf(&buf, "  call void @llvm.trap()\n  unreachable\n");
      break;
    default:
      err = "unsupported terminator";
      break;
    }
  }

  lb_printf(&buf, "}\n\n");
  if (buf.oom) err = "out of memory";
  if (!err) {
    *out_str = buf.data;
    *out_len = buf.len;
    return NULL;
  }
  free(buf.data);
  return err;
}

const char *air_emit_llvm_fn_str(char **out_str, size_t *out_len,
                                 const AirFunction *f,
                                 const AirLlvmOptions *opts,
                                 const AirLlvmCallbacks *cb) {
  return air_emit_llvm_fn_str_impl(out_str, out_len, f, opts, cb, NULL, NULL, NULL);
}

const char *air_emit_llvm_c_fn_str(char **out_str, size_t *out_len,
    const AirFunction *f, const AirLlvmOptions *opts,
    const AirLlvmCallbacks *cb, const AirLlvmCSignature *sig,
    AirLlvmCCallSignature sig_cb, void *sig_ctx) {
  if (!sig) return "typed C LLVM: missing function signature";
  return air_emit_llvm_fn_str_impl(out_str, out_len, f, opts, cb, sig, sig_cb, sig_ctx);
}

const char *air_emit_llvm_c_fn(FILE *out, const AirFunction *f,
    const AirLlvmOptions *opts, const AirLlvmCallbacks *cb,
    const AirLlvmCSignature *sig, AirLlvmCCallSignature sig_cb, void *sig_ctx) {
  if (!out) return "invalid arguments";
  char *str = NULL; size_t len = 0;
  const char *why = air_emit_llvm_c_fn_str(&str, &len, f, opts, cb, sig, sig_cb, sig_ctx);
  if (why) return why;
  if (fwrite(str, 1, len, out) != len) why = "write failed";
  free(str);
  return why;
}

const char *air_emit_llvm_fn(FILE *out, const AirFunction *f,
                             const AirLlvmOptions *opts,
                             const AirLlvmCallbacks *cb) {
  if (!out) return "invalid arguments";
  char *str = NULL;
  size_t len = 0;
  const char *err = air_emit_llvm_fn_str(&str, &len, f, opts, cb);
  if (err) return err;
  if (fwrite(str, 1, len, out) != len) err = "write failed";
  free(str);
  return err;
}

const char *air_llvm_intrinsics_str(void) {
  return "declare double @llvm.fabs.f64(double)\n"
         "declare float @llvm.fabs.f32(float)\n"
         "declare double @llvm.sqrt.f64(double)\n"
         "declare float @llvm.sqrt.f32(float)\n"
         "declare double @llvm.fma.f64(double, double, double)\n"
         "declare float @llvm.fma.f32(float, float, float)\n"
         "declare i64 @llvm.fptosi.sat.i64.f64(double)\n"
         "declare i64 @llvm.fptoui.sat.i64.f64(double)\n"
         "declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1)\n"
         "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n"
         "declare void @llvm.memset.inline.p0.i64(ptr, i8, i64, i1)\n"
         "declare i64 @llvm.cttz.i64(i64, i1)\n"
         "declare i64 @llvm.ctpop.i64(i64)\n"
         "declare void @llvm.prefetch.p0(ptr, i32, i32, i32)\n"
         "declare i32 @llvm.cttz.i32(i32, i1)\n"
         "declare i16 @llvm.cttz.i16(i16, i1)\n"
         "declare i64 @llvm.ctlz.i64(i64, i1)\n"
         "declare i32 @llvm.ctlz.i32(i32, i1)\n"
         "declare void @llvm.trap()\n"
         "attributes #1 = { returns_twice }\n\n";
}

void air_emit_llvm_intrinsics(FILE *out) {
  if (!out) return;
  fputs(air_llvm_intrinsics_str(), out);
}
