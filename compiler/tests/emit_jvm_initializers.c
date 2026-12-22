/* Exercise ordered class initializers through AIR's public embedding API. */
#undef NDEBUG
#include "air/jvm.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define BODY(values, blocks) .v=values,.nv=COUNT(values),.block=blocks,.nb=COUNT(blocks)
#define VAL(op_, type_, ...) { .op=AIR_##op_,.type=AIR_##type_, __VA_ARGS__ }
#define RET(end_, value_) { .end=end_,.exit=AIR_RET,.result=value_ }

enum { NINIT = 22001, NFIELDS = 10000 };
static const AirJvmGlobal globals[] = {{"state",UINT64_C(0x8123fedcba094536)},{"calls",17}};
static const AirJvmBinding step_bound[] = {{0,0},{8,1}}, state_bound[] = {{0,0}}, count_bound[] = {{0,1}};
static unsigned order[NINIT];

#define STEP(name, mul, add, ret_type, ret_bits, fp) \
  static AirValue name##_v[] = { \
    VAL(DATA_ADDR,U64,.imm=0), VAL(LOAD,U64,.a=0,.aux=8), \
    VAL(IMM,U64,.imm=mul), VAL(IMM,U64,.imm=add), \
    VAL(MUL,U64,.a=1,.b=2), VAL(ADD,U64,.a=4,.b=3), \
    VAL(STORE,U64,.a=0,.b=5,.aux=8), VAL(IMM,ret_type,.imm=ret_bits), \
    VAL(DATA_ADDR,U64,.imm=0), VAL(LOAD,U64,.a=8,.aux=8), VAL(IMM,U64,.imm=1), \
    VAL(ADD,U64,.a=9,.b=10), VAL(STORE,U64,.a=8,.b=11,.aux=8), \
  }; \
  static AirBlock name##_b[] = { RET(COUNT(name##_v),7) }; \
  static AirFunction name = {BODY(name##_v,name##_b),.ret_f64=fp}

STEP(step_a,39,5,I64,0x109,0);
STEP(step_b,17,2,F32,0xc0a00000,1);
STEP(step_c,29,7,F64,UINT64_C(0x7ff0000000000000),1);

static AirValue get_v[] = {
  VAL(DATA_ADDR,U64,.imm=0),VAL(LOAD,U64,.a=0,.aux=8)
};
static AirBlock get_b[] = { RET(COUNT(get_v),1) };
static AirFunction get = { BODY(get_v,get_b) };

static AirBlock trap_b[] = {{ .exit=AIR_TRAP }};
static AirFunction trap = { .block=trap_b,.nb=1 };

static AirValue arg_v[] = { VAL(ARG,I64,.imm=0) };
static AirBlock arg_b[] = { RET(COUNT(arg_v),0) };
static uint8_t param[] = {0};
static AirFunction with_arg = { BODY(arg_v,arg_b),.argc=1,.param_f64=param };

static const AirJvmMethod methods[] = {
  {.name="first",.function=&step_a,.globals=step_bound,.nglobals=COUNT(step_bound)},
  {.name="second",.function=&step_b,.globals=step_bound,.nglobals=COUNT(step_bound)},
  {.name="third",.function=&step_c,.globals=step_bound,.nglobals=COUNT(step_bound)},
  {.name="get",.function=&get,.globals=state_bound,.nglobals=COUNT(state_bound)},
  {.name="fail",.function=&trap},
  {.name="argument",.function=&with_arg},
  {.name="count",.function=&get,.globals=count_bound,.nglobals=COUNT(count_bound)},
};

static AirMachineCode compile(const char *class_name,const AirJvmMethod *m,size_t nm,
                              const AirJvmGlobal *g,size_t ng,const unsigned *in,size_t ni) {
  AirMachineCode out={0}; AirCompileError error={0};
  int ok=air_compile_jvm_module_init(class_name,m,nm,g,ng,in,ni,0,&out,&error);
  if (!ok) fprintf(stderr,"%s: %u: %s\n",class_name,error.line,error.message);
  assert(ok);
  return out;
}

static void save(const char *path,AirMachineCode out) {
  FILE *fp=fopen(path,"wbx");
  assert(fp);
  assert(fwrite(out.bytes,1,out.size,fp)==out.size);
  assert(fclose(fp)==0);
  air_machine_code_dispose(&out);
}

static void rejected(const unsigned *in,size_t n,const char *expected) {
  AirMachineCode out={0}; AirCompileError error={0};
  assert(!air_compile_jvm_module_init("NoOutput",methods,COUNT(methods),
                                      globals,COUNT(globals),in,n,0,&out,&error));
  assert(!out.bytes && !out.size && error.message && strstr(error.message,expected));
}

static void many_fields(void) {
  AirJvmGlobal *g=calloc(NFIELDS,sizeof *g);
  char (*names)[18]=calloc(NFIELDS,sizeof *names);
  assert(g && names);
  for (unsigned i=0;i<NFIELDS;i++) {
    snprintf(names[i],sizeof names[i],"field%u",i);
    g[i]=(AirJvmGlobal){names[i],20000};
  }
  /* The callback observes the last initialized field after earlier chunks. */
  static const AirJvmBinding last_step[]={{0,NFIELDS-1},{8,NFIELDS-2}}, last[]={{0,NFIELDS-1}};
  static const AirJvmMethod m[]={
    {.name="bump",.function=&step_a,.globals=last_step,.nglobals=COUNT(last_step)},
    {.name="last",.function=&get,.globals=last,.nglobals=COUNT(last)}
  };
  const unsigned init[]={0};
  save("ManyFields.class",compile("ManyFields",m,COUNT(m),g,NFIELDS,init,COUNT(init)));
  free(g); free(names);
}

int main(void) {
  for (unsigned i=0;i<NINIT;i++) order[i]=(i^(i>>3)^(i>>7))%3;
  save("Ordered.class",compile("Ordered",methods,COUNT(methods),globals,COUNT(globals),order,NINIT));
  order[NINIT-2]=4; /* a trap after five complete chunks */
  save("Failing.class",compile("Failing",methods,COUNT(methods),globals,COUNT(globals),order,NINIT));
  const unsigned with_args[]={5}, invalid_index[]={99};
  rejected(with_args,COUNT(with_args),"zero parameters");
  rejected(invalid_index,COUNT(invalid_index),"method index");
  rejected(NULL,1,"invalid");
  rejected(order,SIZE_MAX,"dispatch limits");
  AirMachineCode legacy={0};
  assert(air_compile_jvm_module("Legacy",methods,COUNT(methods),globals,COUNT(globals),0,&legacy,NULL));
  AirMachineCode empty=compile("Legacy",methods,COUNT(methods),globals,COUNT(globals),NULL,0);
  assert(legacy.size==empty.size && !memcmp(legacy.bytes,empty.bytes,legacy.size));
  air_machine_code_dispose(&empty);
  save("Legacy.class",legacy);
  many_fields();
  return 0;
}
