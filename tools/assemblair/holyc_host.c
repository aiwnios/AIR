#include "holyc_host.h"
#include "assemblair.h"
#include "contract.h"
#include "../../c23/ias/ias_x64.h"
#include "../../include/air/assemblair_inline.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ROW_WORDS=14, MAX_ROWS=32 };
/* No guest compiler pointer survives this call. */
static int decode(const char *mnemonic, int64_t count, const int64_t *args,
                  AssemblairInsn *i, int *memory_out) {
    if (!mnemonic || count < 0 || count > 2 || (count && !args)) return 0;
    unsigned width = 0;
    AssemblairOperand ops[2] = {0};
    int memory = -1;
    for (int n = 0; n < count; ++n) {
        const int64_t *a = args + 6*n;
        int64_t w = a[1];
        switch (a[0]) {
        case 1: /* X86MT_REG */
            if (a[2] < 0 || a[2] > 15 || (w != 1 && w != 2 && w != 4 && w != 8) ||
                (w == 1 && a[2] >= 4 && a[2] <= 7)) return 0;
            ops[n].kind = ASSEMBLAIR_REGISTER;
            ops[n].gpr.number = (unsigned)a[2];
            ops[n].gpr.width = (unsigned)w;
            break;
        case 2: /* X86MT_INDIR */
            if (memory >= 0 || a[2] < 0 || a[2] > 15 || a[3] < -1 || a[3] > 15 ||
                (a[4] != 1 && a[4] != 2 && a[4] != 4 && a[4] != 8)) return 0;
            memory = n;
            ops[n].kind = ASSEMBLAIR_MEMORY;
            ops[n].memory.base = (int)a[2];
            ops[n].memory.index = (int)a[3];
            ops[n].memory.scale = (unsigned)a[4];
            ops[n].memory.displacement = a[5];
            if (w == -1) w = 0; /* unqualified; the register supplies width */
            break;
        case 3: /* X86MT_IMM */
            ops[n].kind = ASSEMBLAIR_IMMEDIATE;
            ops[n].immediate = (uint64_t)a[5];
            if (w) return 0;
            break;
        default: return 0;
        }
        if (w) {
            if ((w != 1 && w != 2 && w != 4 && w != 8) || (width && w != width)) return 0;
            width = (unsigned)w;
        }
    }
    *memory_out = memory;
    return assemblair_from_holyc_operands(mnemonic, width, (unsigned)count, ops, i) == ASSEMBLAIR_OK;
}

int64_t assemblair_holyc_host(const char *mnemonic, int64_t count, const int64_t *args,
                             int64_t selected_size, unsigned char *dst, int64_t capacity,
                             int64_t *checked_row) {
    if (!dst || selected_size < 1 || selected_size > ASSEMBLAIR_INSN_CAP ||
        capacity < selected_size) return 0;
    AssemblairInsn i;
    AssemblairCode code;
    int memory;
    if (!decode(mnemonic, count, args, &i, &memory) ||
        assemblair_encode(&i, &code) != ASSEMBLAIR_OK) return 0;
    /* Preserve lengths: existing labels, fixed offsets and layout depend on
     * the choice made by the HolyC table. Try its longer disp32 before falling
     * back. Never copy a fixup into a raw byte buffer. */
    if (!checked_row && memory >= 0 && code.size != selected_size) {
        i.arg[memory].memory.disp_width = ASSEMBLAIR_DISP32;
        if (assemblair_encode(&i, &code) != ASSEMBLAIR_OK) return 0;
    }
    if (code.fixup.kind != ASSEMBLAIR_NO_FIXUP || code.size > capacity) return 0;
    if (checked_row) {
        size_t len = strlen(mnemonic);
        if (len >= sizeof *checked_row) return 0;
        /* Self-contained short mnemonic and operands; no references to guest
         * strings, temporary expressions, compiler structs or symbol tables. */
        memset(checked_row, 0, ROW_WORDS * sizeof *checked_row);
        memcpy(checked_row, mnemonic, len);
        checked_row[1] = count;
        if (count) memcpy(checked_row+2, args, (size_t)count*6*sizeof *args);
    } else if (code.size != selected_size || memcmp(dst, code.bytes, code.size) != 0) return 0;
    memcpy(dst, code.bytes, code.size);
    if (!checked_row && getenv("AIWN_ASSEMBLAIR_TRACE"))
        fprintf(stderr, "assemblair: HolyC %s %u\n", mnemonic, code.size);
    return code.size;
}

int64_t assemblair_holyc_vex_operands(const char *mnemonic, int64_t count,
                                      const int64_t *args, unsigned char *dst,
                                      int64_t capacity) {
    if (!mnemonic) return 0;
    unsigned arities = air_ias_x64_vex_operand_arities(mnemonic);
    if (!count) return !args && !dst && !capacity ? arities : 0;
    if (count < 3 || count > 4 || !(arities & (1u << count)) ||
        !args || !dst || capacity < 1) return 0;
    AssemblairInsn i = {.opcode=ASSEMBLAIR_VECTOR_INSN, .count=(unsigned)count};
    bool memory=false, immediate=false;
    for (unsigned n=0; n<i.count; ++n) {
        const int64_t *a = args + 6*n;
        AssemblairOperand *op = i.arg + n;
        switch (a[0]) {
        case 4: /* X86MT_YMM wire tag for either XMM or YMM */
            if ((a[1]!=16 && a[1]!=32) || (uint64_t)a[2]>=16 ||
                (i.width && a[1]!=i.width)) return 0;
            op->kind=ASSEMBLAIR_VECTOR;
            i.width=op->vec.width=(unsigned)a[1];
            op->vec.number=(unsigned)a[2];
            break;
        case 2: /* X86MT_INDIR: unsized, non-symbolic 64-bit addressing */
            if (memory || (uint64_t)a[2]>=16 || a[3]<-1 || a[3]>15 ||
                (a[4]!=1 && a[4]!=2 && a[4]!=4 && a[4]!=8)) return 0;
            memory=true;
            op->kind=ASSEMBLAIR_MEMORY;
            op->memory=(AssemblairMemory){.base=(int)a[2],.index=(int)a[3],
                .scale=(unsigned)a[4],.displacement=a[5],.disp_width=ASSEMBLAIR_DISP_AUTO};
            break;
        case 3: /* X86MT_IMM */
            if (immediate) return 0;
            immediate=true;
            op->kind=ASSEMBLAIR_IMMEDIATE;
            op->immediate=(uint64_t)a[5];
            break;
        default: return 0;
        }
    }
    if (!memory && !immediate) return 0; /* The existing RRR route owns these. */
    i.vector_form=air_ias_x64_select_vex_form(mnemonic,&i);
    AssemblairCode code;
    if (!i.vector_form || assemblair_encode(&i,&code)!=ASSEMBLAIR_OK ||
        code.fixup.kind!=ASSEMBLAIR_NO_FIXUP || code.size>capacity) return 0;
    memcpy(dst,code.bytes,code.size);
    if (getenv("AIWN_ASSEMBLAIR_TRACE"))
        fprintf(stderr,"assemblair: HolyC native-vex-operands %s width=%u size=%u\n",
                mnemonic,i.width,code.size);
    return code.size;
}

enum { ASMBUF_TEXT=1024, ASMBUF_SIZE=48, ASMBUF_INSNS=8,
       ASMBUF_NAMES=2+4*ASMBUF_INSNS, ASMBUF_NAME=31 };

static bool asmbuf_space(char c) { return c==' ' || c=='\t' || c=='\r' || c=='\n'; }
static bool asmbuf_upper(char c) { return 'A'<=c && c<='Z'; }

/* The single-instruction parser is intentionally broader than AsmBuf's
 * transactional compatibility path (e.g. case folding, comments, EVEX,
 * symbols, constants and addressing). This lexical filter confines it to
 * the unambiguous ASCII tokens the guest already interprets identically.
 * Record identifiers so the guest can veto expansions and bound symbols. */
int64_t assemblair_holyc_asmbuf(const char *src, unsigned char *dst, int64_t *names) {
    if (!src || !dst || !names) return 0;
    size_t limit=0;
    while (limit<ASMBUF_TEXT && src[limit]) ++limit;
    if (limit==ASMBUF_TEXT) return 0;
    const char *p=src,*end=src+limit;
    while (asmbuf_space(*p)) ++p;
    if (end-p<3 || memcmp(p,"asm",3)) return 0;
    int64_t used=0, ids[1+ASMBUF_NAMES*3]={0};
    ids[1+3*used]=p-src; ids[2+3*used]=3; ids[3+3*used++]=0;
    p+=3;
    while (asmbuf_space(*p)) ++p;
    if (*p++!='{') return 0;
    unsigned n=0, size=0;
    bool explicit64=false;
    unsigned char bytes[ASMBUF_SIZE];
    for (;;) {
        while (asmbuf_space(*p) || *p==';') ++p;
        if (*p=='}') break;
        if (!*p || n==ASMBUF_INSNS) return 0;
        const char *line=p;
        while (*p && *p!='\n' && *p!=';' && *p!='}') ++p;
        const char *trim=p;
        while (trim>line && asmbuf_space(trim[-1])) --trim;
        if (!n && !explicit64 && trim-line==5 && !memcmp(line,"USE64",5)) {
            ids[1+3*used]=line-src; ids[2+3*used]=5; ids[3+3*used++]=1;
            explicit64=true;
            continue;
        }
        if (*line!='V') return 0;
        /* Every accepted text row has exactly one mnemonic and three vector
         * registers. Collect spans, not operands: AssemblAIR parses all
         * operands and chooses the typed fields used by the shared encoder. */
        int64_t first=used;
        for (const char *q=line; q<trim;) {
            if (asmbuf_space(*q) || *q==',') { ++q; continue; }
            if (!asmbuf_upper(*q) || used-first==4) return 0;
            const char *name=q++;
            while (q<trim && (asmbuf_upper(*q) || ('0'<=*q && *q<='9'))) ++q;
            if (q-name>ASMBUF_NAME) return 0;
            ids[1+3*used]=name-src; ids[2+3*used]=q-name; ids[3+3*used++]=2;
        }
        if (used-first!=4) return 0;
        char stmt[ASMBUF_TEXT], name[ASMBUF_NAME+1];
        size_t text_size=(size_t)(trim-line), name_size=(size_t)ids[2+3*first];
        memcpy(stmt,line,text_size); stmt[text_size]=0;
        memcpy(name,line,name_size); name[name_size]=0;
        AssemblairInsn insn;
        if (assemblair_parse(ASSEMBLAIR_HOLYC_X64,stmt,&insn)!=ASSEMBLAIR_OK ||
            insn.opcode!=ASSEMBLAIR_VECTOR_INSN || insn.count!=3 ||
            (insn.width!=16 && insn.width!=32)) return 0;
        unsigned regs=0;
        for (unsigned j=0;j<3;++j) {
            const AssemblairOperand *arg=insn.arg+j;
            if (arg->kind!=ASSEMBLAIR_VECTOR || arg->vec.width!=insn.width || arg->vec.number>=16)
                return 0;
            ids[3+3*(first+j+1)]=insn.width==32 ? 3 : 4+arg->vec.number;
            regs|=arg->vec.number<<(4*j);
        }
        /* Use exactly the RRR selector and byte policy that the existing
         * native guest route would use, not a simpler mnemonic heuristic. */
        AirIasX64Insn code;
        if (!air_ias_x64_encode_vex_rrr(name,insn.width,regs,&code) || !code.size ||
            code.fixup_kind!=AIR_X64_NO_FIXUP || code.size>sizeof bytes-size) return 0;
        memcpy(bytes+size,code.bytes,code.size);
        size+=code.size;
        ++n;
    }
    ++p;
    while (asmbuf_space(*p)) ++p;
    if (*p++!=';' || !n) return 0;
    while (asmbuf_space(*p)) ++p;
    if (*p) return 0;
    ids[0]=used;
    memcpy(names,ids,(size_t)(1+3*used)*sizeof *names);
    memcpy(dst,bytes,size);
    if (getenv("AIWN_ASSEMBLAIR_TRACE"))
        fprintf(stderr,"assemblair: HolyC AsmBuf candidate %u instructions %u bytes\n",n,size);
    return size;
}

static int64_t holyc_verify(const int64_t *masks, const int64_t *rows, int64_t count,
                            uint16_t fpr_clobbers) {
    if (!masks || !rows || count < 1 || count > MAX_ROWS) return 0;
    for (unsigned j=0; j<6; ++j)
        if (masks[j] < 0 || masks[j] > (j < 3 ? UINT16_MAX : UINT8_MAX)) return 0;
    AssemblairContract c = {.gpr_inputs=(uint16_t)masks[0],.gpr_outputs=(uint16_t)masks[1],
        .gpr_clobbers=(uint16_t)masks[2],
        /* Vector reads stay permitted: AIR has no XMM operand binding, and a
         * read does not destroy the incoming value. Only writes are declared. */
        .fpr_inputs=UINT16_MAX,.fpr_outputs=0,.fpr_clobbers=fpr_clobbers,
        .flags_inputs=(uint8_t)masks[3],
        .flags_writes=(uint8_t)masks[4],.memory=(uint8_t)masks[5],.flow=ASSEMBLAIR_FLOW_NEXT};
    AssemblairInsn *insns = calloc((size_t)count, sizeof *insns);
    if (!insns) return 0;
    int ok = 0;
    for (int k=0; k<count; ++k) {
        const int64_t *row=rows+k*ROW_WORDS;
        char name[sizeof *row];
        int memory;
        memcpy(name,row,sizeof name);
        if (!memchr(name,0,sizeof name) || !decode(name,row[1],row+2,insns+k,&memory)) goto done;
    }
    AssemblairContractIssue issue;
    AssemblairContractStatus status=assemblair_check_contract(insns,(size_t)count,&c,NULL,&issue);
    ok=status==ASSEMBLAIR_CONTRACT_OK;
    if (ok && getenv("AIWN_ASSEMBLAIR_TRACE"))
        fprintf(stderr,"assemblair: checked %lld instructions\n",(long long)count);
    if (!ok) {
        static const char *const errors[]={
            "ok","invalid declaration","unmodeled instruction","opaque instruction","control flow",
            "stack-pointer write","undeclared register read","undeclared register write",
            "undeclared flag input","undeclared flag clobber","undefined flag",
            "undeclared memory effect","unwritten output",
            "undeclared vector read","undeclared vector write"
        };
        fprintf(stderr,"assemblair: %s", errors[status]);
        if(issue.instruction != SIZE_MAX)fprintf(stderr," at block index %zu",issue.instruction);
        fputc('\n',stderr);
    }
done:
    free(insns);
    return ok;
}

int64_t assemblair_holyc_verify(const int64_t *masks, const int64_t *rows, int64_t count) {
    /* Undeclared vector writes keep the historical all-XMM barrier. */
    return holyc_verify(masks, rows, count, UINT16_MAX);
}

int64_t assemblair_holyc_verify_fpr(const int64_t *masks, const int64_t *rows,
                                    int64_t count, int64_t fpr_clobbers) {
    if (fpr_clobbers < 0 || fpr_clobbers > UINT16_MAX) return 0;
    return holyc_verify(masks, rows, count, (uint16_t)fpr_clobbers);
}

int64_t assemblair_holyc_inline_check(int dialect, const char *src, int64_t src_len,
                                      int64_t *out) {
    if (!src || src_len < 0 ||
        (dialect != (int)ASSEMBLAIR_DIALECT_HOLYC &&
         dialect != (int)ASSEMBLAIR_DIALECT_GNU &&
         dialect != (int)ASSEMBLAIR_DIALECT_HOLYC_EXT))
        return -1;
    /* The caller's span can run past the block's closing brace into the
       following ';'. The brace is not part of the template. A NUL before the
       brace means the span crossed into another lexer buffer (multi-line asm
       can switch buffers), so the text is not a reliable template. */
    size_t use_len = (size_t)src_len;
    for (size_t k = 0; k < use_len; ++k) {
        if (src[k] == 0) return -1;
        if (src[k] == '}') { use_len = k; break; }
    }
    while (use_len && (src[use_len - 1] == ' ' || src[use_len - 1] == '\t' ||
                       src[use_len - 1] == '\n' || src[use_len - 1] == '\r'))
        --use_len;
    if (getenv("AIWN_ASSEMBLAIR_TRACE")) {
        fprintf(stderr, "assemblair: inline text len=%zu [", use_len);
        for (size_t k = 0; k < use_len && k < 80; ++k) {
            unsigned char ch = (unsigned char)src[k];
            if (ch >= 32 && ch < 127) fputc(ch, stderr);
            else fprintf(stderr, "\\x%02x", ch);
        }
        fputs("]\n", stderr);
    }
    AssemblairInlineBlock blk;
    char err[256] = {0};
    if (!assemblair_inline_parse_block((AssemblairInlineDialect)dialect,
                                       src, use_len, &blk,
                                       err, sizeof(err)))
        return -1;
    AssemblairContractSummary summary = {0};
    AssemblairContractIssue issue = {.instruction = SIZE_MAX};
    AssemblairContractStatus status = assemblair_inline_check(&blk, &summary, &issue);
    assemblair_inline_block_dispose(&blk);
    if (out) {
        out[0] = summary.gpr_read_before_full_write;
        out[1] = summary.gpr_written;
        out[2] = summary.gpr_full_written;
        out[3] = summary.flags_read_before_write;
        out[4] = summary.flags_written;
        out[5] = summary.flags_defined_at_exit;
        out[6] = summary.memory;
        out[7] = (int64_t)issue.instruction;
        out[8] = summary.fpr_written;
    }
    if (getenv("AIWN_ASSEMBLAIR_TRACE"))
        fprintf(stderr, "assemblair: inline contract status=%d gpr_in=%lld gpr_out=%lld "
                "fpr_out=%lld flags_in=%lld flags_out=%lld mem=%lld issue=%lld\n",
                (int)status, (long long)summary.gpr_read_before_full_write,
                (long long)summary.gpr_written, (long long)summary.fpr_written,
                (long long)summary.flags_read_before_write,
                (long long)summary.flags_written, (long long)summary.memory,
                (long long)issue.instruction);
    return (int64_t)status;
}

int64_t assemblair_holyc_inline_emit(int dialect, const char *src, int64_t src_len,
                                     const int64_t *var_hints, int64_t hint_count,
                                     unsigned char *dst, int64_t capacity,
                                     int64_t *out_effects_words) {
    if (!src || src_len < 0 || !dst || capacity < 0 ||
        hint_count < 0 || (hint_count > 0 && !var_hints) ||
        (dialect != (int)ASSEMBLAIR_DIALECT_HOLYC &&
         dialect != (int)ASSEMBLAIR_DIALECT_GNU &&
         dialect != (int)ASSEMBLAIR_DIALECT_HOLYC_EXT)) {
        return -1;
    }

    AirAsmRegHint hints_buf[32];
    size_t nhints = (size_t)hint_count;
    if (nhints > 32) nhints = 32;
    for (size_t i = 0; i < nhints; ++i) {
        int64_t h = var_hints[i];
        if (h == (int64_t)AIR_ASM_HINT_REG) hints_buf[i] = AIR_ASM_HINT_REG;
        else if (h == (int64_t)AIR_ASM_HINT_NOREG) hints_buf[i] = AIR_ASM_HINT_NOREG;
        else hints_buf[i] = AIR_ASM_HINT_DEFAULT;
    }

    AssemblairInlineBlock blk;
    char err[256] = {0};
    if (!assemblair_inline_parse_block((AssemblairInlineDialect)dialect,
                                       src, (size_t)src_len, &blk,
                                       err, sizeof(err))) {
        return -1;
    }

    AssemblairInlineEmitOptions opts = {
        .var_hints = nhints ? hints_buf : NULL,
        .var_hint_count = nhints,
    };
    AssemblairInlineEmitResult res;
    if (!air_assemblair_emit_inline(&blk, &opts, &res, err, sizeof(err))) {
        assemblair_inline_block_dispose(&blk);
        return -1;
    }

    int64_t out_size = -1;
    if (res.size <= (size_t)capacity) {
        if (res.size > 0) memcpy(dst, res.bytes, res.size);
        if (out_effects_words) {
            const AssemblairInlineEffects *e = &res.effects;
            int64_t flags = 0;
            if (e->reads_flags) flags |= (1LL << 0);
            if (e->writes_flags) flags |= (1LL << 1);
            if (e->reads_mem) flags |= (1LL << 2);
            if (e->writes_mem) flags |= (1LL << 3);
            if (e->is_volatile) flags |= (1LL << 4);
            if (e->has_control_flow) flags |= (1LL << 5);
            if (e->is_opaque) flags |= (1LL << 6);
            if (e->has_memory_barrier) flags |= (1LL << 7);
            out_effects_words[0] = (int64_t)e->reads_gpr_mask;
            out_effects_words[1] = (int64_t)e->writes_gpr_mask;
            out_effects_words[2] = (int64_t)e->clobbers_gpr_mask;
            out_effects_words[3] = (int64_t)e->reads_fpr_mask;
            out_effects_words[4] = (int64_t)e->writes_fpr_mask;
            out_effects_words[5] = (int64_t)e->clobbers_fpr_mask;
            out_effects_words[6] = flags;
            out_effects_words[7] = (int64_t)res.reg_constraints.spill_required_mask;
        }
        out_size = (int64_t)res.size;
    }

    assemblair_inline_emit_result_dispose(&res);
    assemblair_inline_block_dispose(&blk);
    return out_size;
}
