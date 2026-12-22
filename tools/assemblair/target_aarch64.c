#include "targets.h"
#include "target_scan.h"
#include "../../include/air/risc64_bits.h"
#include <stdio.h>

static void set_err(char *err, size_t err_cap, const char *msg) {
    if (err && err_cap) snprintf(err, err_cap, "%s", msg);
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)(v&0xffu);
    p[1]=(uint8_t)((v>>8)&0xffu);
    p[2]=(uint8_t)((v>>16)&0xffu);
    p[3]=(uint8_t)((v>>24)&0xffu);
}
static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) |
           ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}

typedef struct { int n; unsigned sf; bool sp; } AReg;

/* Compiled opcode descriptors use the existing typed fields and fixups. */
typedef struct {
    const char *name;
    uint32_t reg[2], imm[2];
    bool compare_alias;
} A64AluForm;
typedef enum { A64_DISP26, A64_COND19, A64_CMP19, A64_REG } A64ControlOperands;
typedef struct {
    const char *name;
    uint32_t base[2];
    A64ControlOperands operands;
    AssemblairTargetFixupKind fixup_kind;
    int default_reg;
} A64ControlForm;
typedef enum { A64_FIXED, A64_U12, A64_WIDE16 } A64SimpleOperands;
typedef struct {
    const char *name;
    uint32_t base[2];
    A64SimpleOperands operands;
} A64SimpleForm;
#include "aarch64_forms.inc"

static bool areg(AsmScan *s, AReg *r) {
    char token[16];
    if (!asm_word(s,token)) return false;
    if (!strcmp(token,"sp") || !strcmp(token,"wsp")) {
        *r=(AReg){31,token[0]=='s',true}; return true;
    }
    if (!strcmp(token,"xzr") || !strcmp(token,"wzr")) {
        *r=(AReg){31,token[0]=='x',false}; return true;
    }
    int n=asm_regnum(token,'x',30);
    if (n>=0) { *r=(AReg){n,1,false}; return true; }
    n=asm_regnum(token,'w',30);
    if (n>=0) { *r=(AReg){n,0,false}; return true; }
    return false;
}
static bool shift12(AsmScan *s, unsigned *shift) {
    *shift=0;
    if (!asm_take(s,',')) return true;
    char token[16]; int64_t v;
    if (!asm_word(s,token)||strcmp(token,"lsl")||!asm_num(s,true,&v)||v!=12) return false;
    *shift=1;
    return true;
}
static int cond(const char *s) {
    static const char *const names[]={
        "eq","ne","cs","cc","mi","pl","vs","vc","hi","ls","ge","lt","gt","le","al","nv"
    };
    if (!strcmp(s,"hs")) return 2;
    if (!strcmp(s,"lo")) return 3;
    for (unsigned i=0;i<sizeof names/sizeof *names;++i)
        if (!strcmp(s,names[i])) return (int)i;
    return -1;
}
static bool check_branch_delta(AssemblairTargetFixupKind kind, int64_t delta,
                               char *err, size_t err_cap) {
    unsigned bits;
    if (kind == ASSEMBLAIR_FIXUP_AARCH64_BRANCH26 ||
        kind == ASSEMBLAIR_FIXUP_AARCH64_CALL26) bits=28;
    else if (kind == ASSEMBLAIR_FIXUP_AARCH64_COND19) bits=21;
    else {
        set_err(err, err_cap, "unsupported AArch64 fixup kind");
        return false;
    }
    if (delta % 4) {
        set_err(err, err_cap, "branch offset must be 4-byte aligned");
        return false;
    }
    if (!asm_range(delta,bits,4)) {
        set_err(err, err_cap, bits==28 ? "branch offset out of signed 28-bit range"
                                      : "branch offset out of signed 21-bit range");
        return false;
    }
    return true;
}
static bool parse_branch_target(AsmScan *s, AssemblairTargetFixupKind kind,
                                AssemblairTargetFixup *local_fixup,
                                bool allow_label, int64_t *imm_out,
                                char *err, size_t err_cap) {
    AsmScan start=*s;
    if (asm_num(s,true,imm_out)) return check_branch_delta(kind,*imm_out,err,err_cap);
    *s=start;
    if (allow_label && asm_label(s,local_fixup->symbol)) {
        local_fixup->kind=kind;
        *imm_out=0;
        return true;
    }
    set_err(err, err_cap, "invalid branch target");
    return false;
}
static const A64ControlForm *control_form(const char *mnemonic) {
    const char *key=!strncmp(mnemonic,"b.",2) ? "b." : mnemonic;
    for (size_t i=0; i<sizeof a64_control_forms/sizeof *a64_control_forms; ++i)
        if (!strcmp(key,a64_control_forms[i].name)) return &a64_control_forms[i];
    return NULL;
}
static bool encode_control(const A64ControlForm *form, const char *mnemonic,
                           AsmScan *s, AssemblairTargetFixup *local_fixup, bool allow_label,
                           uint32_t *word, char *err, size_t err_cap) {
    AReg reg;
    unsigned sf=0, low=0;
    int64_t delta;

    switch (form->operands) {
    case A64_COND19: {
        int c=cond(mnemonic+2);
        if (c<0) { set_err(err, err_cap, "unknown branch condition"); return false; }
        low=(unsigned)c;
        break;
    }
    case A64_CMP19:
        if (!areg(s,&reg)||reg.sp||!asm_take(s,',')) {
            set_err(err, err_cap, "malformed cbz/cbnz operand");
            return false;
        }
        sf=reg.sf;
        low=(unsigned)reg.n;
        break;
    case A64_REG:
        if (form->default_reg>=0&&asm_done(s)) reg=(AReg){form->default_reg,1,false};
        else if (!areg(s,&reg)||!reg.sf||reg.n==31) return false;
        *word=arm_r(form->base[0],0,(unsigned)reg.n,0);
        return true;
    case A64_DISP26:
        break;
    }
    if (!parse_branch_target(s,form->fixup_kind,local_fixup,allow_label,&delta,err,err_cap))
        return false;
    if (form->operands==A64_DISP26)
        *word=arm_branch26(form->base[sf],delta/4);
    else
        *word=arm_branch19(form->base[sf],low,delta/4);
    return true;
}
static const A64SimpleForm *simple_form(const char *mnemonic) {
    for (size_t i=0; i<sizeof a64_simple_forms/sizeof *a64_simple_forms; ++i)
        if (!strcmp(mnemonic,a64_simple_forms[i].name)) return &a64_simple_forms[i];
    return NULL;
}
static bool encode_simple(const A64SimpleForm *form, AsmScan *s, uint32_t *word) {
    AReg d,n;
    int64_t imm;

    switch (form->operands) {
    case A64_FIXED:
        *word=form->base[0];
        return true;
    case A64_U12: {
        if (!areg(s,&d)||d.sp||!asm_take(s,',')||!asm_take(s,'[')||
            !areg(s,&n)||!n.sf||(n.n==31&&!n.sp)) return false;
        imm=0;
        if (asm_take(s,',')&&!asm_num(s,true,&imm)) return false;
        uint32_t base=form->base[d.sf];
        unsigned scale=1u<<(base>>30);
        if (!asm_take(s,']')||imm<0||imm%scale||imm/scale>4095) return false;
        *word=arm_i12(base,(unsigned)d.n,(unsigned)n.n,(unsigned)(imm/scale));
        return true;
    }
    case A64_WIDE16: {
        if (!areg(s,&d)||d.sp||!asm_take(s,',')||
            !asm_num(s,true,&imm)||imm<0||imm>65535) return false;
        int64_t shift=0; char token[16];
        if (asm_take(s,',')&&(!asm_word(s,token)||strcmp(token,"lsl")||
            !asm_num(s,true,&shift)||shift<0||shift>=32+32*(int)d.sf||shift%16)) return false;
        *word=arm_wide16(form->base[d.sf],(unsigned)d.n,(unsigned)imm,(unsigned)shift/16);
        return true;
    }
    }
    return false;
}
static bool encode_mov_alias(AsmScan *s, uint32_t *word) {
    AReg d,n;
    if (!areg(s,&d)||!asm_take(s,',')||!areg(s,&n)||d.sf!=n.sf) return false;
    if (d.sp||n.sp) {
        if ((d.n==31&&!d.sp)||(n.n==31&&!n.sp)) return false;
        *word=arm_i12(a64_alu_forms[A64_ALU_ADD].imm[d.sf],(unsigned)d.n,(unsigned)n.n,0);
    } else {
        *word=arm_r(a64_alu_forms[A64_ALU_ORR].reg[d.sf],(unsigned)d.n,31,(unsigned)n.n);
    }
    return true;
}
bool assemblair_aarch64_ex(const char *text, uint32_t *word,
                           AssemblairTargetFixup *fixup,
                           char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    AsmScan s={text}; char m[16]; AReg d,n,r;
    uint32_t w=0; int64_t imm;
    AssemblairTargetFixup local_fixup = {0};
    if (!text||!word||!asm_word(&s,m)) {
        set_err(err, err_cap, "malformed AArch64 instruction");
        return false;
    }
    const A64ControlForm *control=control_form(m);
    const A64SimpleForm *simple;
    if (control) {
        if (!encode_control(control,m,&s,&local_fixup,fixup!=NULL,&w,err,err_cap))
            return false;
    } else if ((simple=simple_form(m))!=NULL) {
        if (!encode_simple(simple,&s,&w)) return false;
    } else if (!strcmp(m,"mov")) {
        if (!encode_mov_alias(&s,&w)) return false;
    } else {
        const size_t count=sizeof a64_alu_forms/sizeof *a64_alu_forms;
        size_t i=0;
        while (i<count && strcmp(m,a64_alu_forms[i].name)) ++i;
        if (i==count) return false;
        const A64AluForm *form=&a64_alu_forms[i];
        bool cmp=form->compare_alias;
        if (!cmp&&(!areg(&s,&d)||!asm_take(&s,','))) return false;
        if (!areg(&s,&n)||!asm_take(&s,',')) return false;
        if (cmp) d=(AReg){31,n.sf,false};
        if (d.sf!=n.sf) return false;
        AsmScan start=s;
        if (areg(&s,&r)) {
            if (r.sf!=d.sf||r.sp||n.sp||d.sp) return false;
            w=arm_r(form->reg[d.sf],(unsigned)d.n,(unsigned)n.n,(unsigned)r.n);
        } else {
            unsigned shift;
            s=start;
            uint32_t base=form->imm[d.sf];
            if (!base||!asm_num(&s,true,&imm)||imm<0||imm>4095||!shift12(&s,&shift))
                return false;
            /* Register 31 names SP in the source field, and either SP or
             * ZR in the destination according to whether S is set. */
            bool sets_flags=(base & (UINT32_C(1)<<29))!=0;
            if ((n.n==31&&!n.sp)||(d.n==31&&d.sp==sets_flags)) return false;
            w=arm_i12(base|(shift<<22),(unsigned)d.n,(unsigned)n.n,(unsigned)imm);
        }
    }
    if (!asm_done(&s)) {
        set_err(err, err_cap, "unexpected trailing token");
        return false;
    }
    *word=w;
    if (fixup) *fixup=local_fixup;
    return true;
}
bool assemblair_aarch64(const char *text, uint32_t *word) {
    return assemblair_aarch64_ex(text, word, NULL, NULL, 0);
}
bool assemblair_aarch64_apply_fixup(uint8_t *insn_bytes, unsigned insn_size,
                                    int64_t delta, AssemblairTargetFixupKind kind,
                                    char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!insn_bytes || insn_size != 4) {
        set_err(err, err_cap, "invalid AArch64 instruction buffer");
        return false;
    }
    if (!check_branch_delta(kind,delta,err,err_cap)) return false;
    uint32_t w=get_le32(insn_bytes);
    if (kind==ASSEMBLAIR_FIXUP_AARCH64_BRANCH26 ||
        kind==ASSEMBLAIR_FIXUP_AARCH64_CALL26)
        w=arm_branch26(w & ~AIR_ARM_BRANCH26_FIELD_MASK,delta/4);
    else
        w=arm_branch19(w & ~AIR_ARM_BRANCH19_FIELD_MASK,0,delta/4);
    put_le32(insn_bytes, w);
    return true;
}
