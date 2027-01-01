#include "contract.h"
#include <stdlib.h>
#include <string.h>

enum { RSP_MASK=1u<<4, ALL_MEMORY=ASSEMBLAIR_MEMORY_READ|ASSEMBLAIR_MEMORY_WRITE };

static AssemblairContractStatus reject(AssemblairContractStatus status,AssemblairContractIssue *issue,
                                       size_t at,uint16_t regs,uint16_t fprs,uint8_t flags,uint8_t memory){
    if(issue)*issue=(AssemblairContractIssue){.instruction=at,.gprs=regs,.fprs=fprs,.flags=flags,.memory=memory};
    return status;
}

AssemblairContractStatus assemblair_check_contract(const AssemblairInsn *insns,size_t count,
                                                   const AssemblairContract *c,
                                                   AssemblairContractSummary *out,
                                                   AssemblairContractIssue *issue){
    if(!c||(!insns&&count)||count>ASSEMBLAIR_CONTRACT_MAX_INSNS)
        return reject(ASSEMBLAIR_CONTRACT_INVALID,issue,SIZE_MAX,0,0,0,0);

    uint16_t allowed_writes=c->gpr_outputs|c->gpr_clobbers;
    uint16_t bad_gprs=(c->gpr_clobbers&(c->gpr_inputs|c->gpr_outputs))|(allowed_writes&RSP_MASK)
        |(c->gpr_passthrough&~(c->gpr_inputs&c->gpr_outputs));
    uint16_t allowed_fpr_writes=c->fpr_outputs|c->fpr_clobbers;
    /* Unlike GPRs, an FPR clobber may also be an input: without XMM operand
     * binding an instruction that reads and overwrites XMMn names one
     * register for both. Outputs stay disjoint from clobbers. */
    uint16_t bad_fprs=c->fpr_clobbers&c->fpr_outputs;
    uint8_t bad_flags=(c->flags_inputs|c->flags_writes)&~ASSEMBLAIR_STATUS_FLAGS;
    uint8_t bad_memory=c->memory&~ALL_MEMORY;
    if(bad_gprs||bad_fprs||bad_flags||bad_memory||c->flow!=ASSEMBLAIR_FLOW_NEXT)
        return reject(ASSEMBLAIR_CONTRACT_INVALID,issue,SIZE_MAX,bad_gprs,bad_fprs,bad_flags,bad_memory);

    AssemblairContractSummary s={.gpr_only=true};
    for(size_t j=0;j<count;j++){
        AssemblairEffects e;
        if(!assemblair_effects(&insns[j],&e))
            return reject(ASSEMBLAIR_CONTRACT_UNMODELED,issue,j,0,0,0,0);
        if(e.opaque||e.asm_volatile)
            return reject(ASSEMBLAIR_CONTRACT_OPAQUE,issue,j,0,0,0,0);
        if(e.flow!=ASSEMBLAIR_FLOW_NEXT)
            return reject(ASSEMBLAIR_CONTRACT_CONTROL,issue,j,0,0,0,0);
        s.gpr_only &= e.gpr_only;
        if(e.gpr_write&RSP_MASK)
            return reject(ASSEMBLAIR_CONTRACT_STACK_WRITE,issue,j,RSP_MASK,0,0,0);

        /* Check reads before writes, including partial-register merge
         * inputs and RMW operands. A write permission never grants access
         * to the incoming value. */
        uint16_t inputs=e.gpr_read&~s.gpr_full_written;
        uint16_t bad=inputs&~c->gpr_inputs;
        if(bad)return reject(ASSEMBLAIR_CONTRACT_GPR_READ,issue,j,bad,0,0,0);
        bad=e.gpr_write&~allowed_writes;
        if(bad)return reject(ASSEMBLAIR_CONTRACT_GPR_WRITE,issue,j,bad,0,0,0);

        /* Vector registers alias XMM/YMM/ZMM n as one resource: any write
         * destroys the whole incoming value, so it counts as a full write. */
        uint16_t fpr_inputs=e.fpr_read&~s.fpr_full_written;
        bad=fpr_inputs&~c->fpr_inputs;
        if(bad)return reject(ASSEMBLAIR_CONTRACT_FPR_READ,issue,j,0,bad,0,0);
        bad=e.fpr_write&~allowed_fpr_writes;
        if(bad)return reject(ASSEMBLAIR_CONTRACT_FPR_WRITE,issue,j,0,bad,0,0);

        uint8_t flags=e.flags_read&s.flags_written&~s.flags_defined_at_exit;
        if(flags)return reject(ASSEMBLAIR_CONTRACT_UNDEFINED_FLAG,issue,j,0,0,flags,0);
        uint8_t flag_inputs=e.flags_read&~s.flags_written;
        flags=flag_inputs&~c->flags_inputs;
        if(flags)return reject(ASSEMBLAIR_CONTRACT_FLAG_READ,issue,j,0,0,flags,0);
        flags=e.flags_write&~c->flags_writes;
        if(flags)return reject(ASSEMBLAIR_CONTRACT_FLAG_WRITE,issue,j,0,0,flags,0);

        uint8_t memory=(e.memory_read?ASSEMBLAIR_MEMORY_READ:0)|(e.memory_write?ASSEMBLAIR_MEMORY_WRITE:0);
        if(memory&~c->memory)
            return reject(ASSEMBLAIR_CONTRACT_MEMORY,issue,j,0,0,0,memory&~c->memory);

        s.gpr_read_before_full_write|=inputs;
        s.address_read_before_full_write|=e.address_gpr_read&~s.gpr_full_written;
        s.gpr_written|=e.gpr_write;
        s.gpr_full_written|=e.gpr_full_write;
        s.fpr_read_before_full_write|=fpr_inputs;
        s.fpr_written|=e.fpr_write;
        s.fpr_full_written|=e.fpr_write;
        s.flags_read_before_write|=flag_inputs;
        s.flags_defined_at_exit=(s.flags_defined_at_exit&~e.flags_write)|e.flags_defined;
        s.flags_written|=e.flags_write;
        s.memory|=memory;
    }
    uint16_t unwritten=c->gpr_outputs&~(s.gpr_written|c->gpr_passthrough);
    if(unwritten)return reject(ASSEMBLAIR_CONTRACT_OUTPUT_NOT_WRITTEN,issue,count,unwritten,0,0,0);
    unwritten=c->fpr_outputs&~s.fpr_written;
    if(unwritten)return reject(ASSEMBLAIR_CONTRACT_OUTPUT_NOT_WRITTEN,issue,count,0,unwritten,0,0);

    if(out)*out=s;
    return ASSEMBLAIR_CONTRACT_OK;
}

/* This path is intentionally strict, unlike the permissive inline-block
 * inference path used by legacy HolyC text. The measured bytes are the
 * evidence tying a typed effect summary to the actual emitted fragment. */
AssemblairContractStatus assemblair_check_encoded_contract(
    AssemblairDialect dialect,const char *text,const unsigned char *bytes,size_t size,
    const AssemblairContract *c,AssemblairContractSummary *out,AssemblairContractIssue *issue){
    if(!text||!c||(!bytes&&size)||size>ASSEMBLAIR_CONTRACT_MAX_INSNS*ASSEMBLAIR_INSN_CAP)
        return reject(ASSEMBLAIR_CONTRACT_INVALID,issue,SIZE_MAX,0,0,0,0);
    /* Each valid instruction must consume at least one measured byte.
     * Bound temporary storage by that fact as well as the checker limit. */
    size_t cap=size<ASSEMBLAIR_CONTRACT_MAX_INSNS?size:ASSEMBLAIR_CONTRACT_MAX_INSNS;
    AssemblairInsn local[8];
    AssemblairInsn *insns=cap<=8?local:malloc(cap*sizeof *insns);
    if(!insns)return reject(ASSEMBLAIR_CONTRACT_INVALID,issue,SIZE_MAX,0,0,0,0);
    size_t count=0,offset=0;
    AssemblairContractStatus status=ASSEMBLAIR_CONTRACT_OK;
    const char *p=text;
    while(*p){
        const char *end=p+strcspn(p,"\n;");
        const char *start=p,*stop=end;
        p=*end?end+1:end;
        while(start<stop&&(*start==' '||*start=='\t'||*start=='\r'))start++;
        while(stop>start&&(stop[-1]==' '||stop[-1]=='\t'||stop[-1]=='\r'))stop--;
        if(start==stop)continue;
        char line[1024];size_t n=(size_t)(stop-start);
        if(n>=sizeof line||count>=cap){
            status=reject(ASSEMBLAIR_CONTRACT_UNMODELED,issue,count,0,0,0,0);goto done;
        }
        memcpy(line,start,n);line[n]=0;
        AssemblairCode code;
        if(assemblair_parse(dialect,line,&insns[count])!=ASSEMBLAIR_OK||
           assemblair_encode(&insns[count],&code)!=ASSEMBLAIR_OK||!code.size||code.fixup.kind!=ASSEMBLAIR_NO_FIXUP){
            status=reject(ASSEMBLAIR_CONTRACT_UNMODELED,issue,count,0,0,0,0);goto done;
        }
        if(code.size>size-offset||memcmp(bytes+offset,code.bytes,code.size)){
            status=reject(ASSEMBLAIR_CONTRACT_ENCODING_MISMATCH,issue,count,0,0,0,0);goto done;
        }
        offset+=code.size;count++;
    }
    if(offset!=size){status=reject(ASSEMBLAIR_CONTRACT_ENCODING_MISMATCH,issue,count,0,0,0,0);goto done;}
    status=assemblair_check_contract(insns,count,c,out,issue);
done:
    if(insns!=local)free(insns);
    return status;
}
