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
static int cfg(void){
  unsigned char b[4096],copy[4096],tmp[4096];
  CirType i32={.kind=CIR_INT,.bits=32,.size=4,.align=4};
  CirType p64={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
  CirInst entry[]={{.op=CIR_CONST,.type=i32,.id=8,.imm=9},
                   {.op=CIR_LOCAL,.type=p64,.id=2,.imm=4,.hi=4},
                   {.op=CIR_STORE,.type=i32,.a=2,.b=8},{.op=CIR_JUMP,.yes=3}};
  CirInst join[]={{.op=CIR_RETURN,.a=1}}; /* bb3 dominates, despite physical order. */
  CirInst head[]={{.op=CIR_LOAD,.type=i32,.id=1,.a=2},{.op=CIR_BRANCH,.a=1,.yes=4,.no=5}};
  CirInst side[]={{.op=CIR_CONST,.type=i32,.id=4,.imm=1},{.op=CIR_STORE,.type=i32,.a=2,.b=4},
                  {.op=CIR_BRANCH,.a=4,.yes=2,.no=3}}; /* Structural backedge. */
  CirInst end[]={{.op=CIR_JUMP,.yes=2}};
  CirInst dead[]={{.op=CIR_UNREACHABLE}};
  CirBlock blocks[]={{.len=4,.inst=entry},{.len=1,.inst=join},{.len=2,.inst=head},
                     {.len=3,.inst=side},{.len=1,.inst=end},{.len=1,.inst=dead}};
  CirFn f={.name="cfg",.result=i32,.blocks=blocks,.len=6,.next_id=9,.lto_sig=1};
  CirFn *funcs[]={&f};CirModule m={.fns=funcs,.len=1,.lto=true,.inline_small=true};
  size_t n=encode(&m,b,sizeof b);CHECK(n>100&&b[8]==2&&b[9]==0);memcpy(copy,b,n);
  for(size_t j=0;j<n;j++)CHECK(rejects(b,j));
  memcpy(tmp,b,n);tmp[8]=1;CHECK(rejects(tmp,n)); /* Don't reinterpret v2 as old bytes. */
  size_t meta=37+4+3+5+1+4+2+4;
  CHECK(b[meta]==9&&b[meta+4]==6);
  memcpy(tmp,b,n);tmp[meta+5]=1;CHECK(rejects(tmp,n)); /* >256 blocks. */
  size_t jump=meta+8+4+26+34+18;
  CHECK(b[jump]==28&&b[jump+18]==3);
  memcpy(tmp,b,n);tmp[jump+18]=7;CHECK(rejects(tmp,n)); /* Out-of-range jump target. */
  memcpy(tmp,b,n);tmp[jump+18]=0;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[jump+18]=1;CHECK(rejects(tmp,n)); /* No backedge to prologue. */
  size_t ret=jump+22+4;
  CHECK(b[ret]==27&&b[ret+10]==1);
  memcpy(tmp,b,n);tmp[ret+10]=4;CHECK(rejects(tmp,n)); /* Other predecessor skipped def. */
  memcpy(tmp,b,n);tmp[ret+10]=3;CHECK(rejects(tmp,n)); /* No definition at all. */
  size_t branch=ret+18+4+18;
  CHECK(b[branch]==29&&b[branch+22]==5);
  memcpy(tmp,b,n);tmp[branch+22]=7;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[branch+10]=6;CHECK(rejects(tmp,n));
  CirFullArtifact unit={0};CHECK(!cir_full_artifact_read(b,n,&unit));
  CHECK(unit.module.fns[0]->len==6&&unit.module.fns[0]->next_id==9);
  CHECK(encode(&unit.module,b,sizeof b)==n&&!memcmp(copy,b,n));
  cir_full_artifact_dispose(&unit);
  /* Validation is identical on the trusted writer and byte-level reader. */
  FILE *bad=tmpfile();CHECK(bad);
  join[0].a=4;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  join[0].a=1;side[0].id=8;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  side[0].id=4;head[0].a=1;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  head[0].a=2;blocks[5].inst=end;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  blocks[5].inst=dead;head[1].no=1;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  fclose(bad);
  return 0;
}
static int callback(void){
  unsigned char b[4096],copy[4096],tmp[4096];
  CirType i32={.kind=CIR_INT,.bits=32,.size=4,.align=4};
  CirType p64={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
  CirId args[]={2};CirCall c={.args=args,.arg_types=&i32,.nargs=1};
  CirInst i[]={{.op=CIR_PARAM,.type=p64,.id=1},
               {.op=CIR_PARAM,.type=i32,.id=2,.imm=1},
               {.op=CIR_CALL,.type=i32,.id=3,.a=1,.call=&c},
               {.op=CIR_RETURN,.a=3}};
  CirType params[]={p64,i32};CirBlock blk={.len=4,.inst=i};
  CirFn f={.name="call",.result=i32,.nparams=2,.params=params,.blocks=&blk,.len=1,.next_id=4};
  CirFn *funcs[]={&f};CirModule m={.fns=funcs,.len=1,.lto=true,.inline_small=true};
  size_t n=encode(&m,b,sizeof b);CHECK(n>130&&b[8]==3&&b[9]==0);memcpy(copy,b,n);
  for(size_t j=0;j<n;j++)CHECK(rejects(b,j));
  memcpy(tmp,b,n);tmp[8]=2;CHECK(rejects(tmp,n)); /* Empty symbol remains invalid in v2. */
  size_t start=37+4+4+5+1+4+2+4+10+4+4+4+2*22;
  CHECK(b[start]==26&&b[start+10]==1&&b[start+18]==0);
  memcpy(tmp,b,n);tmp[start+10]=2;CHECK(rejects(tmp,n)); /* Callee must be a pointer. */
  memcpy(tmp,b,n);tmp[start+10]=3;CHECK(rejects(tmp,n)); /* Result can't be its own callee. */
  memcpy(tmp,b,n);tmp[start+10]=0;CHECK(rejects(tmp,n)); /* No target of any kind. */
  memcpy(tmp,b,n);tmp[start+22]=CIR_CALL_LTO_CANDIDATE;CHECK(rejects(tmp,n));
  CirFullArtifact unit={0};CHECK(!cir_full_artifact_read(b,n,&unit));
  const CirInst *call=unit.module.fns[0]->blocks[0].inst+2;
  CHECK(call->op==CIR_CALL&&!call->sym&&call->a==1&&cir_arg(call,0)==2);
  CHECK(encode(&unit.module,b,sizeof b)==n&&!memcmp(copy,b,n));cir_full_artifact_dispose(&unit);
  FILE *bad=tmpfile();CHECK(bad);
  i[2].a=2;const char *why=cir_full_artifact_write(bad,&m);
  CHECK(why&&strstr(why,"indirect callee type in function 'call'")&&ftell(bad)==0);
  fclose(bad);
  return 0;
}
static int aggregate_copy(void){
  unsigned char b[4096],copy[4096],tmp[4096];
  CirType i32={.kind=CIR_INT,.bits=32,.size=4,.align=4};
  CirType p64={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
  CirType aggregate={.kind=CIR_AGG,.bits=32,.size=4,.align=2,.abi=1};
  CirInst i[]={{.op=CIR_PARAM,.type=p64,.id=1},
               {.op=CIR_PARAM,.type=p64,.id=2,.imm=1},
               {.op=CIR_CONST,.type=i32,.id=3,.imm=1},
               {.op=CIR_COPY,.type=aggregate,.a=1,.b=2},
               {.op=CIR_RETURN}};
  CirType params[]={p64,p64};CirBlock blk={.len=5,.inst=i};
  CirFn f={.name="copy",.nparams=2,.params=params,.blocks=&blk,.len=1,.next_id=4};
  CirFn *funcs[]={&f};CirModule m={.fns=funcs,.len=1,.lto=true,.inline_small=true};
  size_t n=encode(&m,b,sizeof b);CHECK(n>130&&b[8]==3&&b[9]==0);memcpy(copy,b,n);
  for(size_t j=0;j<n;j++)CHECK(rejects(b,j));
  memcpy(tmp,b,n);tmp[8]=2;CHECK(rejects(tmp,n)); /* Copy has no v2 tag. */
  size_t start=37+4+4+5+1+4+2+4+10+4+4+4+2*22+26;
  CHECK(b[start]==31&&b[start+1]==4&&b[start+2]==2&&b[start+4]==1);
  memcpy(tmp,b,n);tmp[start+1]=0;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[start+1]=129;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[start+1]=3;CHECK(rejects(tmp,n)); /* Size must match alignment. */
  memcpy(tmp,b,n);tmp[start+2]=3;CHECK(rejects(tmp,n)); /* Non-power-of-two. */
  memcpy(tmp,b,n);tmp[start+2]=32;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[start+3]=CIR_VOLATILE;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[start+3]=CIR_BY_MEMORY;CHECK(rejects(tmp,n)); /* Contradictory register ABI. */
  memcpy(tmp,b,n);tmp[start+4]=CIR_ABI_X87;CHECK(rejects(tmp,n));
  memcpy(tmp,b,n);tmp[start+5]=3;CHECK(rejects(tmp,n)); /* No result ID. */
  memcpy(tmp,b,n);tmp[start+9]=0;CHECK(rejects(tmp,n)); /* Destination is required. */
  memcpy(tmp,b,n);tmp[start+13]=3;CHECK(rejects(tmp,n)); /* Source must be a pointer. */
  memcpy(tmp,b,n);tmp[start+13]=4;CHECK(rejects(tmp,n)); /* Source must exist. */
  CirFullArtifact unit={0};CHECK(!cir_full_artifact_read(b,n,&unit));
  const CirInst *op=unit.module.fns[0]->blocks[0].inst+3;
  CHECK(op->op==CIR_COPY&&!op->id&&op->type.kind==CIR_AGG&&op->type.bits==32);
  CHECK(op->a==1&&op->b==2&&op->type.size==4&&op->type.align==2&&op->type.abi==1);
  CHECK(encode(&unit.module,b,sizeof b)==n&&!memcmp(copy,b,n));cir_full_artifact_dispose(&unit);
  FILE *bad=tmpfile();CHECK(bad);
  i[3].a=3;const char *why=cir_full_artifact_write(bad,&m);
  CHECK(why&&strstr(why,"aggregate copy operands in function 'copy'")&&ftell(bad)==0);
  i[3].a=1;i[3].type.size=129;CHECK(cir_full_artifact_write(bad,&m)&&ftell(bad)==0);
  fclose(bad);
  return 0;
}
static int native_prefetch_rejected(void){
  CirType ptr={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
  CirType i32={.kind=CIR_INT,.bits=32,.size=4,.align=4};
  CirInst i[]={{.op=CIR_PARAM,.type=ptr,.id=1},
               {.op=CIR_PREFETCH,.a=1,.imm=7},
               {.op=CIR_CONST,.type=i32,.id=2,.imm=9},
               {.op=CIR_RETURN,.a=2}};
  CirBlock block={.len=4,.inst=i};
  CirFn fn={.name="hint",.result=i32,.nparams=1,.params=&ptr,.blocks=&block,.len=1,.next_id=3};
  CirFn *fs[]={&fn};CirModule m={.fns=fs,.len=1,.lto=true,.inline_small=true};
  FILE *bad=tmpfile();CHECK(bad);
  const char *why=cir_full_artifact_write(bad,&m);
  CHECK(why&&strstr(why,"unsupported full CIR opcode")&&ftell(bad)==0);
  fclose(bad);return 0;
}
int main(void){
  CHECK(!native_prefetch_rejected());
  CHECK(!aggregate_copy());
  CHECK(!callback());
  CHECK(!cfg());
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
  memcpy(tmp,b,n);tmp[ni]=32;CHECK(rejects(tmp,n)); /* No native prefetch wire tag. */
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
