/* Exercise the compiler-only channel without depending on AIRcc. */
#include "ias.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

static FILE *metadata(const char *text){
  FILE *f=tmpfile();
  assert(f && fputs(text,f)>=0 && !fflush(f));
  rewind(f);return f;
}
static void fail(const char *meta,AirIasStream *s,unsigned flags){
  char why[256]={0};FILE *in=metadata(meta),*out=tmpfile();
  assert(out && air_ias_assemble_stream(in,s,out,"fixture",flags,NULL,0,why,sizeof why)!=0);
  assert(why[0] && ftell(out)==0);
  fclose(in);fclose(out);
}
static void span(const char *text,AirIasSpanProof proof,const char *error){
  char why[256]={0};
  FILE *in=metadata(text),*out=tmpfile();
  assert(out);
  int rc=air_ias_assemble_checked(in,out,"fixture",0,&proof,1,why,sizeof why);
  if(error)assert(rc && strstr(why,error) && ftell(out)==0);
  else assert(!rc && ftell(out)>0);
  fclose(in);fclose(out);
}
int main(void){
  const char *head=".text\n.globl f\nf:\n",*tail=".size f,.-f\n";
  const char *types[]={"R_X86_64_PC32","R_X86_64_PLT32","R_X86_64_32","R_X86_64_32S","R_X86_64_TLSGD"};
  AirIasStream s={0},part={0};
  size_t at=strlen(head);
  unsigned char b[]={0,255,'\n','#'};
  char name[]="outside";
  assert(air_ias_stream_bytes(&part,0,b,sizeof b));
  for(unsigned i=0;i<5;i++)assert(air_ias_stream_reloc32(&part,0,(AirIasReloc32)(i+1),name,-4));
  memset(b,0,sizeof b);strcpy(name,"other");
  assert(air_ias_stream_join(&s,at,&part));
  air_ias_stream_dispose(&part);
  char text[1024],why[256]={0};
  snprintf(text,sizeof text,"%s%s",head,tail);
  FILE *in=metadata(text),*a=tmpfile(),*ref=tmpfile();
  assert(a && ref && !air_ias_assemble_stream(in,&s,a,"fixture",0,NULL,0,why,sizeof why));
  fclose(in); air_ias_stream_dispose(&s);
  in=tmpfile();
  assert(in && fputs(head,in)>=0 && fputs(".byte 0,255,10,35\n",in)>=0);
  for(unsigned i=0;i<5;i++)fprintf(in,".reloc ., %s, outside-4\n.long 0\n",types[i]);
  fputs(tail,in);rewind(in);
  assert(!air_ias_assemble(in,ref,"fixture",0,why,sizeof why));
  rewind(a);rewind(ref);int x;do{x=fgetc(a);assert(x==fgetc(ref));}while(x!=EOF);
  fclose(in);fclose(a);fclose(ref);
  assert(air_ias_stream_bytes(&s,2,"X",1));
  assert(!air_ias_stream_bytes(&s,1,"Y",1));
  fail(".text\n",&s,0);fail("",&s,0);
  air_ias_stream_dispose(&s);
  assert(air_ias_stream_reloc32(&s,0,AIR_IAS_PC32,"outside",0));
  fail(".text\n",&s,AIR_IAS_TARGET_AARCH64);
  air_ias_stream_dispose(&s);
  const char *proof_text=".text\n.p2align 4\n"
      ".Lair_c23_asm_span_7_b:\nnop\n.Lair_c23_asm_span_7_e:\n";
  span(proof_text,(AirIasSpanProof){7,1,16,0},NULL);
  span(proof_text,(AirIasSpanProof){7,2,16,0},"changed its measured instruction span");
  span(proof_text,(AirIasSpanProof){8,1,16,0},"changed its measured instruction span");
  span(proof_text,(AirIasSpanProof){7,1,16,1},"different alignment phase");
  span(".text\n.Lair_c23_asm_span_7_b:\nnop\n",
       (AirIasSpanProof){7,1,1,0},"changed its measured instruction span");
  puts("IAS binary stream: constants, 5 fixups, owned inputs, join and negative boundaries OK");
  return 0;
}
