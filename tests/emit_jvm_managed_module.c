/* Exercise explicitly managed call sites through AIR's public linking API. */
#undef NDEBUG
#include "air/jvm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define BODY(values, blocks) .v=values,.nv=COUNT(values),.block=blocks,.nb=COUNT(blocks)
#define CALLS(calls_, args_) .calls=calls_,.ncalls=COUNT(calls_),.call_args=args_,.ncall_args=COUNT(args_)
#define VAL(op_, type_, ...) { .op=AIR_##op_,.type=AIR_##type_, __VA_ARGS__ }
#define RET(end_, value_) { .end=end_,.exit=AIR_RET,.result=value_ }

static uint8_t mixed[]={0,0,0,0,1,1}, words[]={0,0};
static AirValue pick_v[] = {
  VAL(ARG,U64,.imm=0), VAL(ARG,U64,.imm=1), VAL(ARG,I64,.imm=2),
  VAL(ARG,I64,.imm=3), VAL(ARG,F32,.imm=4), VAL(ARG,F64,.imm=5),
  VAL(SELECT,U64,.a=2,.b=0,.c=1), VAL(CALL,F64,.a=6,.aux=0)
};
static AirBlock pick_b[]={RET(COUNT(pick_v),7)};
static AirCall pick_calls[]={{.nargs=3,.ret_f64=1}};
static AirCallArg pick_args[]={{3,0},{4,1},{5,1}};
static AirFunction pick={BODY(pick_v,pick_b),CALLS(pick_calls,pick_args),.argc=6,.param_f64=mixed,.ret_f64=1};

static AirValue step_v[] = {
  VAL(ARG,U64,.imm=0), VAL(ARG,I64,.imm=1), VAL(CALL,I64,.a=0,.aux=0)
};
static AirBlock step_b[]={RET(COUNT(step_v),2)};
static AirCall step_calls[]={{.nargs=1}};
static AirCallArg step_args[]={{1,0}};
static AirFunction step={BODY(step_v,step_b),CALLS(step_calls,step_args),.argc=2,.param_f64=words};
static const AirJvmBinding direct[]={{2,2}};

static AirValue add_v[]={VAL(ARG,I64,.imm=0),VAL(IMM,I64,.imm=8),VAL(ADD,I64,.a=0,.b=1)};
static AirBlock add_b[]={RET(COUNT(add_v),2)};
static AirFunction add={BODY(add_v,add_b),.argc=1,.param_f64=words};
static const unsigned pick_ids[]={7},step_ids[]={2};

static AirJvmMethod methods[]={
  {.name="pick",.function=&pick,.managed_calls=pick_ids,.nmanaged_calls=COUNT(pick_ids)},
  {.name="step",.function=&step,.managed_calls=step_ids,.nmanaged_calls=COUNT(step_ids)},
  {.name="add",.function=&add}
};

static void rejected(int native_memory,const char *why) {
  AirMachineCode out={0}; AirCompileError error={0};
  assert(!air_compile_jvm_module_linked("NoOutput",methods,COUNT(methods),NULL,0,NULL,0,
                                       NULL,0,native_memory,&out,&error));
  if (!error.message || !strstr(error.message,why))
    fprintf(stderr,"wanted %s; got %s\n",why,error.message?error.message:"(no diagnostic)");
  assert(!out.bytes && !out.size && error.message && strstr(error.message,why));
}

static void emit(const char *class_name,const char *path,int native_memory) {
  AirMachineCode out={0}; AirCompileError error={0};
  int ok=air_compile_jvm_module_linked(class_name,methods,COUNT(methods),NULL,0,NULL,0,
                                      NULL,0,native_memory,&out,&error);
  if (!ok) fprintf(stderr,"%s: %u: %s\n",class_name,error.line,error.message);
  assert(ok);
  FILE *fp=fopen(path,"wbx");
  assert(fp);
  assert(fwrite(out.bytes,1,out.size,fp)==out.size);
  assert(fclose(fp)==0);
  air_machine_code_dispose(&out);
}

int main(void) {
  emit("ManagedModule","ManagedModule.class",0);
  emit("ManagedUnsafe","ManagedUnsafe.class",1);

  methods[1].nmanaged_calls=0;
  rejected(0,"unbound JVM module call");
  rejected(1,"unbound JVM module call");
  methods[1].nmanaged_calls=1;
  methods[1].managed_calls=NULL;
  rejected(0,"binding arrays");
  static const unsigned duplicate[]={2,2},noncall[]={1},out_of_range[]={3};
  methods[1].managed_calls=duplicate; methods[1].nmanaged_calls=2;
  rejected(0,"duplicate or conflicting");
  methods[1].managed_calls=noncall; methods[1].nmanaged_calls=1;
  rejected(0,"requires AIR_CALL");
  methods[1].managed_calls=out_of_range;
  rejected(0,"managed call value index");
  methods[1].managed_calls=step_ids;
  step_calls[0].is_short=1;
  rejected(0,"a fixed indirect call");
  methods[1].calls=direct; methods[1].ncalls=1;
  rejected(0,"duplicate or conflicting");
  methods[1].calls=NULL; methods[1].ncalls=0;
  step_calls[0].is_short=0; step_calls[0].is_vararg=1;
  rejected(0,"a fixed indirect call");
  step_calls[0].is_vararg=0; step_calls[0].has_vargc_val=1; step_calls[0].vargc_val=1;
  rejected(0,"a fixed indirect call");
  step_calls[0].has_vargc_val=0;
  step_v[1].type=AIR_I8;
  rejected(0,"argument carrier");
  step_v[1].type=AIR_I64; step_v[2].type=AIR_U16;
  rejected(0,"result carrier");
  return 0;
}
