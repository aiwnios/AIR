#undef NDEBUG
#include "air/jvm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t bytes[]={0, 0x80, 0, 0xff, 1, 0x7f};
static uint8_t big[32767];
static AirJvmBlob blobs[]={{bytes,sizeof bytes,64},{bytes,sizeof bytes,32},{big,sizeof big,8}};
static AirValue first[]={{.op=AIR_DATA_ADDR,.type=AIR_U64}};
static AirValue second[]={{.op=AIR_DATA_ADDR,.type=AIR_U64,.imm=3}};
static AirBlock ret[]={{.exit=AIR_RET,.end=1,.result=0}};
static AirFunction base={.v=first,.nv=1,.block=ret,.nb=1};
static AirFunction addend={.v=second,.nv=1,.block=ret,.nb=1};
static const AirJvmBinding b0[]={{0,0}}, b1[]={{0,1}}, b2[]={{0,2}}, bad[]={{0,3}};
static AirJvmMethod methods[]={
  {.name="base",.function=&base,.blobs=b0,.nblobs=1},
  {.name="offset",.function=&addend,.blobs=b0,.nblobs=1},
  {.name="distinct",.function=&base,.blobs=b1,.nblobs=1},
  {.name="large",.function=&base,.blobs=b2,.nblobs=1},
};
static int emit(const char *name,int unsafe,AirMachineCode *out,AirCompileError *error) {
  return air_compile_jvm_module_with_data(name,methods,sizeof methods/sizeof methods[0],
                                         NULL,0,NULL,0,NULL,0,blobs,sizeof blobs/sizeof blobs[0],
                                         unsafe,out,error);
}
static void rejected(int unsafe,const char *why) {
  AirMachineCode out={0}; AirCompileError error={0};
  assert(!emit("Rejected",unsafe,&out,&error));
  assert(!out.bytes && !out.size && error.message && strstr(error.message,why));
}
int main(void) {
  for (size_t i=0;i<sizeof big;i++) big[i]=(uint8_t)(i*11);
  AirMachineCode out={0}; AirCompileError error={0};
  int ok=emit("ModuleData",1,&out,&error);
  if (!ok) fprintf(stderr,"%u: %s\n",error.line,error.message);
  assert(ok);
  FILE *fp=fopen("ModuleData.class","wbx");
  assert(fp && fwrite(out.bytes,1,out.size,fp)==out.size && fclose(fp)==0);
  air_machine_code_dispose(&out);

  rejected(0,"opt-in");
  blobs[2].size++;
  rejected(1,"extent");
  blobs[2].size--;
  blobs[0].alignment=3;
  rejected(1,"alignment");
  blobs[0].alignment=64;
  methods[0].blobs=bad;
  rejected(1,"binding index");
  methods[0].blobs=b0;
  second[0].imm=sizeof bytes;
  rejected(1,"blob address");
  second[0].imm=0;
  methods[1].nblobs=0;
  rejected(1,"unbound");
  return 0;
}
