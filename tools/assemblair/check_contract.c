#include "assemblair.h"
#include "contract.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if(!(expr)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#expr);return 1;} } while(0)
#define G(n) (1u<<(n))
#define ALL ASSEMBLAIR_STATUS_FLAGS
#define CF ASSEMBLAIR_FLAG_CF
#define AF ASSEMBLAIR_FLAG_AF
#define R ASSEMBLAIR_MEMORY_READ
#define W ASSEMBLAIR_MEMORY_WRITE

static int reject_case(const AssemblairInsn *i,size_t n,AssemblairContract c,
                       AssemblairContractStatus want,size_t at,uint16_t regs,uint8_t flags,uint8_t memory){
    AssemblairContractSummary summary;
    memset(&summary,0xa5,sizeof summary);
    unsigned char untouched[sizeof summary];memcpy(untouched,&summary,sizeof summary);
    AssemblairContractIssue reason;
    AssemblairContractStatus result=assemblair_check_contract(i,n,&c,&summary,&reason);
    if(result!=want){
        fprintf(stderr,"status: got %d, want %d at instruction %zu\n",result,want,at);
        return 1;
    }
    CHECK(reason.instruction==at&&reason.gprs==regs&&reason.flags==flags&&reason.memory==memory);
    CHECK(!memcmp(&summary,untouched,sizeof summary));
    return 0;
}

static int straight_line(void){
    static const char *att[]={
        "movq (%rdi,%rcx,8),%r11", "leaq 8(%r11,%rdx,2),%r10",
        "addl %esi,%r10d", "adcq $2,%r10", "movq %r10,%rax", "movq %rax,(%rdi)",
    };
    static const char *holyc[]={
        "MOV R11,[RDI+RCX*8]", "LEA R10,[R11+RDX*2+8]",
        "ADD R10D,ESI", "ADC R10,2", "MOV RAX,R10", "MOV [RDI],RAX",
    };
    enum {N=sizeof att/sizeof *att};
    AssemblairInsn i[N];
    AssemblairContract c={.gpr_inputs=G(7)|G(1)|G(2)|G(6),.gpr_outputs=G(0),.gpr_clobbers=G(10)|G(11),
                          .flags_writes=ALL,.memory=R|W};
    for(unsigned d=0;d<2;d++){
        for(unsigned j=0;j<N;j++)
            CHECK(assemblair_parse(d?ASSEMBLAIR_HOLYC_X64:ASSEMBLAIR_ATT,d?holyc[j]:att[j],i+j)==ASSEMBLAIR_OK);
        AssemblairContractSummary s;
        CHECK(assemblair_check_contract(i,N,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
        CHECK(s.gpr_read_before_full_write==(G(7)|G(1)|G(2)|G(6)));
        CHECK(s.address_read_before_full_write==(G(7)|G(1)|G(2)));
        CHECK(s.gpr_written==(G(0)|G(10)|G(11))&&s.gpr_full_written==s.gpr_written);
        CHECK(!s.flags_read_before_write&&s.flags_written==ALL&&s.flags_defined_at_exit==ALL);
        CHECK(s.memory==(R|W)&&s.gpr_only);
    }
    AssemblairContract bad=c;
    bad.gpr_inputs&=~G(1);
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_GPR_READ,0,G(1),0,0));
    bad=c;bad.gpr_inputs&=~G(2);
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_GPR_READ,1,G(2),0,0)); /* LEA still reads its address */
    bad=c;bad.gpr_clobbers&=~G(10);
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_GPR_WRITE,1,G(10),0,0));
    bad=c;bad.gpr_outputs=0;
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_GPR_WRITE,4,G(0),0,0));
    bad=c;bad.gpr_outputs|=G(9);
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_OUTPUT_NOT_WRITTEN,N,G(9),0,0));
    bad=c;bad.flags_writes&=~AF;
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_FLAG_WRITE,2,0,AF,0));
    bad=c;bad.memory=W;
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_MEMORY,0,0,0,R));
    bad=c;bad.memory=R;
    CHECK(!reject_case(i,N,bad,ASSEMBLAIR_CONTRACT_MEMORY,5,0,0,W));
    return 0;
}

static int fixed_aliases(void){
    AssemblairInsn i[3];
    AssemblairContractSummary s;
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movb $2,%r8b",i)==ASSEMBLAIR_OK);
    AssemblairContract c={.gpr_outputs=G(8)};
    CHECK(!reject_case(i,1,c,ASSEMBLAIR_CONTRACT_GPR_READ,0,G(8),0,0)); /* upper bits are incoming */
    c.gpr_inputs=G(0); /* AL is a different physical alias, not interchangeable with R8B */
    CHECK(!reject_case(i,1,c,ASSEMBLAIR_CONTRACT_GPR_READ,0,G(8),0,0));
    c.gpr_inputs=G(8);
    CHECK(assemblair_check_contract(i,1,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(s.gpr_read_before_full_write==G(8)&&s.gpr_written==G(8)&&!s.gpr_full_written);
    c.gpr_outputs=0;c.gpr_clobbers=G(8);
    CHECK(!reject_case(i,1,c,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,G(8),0,0));
    c.gpr_inputs=0;
    CHECK(!reject_case(i,1,c,ASSEMBLAIR_CONTRACT_GPR_READ,0,G(8),0,0));

    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movl $1,%r8d",i)==ASSEMBLAIR_OK);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"addw $3,%r8w",i+1)==ASSEMBLAIR_OK);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movq %r8,%rax",i+2)==ASSEMBLAIR_OK);
    c.gpr_outputs=G(0);c.flags_writes=ALL;
    CHECK(assemblair_check_contract(i,3,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(!s.gpr_read_before_full_write&&s.gpr_full_written==(G(8)|G(0)));
    CHECK(!reject_case(i+1,2,c,ASSEMBLAIR_CONTRACT_GPR_READ,0,G(8),0,0)); /* RMW needs a prior full write */
    CHECK(!reject_case(i+2,1,c,ASSEMBLAIR_CONTRACT_GPR_READ,0,G(8),0,0)); /* clobber alone grants no read */

    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"leaq (%rax),%rax",i)==ASSEMBLAIR_OK);
    c=(AssemblairContract){.gpr_outputs=G(0)};
    CHECK(!reject_case(i,1,c,ASSEMBLAIR_CONTRACT_GPR_READ,0,G(0),0,0)); /* reads before its full write */
    c.gpr_inputs=G(0);
    CHECK(assemblair_check_contract(i,1,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(s.address_read_before_full_write==G(0)&&s.gpr_full_written==G(0)&&!s.memory);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"leaq (%rsp),%rax",i)==ASSEMBLAIR_OK);
    c.gpr_inputs=G(4);
    CHECK(assemblair_check_contract(i,1,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(s.address_read_before_full_write==G(4)&&!s.memory);
    return 0;
}

static int flags(void){
    AssemblairInsn i[2];
    AssemblairContractSummary s;
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"adcq $1,%rax",i+1)==ASSEMBLAIR_OK);
    AssemblairContract c={.gpr_inputs=G(0),.gpr_outputs=G(0),.flags_writes=ALL,
                          .flags_inputs=ASSEMBLAIR_FLAG_ZF};
    CHECK(!reject_case(i+1,1,c,ASSEMBLAIR_CONTRACT_FLAG_READ,0,0,CF,0));
    c.flags_inputs=CF;
    CHECK(assemblair_check_contract(i+1,1,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(s.flags_read_before_write==CF&&s.flags_defined_at_exit==ALL);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"testq %rax,%rax",i)==ASSEMBLAIR_OK);
    c.flags_inputs=0;
    CHECK(assemblair_check_contract(i,2,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(!s.flags_read_before_write&&s.flags_defined_at_exit==ALL);
    c.gpr_outputs=0;
    CHECK(assemblair_check_contract(i,1,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(s.flags_written==ALL&&s.flags_defined_at_exit==(ALL&~AF));
    c.flags_writes&=~AF;
    CHECK(!reject_case(i,1,c,ASSEMBLAIR_CONTRACT_FLAG_WRITE,0,0,AF,0)); /* undefined is still clobbered */
    return 0;
}

static int vector_contract(void){
    /* The typed row scanner does not model vector instructions yet, but the
       FPR declaration rules are checked independently of any instruction. */
    AssemblairContractSummary s;
    AssemblairContract c={.fpr_clobbers=G(1)};
    CHECK(assemblair_check_contract(NULL,0,&c,&s,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(!s.fpr_written&&!s.fpr_full_written);
    AssemblairContract bad=c;
    bad.fpr_outputs=G(1);
    CHECK(!reject_case(NULL,0,bad,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,0,0,0));
    bad=c;bad.fpr_outputs=G(3);
    CHECK(!reject_case(NULL,0,bad,ASSEMBLAIR_CONTRACT_OUTPUT_NOT_WRITTEN,0,0,0,0));
    return 0;
}

static int rejects_and_legacy(void){
    AssemblairContract c={0};
    AssemblairInsn i;
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"jmp local_target",&i)==ASSEMBLAIR_OK);
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_CONTROL,0,0,0,0));
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"jne local_target",&i)==ASSEMBLAIR_OK);
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_CONTROL,0,0,0,0));
    c.flow=ASSEMBLAIR_FLOW_COND_JUMP;
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,0,0,0));
    c.flow=ASSEMBLAIR_FLOW_NEXT;
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"call potential_callee@PLT",&i)==ASSEMBLAIR_OK);
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_OPAQUE,0,0,0,0));
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"ret",&i)==ASSEMBLAIR_OK);
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_OPAQUE,0,0,0,0));

    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movq $1,%rsp",&i)==ASSEMBLAIR_OK);
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_STACK_WRITE,0,G(4),0,0));
    c.gpr_clobbers=G(4);
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,G(4),0,0));
    c=(AssemblairContract){.flags_inputs=128,.memory=4};
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,0,128,4));
    c=(AssemblairContract){.gpr_outputs=G(0),.gpr_clobbers=G(0)};
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,G(0),0,0));
    c=(AssemblairContract){0};
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movq $0x80000000,(%rax)",&i)==ASSEMBLAIR_OK);
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_UNMODELED,0,0,0,0));
    i.opcode=(AssemblairOpcode)999;
    CHECK(!reject_case(&i,1,c,ASSEMBLAIR_CONTRACT_UNMODELED,0,0,0,0));
    CHECK(!reject_case(&i,ASSEMBLAIR_CONTRACT_MAX_INSNS+1,c,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,0,0,0));
    CHECK(!reject_case(NULL,1,c,ASSEMBLAIR_CONTRACT_INVALID,SIZE_MAX,0,0,0));
    CHECK(assemblair_check_contract(NULL,0,&c,NULL,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"mfence",&i)==ASSEMBLAIR_UNSUPPORTED);
    AssemblairEffects legacy=assemblair_legacy_effects();
    CHECK(legacy.opaque&&legacy.asm_volatile&&legacy.flow==ASSEMBLAIR_FLOW_UNKNOWN);
    CHECK(legacy.memory_read&&legacy.memory_write&&!legacy.gpr_full_write&&!legacy.flags_defined);
    return 0;
}

static int encoded_contract(void){
    static const char *text="movq %rdi,%rax;\n addq %rsi,%rax";
    /* mov %rdi,%rax; add %rsi,%rax, in the canonical typed encoding. */
    unsigned char bytes[32];
    size_t n=0;
    AssemblairInsn insn;
    AssemblairCode code;
    const char *lines[]={"movq %rdi,%rax","addq %rsi,%rax"};
    for(unsigned j=0;j<2;j++){
        CHECK(assemblair_parse(ASSEMBLAIR_ATT,lines[j],&insn)==ASSEMBLAIR_OK);
        CHECK(assemblair_encode(&insn,&code)==ASSEMBLAIR_OK);
        memcpy(bytes+n,code.bytes,code.size);n+=code.size;
    }
    AssemblairContract c={.gpr_inputs=G(7)|G(6),.gpr_outputs=G(0),.flags_writes=ALL};
    AssemblairContractSummary sum;
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,text,bytes,n,&c,&sum,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(sum.gpr_only&&sum.gpr_written==G(0)&&sum.flags_written==ALL&&!sum.memory);
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,text,bytes,n-1,&c,NULL,NULL)==ASSEMBLAIR_CONTRACT_ENCODING_MISMATCH);
    bytes[n]=0x90;
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,text,bytes,n+1,&c,NULL,NULL)==ASSEMBLAIR_CONTRACT_ENCODING_MISMATCH);
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,".byte 0x90;movq %rdi,%rax",bytes,n,&c,NULL,NULL)!=ASSEMBLAIR_CONTRACT_OK);
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,"local:movq %rdi,%rax",bytes,n,&c,NULL,NULL)!=ASSEMBLAIR_CONTRACT_OK);
    c.gpr_inputs=G(7);
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,text,bytes,n,&c,NULL,NULL)==ASSEMBLAIR_CONTRACT_GPR_READ);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movq (%rdi),%rax",&insn)==ASSEMBLAIR_OK);
    CHECK(assemblair_encode(&insn,&code)==ASSEMBLAIR_OK);
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,"movq (%rdi),%rax",code.bytes,code.size,&c,NULL,NULL)==ASSEMBLAIR_CONTRACT_MEMORY);
    c.memory=R;
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,"movq (%rdi),%rax",code.bytes,code.size,&c,&sum,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(sum.gpr_only&&sum.memory==R);
    c=(AssemblairContract){.gpr_inputs=G(7),.gpr_outputs=G(7)};
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,"",NULL,0,&c,NULL,NULL)==ASSEMBLAIR_CONTRACT_OUTPUT_NOT_WRITTEN);
    c.gpr_passthrough=G(7);
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,"",NULL,0,&c,&sum,NULL)==ASSEMBLAIR_CONTRACT_OK);
    CHECK(sum.gpr_only&&!sum.gpr_written&&!sum.memory);
    c.gpr_inputs=0;
    CHECK(assemblair_check_encoded_contract(ASSEMBLAIR_ATT,"",NULL,0,&c,NULL,NULL)==ASSEMBLAIR_CONTRACT_INVALID);
    return 0;
}

int main(void){
    CHECK(straight_line()==0);
    CHECK(fixed_aliases()==0);
    CHECK(flags()==0);
    CHECK(vector_contract()==0);
    CHECK(rejects_and_legacy()==0);
    CHECK(encoded_contract()==0);
    puts("Assemblair typed contract: fixed GPR/FPR/flags/memory, ordered definitions, and opaque/control rejects passed");
    return 0;
}
