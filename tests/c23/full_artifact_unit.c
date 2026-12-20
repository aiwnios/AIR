#include "cir_full_artifact.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if(!(e)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#e);return 1;} } while(0)
static size_t encode(const CirModule *m,unsigned char *out,size_t cap){
  FILE *f=tmpfile();if(!f)return 0;
  if(cir_full_artifact_write(f,m)||fflush(f)||fseek(f,0,SEEK_SET)){fclose(f);return 0;}
  size_t n=fread(out,1,cap,f);int remain=fgetc(f);fclose(f);return remain==EOF?n:0;
}
static bool rejects(const unsigned char *b,size_t n){
  CirFullArtifact previous={.storage=(void *)b,.module={.len=321}};
  return cir_full_artifact_read(b,n,&previous)!=NULL&&previous.module.len==321&&previous.storage==(void *)b;
}
int main(void){
  unsigned char b[4096],copy[4096],tmp[4096];
  CirType i32={.kind=CIR_INT,.bits=32,.size=4,.align=4};
  CirInst inst[]={{.op=CIR_CONST,.type=i32,.id=1,.imm=UINT64_C(0xa1b2c3d4)},
                  {.op=CIR_RETURN,.a=1}};
  CirBlock block={.len=2,.cap=2,.inst=inst};
  CirFn fn={.name="answer",.len=1,.cap=1,.blocks=&block,.result=i32,.next_id=2,.lto_sig=1};
  CirFn *fs[]={&fn};
  unsigned char image[]={4,3,2,1,0,0,0,0};
  CirReloc reloc={.offset=4,.width=4,.symbol="anchor",.addend=-7};
  CirData dt={.name="placed",.size=sizeof image,.bytes=image,.align=4,.relocs=&reloc,.nrelocs=1,.internal=true};
  CirModule m={.fns=fs,.len=1,.cap=1,.data=&dt,.ndata=1,.datacap=1,.lto=true,.inline_small=true};
  size_t n=encode(&m,b,sizeof b);CHECK(n>100);memcpy(copy,b,n);
  const unsigned char hdr[]={65,73,82,67,70,85,76,76,1,0,62,0,1,8,8,1,4,0,0,0,0,
                             1,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0};
  CHECK(!memcmp(b,hdr,sizeof hdr));
  /* Complete consumption, unchanged output on errors and explicit ABI. */
  for(size_t j=0;j<n;j++)CHECK(rejects(b,j));
  for(size_t j=0;j<20;j++){memcpy(tmp,b,n);tmp[j]^=128;CHECK(rejects(tmp,n));}
  memcpy(tmp,b,n);tmp[n]=0;CHECK(rejects(tmp,n+1));
  CHECK(rejects(b,(size_t)CIR_FULL_ARTIFACT_MAX+1));
  /* Offsets use known fixed wire fields above, not host struct layouts. */
  size_t ni=sizeof hdr+4+6+5+1+4+2+4+4;
  CHECK(b[ni]==1); /* canonical CONST opcode */
  memcpy(tmp,b,n);tmp[ni]=255;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[ni+6]=2;CHECK(rejects(tmp,n)); /* first result ID */
  memcpy(tmp,b,n);tmp[ni+10]=1;CHECK(rejects(tmp,n)); /* self input */
  CHECK(!memcmp(b+ni+18,"\xd4\xc3\xb2\xa1\0\0\0\0",8));
  size_t ret=ni+26;CHECK(b[ret]==27);
  memcpy(tmp,b,n);tmp[ret+10]=9;CHECK(rejects(tmp,n)); /* missing return value */
  CirFullArtifact unit={0};CHECK(!cir_full_artifact_read(b,n,&unit));
  memset(b,0,n);CHECK(unit.module.len==1&&unit.module.ndata==1);
  CHECK(!strcmp(unit.module.fns[0]->name,"answer"));
  CHECK(unit.module.fns[0]->blocks[0].inst[0].imm==UINT64_C(0xa1b2c3d4));
  CHECK(!memcmp(unit.module.data[0].bytes,image,sizeof image));
  CHECK(unit.module.data[0].relocs[0].addend==-7&&!strcmp(unit.module.data[0].relocs[0].symbol,"anchor"));
  CHECK(encode(&unit.module,b,sizeof b)==n&&!memcmp(copy,b,n));
  cir_full_artifact_dispose(&unit);cir_full_artifact_dispose(&unit);
  /* Never publish partial payloads for source features outside v1. */
  FILE *bad=tmpfile();CHECK(bad);inst[0].op=CIR_ASM;
  CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  inst[0].op=CIR_CONST;fn.ms_abi=true;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  fn.ms_abi=false;inst[0].type.kind=CIR_FLOAT;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  fclose(bad);puts("full CIR artifacts: canonical encoding, target, ownership, size, range and rejection checks passed");return 0;
}
