#include "effects.h"
#include "assemblair.h"
#include "../../include/air/assemblair_inline.h"

static uint16_t gpr_bit(unsigned n){
    return (uint16_t)(1u<<n); /* n has been validated by the typed encoder */
}

static void read_address(AssemblairEffects *e,const AssemblairMemory *m){
    uint16_t regs=0;
    if(m->base>=0)regs|=gpr_bit((unsigned)m->base);
    if(m->index>=0)regs|=gpr_bit((unsigned)m->index);
    e->address_gpr_read|=regs;
    e->gpr_read|=regs;
}

static void read_value(AssemblairEffects *e,const AssemblairOperand *o){
    if(o->kind==ASSEMBLAIR_REGISTER)e->gpr_read|=gpr_bit(o->gpr.number);
    else if(o->kind==ASSEMBLAIR_MEMORY){
        read_address(e,&o->memory);
        e->memory_read=true;
    }
}

static void write_value(AssemblairEffects *e,const AssemblairOperand *o){
    if(o->kind==ASSEMBLAIR_REGISTER){
        uint16_t reg=gpr_bit(o->gpr.number);
        /* A byte/word write preserves the rest of the physical register.
         * Do not model a partial write as a fresh independent value. */
        if(o->gpr.width<4)e->gpr_read|=reg;
        else e->gpr_full_write|=reg; /* 32-bit writes zero-extend. */
        e->gpr_write|=reg;
    }else if(o->kind==ASSEMBLAIR_MEMORY){
        read_address(e,&o->memory);
        e->memory_write=true;
    }
}

static AssemblairEffects opaque_effects(AssemblairFlow flow,bool is_volatile){
    return (AssemblairEffects){
        .gpr_read=UINT16_MAX,.gpr_write=UINT16_MAX,
        .fpr_read=UINT16_MAX,.fpr_write=UINT16_MAX,
        .flags_read=ASSEMBLAIR_STATUS_FLAGS,.flags_write=ASSEMBLAIR_STATUS_FLAGS,
        .memory_read=true,.memory_write=true,
        .opaque=true,.asm_volatile=is_volatile,.flow=flow,
    };
}

AssemblairEffects assemblair_legacy_effects(void){
    return opaque_effects(ASSEMBLAIR_FLOW_UNKNOWN,true);
}

bool assemblair_effects(const AssemblairInsn *i,AssemblairEffects *out){
    /* Check admissibility with the current encoder, including immediate
     * representability, rather than copying its encoding rules here. */
    AssemblairCode unused;
    if(!out||assemblair_encode(i,&unused)!=ASSEMBLAIR_OK)return false;

    AssemblairEffects e={.flow=ASSEMBLAIR_FLOW_NEXT};
    const AssemblairOperand *d=i->arg,*s=d+1;
    switch(i->opcode){
    case ASSEMBLAIR_MOV:case ASSEMBLAIR_MOVABS:
        e.gpr_only=true;
        read_value(&e,s);
        write_value(&e,d);
        break;
    case ASSEMBLAIR_LEA:
        e.gpr_only=true;
        read_address(&e,&s->memory);
        write_value(&e,d);
        break;
    case ASSEMBLAIR_CMP:case ASSEMBLAIR_TEST:
        e.gpr_only=true;
        read_value(&e,d);
        read_value(&e,s);
        e.flags_write=e.flags_defined=ASSEMBLAIR_STATUS_FLAGS;
        if(i->opcode==ASSEMBLAIR_TEST)e.flags_defined&=~ASSEMBLAIR_FLAG_AF;
        break;
    case ASSEMBLAIR_ADD:case ASSEMBLAIR_OR:case ASSEMBLAIR_ADC:
    case ASSEMBLAIR_SBB:case ASSEMBLAIR_AND:case ASSEMBLAIR_SUB:case ASSEMBLAIR_XOR:
        e.gpr_only=true;
        read_value(&e,d);
        read_value(&e,s);
        write_value(&e,d);
        e.flags_write=e.flags_defined=ASSEMBLAIR_STATUS_FLAGS;
        if(i->opcode==ASSEMBLAIR_OR||i->opcode==ASSEMBLAIR_AND||i->opcode==ASSEMBLAIR_XOR)
            e.flags_defined&=~ASSEMBLAIR_FLAG_AF;
        if(i->opcode==ASSEMBLAIR_ADC||i->opcode==ASSEMBLAIR_SBB)e.flags_read=ASSEMBLAIR_FLAG_CF;
        break;
    case ASSEMBLAIR_JMP:
        e.flow=ASSEMBLAIR_FLOW_DIRECT_JUMP;
        break;
    case ASSEMBLAIR_JE:case ASSEMBLAIR_JNE:
        e.flow=ASSEMBLAIR_FLOW_COND_JUMP;
        e.flags_read=ASSEMBLAIR_FLAG_ZF;
        break;
    case ASSEMBLAIR_CALL:case ASSEMBLAIR_RET:
        /* Absent an ABI/target or stack proof, keep the full operation
         * opaque. Both instructions have a known implicit stack address. */
        e=opaque_effects(i->opcode==ASSEMBLAIR_CALL?
                         ASSEMBLAIR_FLOW_DIRECT_CALL:ASSEMBLAIR_FLOW_RETURN,false);
        e.address_gpr_read=gpr_bit(4); /* RSP */
        break;
    case ASSEMBLAIR_NOP:
        e.gpr_only=true;
        break;
    default:
        return false;
    }
    *out=e;
    return true;
}

void assemblair_effects_merge(AssemblairEffects *dst, const AssemblairEffects *src){
    if(!dst||!src)return;
    dst->gpr_read|=src->gpr_read;
    dst->gpr_write|=src->gpr_write;
    dst->gpr_full_write|=src->gpr_full_write;
    dst->address_gpr_read|=src->address_gpr_read;
    dst->fpr_read|=src->fpr_read;
    dst->fpr_write|=src->fpr_write;
    dst->flags_read|=src->flags_read;
    dst->flags_write|=src->flags_write;
    dst->flags_defined&=~src->flags_write;
    dst->flags_defined|=src->flags_defined;
    dst->memory_read=dst->memory_read||src->memory_read;
    dst->memory_write=dst->memory_write||src->memory_write;
    dst->opaque=dst->opaque||src->opaque;
    dst->asm_volatile=dst->asm_volatile||src->asm_volatile;
    dst->has_memory_barrier=dst->has_memory_barrier||src->has_memory_barrier;
    dst->gpr_only=dst->gpr_only&&src->gpr_only;
    if(src->flow!=ASSEMBLAIR_FLOW_NEXT){
        dst->flow=dst->flow==ASSEMBLAIR_FLOW_NEXT?src->flow:ASSEMBLAIR_FLOW_UNKNOWN;
    }
}

bool assemblair_effects_from_inline(const AssemblairInlineBlock *blk,
                                    AssemblairEffects *out){
    if(!blk||!out)return false;
    const AssemblairInlineEffects *ie=&blk->effects;
    *out=(AssemblairEffects){
        .gpr_read=(uint16_t)(ie->reads_gpr_mask&0xffffu),
        .gpr_write=(uint16_t)((ie->writes_gpr_mask|ie->clobbers_gpr_mask)&0xffffu),
        .fpr_read=(uint16_t)(ie->reads_fpr_mask&0xffffu),
        .fpr_write=(uint16_t)((ie->writes_fpr_mask|ie->clobbers_fpr_mask)&0xffffu),
        .flags_read=ie->reads_flags?ASSEMBLAIR_STATUS_FLAGS:0,
        .flags_write=ie->writes_flags?ASSEMBLAIR_STATUS_FLAGS:0,
        .memory_read=ie->reads_mem,
        .memory_write=ie->writes_mem,
        .opaque=ie->is_opaque,
        .asm_volatile=ie->is_volatile,
        .has_memory_barrier=ie->has_memory_barrier,
        .flow=ie->has_control_flow?ASSEMBLAIR_FLOW_UNKNOWN:ASSEMBLAIR_FLOW_NEXT,
    };
    return true;
}
