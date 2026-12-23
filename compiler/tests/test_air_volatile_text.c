#undef NDEBUG
#include "air/air.h"
#include "air/bytecode.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void reject(const char *text, const char *why) {
  AirTextError e={0};
  assert(!air_text_parse(text,strlen(text),&e));
  assert(e.line && e.message && strstr(e.message,why));
}

static void text_modes(void) {
  const char *const text[]={
    "air 3.1\nfn m u64 u64\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = imm u64 0 0 0 0 7\n"
    "2 = store u64 0 1 0 65 0\n3 = load u64 0 0 0 65 0\n"
    "4 = load u64 0 0 0 65 0\nret 4\n",

    "air 3.1\nfn m u64 u64 %p\n.reg .u8 %x;\n.reg .u64 %ret;\n"
    "st.volatile.u8 %p,7;\nld.volatile.u8 _,%p;\n"
    "ld.volatile.u8 %x,%p;\ncvt.u64.u8 %ret,%x;\nret %ret;\n",

    "air 3.1\nfn m u64 u64 %p\n.reg .u64 %v,%out;\nmov.u64 %v,7;\n"
    "ir.store.u64 _,%p,%v,0,65,0;\nir.load.u64 _,%p,0,0,65,0;\n"
    "ir.load.u64 %out,%p,0,0,65,0;\nret %out;\n",
  };
  static const AirOp ops[]={AIR_STORE,AIR_LOAD,AIR_LOAD};
  static const AirTarget targets[]={AIR_TARGET_X64_SYSV,AIR_TARGET_X64_WIN64,
                                   AIR_TARGET_AARCH64,AIR_TARGET_RV64};
  for(unsigned i=0;i<AIR_ARRAY_COUNT(text);++i){
    for(unsigned t=0;t<AIR_ARRAY_COUNT(targets);++t){
      AirTextProgram *p=air_text_parse(text[i],strlen(text[i]),NULL);
      assert(p);
      AirFunction *f=air_text_function(p);
      for(unsigned pass=0;pass<2;++pass){
        unsigned n=0;
        for(unsigned j=0;j<f->nv;++j){
          const AirValue *v=&f->v[j];
          if (v->op!=AIR_LOAD && v->op!=AIR_STORE) continue;
          assert(v->aux==(1|AIR_MEM_VOLATILE) && n<AIR_ARRAY_COUNT(ops) && v->op==ops[n++]);
        }
        assert(n==3);
        if(!pass){
          AirMachineCode mc={0};
          assert(air_compile(targets[t],f,&mc) && mc.size);
          air_machine_code_dispose(&mc);
        }
      }
      air_text_free(p);
    }
    const char *without_header=strchr(text[i],'\n')+1;
    reject(without_header,"requires explicit 'air 3.1'");
  }
}

static void typed_modes(void) {
  static const struct { const char *name, *bits; AirType type; int load,store; } cases[]={
    {"s16","-7",AIR_I16,16|2,2},
    {"f32","0x80000000",AIR_F32,32|4,32|4},
    {"f64","0x8000000000000000",AIR_F64,32|8,32|8}
  };
  static const AirTarget targets[]={AIR_TARGET_X64_SYSV,AIR_TARGET_AARCH64,AIR_TARGET_RV64};
  for(unsigned j=0;j<AIR_ARRAY_COUNT(cases);++j){
    char text[384];
    const char *sig=j ? cases[j].name : "i16";
    int size=snprintf(text,sizeof text,
      "air 3.1\nfn m %s u64 %%p\n.reg .%s %%v;\n"
      "st.volatile.%s %%p,%s;\nld.volatile.%s %%v,%%p;\nret %%v;\n",
      sig,cases[j].name,cases[j].name,cases[j].bits,cases[j].name);
    assert(size>0 && (size_t)size<sizeof text);
    AirTextProgram *p=air_text_parse(text,(size_t)size,NULL);
    assert(p);
    const AirFunction *f=air_text_function(p);
    unsigned found=0;
    for(unsigned i=0;i<f->nv;++i){
      const AirValue *v=&f->v[i];
      if(v->op==AIR_LOAD){
        assert(v->type==cases[j].type && v->aux==(cases[j].load|AIR_MEM_VOLATILE));
        found|=1;
      }else if(v->op==AIR_STORE){
        assert(f->v[v->b].type==cases[j].type && v->aux==(cases[j].store|AIR_MEM_VOLATILE));
        found|=2;
      }
    }
    assert(found==3);
    for(unsigned i=0;i<AIR_ARRAY_COUNT(targets);++i){
      AirMachineCode mc={0};
      assert(air_compile_copy(targets[i],f,&mc) && mc.size);
      air_machine_code_dispose(&mc);
    }
    air_text_free(p);
  }
}

#define HEADER "air 3.1\nfn m u64 u64\nblock 0\n0 = arg u64 0 0 0 0 0\n"
#define NUM_LOAD(row) HEADER "1 = load " row "\nret 1\n"
static void malformed_text(void) {
  reject("air 3.2\nfn m u64\nret 0;\n","invalid version marker");
  reject("air 4\nfn m u64\nret 0;\n","invalid version marker");
  reject("air 3.1 extra\nfn m u64\nret 0;\n","invalid version marker");
  reject("air 3\n" HEADER "ret 0\n","fn NAME");
  reject(HEADER "air 3.1\nret 0\n","expected an AIR record");
  reject(NUM_LOAD("u64 0 0 0 193 0"),"unknown AIR memory mode bits");
  reject(NUM_LOAD("u64 0 0 0 -1 0"),"unknown AIR memory mode bits");
  reject(NUM_LOAD("u64 0 0 0 64 0"),"invalid volatile memory operands or mode");
  reject(NUM_LOAD("u64 0 0 0 67 0"),"invalid volatile memory operands or mode");
  reject(NUM_LOAD("u64 0 0 0 65 3"),"invalid volatile memory operands or mode");
  reject(NUM_LOAD("u64 0 1 0 65 0"),"invalid volatile memory operands or mode");
  reject(NUM_LOAD("u64 0 0 1 65 0"),"invalid volatile memory operands or mode");
  reject(NUM_LOAD("f64 0 0 0 100 0"),"invalid volatile memory operands or mode");
  reject(NUM_LOAD("u64 99 0 0 65 0"),"invalid volatile memory operands or mode");
  reject(HEADER "1 = store u64 0 0 0 81 0\nret 0\n","invalid volatile memory operands or mode");
  reject(HEADER "1 = store u64 0 0 0 8 0\n2 = load u64 1 0 0 65 0\nret 2\n",
         "invalid volatile memory operands or mode");
  /* air_valid owns the no-result rule now; the volatile-specific message only
     remains for the register spellings. */
  reject(HEADER "1 = store u64 0 0 0 65 0\nret 1\n","invalid AIR block");
  reject(HEADER "1 = store u64 0 0 0 65 0\n2 = copy u64 1 0 0 0 0\nret 2\n",
         "invalid AIR block");
  reject("air 3.1\nfn m u64 u64 %p\n.reg .u64 %out;\n"
         "ir.store.u64 %out,%p,%p,0,72,0;\nret 0;\n","volatile store has no result");
  reject("air 3.1\nfn m u64 u64 %p\nld.volatile.pred _,%p;\nret 0;\n","expected ld.TYPE");
  reject("air 3.1\nfn m u64 u64 %p\nld.volatile.u31 _,%p;\nret 0;\n","expected ld.TYPE");
}
#undef NUM_LOAD
#undef HEADER

static void wire_rejects_native(void) {
  const char *const source="air 3.1\nfn m u64\nblock 0\n0 = imm u64 0 0 0 0 1\n"
                          "1 = load u64 0 0 0 65 0\nret 1\n";
  AirTextProgram *p=air_text_parse(source,strlen(source),NULL);
  assert(p);
  AirFunction *f=air_text_function(p);
  AirBytecodeBuffer bytes={0};
  AirBytecodeError e;
  assert(air_bytecode_encode(f,&bytes,&e)==AIR_BYTECODE_UNSUPPORTED && !bytes.bytes);
  assert(air_bytecode_encode_memory(f,16,&bytes,&e)==AIR_BYTECODE_UNSUPPORTED && !bytes.bytes);
  AirInterpretStatus s=AIR_INTERPRET_OK;
  AirScalarBundleFn fn={.function=f,.ret_type=AIR_U64};
  assert(!air_scalar_bundle_create(&fn,1,&s) && s==AIR_INTERPRET_UNSUPPORTED);

  /* Merely setting the native marker in an otherwise valid 1.1 wire
   * record cannot acquire volatility: width is 1/2/4/8 with no flags. */
  f->v[1].aux=1;
  assert(air_bytecode_encode_memory(f,16,&bytes,&e)==AIR_BYTECODE_OK);
  size_t load_aux=36+13+27+15;
  assert(bytes.size==36+13+2*27 && bytes.bytes[load_aux]==1);
  AirBytecodeProgram *plain=air_bytecode_decode(bytes.bytes,bytes.size,&e);
  assert(plain);
  air_bytecode_program_free(plain);
  bytes.bytes[load_aux]=65;
  assert(!air_bytecode_decode(bytes.bytes,bytes.size,&e) &&
         e.status==AIR_BYTECODE_INVALID && e.offset==load_aux);
  bytes.bytes[load_aux]=1;
  /* An unknown profile is unsupported at the profile/features header.
   * Poking a feature bit here would go stale as soon as the next feature is
   * defined (this happened twice), so use the profile field instead. */
  bytes.bytes[12]=9;
  assert(!air_bytecode_decode(bytes.bytes,bytes.size,&e) &&
         e.status==AIR_BYTECODE_UNSUPPORTED && e.offset==12);
  bytes.bytes[12]=2; /* back to the memory profile */
  /* Claiming the known UDIV feature without UDIV/UMOD is a noncanonical
   * record, rejected as invalid at the feature field. */
  bytes.bytes[14]=1;
  assert(!air_bytecode_decode(bytes.bytes,bytes.size,&e) &&
         e.status==AIR_BYTECODE_INVALID && e.offset==14);
  air_bytecode_buffer_dispose(&bytes);
  air_text_free(p);
}

static size_t append_mem_record(char *out,size_t cap,size_t used,AirTextVersion version,
                                const AirFunction *f,unsigned id) {
  assert(used<cap);
  size_t n=air_text_format_memory_record(out+used,cap-used,version,f,0,id);
  assert(n && n<cap-used);
  return used+n;
}

static void format_modes(void) {
  assert(!strcmp(air_text_version_header(AIR_TEXT_V3),"air 3\n"));
  assert(!strcmp(air_text_version_header(AIR_TEXT_V3_1),"air 3.1\n"));
  assert(!air_text_version_header((AirTextVersion)0));
  static const struct { unsigned width; int mode; AirType type; const char *name; uint64_t bits; } cases[]={
    {1,0,AIR_U64,"u64",0x91},
    {2,16,AIR_I64,"i64",0xffc1},
    {4,0,AIR_U64,"u64",0xaabbccdd},
    {8,16,AIR_I64,"i64",UINT64_C(0xfeddccbbaa990088)},
    {4,32,AIR_F32,"f32",UINT64_C(0x80000000)},
    {8,32,AIR_F64,"f64",UINT64_C(0x7ff8abc123456789)}
  };
  for (unsigned j=0;j<AIR_ARRAY_COUNT(cases);++j) {
    for (unsigned marked=0;marked<2;++marked) {
      AirValue v[]={
        {.op=AIR_ARG,.type=AIR_U64},
        {.op=AIR_IMM,.type=cases[j].type,.imm=cases[j].bits},
        {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,
          .aux=(int)cases[j].width|(cases[j].mode&32)|(marked?AIR_MEM_VOLATILE:0)},
        {.op=AIR_LOAD,.type=cases[j].type,.a=0,
          .aux=(int)cases[j].width|cases[j].mode|(marked?AIR_MEM_VOLATILE:0)},
      };
      AirBlock b[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=3}};
      uint8_t abi[]={0};
      AirFunction f={AIR_LITERAL(v,b),.argc=1,.param_f64=abi,
        .ret_f64=cases[j].type==AIR_F32||cases[j].type==AIR_F64};
      char text[512], buf[128], before[128];
      memset(before,'X',sizeof before);
      memcpy(buf,before,sizeof buf);
      size_t n=air_text_format_memory_record(NULL,0,AIR_TEXT_V3_1,&f,0,3);
      assert(n>0 && n<sizeof buf);
      assert(air_text_format_memory_record(buf,n,AIR_TEXT_V3_1,&f,0,3)==n &&
             !memcmp(buf,before,sizeof buf));
      if(marked){
        assert(!air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3,&f,0,2));
        assert(!air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3,&f,0,3));
        assert(!memcmp(buf,before,sizeof buf));
      }else{
        assert(air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3,&f,0,3)==n);
        char second[128];
        assert(air_text_format_memory_record(second,sizeof second,AIR_TEXT_V3_1,&f,0,3)==n);
        assert(!strcmp(buf,second));
      }
      AirTextVersion version=marked?AIR_TEXT_V3_1:AIR_TEXT_V3;
      int head=snprintf(text,sizeof text,"%sfn form %s u64\nblock 0\n"
        "0 = arg u64 0 0 0 0 0\n1 = imm %s 0 0 0 0 0x%llx\n",
        air_text_version_header(version),cases[j].name,cases[j].name,
        (unsigned long long)cases[j].bits);
      assert(head>0 && (size_t)head<sizeof text);
      size_t used=append_mem_record(text,sizeof text,(size_t)head,version,&f,2);
      used=append_mem_record(text,sizeof text,used,version,&f,3);
      assert(sizeof text-used>=7);
      memcpy(text+used,"ret 3\n",7);
      AirTextProgram *p=air_text_parse(text,used+6,NULL);
      assert(p);
      const AirFunction *back=air_text_function(p);
      assert(back->nv==4);
      for(unsigned i=2;i<=3;++i){
        const AirValue *x=&back->v[i],*y=&v[i];
        assert(x->op==y->op && x->type==y->type && x->a==y->a && x->b==y->b &&
               x->c==y->c && x->aux==y->aux && x->imm==y->imm);
      }
      air_text_free(p);
      memcpy(buf,before,sizeof buf);
      assert(!air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3_1,&f,1,2));
      assert(!air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3_1,&f,0,4));
      assert(!air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3_1,&f,0,1));
      assert(!air_text_format_memory_record(buf,sizeof buf,(AirTextVersion)32,&f,0,2));
      v[3].aux|=128;
      assert(!air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3_1,&f,0,3));
      v[3].aux&=~128; v[3].a=2; /* a store has no result */
      assert(!air_text_format_memory_record(buf,sizeof buf,AIR_TEXT_V3_1,&f,0,3));
      assert(!memcmp(buf,before,sizeof buf));
    }
  }
}

/* CLI fixture uses the production record writer on AIR, not prewritten
 * numbered memory rows. The caller still owns function signatures and CFG. */
static void emit_cli_fixture(unsigned width) {
  int mode=(int)width|AIR_MEM_VOLATILE;
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=19},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=2,.aux=mode},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=mode},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=mode},
    {.op=AIR_IMM,.type=AIR_U64,.imm=23},
    {.op=AIR_STORE,.type=AIR_U64,.a=1,.b=6,.aux=mode},
    {.op=AIR_LOAD,.type=AIR_U64,.a=1,.aux=mode},
    {.op=AIR_ADD,.type=AIR_U64,.a=5,.b=8},
  };
  AirBlock b[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=9}};
  uint8_t abi[]={0,0};
  AirFunction f={AIR_LITERAL(v,b),.argc=2,.param_f64=abi,.is_aot=1};
  AirTextVersion version=AIR_TEXT_V3_1;
  char text[512];
  int head=snprintf(text,sizeof text,
    "%sfn num_%u u64 u64 u64\nflags 0 1 0 0\nblock 0\n0 = arg u64 0 0 0 0 0\n"
    "1 = arg u64 0 0 0 0 1\n2 = imm u64 0 0 0 0 19\n",
    air_text_version_header(version),width);
  assert(head>0 && (size_t)head<sizeof text);
  size_t used=(size_t)head;
  for(unsigned i=3;i<=5;++i) used=append_mem_record(text,sizeof text,used,version,&f,i);
  static const char middle[]="6 = imm u64 0 0 0 0 23\n";
  assert(sizeof text-used>=sizeof middle);
  memcpy(text+used,middle,sizeof middle);
  used+=sizeof middle-1;
  for(unsigned i=7;i<=8;++i) used=append_mem_record(text,sizeof text,used,version,&f,i);
  static const char tail[]="9 = add u64 5 8 0 0 0\nret 9\n";
  assert(sizeof text-used>=sizeof tail);
  memcpy(text+used,tail,sizeof tail);
  fputs(text,stdout);
}

/* Canonical record in a non-entry block. The test owns the surrounding CFG;
 * the production memory record formatter owns ID, op, type and AUX. */
static void emit_guarded_cli_fixture(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64,.imm=1}, {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_LOAD,.type=AIR_U64,.a=1,.aux=8|AIR_MEM_VOLATILE},
    {.op=AIR_IMM,.type=AIR_U64,.imm=42},
  };
  AirBlock b[]={
    {.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=3,.exit=AIR_NEXT},
    {.start=3,.end=4,.exit=AIR_RET,.result=3},
  };
  uint8_t abi[]={0,0};
  AirFunction f={AIR_LITERAL(v,b),.argc=2,.param_f64=abi,.is_aot=1};
  char row[128];
  size_t n=air_text_format_memory_record(row,sizeof row,AIR_TEXT_V3_1,&f,1,2);
  assert(n && n<sizeof row);
  assert(!air_text_format_memory_record(row,sizeof row,AIR_TEXT_V3,&f,1,2));
  fputs(air_text_version_header(AIR_TEXT_V3_1),stdout);
  fputs("fn guarded_volatile u64 u64 u64\nflags 0 1 0 0\nblock 0\n"
        "0 = arg u64 0 0 0 0 1\njnz 0 2\nblock 1\n1 = arg u64 0 0 0 0 0\n",stdout);
  fputs(row,stdout);
  fputs("next\nblock 2\n3 = imm u64 0 0 0 0 42\nret 3\n",stdout);
}

int main(int argc,char **argv) {
  if(argc==2 && !strcmp(argv[1],"--emit-guarded")){
    emit_guarded_cli_fixture();
    return 0;
  }
  if(argc==3 && !strcmp(argv[1],"--emit") &&
     strlen(argv[2])==1 && strchr("1248",argv[2][0])){
    emit_cli_fixture((unsigned)(argv[2][0]-'0'));
    return 0;
  }
  if(argc!=1) return 2;
  format_modes();
  text_modes();
  typed_modes();
  malformed_text();
  wire_rejects_native();
  puts("AIR 3.1 mode transport, malformed text, and fail-closed AIRBC");
  return 0;
}
