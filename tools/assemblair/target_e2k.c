/* Translate a bounded MCST-style E2K assembly grammar into AIR bundles. */
#include "targets.h"
#include "target_scan.h"
#include "../../src/e2k_encode.h"
#include <stdio.h>

_Static_assert((unsigned)ASSEMBLAIR_TARGET_INSN_CAP >= (unsigned)AIR_E2K_BUNDLE_MAX,
               "raw assembly buffer must fit an E2K bundle");

static bool exact_word(AsmScan *s, const char *name) {
    char word[16];
    return asm_word(s,word) && !strcmp(word,name);
}

static bool nonnegative(AsmScan *s, unsigned limit, unsigned *n) {
    int64_t v;
    if (!asm_num(s,false,&v) || v < 0 || v > limit) return false;
    *n=(unsigned)v;
    return true;
}

static int pct_index(AsmScan *s, const char *prefix, int limit) {
    char word[16];
    if (!asm_take(s,'%') || !asm_word(s,word)) return -1;
    size_t n=strlen(prefix);
    if (strncmp(word,prefix,n)!=0) return -1;
    return asm_regnum(word+n-1,prefix[n-1],limit);
}

static bool data_reg(AsmScan *s, unsigned *out) {
    char word[16];
    if (!asm_take(s,'%') || !asm_word(s,word)) return false;
    const char *p=word[0]=='d'?word+1:word;
    if (!strcmp(p,"b")) {
        unsigned n;
        if (!asm_take(s,'[') || !nonnegative(s,127,&n) || !asm_take(s,']')) return false;
        *out=air_e2k_b(n);
        return true;
    }
    if (p[0]!='r' && p[0]!='g') return false;
    int n=asm_regnum(p,p[0],p[0]=='r'?63:31);
    if (n<0) return false;
    *out=p[0]=='r'?air_e2k_r((unsigned)n):air_e2k_g((unsigned)n);
    return true;
}

static bool src1(AsmScan *s, unsigned *out) {
    asm_space(s);
    if (*s->p=='%') return data_reg(s,out);
    unsigned imm;
    if (!nonnegative(s,31,&imm)) return false;
    *out=air_e2k_u5(imm);
    return true;
}

static bool src2(AsmScan *s, AirE2kOperand *out) {
    asm_space(s);
    if (*s->p=='%') {
        unsigned r;
        if (!data_reg(s,&r)) return false;
        *out=air_e2k_reg(r);
    } else {
        int64_t imm;
        if (!asm_num(s,false,&imm)) return false;
        *out=air_e2k_imm((uint64_t)imm);
    }
    return true;
}

static bool condition(AsmScan *s, unsigned *cond) {
    *cond=AIR_E2K_ALWAYS;
    if (!asm_take(s,'?')) return true;
    unsigned inv=asm_take(s,'~');
    int n=pct_index(s,"pred",31);
    if (n<0) return false;
    *cond=air_e2k_pred((unsigned)n,inv);
    return true;
}

static bool pc_delta(AsmScan *s, int64_t *delta, AssemblairTargetFixup *fixup) {
    asm_space(s);
    /* GNU/MCST relative spelling .+N / .-N, or a plain byte displacement. */
    if (s->p[0]=='.' && (s->p[1]=='+' || s->p[1]=='-')) {
        ++s->p;
        return asm_num(s,false,delta);
    }
    if (s->p[0]=='.' && (s->p[1]==0 || s->p[1]==' ' || s->p[1]=='\t' ||
                         s->p[1]=='?' || s->p[1]==';' || s->p[1]=='}')) {
        ++s->p;
        *delta=0;
        return true;
    }
    if (asm_num(s,false,delta)) return true;
    if (!fixup || fixup->kind!=ASSEMBLAIR_FIXUP_NONE || !asm_label(s,fixup->symbol))
        return false;
    fixup->kind=ASSEMBLAIR_FIXUP_E2K_PCREL28;
    *delta=0;
    return true;
}

typedef enum { BINARY, COMPARE, UNARY, CT, DISP, IBRANCH, NOP, RETURN, SETBN, SETWD } SourceForm;
typedef struct { const char *name; SourceForm form; AirE2kOpcode op; } SourceOp;

static const SourceOp source_ops[] = {
#include "e2k_source_rows.inc"
};

static const SourceOp *source_lookup(const char *name) {
    size_t lo = 0, hi = sizeof source_ops / sizeof source_ops[0];
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int order = strcmp(name, source_ops[mid].name);
        if (!order) return &source_ops[mid];
        if (order < 0) hi = mid;
        else lo = mid + 1;
    }
    return NULL;
}

static bool scalar(AsmScan *s, AirE2kBundle *packet, const SourceOp *op) {
    unsigned channel, a=0, dst, cond;
    AirE2kOperand x;
    unsigned channels=air_e2k_channels(op->op);
    if (asm_take(s,',')) {
        if (!nonnegative(s,5,&channel)) return false;
        channels &= 1u << channel;
    }
    /* For unary ALS operations AIR owns the fixed src1 extension byte;
     * the source operand is encoded in src2, including inline literals. */
    if (op->form!=UNARY && (!src1(s,&a) || !asm_take(s,','))) return false;
    if (!src2(s,&x) || !asm_take(s,',')) return false;
    if (op->form==COMPARE) {
        int pred=pct_index(s,"pred",31);
        if (pred<0) return false;
        dst=(unsigned)pred;
    } else if (!data_reg(s,&dst)) {
        return false;
    }
    if (!condition(s,&cond)) return false;
    /* The existing AIR encoder enforces channel/layout/ISA legality. */
    for (unsigned ch=0; ch<6; ++ch) {
        if (!(channels & (1u<<ch))) continue;
        AirE2kBundle trial=*packet;
        if (air_e2k_add(&trial,ch,op->op,dst,a,x) &&
            (cond==AIR_E2K_ALWAYS ||
             air_e2k_predicate(&trial,ch,cond&31u,!!(cond&32u)))) {
            *packet=trial;
            return true;
        }
    }
    return false;
}

typedef struct { const char *name; unsigned limit; } SetArg;
static const SetArg setwd_args[3] = {{"wsz", 112}, {"nfx", 1}, {"dbl", 1}};
static const SetArg setbn_args[3] = {{"rbs", 63}, {"rsz", 63}, {"rcur", 63}};

static bool parse_set_args(AsmScan *s, const SetArg fields[3], unsigned values[3]) {
    for (unsigned i = 0; i < 3; ++i) {
        if ((i && !asm_take(s,',')) || !exact_word(s,fields[i].name) ||
            !asm_take(s,'=') || !nonnegative(s,fields[i].limit,&values[i])) return false;
    }
    return true;
}

static bool operation(AsmScan *s, AirE2kBundle *packet, bool *nop_seen,
                      AssemblairTargetFixup *fixup) {
    char op[16];
    if (!asm_word(s,op)) return false;
    const SourceOp *desc = source_lookup(op);
    if (!desc) return false;
    switch (desc->form) {
    case BINARY: case COMPARE: case UNARY:
        return scalar(s,packet,desc);
    case NOP: {
        if (*nop_seen) return false;
        *nop_seen=true;
        unsigned n=0;
        AsmScan look=*s;
        if (nonnegative(&look,7,&n)) *s=look;
        return air_e2k_nop(packet,n);
    }
    case SETWD: case SETBN: {
        unsigned arg[3];
        bool wd = desc->form == SETWD;
        if (!parse_set_args(s,wd ? setwd_args : setbn_args,arg)) return false;
        if (wd) return air_e2k_setwd(packet,arg[0],arg[1],arg[2]);
        return air_e2k_setbn(packet,arg[0],arg[1],arg[2]);
    }
    case IBRANCH: {
        int64_t delta;
        unsigned cond;
        return pc_delta(s,&delta,fixup) && condition(s,&cond) &&
               air_e2k_ibranch(packet,delta,cond);
    }
    case DISP: case CT: case RETURN: {
        int n=pct_index(s,"ctpr",3);
        if (n<1) return false;
        unsigned ctpr=(unsigned)n;
        if (desc->form == RETURN) return n==3 && air_e2k_return(packet);
        if (desc->form == CT) {
            unsigned cond;
            return condition(s,&cond) && air_e2k_ct(packet,ctpr,cond);
        }
        int64_t delta;
        return asm_take(s,',') && pc_delta(s,&delta,fixup) &&
               air_e2k_disp(packet,ctpr,delta);
    }
    }
    return false;
}

bool assemblair_e2k(const char *text, uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP],
                    unsigned *size, AssemblairTargetFixup *fixup,
                    char *err, size_t err_cap) {
    AirE2kBundle packet={0};
    AssemblairTargetFixup local={0};
    AsmScan s={text};
    bool nop_seen=false, braced=text && asm_take(&s,'{');
    if (!text || !bytes || !size) goto bad;
    do {
        if (!operation(&s,&packet,&nop_seen,fixup?&local:NULL)) goto bad;
    } while (braced && asm_take(&s,';'));
    if ((braced && !asm_take(&s,'}')) || !asm_done(&s)) goto bad;
    size_t n=air_e2k_pack(&packet,bytes,ASSEMBLAIR_TARGET_INSN_CAP);
    if (!n) goto bad;
    if (fixup) *fixup=local;
    *size=(unsigned)n;
    return true;
bad:
    if (err && err_cap) snprintf(err,err_cap,"malformed or unsupported E2K bundle");
    return false;
}

bool assemblair_e2k_apply_fixup(uint8_t *bytes, unsigned size, int64_t delta,
                               char *err, size_t err_cap) {
    if (size>=8 && size<=AIR_E2K_BUNDLE_MAX && !(size%8) &&
        air_e2k_patch_disp(bytes,size,delta)) return true;
    if (err && err_cap)
        snprintf(err,err_cap,"E2K target must be an aligned signed 31-bit byte displacement in a DISP/IBRANCH bundle");
    return false;
}
