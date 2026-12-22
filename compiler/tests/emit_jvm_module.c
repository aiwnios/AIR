/* Exercise the public module embedding API, without a native runtime. */
#include "air/jvm.h"
#include <stdio.h>

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define BODY(values, blocks) .v=values,.nv=COUNT(values),.block=blocks,.nb=COUNT(blocks)
#define CALLS(calls_, args_) .calls=calls_,.ncalls=COUNT(calls_),.call_args=args_,.ncall_args=COUNT(args_)
#define VAL(op_, type_, ...) { .op=AIR_##op_,.type=AIR_##type_, __VA_ARGS__ }
#define RET(end_, value_) { .end=end_,.exit=AIR_RET,.result=value_ }

static uint8_t integer_param[] = {0};
static uint8_t float_param[] = {1};

static AirValue pipeline_v[] = {
  VAL(ARG,I64,.imm=0),
  VAL(CALL,I64,.aux=0),             /* Forward to bump. */
  VAL(DATA_ADDR,U64,.imm=0),
  VAL(CALL,I64,.aux=1,.a=2),       /* Ordinary address-form call to read. */
  VAL(ADD,I64,.a=1,.b=3),
};
static AirBlock pipeline_b[] = { RET(COUNT(pipeline_v),4) };
static AirCall pipeline_calls[] = {
  {.nargs=1,.is_short=1}, {.arg_start=1},
};
static AirCallArg pipeline_args[] = {{.val=0}};
static AirFunction pipeline = {
  BODY(pipeline_v,pipeline_b),CALLS(pipeline_calls,pipeline_args),.argc=1,.param_f64=integer_param
};
static const AirJvmBinding pipeline_bind[] = {{1,1},{3,2}};

static AirValue bump_v[] = {
  VAL(ARG,I64,.imm=0),
  VAL(DATA_ADDR,U64,.imm=0),
  VAL(LOAD,I64,.a=1,.aux=24),
  VAL(ADD,I64,.a=0,.b=2),
  VAL(STORE,I64,.a=1,.b=3,.aux=8),
};
static AirBlock bump_b[] = { RET(COUNT(bump_v),3) };
static AirFunction bump = { BODY(bump_v,bump_b),.argc=1,.param_f64=integer_param };
static const AirJvmBinding bump_bind[] = {{1,0}};

static AirValue read_v[] = {
  VAL(SHORT_ADDR,U64,.imm=0),
  VAL(LOAD,U64,.a=0,.aux=8),
};
static AirBlock read_b[] = { RET(COUNT(read_v),1) };
static AirFunction read_value = { BODY(read_v,read_b) };
static const AirJvmBinding read_bind[] = {{0,0}};

static AirValue other_v[] = {
  VAL(DATA_ADDR,U64,.imm=0),
  VAL(LOAD,U64,.a=0,.aux=8),
};
static AirBlock other_b[] = { RET(COUNT(other_v),1) };
static AirFunction other = { BODY(other_v,other_b) };
static const AirJvmBinding other_bind[] = {{0,1}};

/* Recursion tests reentrant locals and a self-bound Methodref. */
static AirValue fact_v[] = {
  VAL(ARG,I64,.imm=0),
  VAL(IMM,I64,.imm=1),
  VAL(ICMP,BOOL,.a=0,.b=1,.aux=AIR_CC_SLE),
  VAL(ARG,I64,.imm=0),
  VAL(IMM,I64,.imm=1),
  VAL(SUB,I64,.a=3,.b=4),
  VAL(CALL,I64,.aux=0),
  VAL(MUL,I64,.a=3,.b=6),
  VAL(IMM,I64,.imm=1),
};
static AirBlock fact_b[] = {
  {.end=3,.exit=AIR_JNZ,.result=2,.target=2},
  {.start=3,.end=8,.exit=AIR_RET,.result=7},
  {.start=8,.end=9,.exit=AIR_RET,.result=8},
};
static AirCall fact_call[] = {{.nargs=1,.is_short=1}};
static AirCallArg fact_args[] = {{.val=5}};
static AirFunction fact = {
  BODY(fact_v,fact_b),CALLS(fact_call,fact_args),.argc=1,.param_f64=integer_param
};
static const AirJvmBinding fact_bind[] = {{6,4}};

static AirValue forward_v[] = {
  VAL(ARG,F32,.imm=0),
  VAL(IMM,I64,.imm=0),
  VAL(CALL,F32,.aux=0),
};
static AirBlock forward_b[] = { RET(COUNT(forward_v),2) };
static AirCall forward_call[] = {{.nargs=1,.ret_f64=1,.is_short=1}};
static AirCallArg forward_args[] = {{.val=0,.is_f64=1}};
static AirFunction forward = {
  BODY(forward_v,forward_b),CALLS(forward_call,forward_args),
  .argc=1,.param_f64=float_param,.ret_f64=1,
};
static const AirJvmBinding forward_bind[] = {{2,6}};
static AirValue identity_v[] = { VAL(ARG,F32,.imm=0) };
static AirBlock identity_b[] = { RET(COUNT(identity_v),0) };
static AirFunction identity = {
  BODY(identity_v,identity_b),.argc=1,.param_f64=float_param,.ret_f64=1
};

static AirValue set_v[] = {
  VAL(ARG,I64,.imm=0),
  VAL(DATA_ADDR,U64,.imm=0),
  VAL(STORE,I64,.a=1,.b=0,.aux=8),
};
static AirBlock set_b[] = { RET(COUNT(set_v),0) };
static AirFunction set = { BODY(set_v,set_b),.argc=1,.param_f64=integer_param };
static const AirJvmBinding set_bind[] = {{1,0}};

static AirValue void_forward_v[] = {
  VAL(ARG,I64,.imm=0),
  VAL(CALL,I64,.aux=0),
  VAL(ADD,I64,.a=1,.b=1), /* Only in invalid fixture below. */
};
static AirBlock void_forward_b[] = { RET(2,1) };
static AirCall void_forward_call[] = {{.nargs=1,.is_short=1}};
static AirCallArg void_forward_args[] = {{.val=0}};
static AirFunction void_forward = {
  .v=void_forward_v,.nv=2,.block=void_forward_b,.nb=1,
  CALLS(void_forward_call,void_forward_args),.argc=1,.param_f64=integer_param,
};
enum { VOID_SETTER=7, VOID_FORWARD=8 };
static const AirJvmBinding void_forward_bind[] = {{1,VOID_SETTER}};

static AirJvmMethod methods[] = {
  {.name="pipeline",.function=&pipeline,.calls=pipeline_bind,.ncalls=COUNT(pipeline_bind)},
  {.name="bump",.function=&bump,.globals=bump_bind,.nglobals=COUNT(bump_bind)},
  {.name="readValue",.function=&read_value,.globals=read_bind,.nglobals=COUNT(read_bind)},
  {.name="other",.function=&other,.globals=other_bind,.nglobals=COUNT(other_bind)},
  {.name="factorial",.function=&fact,.calls=fact_bind,.ncalls=COUNT(fact_bind)},
  {.name="forwardFloat",.function=&forward,.calls=forward_bind,.ncalls=COUNT(forward_bind)},
  {.name="identity",.function=&identity},
  {.name="set",.function=&set,.globals=set_bind,.nglobals=COUNT(set_bind),.returns_void=1},
  {.name="setViaCall",.function=&void_forward,.calls=void_forward_bind,
     .ncalls=COUNT(void_forward_bind),.returns_void=1},
};
static AirJvmGlobal globals[] = {
  {.name="counter",.initial=UINT64_C(0xfedcba9876543210)},
  {.name="untouched",.initial=UINT64_C(0x0000000100000005)},
};

static int rejected(const char *test) {
  AirMachineCode out = {0};
  AirCompileError err = {0};
  int ok = air_compile_jvm_module("AirModule",methods,COUNT(methods),
                                  globals,COUNT(globals),0,&out,&err);
  if (!ok && !out.bytes && !out.size && err.message && *err.message) return 1;
  fprintf(stderr,"%s: expected clean rejection, got success=%d size=%zu message=%s\n",
          test,ok,out.size,err.message ? err.message : "(none)");
  air_machine_code_dispose(&out);
  return 0;
}

static int negatives(void) {
  const AirJvmMethod pipeline_method = methods[0];
  const AirJvmBinding invalid_target[] = {{1,COUNT(methods)},{3,2}};
  const AirJvmBinding duplicate[] = {{1,1},{1,1}};
  const AirJvmBinding invalid_value[] = {{COUNT(pipeline_v),1},{3,2}};
  const AirJvmBinding not_call[] = {{0,1},{3,2}};
  const AirJvmBinding bad_args[] = {{1,2},{3,2}};
  const AirJvmBinding bad_type[] = {{1,6},{3,2}};
  const AirJvmBinding bad_field[] = {{0,COUNT(globals)}};
  methods[0].calls=invalid_target;
  if (!rejected("invalid method index")) return 0;
  methods[0].calls=invalid_value;
  if (!rejected("invalid call value index")) return 0;
  methods[0].calls=not_call;
  if (!rejected("binding to a non-call value")) return 0;
  methods[0].calls=duplicate;
  if (!rejected("duplicate call binding")) return 0;
  methods[0].calls=bad_args;
  if (!rejected("wrong call arity")) return 0;
  methods[0].calls=bad_type;
  if (!rejected("wrong type descriptor")) return 0;
  methods[0].calls=NULL;
  if (!rejected("missing call bindings table")) return 0;
  methods[0].ncalls=0;
  if (!rejected("unbound call")) return 0;
  methods[0]=pipeline_method;
  pipeline_calls[0].is_vararg=1;
  if (!rejected("variadic module call")) return 0;
  pipeline_calls[0].is_vararg=0;
  pipeline_v[2].op=AIR_IMM;
  if (!rejected("computed target in a direct module call")) return 0;
  pipeline_v[2].op=AIR_DATA_ADDR;
  forward_args[0]=(AirCallArg){.val=1};
  if (!rejected("wrong call argument type with the same return type")) return 0;
  forward_args[0]=(AirCallArg){.val=0,.is_f64=1};

  methods[2].globals=bad_field;
  if (!rejected("invalid field index")) return 0;
  methods[2].globals=read_bind;
  read_b[0].result=0;
  if (!rejected("escaping field address")) return 0;
  read_b[0].result=1;
  read_v[0].imm=8;
  if (!rejected("nonzero field address addend")) return 0;
  read_v[0].imm=0;
  read_v[1].aux=4;
  if (!rejected("narrow field access")) return 0;
  read_v[1].aux=8;
  globals[1].name=globals[0].name;
  if (!rejected("duplicate global name")) return 0;
  globals[1].name="untouched";
  methods[3].name=methods[2].name;
  if (!rejected("duplicate method signature")) return 0;
  methods[3].name="other";
  methods[VOID_FORWARD].returns_void=0;
  if (!rejected("void call returned as a value")) return 0;
  methods[VOID_FORWARD].returns_void=1;
  void_forward.nv=void_forward_b[0].end=3;
  if (!rejected("void call result used as an arithmetic operand")) return 0;
  void_forward.nv=void_forward_b[0].end=2;
  methods[6].returns_void=1;
  if (!rejected("floating AIR result declared void")) return 0;
  methods[6].returns_void=0;
  return 1;
}

int main(int argc,char **argv) {
  if (argc!=2) { fprintf(stderr,"usage: %s AirModule.class\n",argv[0]); return 2; }
  AirMachineCode out = {0};
  AirCompileError err = {0};
  if (!air_compile_jvm_module("AirModule",methods,COUNT(methods),
                              globals,COUNT(globals),0,&out,&err)) {
    fprintf(stderr,"module emission failed on AIR line %u: %s\n",err.line,
            err.message ? err.message : "(no diagnostic)");
    return 1;
  }
  FILE *fp=fopen(argv[1],"wb");
  if (!fp) { perror(argv[1]); air_machine_code_dispose(&out); return 1; }
  int ok=fwrite(out.bytes,1,out.size,fp)==out.size;
  if (fclose(fp)!=0) ok=0;
  air_machine_code_dispose(&out);
  if (!ok) { fprintf(stderr,"could not write complete module\n"); return 1; }
  return !negatives();
}
