#include "assemblair.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if(!(expr)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#expr);return 1;} } while(0)

static int memory_test(void) {
    AssemblairInsn i = {
        .opcode=ASSEMBLAIR_MOV,.width=8,.count=2,
        .arg={{.kind=ASSEMBLAIR_REGISTER,.gpr={0,8}},
              {.kind=ASSEMBLAIR_MEMORY,.memory={.base=0,.index=-1,.scale=1}}},
    };
    AssemblairMemory *m=&i.arg[1].memory;
    AssemblairCode code;
    const unsigned char auto_bytes[]={0x48,0x8b,0x00};
    const unsigned char byte_bytes[]={0x48,0x8b,0x40,0x00};
    const unsigned char long_bytes[]={0x48,0x8b,0x80,0x00,0x00,0x00,0x00};
    const unsigned char bases[]={5,13};
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==sizeof auto_bytes&&!memcmp(code.bytes,auto_bytes,sizeof auto_bytes));
    m->disp_width=ASSEMBLAIR_DISP8;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==sizeof byte_bytes&&!memcmp(code.bytes,byte_bytes,sizeof byte_bytes));
    m->disp_width=ASSEMBLAIR_DISP32;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==sizeof long_bytes&&!memcmp(code.bytes,long_bytes,sizeof long_bytes));

    m->disp_width=ASSEMBLAIR_DISP_AUTO;
    for(unsigned j=0;j<sizeof bases;j++){
        m->base=bases[j]; /* RBP/R13 zero cannot use ModR/M mod=00. */
        CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
        CHECK(code.size==4&&code.bytes[0]==0x48+j&&code.bytes[2]==0x45&&code.bytes[3]==0);
    }
    m->base=-1;m->index=12;m->scale=8;m->displacement=17;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==8&&!memcmp(code.bytes,(unsigned char[]){0x4a,0x8b,0x04,0xe5,17,0,0,0},8));
    unsigned char before[sizeof code];memcpy(before,&code,sizeof code);
    m->disp_width=ASSEMBLAIR_DISP8;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->base=0;m->index=4;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->index=16;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->index=-1;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->index=1;m->scale=3;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->scale=2;m->displacement=INT8_MAX+1;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->displacement=INT8_MIN-1;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->disp_width=ASSEMBLAIR_DISP32;m->displacement=(int64_t)INT32_MAX+1;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->displacement=(int64_t)INT32_MIN-1;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->displacement=0;m->disp_width=(AssemblairDispWidth)2;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->disp_width=ASSEMBLAIR_DISP32;m->base=-2;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->base=16;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->base=-1;m->index=-1;m->scale=1;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT); /* no absolute memory */
    m->rip_relative=true;m->disp_width=ASSEMBLAIR_DISP8;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->disp_width=ASSEMBLAIR_DISP32;m->base=0;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    m->base=-1;
    strcpy(m->rip_symbol,"name@GOTPCREL");
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    CHECK(!memcmp(&code,before,sizeof code));
    i.opcode=ASSEMBLAIR_LEA;
    strcpy(m->rip_symbol,"typed_data");m->displacement=7;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==7&&!memcmp(code.bytes,(unsigned char[]){0x48,0x8d,5,0,0,0,0},7));
    CHECK(code.fixup.kind==ASSEMBLAIR_PC_REL32&&code.fixup.offset==3&&code.fixup.addend==3);
    CHECK(!strcmp(code.fixup.symbol,"typed_data"));
    /* The legacy Aiwnios 44cdac77 AsmBuf used disp32 for this SIB
     * expression, even though its value fits disp8. Reproduce that
     * encoding explicitly without changing the existing AUTO policy. */
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"MOV RBX,[RSP+8]",&i)==ASSEMBLAIR_OK);
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK&&code.size==5);
    i.arg[1].memory.disp_width=ASSEMBLAIR_DISP32;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==8&&!memcmp(code.bytes,(unsigned char[]){0x48,0x8b,0x9c,0x24,8,0,0,0},8));
    return 0;
}

static int selftest(void) {
    CHECK(memory_test()==0);
    AssemblairInsn i = {
        .opcode=ASSEMBLAIR_ADD,.width=8,.count=2,
        .arg={{.kind=ASSEMBLAIR_REGISTER,.gpr={0,8}},{.kind=ASSEMBLAIR_IMMEDIATE,.immediate=42}},
    };
    AssemblairCode code;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==4&&!memcmp(code.bytes,(unsigned char[]){0x48,0x83,0xc0,42},4));
    CHECK(code.fixup.kind==ASSEMBLAIR_NO_FIXUP);
    unsigned char before[sizeof code];memcpy(before,&code,sizeof code);
    i.arg[0].gpr.width=4;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    CHECK(!memcmp(&code,before,sizeof code));
    i.arg[0].gpr.width=8;i.arg[0].gpr.number=16;
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    i.arg[0].gpr.number=0;i.arg[1].immediate=UINT64_C(0x80000000);
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(!memcmp(&code,before,sizeof code));

    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"addq $42, %rax # this is a comment\n",&i)==ASSEMBLAIR_OK);
    CHECK(i.opcode==ASSEMBLAIR_ADD&&i.width==8&&i.count==2);
    CHECK(i.arg[0].kind==ASSEMBLAIR_REGISTER&&i.arg[0].gpr.number==0);
    CHECK(i.arg[1].kind==ASSEMBLAIR_IMMEDIATE&&i.arg[1].immediate==42);
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"aDd Rax, 42; // this is a comment",&i)==ASSEMBLAIR_OK);
    CHECK(i.opcode==ASSEMBLAIR_ADD&&i.width==8&&i.count==2);
    CHECK(i.arg[0].kind==ASSEMBLAIR_REGISTER&&i.arg[0].gpr.number==0);
    CHECK(i.arg[1].kind==ASSEMBLAIR_IMMEDIATE&&i.arg[1].immediate==42);
    unsigned char saved[sizeof i];memcpy(saved,&i,sizeof i);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"addq %eax, %rax",&i)==ASSEMBLAIR_BAD_INPUT);
    CHECK(!memcmp(&i,saved,sizeof i));
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movq %rax,, %rbx",&i)==ASSEMBLAIR_BAD_INPUT);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"addq $013, %rax",&i)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"call 1f",&i)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"ADD RBX,QWORD PTR [RAX+RBX*8]",&i)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"JMP RAX",&i)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"JMP XMM0",&i)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"CALL AH",&i)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"CALL target\nRET",&i)==ASSEMBLAIR_BAD_INPUT);
    CHECK(!memcmp(&i,saved,sizeof i));

    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"call an_external_function@PLT+7",&i)==ASSEMBLAIR_OK);
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_OK);
    CHECK(code.size==5&&code.bytes[0]==0xe8);
    CHECK(code.fixup.kind==ASSEMBLAIR_PLT_REL32&&code.fixup.offset==1&&code.fixup.addend==3);
    CHECK(!strcmp(code.fixup.symbol,"an_external_function"));
    memcpy(before,&code,sizeof code);
    strcpy(i.arg[0].symbol.name,"target\nret");
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    strcpy(i.arg[0].symbol.name,"target@PLT");
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    strcpy(i.arg[0].symbol.name,"target; ret");
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    memset(i.arg[0].symbol.name,'a',sizeof i.arg[0].symbol.name);
    CHECK(assemblair_encode(&i,&code)==ASSEMBLAIR_BAD_INPUT);
    CHECK(!memcmp(&code,before,sizeof code));
    puts("Assemblair typed validation and unchanged rejection outputs passed");
    return 0;
}
int main(int argc,char **argv){
    if(argc==1)return selftest();
    if(argc!=3)return 2;
    AssemblairDialect d;
    if(!strcmp(argv[1],"att"))d=ASSEMBLAIR_ATT;
    else if(!strcmp(argv[1],"holyc"))d=ASSEMBLAIR_HOLYC_X64;
    else return 2;
    AssemblairInsn i;AssemblairCode code;
    AssemblairStatus status=assemblair_parse(d,argv[2],&i);
    if(status==ASSEMBLAIR_OK)status=assemblair_encode(&i,&code);
    if(status!=ASSEMBLAIR_OK){
        fprintf(stderr,"%s\n",status==ASSEMBLAIR_BAD_INPUT?"malformed instruction":"unsupported instruction");
        return 1;
    }
    for(unsigned j=0;j<code.size;j++)printf("%02x",(unsigned)code.bytes[j]);
    printf("\t%d\t%u\t%" PRId64 "\t%s\n",code.fixup.kind,code.fixup.offset,code.fixup.addend,code.fixup.symbol);
    return 0;
}
