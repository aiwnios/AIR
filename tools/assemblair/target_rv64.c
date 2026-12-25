#include "targets.h"
#include "target_scan.h"
#include "../../include/air/rv64_asm_control.h"
#include "../../include/air/rv64_asm_memory.h"
#include "../../include/air/rv64_asm_upper.h"
#include "../../include/air/rv64_opcode_table.h"
#include <stdio.h>

static void set_err(char *err, size_t err_cap, const char *msg) {
    if (err && err_cap) snprintf(err, err_cap, "%s", msg);
}
static bool rvreg(AsmScan *s, unsigned *r) {
    static const char *const abi[]={
        "zero","ra","sp","gp","tp","t0","t1","t2","s0","s1",
        "a0","a1","a2","a3","a4","a5","a6","a7","s2","s3",
        "s4","s5","s6","s7","s8","s9","s10","s11","t3","t4","t5","t6"
    };
    char word[16];
    if (!asm_word(s,word)) return false;
    int n=asm_regnum(word,'x',31);
    if (n>=0) { *r=(unsigned)n; return true; }
    if (!strcmp(word,"fp")) { *r=8; return true; }
    for (unsigned i=0;i<32;++i) if (!strcmp(word,abi[i])) { *r=i; return true; }
    return false;
}

static bool rvaddr(AsmScan *s, unsigned *base, int64_t *off) {
    *off=0;
    AsmScan start=*s;
    if (!asm_num(s,false,off)) *s=start;
    return asm_take(s,'(')&&rvreg(s,base)&&asm_take(s,')');
}

enum Shape { RR, RI, SHIFT, LD, ST, BR, UP, J, JR };

static bool rv_control_status(AirRv64ControlKind kind,AirRv64ControlStatus status,
                              char *err,size_t err_cap) {
    if (status==AIR_RV64_CONTROL_OK) return true;
    bool branch=kind==AIR_RV64_CONTROL_BRANCH13;
    if (status==AIR_RV64_CONTROL_MISALIGNED)
        set_err(err,err_cap,branch?"branch offset must be 2-byte aligned":"jump offset must be 2-byte aligned");
    else if (status==AIR_RV64_CONTROL_RANGE)
        set_err(err,err_cap,branch?"branch offset out of signed 13-bit range":"jump offset out of signed 21-bit range");
    else
        set_err(err,err_cap,"invalid RV64 control instruction");
    return false;
}
static bool rv_control_operand(AsmScan *s,AirRv64ControlKind kind,
                               unsigned f3,unsigned rs1_rd,unsigned rs2,
                               AssemblairTargetFixup *local,bool allow_label,
                               uint32_t *word,char *err,size_t err_cap) {
    AsmScan start=*s;
    int64_t delta=0;
    bool symbolic=false;
    if (!asm_num(s,false,&delta)) {
        *s=start;
        if (!allow_label || !asm_label(s,local->symbol)) {
            set_err(err,err_cap,kind==AIR_RV64_CONTROL_BRANCH13?"invalid branch target":"invalid jump target");
            return false;
        }
        delta=0;
        symbolic=true;
    }
    AirRv64Control enc = {0};
    if (!rv_control_status(kind,air_rv64_control_emit(kind,f3,rs1_rd,rs2,delta,symbolic,&enc),
                           err,err_cap)) return false;
    *word=enc.word;
    if (enc.fixup==AIR_RV64_CONTROL_BRANCH13) local->kind=ASSEMBLAIR_FIXUP_RV64_BRANCH13;
    else if (enc.fixup==AIR_RV64_CONTROL_JAL21) local->kind=ASSEMBLAIR_FIXUP_RV64_JAL21;
    return true;
}

bool assemblair_rv64_ex(const char *text, uint32_t *word,
                        AssemblairTargetFixup *fixup,
                        char *err, size_t err_cap) {
#if !AIR_EXPERIMENTAL_RV64_OPCODE_TABLE
    static const struct { const char *m; enum Shape shape; uint32_t op; } ops[]={
        {"add",RR,0x33},{"sub",RR,0x40000033},{"and",RR,0x7033},
        {"or",RR,0x6033},{"xor",RR,0x4033},{"sll",RR,0x1033},
        {"srl",RR,0x5033},{"sra",RR,0x40005033},{"slt",RR,0x2033},{"sltu",RR,0x3033},
        {"addi",RI,0x13},{"andi",RI,0x7013},{"ori",RI,0x6013},{"xori",RI,0x4013},
        {"slti",RI,0x2013},{"sltiu",RI,0x3013},
        {"lb",LD,0x03},{"lh",LD,0x1003},{"lw",LD,0x2003},{"ld",LD,0x3003},
        {"lbu",LD,0x4003},{"lhu",LD,0x5003},{"lwu",LD,0x6003},
        {"sb",ST,0x23},{"sh",ST,0x1023},{"sw",ST,0x2023},{"sd",ST,0x3023},
        {"beq",BR,0},{"bne",BR,1},{"blt",BR,4},{"bge",BR,5},{"bltu",BR,6},{"bgeu",BR,7},
        {"jal",J,0x6f},{"lui",UP,0x37},{"auipc",UP,0x17},{"jalr",JR,0x67},
        {"slli",SHIFT,0x1013},{"srli",SHIFT,0x5013},{"srai",SHIFT,0x40005013},
    };
#endif
    if (err && err_cap) err[0] = '\0';
    AsmScan s={text}; char m[16];
    uint32_t w=0;
    AssemblairTargetFixup local_fixup = {0};
    if (!text||!word||!asm_word(&s,m)) {
        set_err(err, err_cap, "malformed RV64 instruction");
        return false;
    }
    /* Aliases own implicit operands, not an independent opcode constant. */
    bool nop=!strcmp(m,"nop"),ret=!strcmp(m,"ret");
    const char *physical=nop?"addi":ret?"jalr":m;
    unsigned d,a,b; int64_t imm;
    uint32_t op;
    enum Shape shape;
    const AirRv64OpcodeRow *row=air_rv64_opcode_lookup(physical);
    if (row && !row->standalone) row=NULL;
    if (row) {
        switch (row->shape) {
        case AIR_RV64_TABLE_BRANCH: shape=BR; op=(row->match>>12)&7u; break;
        case AIR_RV64_TABLE_JAL: shape=J; op=row->match&127u; break;
        case AIR_RV64_TABLE_UPPER: shape=UP; op=row->match; break;
        case AIR_RV64_TABLE_LOAD: shape=LD; op=row->match; break;
        case AIR_RV64_TABLE_STORE: shape=ST; op=row->match; break;
        case AIR_RV64_TABLE_RR: shape=RR; op=row->match; break;
        case AIR_RV64_TABLE_RI: shape=RI; op=row->match; break;
        case AIR_RV64_TABLE_JALR: shape=JR; op=row->match; break;
        case AIR_RV64_TABLE_SHIFT: shape=SHIFT; op=row->match; break;
        default: return false;
        }
    } else {
#if AIR_EXPERIMENTAL_RV64_OPCODE_TABLE
        return false;
#else
        unsigned i=0;
        while (i<sizeof ops/sizeof *ops&&strcmp(physical,ops[i].m)) ++i;
        if (i==sizeof ops/sizeof *ops) return false;
        op=ops[i].op;
        shape=ops[i].shape;
#endif
    }
    if (nop || ret) {
        if (shape!=(nop?RI:JR)) return false;
        w=rv_i(op,0,ret?1:0,0);
    } else {
        if (!rvreg(&s,&d)||!asm_take(&s,',')) return false;
        switch (shape) {
        case RR:
            if (!rvreg(&s,&a)||!asm_take(&s,',')||!rvreg(&s,&b)) return false;
            w=rv_r(op,d,a,b); break;
        case RI: case SHIFT:
            if (!rvreg(&s,&a)||!asm_take(&s,',')||!asm_num(&s,false,&imm)) return false;
            if (shape==SHIFT ? imm<0||imm>63 : !asm_range(imm,12,1)) return false;
            w=rv_i(op,d,a,imm); break;
        case LD: case ST: {
            AirRv64AsmMem enc;
            AirRv64AsmMemKind kind=shape==LD?AIR_RV64_MEM_I12:AIR_RV64_MEM_S12;
            if (!rvaddr(&s,&a,&imm) ||
                air_rv64_mem_emit(kind,(op>>12)&7u,d,a,imm,false,&enc)!=AIR_RV64_MEM_OK)
                return false;
            w=enc.word; break;
        }
        case JR:
            if (!rvaddr(&s,&a,&imm)||!asm_range(imm,12,1)) return false;
            w=rv_i(op,d,a,imm); break;
        case BR:
            if (!rvreg(&s,&a)||!asm_take(&s,',') ||
                !rv_control_operand(&s,AIR_RV64_CONTROL_BRANCH13,op,d,a,&local_fixup,
                                    fixup!=NULL,&w,err,err_cap)) return false;
            break;
        case UP: {
            AirRv64Upper enc;
            if (!asm_num(&s,false,&imm) ||
                !air_rv64_upper_emit((AirRv64UpperOpcode)op,d,imm,&enc)) return false;
            w=enc.word; break;
        }
        case J:
            if (!rv_control_operand(&s,AIR_RV64_CONTROL_JAL21,0,d,0,&local_fixup,
                                    fixup!=NULL,&w,err,err_cap)) return false;
            break;
        }
    }
    if (row && (w&row->mask)!=row->match) {
        set_err(err,err_cap,"RV64 instruction disagrees with generated fixed fields");
        return false;
    }
    if (!asm_done(&s)) {
        set_err(err, err_cap, "unexpected trailing token");
        return false;
    }
    *word=w;
    if (fixup) *fixup=local_fixup;
    return true;
}

bool assemblair_rv64(const char *text, uint32_t *word) {
    return assemblair_rv64_ex(text, word, NULL, NULL, 0);
}

bool assemblair_rv64_apply_fixup(uint8_t *insn_bytes, unsigned insn_size,
                                 int64_t delta, AssemblairTargetFixupKind kind,
                                 char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!insn_bytes || insn_size != 4) {
        set_err(err, err_cap, "invalid RV64 instruction buffer");
        return false;
    }
    AirRv64ControlKind local;
    if (kind==ASSEMBLAIR_FIXUP_RV64_BRANCH13) local=AIR_RV64_CONTROL_BRANCH13;
    else if (kind==ASSEMBLAIR_FIXUP_RV64_JAL21) local=AIR_RV64_CONTROL_JAL21;
    else {
        set_err(err,err_cap,"unsupported RV64 fixup kind");
        return false;
    }
    return rv_control_status(local,air_rv64_control_fixup(insn_bytes,insn_size,local,delta),
                             err,err_cap);
}
