/* Exercise direct Java static imports through AIR's public linking API. */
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

enum { NLOCAL=5, HEAP=NLOCAL, QUEUE, MIXED };
static const AirJvmImport imports[] = {
  {"fixtures/TaskHooks","HeapCtrlInit","(JJJ)J"},
  {"fixtures/TaskHooks","QueInit","(J)V"},
  {"fixtures/TaskHooks","mix","(JFD)D"},
};
static const AirJvmGlobal globals[]={{"heapData",0},{"heapCode",0}};
static uint8_t words[]={0,0}, mixed[]={0,1,1};

static AirValue boot_v[] = {
  VAL(IMM,I64,.imm=42), VAL(CALL,I64,.aux=0)
};
static AirBlock boot_b[]={RET(COUNT(boot_v),1)};
static AirCall boot_calls[]={{.nargs=1,.is_short=1}};
static AirCallArg boot_args[]={{.val=0}};
static AirFunction boot={BODY(boot_v,boot_b),CALLS(boot_calls,boot_args)};
static const AirJvmBinding boot_bind[]={{1,QUEUE}};

/* Import projection of KTask.HC's two HeapCtrlInit(NULL, task, is_code)
 * invocations and its later QueInit(pointer). This only tests linkage and
 * the call order, not CTask layout, native heap behavior or HCRT startup. */
static AirValue task_v[] = {
  VAL(ARG,U64,.imm=0), VAL(ARG,I64,.imm=1), VAL(IMM,U64,.imm=0),
  VAL(SHORT_ADDR,U64,.imm=0), VAL(CALL,U64,.a=3,.aux=0),
  VAL(IMM,U64,.imm=1), VAL(CALL,U64,.a=3,.aux=1),
  VAL(DATA_ADDR,U64,.imm=0), VAL(DATA_ADDR,U64,.imm=0),
  VAL(STORE,U64,.a=7,.b=4,.aux=8), VAL(STORE,U64,.a=8,.b=6,.aux=8),
  VAL(IMM,U64,.imm=32), VAL(ADD,U64,.a=0,.b=11), VAL(CALL,I64,.aux=2),
};
static AirBlock task_b[]={RET(COUNT(task_v),0)};
static AirCall task_calls[]={{.nargs=3},{.arg_start=3,.nargs=3},{.arg_start=6,.nargs=1,.is_short=1}};
static AirCallArg task_args[]={{2,0},{0,0},{2,0},{2,0},{0,0},{5,0},{12,0}};
static AirFunction task={BODY(task_v,task_b),CALLS(task_calls,task_args),.argc=2,.param_f64=words};
static const AirJvmBinding task_bind[]={{4,HEAP},{6,HEAP},{13,QUEUE}}, task_globals[]={{7,0},{8,1}};

static AirValue math_v[] = {
  VAL(ARG,I64,.imm=0), VAL(ARG,F32,.imm=1), VAL(ARG,F64,.imm=2), VAL(CALL,F64,.aux=0)
};
static AirBlock math_b[]={RET(COUNT(math_v),3)};
static AirCall math_calls[]={{.nargs=3,.is_short=1,.ret_f64=1}};
static AirCallArg math_args[]={{0,0},{1,1},{2,1}};
static AirFunction math={BODY(math_v,math_b),CALLS(math_calls,math_args),.argc=3,.param_f64=mixed,.ret_f64=1};
static const AirJvmBinding math_bind[]={{3,MIXED}};

static AirValue get_v[]={VAL(DATA_ADDR,U64,.imm=0),VAL(LOAD,U64,.a=0,.aux=8)};
static AirBlock get_b[]={RET(COUNT(get_v),1)};
static AirFunction get={BODY(get_v,get_b)};
static const AirJvmBinding get_data[]={{0,0}}, get_code[]={{0,1}};
static AirJvmMethod methods[] = {
  {.name="boot",.function=&boot,.calls=boot_bind,.ncalls=COUNT(boot_bind),.returns_void=1},
  {.name="task",.function=&task,.calls=task_bind,.ncalls=COUNT(task_bind),.globals=task_globals,.nglobals=COUNT(task_globals)},
  {.name="math",.function=&math,.calls=math_bind,.ncalls=COUNT(math_bind)},
  {.name="data",.function=&get,.globals=get_data,.nglobals=COUNT(get_data)},
  {.name="code",.function=&get,.globals=get_code,.nglobals=COUNT(get_code)}
};
_Static_assert(COUNT(methods)==NLOCAL,"import indices follow local methods");
static const unsigned start[]={0};

static void emit(const char *class_name,const char *path,const AirJvmImport *list) {
  AirMachineCode out={0}; AirCompileError error={0};
  int ok=air_compile_jvm_module_linked(class_name,methods,COUNT(methods),globals,COUNT(globals),
                                      start,COUNT(start),list,COUNT(imports),0,&out,&error);
  if (!ok) fprintf(stderr,"%s: %u: %s\n",class_name,error.line,error.message);
  assert(ok);
  FILE *fp=fopen(path,"wbx");
  assert(fp);
  assert(fwrite(out.bytes,1,out.size,fp)==out.size);
  assert(fclose(fp)==0);
  air_machine_code_dispose(&out);
}

static void rejected(AirJvmImport *bad,const unsigned *init,const char *why) {
  AirMachineCode out={0}; AirCompileError error={0};
  assert(!air_compile_jvm_module_linked("NoOutput",methods,COUNT(methods),globals,COUNT(globals),
                                       init,1,bad,COUNT(imports),0,&out,&error));
  assert(!out.bytes && !out.size && error.message && strstr(error.message,why));
}

int main(void) {
  emit("Linked","Linked.class",imports);
  AirJvmImport changed[COUNT(imports)];
  memcpy(changed,imports,sizeof imports);
  changed[2].method_name="missing";
  emit("Missing","Missing.class",changed); /* JVM resolution requires a matching host method. */
  changed[2]=imports[2];
  const char *invalid[]={"(JJ)","(JV)J","(JJ)Vfoo","([J)J","(I)J","(Ljava/lang/Long;)J",NULL};
  for (size_t i=0;i<COUNT(invalid);i++) {
    changed[0].descriptor=invalid[i];
    rejected(changed,start,"descriptor");
  }
  char many[132];
  memset(many,'J',sizeof many); many[0]='('; many[129]=')'; many[131]=0; /* 256 slots */
  changed[0].descriptor=many;
  rejected(changed,start,"descriptor");
  changed[0].descriptor="(JJJ)D";
  rejected(changed,start,"signature");
  changed[0].descriptor="(JFJ)J";
  rejected(changed,start,"argument");
  changed[0].descriptor="(JJ)J";
  rejected(changed,start,"signature");
  changed[0]=imports[0]; changed[0].class_name="fixtures.TaskHooks";
  rejected(changed,start,"name");
  changed[0].class_name="NoOutput";
  rejected(changed,start,"name");
  changed[0]=imports[0]; changed[0].method_name="<init>";
  rejected(changed,start,"name");
  changed[0]=imports[0];
  const unsigned import_initializer[]={QUEUE};
  rejected(changed,import_initializer,"initializer method index");
  methods[0].returns_void=0;
  rejected(changed,start,"void call result");
  methods[0].returns_void=1;
  methods[0].ncalls=0;
  rejected(changed,start,"unbound");
  methods[0].ncalls=COUNT(boot_bind);
  task_b[0].result=3;
  rejected(changed,start,"symbol use or escape");
  task_b[0].result=0;
  AirMachineCode out={0}; AirCompileError error={0};
  assert(!air_compile_jvm_module_init("NoOutput",methods,COUNT(methods),globals,COUNT(globals),
                                     start,1,1,&out,&error));
  assert(!out.bytes && !out.size && error.message);
  AirMachineCode legacy={0};
  assert(air_compile_jvm_module("Legacy",&methods[3],1,globals,COUNT(globals),0,&legacy,&error));
  assert(air_compile_jvm_module_linked("Legacy",&methods[3],1,globals,COUNT(globals),
                                       NULL,0,NULL,0,0,&out,&error));
  assert(legacy.size==out.size && !memcmp(legacy.bytes,out.bytes,legacy.size));
  air_machine_code_dispose(&legacy);
  air_machine_code_dispose(&out);
  return 0;
}
