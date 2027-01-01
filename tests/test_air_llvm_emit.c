#include "air/memory_ops.h"
#include "air/llvm_emit.h"
#include "air/block_ir.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void emit_text_fn(FILE *out, const char *air_src, const char *name, int no_red_zone) {
  AirTextError err = {0};
  AirTextProgram *prog = air_text_parse(air_src, strlen(air_src), &err);
  if (!prog) {
    fprintf(stderr, "parse failed for %s: %s (line %u)\n", name, err.message, err.line);
    exit(1);
  }
  AirLlvmOptions opts = {.fn_name = name, .is_internal = 0, .no_red_zone = no_red_zone};
  const char *why = air_emit_llvm_fn(out, air_text_function(prog), &opts, NULL);
  if (why) {
    fprintf(stderr, "air_emit_llvm_fn failed for %s: %s\n", name, why);
    exit(1);
  }
  air_text_free(prog);
}

/* A fixed offset into the logical frame must remain a pointer, but an
 * ordinary integer address, out-of-frame access, or volatile use must not
 * acquire that representation. The same address can have other users. */
enum { COMMUTE=1, VOL=2, SYMBOL=4, DYNAMIC=8, UNKNOWN_BASE=16 };
static void check_frame_offset(AirOp op, uint64_t delta, int width, unsigned flags,
                               int want_gep) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_I64},
    {.op=flags & UNKNOWN_BASE ? AIR_ARG : AIR_FRAME_ADDR, .type=AIR_I64, .imm=0},
    {.op=flags & DYNAMIC ? AIR_ARG : AIR_IMM, .type=AIR_U64, .imm=flags & DYNAMIC ? 0 : delta,
     .symbol_kind=flags & SYMBOL ? AIR_SYMBOL_WASM_TABLE : AIR_SYMBOL_NONE},
    {.op=op, .type=AIR_I64, .a=flags & COMMUTE ? 2:1, .b=flags & COMMUTE ? 1:2},
    {.op=AIR_STORE, .type=AIR_I64, .a=3, .b=0, .aux=width|(flags & VOL ? 64 : 0)},
    {.op=AIR_LOAD, .type=AIR_I64, .a=3, .aux=width|(flags & VOL ? 64 : 0)},
    {.op=AIR_XOR, .type=AIR_I64, .a=3, .b=5},
  };
  AirBlock block = {.start=0, .end=7, .result=6, .exit=AIR_RET};
  AirFunction fn = {.v=v, .nv=7, .block=&block, .nb=1, .argc=1, .frame_size=16};
  AirLlvmOptions opts = {.fn_name="offset"};
  char *ir = NULL;
  size_t len = 0;
  assert(!air_emit_llvm_fn_str(&ir, &len, &fn, &opts, NULL));
  assert(!!strstr(ir, "%sp4 = getelementptr i8, ptr %frame") == want_gep);
  assert(!!strstr(ir, "%lp5 = getelementptr i8, ptr %frame") == want_gep);
  assert(strstr(ir, "%v3 = ") && strstr(ir, " = add i64 %v3, 0"));
  free(ir);
}

static void check_f32_ops(void) {
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_F32, .imm=0x3f800000u},
    {.op=AIR_IMM, .type=AIR_F32, .imm=0x40000000u},
    {.op=AIR_IMM, .type=AIR_I64, .imm=1},
    {.op=AIR_SELECT, .type=AIR_F32, .a=2, .b=0, .c=1},
    {.op=AIR_BITCAST_I2F, .type=AIR_F32, .a=2},
    {.op=AIR_BITCAST_F2I, .type=AIR_I64, .a=0},
  };
  AirBlock block = {.start=0, .end=6, .result=5, .exit=AIR_RET};
  AirFunction fn = {.v=v, .nv=6, .block=&block, .nb=1};
  AirLlvmOptions opts = {.fn_name="f32ops"};
  assert(air_valid(&fn));
  char *ir = NULL;
  size_t len = 0;
  assert(!air_emit_llvm_fn_str(&ir, &len, &fn, &opts, NULL));
  assert(strstr(ir, "select i1 %sc3, float") != NULL);
  assert(strstr(ir, "trunc i64 %ci4 to i32") != NULL);
  assert(strstr(ir, "bitcast i32 %bf4 to float") != NULL);
  assert(strstr(ir, "bitcast float %v0 to i32") != NULL);
  free(ir);
}

/* Typed C ABI tests exercise exact LLVM boundary types, not lossier
 * native register classes. Optionally dump a standalone module for a
 * verifier/GCC interoperability oracle. */
typedef struct {
  const AirLlvmCSignature *sig;
  const char *target;
  int slot;
} TypedCall;
static const AirLlvmCSignature *typed_call_signature(void *ctx,
    const AirCall *call, unsigned value_id) {
  TypedCall *c = ctx;
  assert(call->nargs <= value_id);
  return c->sig;
}
static AirLlvmSymKind typed_resolve_call(void *ctx, const AirCall *call,
    char *buf, size_t cap) {
  (void)call;
  TypedCall *c = ctx;
  snprintf(buf, cap, "%s", c->target);
  return c->slot ? AIR_LLVM_SYM_SLOT : AIR_LLVM_SYM_DIRECT;
}
static AirType typed_carrier(AirLlvmCType t) {
  if (t == AIR_LLVM_C_F32) return AIR_F32;
  if (t == AIR_LLVM_C_F64) return AIR_F64;
  return AIR_U64;
}
static void typed_decl(FILE *out, const char *name, const AirLlvmCSignature *sig) {
  const char *attr = air_llvm_c_ext_attr(sig->result);
  fprintf(out, "declare %s%s%s @%s(", attr, *attr ? " " : "",
          air_llvm_c_type_name(sig->result), name);
  for (unsigned j = 0; j < sig->argc; ++j) {
    attr = air_llvm_c_ext_attr(sig->params[j]);
    fprintf(out, "%s%s%s%s", j ? ", " : "", air_llvm_c_type_name(sig->params[j]),
            *attr ? " " : "", attr);
  }
  fputs(")\n", out);
}
static void check_typed_case(FILE *out, const char *suffix,
                            const AirLlvmCSignature *sig, int call) {
  AirValue values[65] = {0};
  uint8_t param_f64[64] = {0};
  AirCallArg args[64] = {0};
  unsigned n = sig->argc;
  assert(n < 64);
  for (unsigned j = 0; j < n; ++j) {
    AirType ty = typed_carrier(sig->params[j]);
    values[j] = (AirValue){.op=AIR_ARG, .type=ty, .imm=j};
    args[j] = (AirCallArg){.val=j, .is_f64=ty==AIR_F32||ty==AIR_F64};
    param_f64[j] = args[j].is_f64;
  }
  char name[64], ref[64];
  snprintf(name, sizeof name, "air_%s_%s", call ? "bridge" : "identity", suffix);
  snprintf(ref, sizeof ref, "ref_%s", suffix);
  AirType rt = typed_carrier(sig->result);
  AirCall record = {.arg_start=0, .nargs=n, .is_short=1,
                    .ret_f64=rt==AIR_F32||rt==AIR_F64};
  TypedCall tc = {sig, ref, 0};
  AirLlvmCallbacks cb = {.ctx=&tc, .resolve_call=typed_resolve_call};
  unsigned count = n, result = 0;
  if (call) {
    result = count++;
    values[result] = (AirValue){.op=AIR_CALL, .type=rt, .aux=0};
  } else if (!n) {
    values[count++] = (AirValue){.op=AIR_IMM, .type=AIR_U64};
  }
  AirBlock block = {.start=0, .end=count, .exit=AIR_RET, .result=result};
  AirFunction f = {.v=values,.nv=count,.block=&block,.nb=1,.argc=n,
    .param_f64=param_f64,.ret_f64=rt==AIR_F32||rt==AIR_F64,
    .calls=call?&record:NULL,.ncalls=call?1:0,
    .call_args=call?args:NULL,.ncall_args=call?n:0};
  AirLlvmOptions opts = {.fn_name=name};
  char *ir = NULL;
  size_t len = 0;
  assert(air_valid(&f));
  const char *why=air_emit_llvm_c_fn_str(&ir,&len,&f,&opts,&cb,sig,
                                       typed_call_signature,&tc);
  if (why) fprintf(stderr, "typed ABI %s: %s\n", name, why);
  assert(!why);
  assert(ir && len && !strstr(ir, "dso_local"));
  char marker[128];
  const char *attr=air_llvm_c_ext_attr(sig->result);
  snprintf(marker,sizeof marker,"define %s%s%s @%s(",attr,*attr?" ":"",
           air_llvm_c_type_name(sig->result),name);
  assert(strstr(ir,marker));
  snprintf(marker,sizeof marker,"ret %s",air_llvm_c_type_name(sig->result));
  assert(strstr(ir,marker));
  if (call) {
    snprintf(marker,sizeof marker,"call %s%s%s @%s(",attr,*attr?" ":"",
             air_llvm_c_type_name(sig->result),ref);
    assert(strstr(ir,marker));
  }
  if (sig->result == AIR_LLVM_C_F32 || sig->result == AIR_LLVM_C_F64)
    assert(!strstr(ir,"fadd")); /* identity does not alter FP bits */
  if (out) {
    if (call) typed_decl(out,ref,sig);
    fputs(ir,out);
  }
  free(ir);
  /* Refuse bad descriptors without transferring an output buffer. */
  char *sentinel=(char *)"untouched";
  ir=sentinel;len=321;
  f.is_vararg=1;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opts,&cb,sig,
                                typed_call_signature,&tc));
  assert(ir==sentinel && len==321);
  f.is_vararg=0;
  if (call) {
    assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opts,&cb,sig,NULL,NULL));
    assert(ir==sentinel && len==321);
    tc.slot=1;
    assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opts,&cb,sig,
                                  typed_call_signature,&tc));
    assert(ir==sentinel && len==321);
    tc.slot=0;
    record.is_short=0;values[result].a=count; /* malformed indirect target */
    assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opts,&cb,sig,
                                  typed_call_signature,&tc));
    assert(ir==sentinel && len==321);
  }
}
static void check_typed_c_abi(FILE *out) {
  static const char *names[] = {"void","bool","i8","u8","i16","u16","i32","u32",
                                "i64","u64","ptr","f32","f64"};
  for (unsigned j=0;j<sizeof(names)/sizeof(names[0]);++j) {
    AirLlvmCType ty=(AirLlvmCType)j;
    AirLlvmCSignature sig={.result=ty,.params=j?&ty:NULL,.argc=j?1u:0u};
    check_typed_case(out,names[j],&sig,0);
    check_typed_case(out,names[j],&sig,1);
  }
  static const AirLlvmCType mix[] = {
    AIR_LLVM_C_I8,AIR_LLVM_C_U16,AIR_LLVM_C_PTR,AIR_LLVM_C_I32,AIR_LLVM_C_U64,
    AIR_LLVM_C_F32,AIR_LLVM_C_F64,AIR_LLVM_C_I64,AIR_LLVM_C_U64,
    AIR_LLVM_C_I32,AIR_LLVM_C_F32,AIR_LLVM_C_F64,AIR_LLVM_C_U8,AIR_LLVM_C_I64
  };
  AirLlvmCSignature sig={.result=AIR_LLVM_C_I64,.params=mix,.argc=sizeof(mix)/sizeof(mix[0])};
  check_typed_case(out,"mix",&sig,1);
}

static void check_typed_call_modes(void) {
  /* Native AIR has only normalized words/classes; the source callback is
   * the authority for the fixed prototype and actual promoted tail. */
  AirLlvmCType params[]={AIR_LLVM_C_PTR,AIR_LLVM_C_I32,AIR_LLVM_C_F64};
  AirLlvmCSignature fn_sig={.result=AIR_LLVM_C_I32,.params=params,.argc=3};
  AirLlvmCSignature call_sig=fn_sig;call_sig.variadic=1;call_sig.fixed_argc=1;
  TypedCall tc={&call_sig,"ref_variadic",0};
  AirLlvmCallbacks cb={.ctx=&tc,.resolve_call=typed_resolve_call};
  AirCall record={.nargs=3,.is_short=1,.is_vararg=1,.vararg_fixed=1};
  uint8_t param_f64[]={0,0,1};
  AirCallArg args[]={{.val=0},{.val=1},{.val=2,.is_f64=1}};
  AirValue values[]={
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_ARG,.type=AIR_I64,.imm=1},
    {.op=AIR_ARG,.type=AIR_F64,.imm=2},
    {.op=AIR_CALL,.type=AIR_I64,.aux=0}
  };
  AirBlock block={.start=0,.end=4,.exit=AIR_RET,.result=3};
  AirFunction f={.v=values,.nv=4,.block=&block,.nb=1,.argc=3,
    .param_f64=param_f64,.calls=&record,.ncalls=1,.call_args=args,.ncall_args=3};
  AirLlvmOptions opt={.fn_name="air_variadic_bridge"};
  char *ir=NULL;size_t len=0;
  assert(air_valid(&f));
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  assert(strstr(ir,"call i32 (ptr, ...) @ref_variadic(ptr "));
  assert(strstr(ir,"double %v2"));
  free(ir);ir=NULL;
  /* Distinguish machine argument count from source fixed prefix. */
  record.vararg_fixed=2;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  record.vararg_fixed=1;
  AirLlvmCType bad[]={AIR_LLVM_C_PTR,AIR_LLVM_C_I8,AIR_LLVM_C_F64};
  call_sig.params=bad;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  call_sig.params=params;
  record.is_short=0;values[3].a=0;
  /* Indirect variadic: the existing physical source callback supplies the
   * prototype prefix, not an inferred type from the callee carrier. */
  record.nargs=2;record.arg_start=1;
  call_sig=(AirLlvmCSignature){.result=AIR_LLVM_C_I32,.params=params+1,.argc=2,.variadic=1,.fixed_argc=1};
  assert(air_valid(&f));
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  assert(strstr(ir,"call i32 (i32, ...) %cfn3("));
  free(ir);ir=NULL;
  call_sig.fixed_argc=0;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  call_sig.fixed_argc=1;call_sig.returns_twice=1;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  /* Same values: caller's first parameter is now a source function
   * pointer; only following two args belong to the indirect prototype. */
  record.is_vararg=0;record.vararg_fixed=0;record.nargs=2;record.arg_start=1;
  call_sig=(AirLlvmCSignature){.result=AIR_LLVM_C_I32,.params=params+1,.argc=2};
  opt.fn_name="air_indirect_bridge";
  assert(air_valid(&f));
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  assert(strstr(ir,"inttoptr i64 %v0 to ptr"));
  assert(strstr(ir,"call i32 %cfn3(i32 "));
  assert(strstr(ir,"double %v2"));
  free(ir);
}

static AirLlvmSymKind move_resolver(void *ctx,const AirCall *call,char *buf,size_t cap){
  (void)call;
  snprintf(buf,cap,"memmove");
  return *(AirLlvmSymKind *)ctx;
}
static void check_typed_large_copy(void){
  AirLlvmCType params[]={AIR_LLVM_C_PTR,AIR_LLVM_C_PTR,AIR_LLVM_C_U64};
  AirLlvmCSignature fn_sig={.result=AIR_LLVM_C_PTR,.params=params,.argc=2};
  AirLlvmCSignature call_sig={.result=AIR_LLVM_C_PTR,.params=params,.argc=3};
  TypedCall tc={&call_sig,"memmove",0};
  AirLlvmSymKind kind=AIR_LLVM_SYM_C_MEMMOVE;
  AirLlvmCallbacks cb={.ctx=&kind,.resolve_call=move_resolver};
  AirCall call={.nargs=3,.is_short=1};
  AirCallArg args[]={{.val=0},{.val=1},{.val=2}};
  AirValue values[]={
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=304},
    {.op=AIR_CALL,.type=AIR_U64,.aux=0}
  };
  AirBlock block={.start=0,.end=4,.exit=AIR_RET,.result=3};
  AirFunction f={.v=values,.nv=4,.block=&block,.nb=1,.argc=2,
    .calls=&call,.ncalls=1,.call_args=args,.ncall_args=3};
  AirLlvmOptions opt={.fn_name="air_copy_bridge"};char *ir=NULL;size_t len=0;
  assert(air_valid(&f));
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  assert(strstr(ir,"call void @llvm.memmove.p0.p0.i64"));
  assert(strstr(ir,"i64 304, i1 false)"));assert(!strstr(ir,"call ptr @memmove("));free(ir);ir=NULL;
  /* The same user symbol and signature do not imply synthetic provenance. */
  kind=AIR_LLVM_SYM_DIRECT;
  assert(!air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc));
  assert(strstr(ir,"call ptr @memmove("));assert(!strstr(ir,"call void @llvm.memmove"));free(ir);ir=NULL;
  kind=AIR_LLVM_SYM_C_MEMMOVE;
  values[2].imm=128;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc)&&!ir);
  values[2].imm=AIR_LLVM_C_MEMMOVE_MAX+1u;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc)&&!ir);
  values[2]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1};
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc)&&!ir);
  values[2]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=304};
  call_sig.result=AIR_LLVM_C_U64;
  assert(air_emit_llvm_c_fn_str(&ir,&len,&f,&opt,&cb,&fn_sig,typed_call_signature,&tc)&&!ir);
  call_sig.result=AIR_LLVM_C_PTR;
  assert(air_emit_llvm_fn_str(&ir,&len,&f,&opt,&cb)&&!ir);
}

/* AIR_MEMORY compare mode returns difference (0 equal, 1 different). In
 * the emitted loop a mismatch exits cm_loop, equality of all bytes exits
 * cm_next; record both outgoing values and reject invalid extents. */
static void check_fixed_difference(void) {
  AirValue v[] = {{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_ARG,.type=AIR_U64,.imm=1},
                  {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COMPARE_DIFFERENT, 0),.type=AIR_U64,.a=0,.b=1}};
  AirBlock b={.end=3,.exit=AIR_RET,.result=2};
  AirFunction f={.v=v,.nv=3,.block=&b,.nb=1,.argc=2};
  AirLlvmOptions opt={.fn_name="fixed_difference"};
  for (unsigned n=0;n<=129;n++) {
    v[2].imm=n;
    char *ir=NULL; size_t len=0;
    const char *why=air_emit_llvm_fn_str(&ir,&len,&f,&opt,NULL);
    if (!n || n>128) { assert(why && !ir); continue; }
    assert(!why && ir);
    assert(strstr(ir,"br i1 %cmeq2, label %cm_next2, label %cm_done2"));
    assert(strstr(ir,"%v2 = phi i64 [ 1, %cm_loop2 ], [ 0, %cm_next2 ]"));
    free(ir);
  }
  v[2].imm=UINT64_MAX;
  char *ir=NULL; size_t len=0;
  assert(air_emit_llvm_fn_str(&ir,&len,&f,&opt,NULL) && !ir);
}

int main(int argc, char **argv) {
  FILE *typed=NULL;
  if (argc==2) {
    typed=fopen(argv[1],"w");
    assert(typed);
    fputs("target triple = \"x86_64-unknown-linux-gnu\"\n\n",typed);
    air_emit_llvm_intrinsics(typed);
  }
  check_fixed_difference();
  check_typed_c_abi(typed);
  check_typed_call_modes();
  check_typed_large_copy();
  if (typed) assert(!fclose(typed));
  check_frame_offset(AIR_ADD, 7, 8, 0, 1);
  check_f32_ops();
  check_frame_offset(AIR_ADD, (uint64_t)-16, 2, COMMUTE, 1);
  check_frame_offset(AIR_SUB, 16, 8, 0, 1);
  check_frame_offset(AIR_SUB, (uint64_t)-79, 1, 0, 1);
  check_frame_offset(AIR_ADD, 79, 2, 0, 0); /* last byte straddles frame */
  check_frame_offset(AIR_SUB, 17, 1, 0, 0); /* before first byte */
  check_frame_offset(AIR_ADD, UINT64_C(1)<<63, 1, 0, 0);
  check_frame_offset(AIR_SUB, 4, 8, COMMUTE, 0);
  check_frame_offset(AIR_ADD, 7, 8, VOL, 0);
  check_frame_offset(AIR_ADD, 7, 8, SYMBOL, 0);
  check_frame_offset(AIR_ADD, 7, 8, DYNAMIC, 0);
  check_frame_offset(AIR_ADD, 7, 8, UNKNOWN_BASE, 0);
  FILE *f = tmpfile();
  assert(f != NULL);
  fputs("target triple = \"x86_64-unknown-linux-gnu\"\n\n", f);
  air_emit_llvm_intrinsics(f);

  char word[256];
  snprintf(word,sizeof word,"air 3\nfn r32 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n"
      "1 = word_builtin u64 0 0 0 %d 0\nret 1\n",
      air_word_builtin_mode(AIR_WORD_OP_ROR,4,5));
  emit_text_fn(f,word,"air_r32",0);
  snprintf(word,sizeof word,"air 3\nfn r64 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n"
      "1 = word_builtin u64 0 0 0 %d 0\nret 1\n",
      air_word_builtin_mode(AIR_WORD_OP_ROR,8,1));
  emit_text_fn(f,word,"air_r64",0);

  emit_text_fn(f,
      "fn sum i64 i64 %n\n"
      "    .reg .s64 %sum;\n"
      "    .reg .pred %more;\n"
      "    mov.s64 %sum, 0;\n"
      "loop:\n"
      "    setp.lt.s64 %more, 0, %n;\n"
      "    @!%more bra done;\n"
      "    add.s64 %sum, %sum, %n;\n"
      "    sub.s64 %n, %n, 1;\n"
      "    bra loop;\n"
      "done:\n"
      "    ret %sum;\n",
      "air_sum_loop", 1);

  emit_text_fn(f,
      "fn fma_like f64 f64 %a f64 %b f64 %c\n"
      "    .reg .f64 %p;\n"
      "    .reg .f64 %r;\n"
      "    mul.f64 %p, %a, %b;\n"
      "    add.f64 %r, %p, %c;\n"
      "    ret %r;\n",
      "air_fma_like", 0);

  long sz = ftell(f);
  assert(sz > 200);
  rewind(f);
  char *ir = (char *)calloc(1, (size_t)sz + 1);
  assert(ir != NULL);
  assert(fread(ir, 1, (size_t)sz, f) == (size_t)sz);
  fclose(f);

  assert(strstr(ir, "define dso_local i64 @air_sum_loop(i64 %p0) \"frame-pointer\"=\"all\" noredzone {") != NULL);
  assert(strstr(ir, "define dso_local double @air_fma_like(double %p0, double %p1, double %p2) \"frame-pointer\"=\"all\" {") != NULL);
  assert(strstr(ir, "lshr i32 %rotin1, 5") != NULL);
  assert(strstr(ir, "shl i32 %rotin1, 27") != NULL);
  assert(strstr(ir, "zext i32 %rotout1 to i64") != NULL);
  assert(strstr(ir, "shl i64 ") != NULL);
  assert(strstr(ir, "fmul double") != NULL);
  assert(strstr(ir, "fadd double") != NULL);

  free(ir);
  puts("AIR_LLVM_EMIT_PASS");
  return 0;
}
