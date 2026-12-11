/* Exercise explicitly imported native addresses through the JVM module API. */
#undef NDEBUG
#include "air/jvm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define BODY(values, blocks) .v=values,.nv=COUNT(values),.block=blocks,.nb=COUNT(blocks)
#define VAL(op_, type_, ...) { .op=AIR_##op_,.type=AIR_##type_, __VA_ARGS__ }
#define RET(end_, value_) { .end=end_,.exit=AIR_RET,.result=value_ }

static const AirJvmImport imports[]={
  {"JvmAddressOracle$Provider","buffer","()J"},
  {"JvmAddressOracle$Provider","cell","()J"},
};
static const AirJvmGlobal globals[]={{"different",UINT64_C(0xface87119)}};
static uint8_t words[]={0,0};
static AirValue access_v[]={
  VAL(ARG,U64,.imm=0), VAL(ARG,U64,.imm=1),
  VAL(DATA_ADDR,U64,.imm=UINT64_C(0)-3), VAL(ADD,U64,.a=2,.b=0),
  VAL(LOAD,U64,.a=3,.aux=8), VAL(STORE,U64,.a=3,.b=1,.aux=8)
};
static AirBlock access_b[]={ RET(COUNT(access_v),4) };
static AirFunction access={BODY(access_v,access_b),.argc=2,.param_f64=words};
static const AirJvmBinding access_provider[]={{2,0}};

static AirValue cell_v[]={
  VAL(ARG,U64,.imm=0), VAL(SHORT_ADDR,U64,.imm=0), VAL(LOAD,U64,.a=1,.aux=8),
  VAL(ADD,U64,.a=2,.b=0), VAL(LOAD,U64,.a=3,.aux=1)
};
static AirBlock cell_b[]={RET(COUNT(cell_v),4)};
static AirFunction cell={BODY(cell_v,cell_b),.argc=1,.param_f64=words};
static const AirJvmBinding cell_provider[]={{1,1}};

static AirValue get_v[]={VAL(DATA_ADDR,U64,.imm=0),VAL(LOAD,U64,.a=0,.aux=8)};
static AirBlock get_b[]={RET(COUNT(get_v),1)};
static AirFunction get={BODY(get_v,get_b)};
static const AirJvmBinding scalar[]={{0,0}};

enum { NLOCAL=3 };
static AirValue alias_v[]={VAL(DATA_ADDR,U64,.imm=0),VAL(CALL,U64,.a=0)};
static AirBlock alias_b[]={RET(COUNT(alias_v),1)};
static AirCall alias_call[]={{0}};
static AirFunction alias={BODY(alias_v,alias_b),.calls=alias_call,.ncalls=COUNT(alias_call)};
static const AirJvmBinding alias_provider[]={{0,0}}, alias_binding[]={{1,NLOCAL}};

static AirJvmMethod methods[]={
  {.name="access",.function=&access,.addresses=access_provider,.naddresses=COUNT(access_provider)},
  {.name="viaCell",.function=&cell,.addresses=cell_provider,.naddresses=COUNT(cell_provider)},
  {.name="separate",.function=&get,.globals=scalar,.nglobals=COUNT(scalar)},
};
_Static_assert(COUNT(methods)==NLOCAL,"alias test should target the first import");

static void rejected(const AirJvmImport *list,int native_memory,const char *why) {
  AirMachineCode out={0}; AirCompileError error={0};
  assert(!air_compile_jvm_module_linked("NoOutput",methods,COUNT(methods),globals,COUNT(globals),
                                       NULL,0,list,COUNT(imports),native_memory,&out,&error));
  assert(!out.bytes && !out.size && error.message && strstr(error.message,why));
}

int main(void) {
  AirMachineCode out={0}; AirCompileError error={0};
  int ok=air_compile_jvm_module_linked("Addresses",methods,COUNT(methods),globals,COUNT(globals),
                                      NULL,0,imports,COUNT(imports),1,&out,&error);
  if (!ok) fprintf(stderr,"Addresses: %u: %s\n",error.line,error.message);
  assert(ok);
  FILE *fp=fopen("Addresses.class","wbx");
  assert(fp);
  assert(fwrite(out.bytes,1,out.size,fp)==out.size);
  assert(fclose(fp)==0);
  air_machine_code_dispose(&out);

  rejected(imports,0,"native-memory opt-in");
  AirJvmImport bad[COUNT(imports)];
  memcpy(bad,imports,sizeof imports);
  bad[0].descriptor="(J)J";
  rejected(bad,1,"descriptor ()J");

  const AirJvmBinding conflict[]={{2,0}}, duplicate[]={{2,0},{2,0}},
                      bad_index[]={{2,NLOCAL}}, bad_value[]={{0,0}};
  access_v[2].imm=0;
  methods[0].globals=conflict; methods[0].nglobals=1;
  rejected(imports,1,"conflicting");
  methods[0].globals=NULL; methods[0].nglobals=0;
  methods[0].addresses=duplicate; methods[0].naddresses=2;
  rejected(imports,1,"duplicate");
  methods[0].addresses=bad_index; methods[0].naddresses=1;
  rejected(imports,1,"binding index");
  methods[0].addresses=bad_value;
  rejected(imports,1,"provider value");
  methods[0].addresses=access_provider; methods[0].naddresses=0;
  rejected(imports,1,"unbound");
  methods[0].naddresses=1;
  cell_v[1].imm=8;
  rejected(imports,1,"provider value");
  cell_v[1].imm=0;
  methods[2]=(AirJvmMethod){.name="alias",.function=&alias,.addresses=alias_provider,
                             .naddresses=1,.calls=alias_binding,.ncalls=1};
  rejected(imports,1,"conflicts with symbolic callee");
  return 0;
}
