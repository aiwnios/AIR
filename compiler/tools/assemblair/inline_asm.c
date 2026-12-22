#include "../../include/air/assemblair_inline.h"
#include "../../include/air/emitters/x86_64.h"
#include "assemblair.h"
#include "contract.h"
#include "effects.h"
#include "source.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void inline_set_err(char *err, size_t err_cap, const char *fmt, ...) {
    if (!err || !err_cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
}

static bool ascii_ieq(const char *a, const char *b) {
    for (; *a && *b; ++a, ++b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    }
    return *a == '\0' && *b == '\0';
}

static char *dup_range(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static void trim_span(const char *src, size_t len, size_t *out_start, size_t *out_len) {
    size_t a = 0;
    size_t b = len;
    while (a < b && isspace((unsigned char)src[a])) ++a;
    while (b > a && isspace((unsigned char)src[b - 1])) --b;
    *out_start = a;
    *out_len = b - a;
}

const char *assemblair_inline_dialect_name(AssemblairInlineDialect dialect) {
    switch (dialect) {
    case ASSEMBLAIR_DIALECT_HOLYC: return "holyc";
    case ASSEMBLAIR_DIALECT_GNU: return "gnu";
    case ASSEMBLAIR_DIALECT_HOLYC_EXT: return "holyc_ext";
    default: return "unknown";
    }
}

void assemblair_inline_block_init(AssemblairInlineBlock *blk,
                                  AssemblairInlineDialect dialect) {
    if (!blk) return;
    memset(blk, 0, sizeof(*blk));
    blk->dialect = dialect;
    blk->use_intel_syntax = (dialect == ASSEMBLAIR_DIALECT_HOLYC ||
                             dialect == ASSEMBLAIR_DIALECT_HOLYC_EXT);
    /* Classic HolyC inline asm carries no operand/clobber contract, so it must
     * remain volatile to prevent dead-code elimination or unsafe reordering. */
    if (dialect == ASSEMBLAIR_DIALECT_HOLYC) {
        blk->explicit_volatile = true;
        blk->effects.is_volatile = true;
    }
}

void assemblair_inline_block_dispose(AssemblairInlineBlock *blk) {
    if (!blk) return;
    free(blk->template_text);
    free(blk->outputs);
    free(blk->inputs);
    if (blk->clobbers) {
        for (size_t i = 0; i < blk->clobber_count; ++i) free(blk->clobbers[i]);
        free(blk->clobbers);
    }
    free(blk->goto_labels);
    memset(blk, 0, sizeof(*blk));
}

void assemblair_inline_emit_result_dispose(AssemblairInlineEmitResult *res) {
    if (!res) return;
    free(res->bytes);
    memset(res, 0, sizeof(*res));
}

static int parse_gpr_clobber_name(const char *s) {
    static const char *const gpr_names[4][16] = {
        {"al","cl","dl","bl","spl","bpl","sil","dil","r8b","r9b","r10b","r11b","r12b","r13b","r14b","r15b"},
        {"ax","cx","dx","bx","sp","bp","si","di","r8w","r9w","r10w","r11w","r12w","r13w","r14w","r15w"},
        {"eax","ecx","edx","ebx","esp","ebp","esi","edi","r8d","r9d","r10d","r11d","r12d","r13d","r14d","r15d"},
        {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi","r8","r9","r10","r11","r12","r13","r14","r15"},
    };
    if (!s || !*s) return -1;
    if (*s == '%') ++s;
    for (unsigned w = 0; w < 4; ++w) {
        for (unsigned r = 0; r < 16; ++r) {
            if (ascii_ieq(s, gpr_names[w][r])) return (int)r;
        }
    }
    /* High-byte aliases map onto their enclosing architectural GPR. */
    if (ascii_ieq(s, "ah")) return 0;
    if (ascii_ieq(s, "ch")) return 1;
    if (ascii_ieq(s, "dh")) return 2;
    if (ascii_ieq(s, "bh")) return 3;
    return -1;
}

static int parse_fpr_clobber_name(const char *s) {
    if (!s || !*s) return -1;
    if (*s == '%') ++s;
    if ((tolower((unsigned char)s[0]) == 'x' ||
         tolower((unsigned char)s[0]) == 'y' ||
         tolower((unsigned char)s[0]) == 'z') &&
        tolower((unsigned char)s[1]) == 'm' &&
        tolower((unsigned char)s[2]) == 'm' &&
        isdigit((unsigned char)s[3])) {
        char *end = NULL;
        long idx = strtol(s + 3, &end, 10);
        if (end && *end == '\0' && idx >= 0 && idx < 32) return (int)idx;
    }
    return -1;
}

bool assemblair_inline_parse_constraint(AssemblairInlineDialect dialect,
                                        const char *constraint,
                                        AirAsmOperandRole default_role,
                                        AssemblairInlineOperand *out,
                                        char *err, size_t err_cap) {
    if (!constraint || !out) {
        inline_set_err(err, err_cap, "invalid argument to constraint parser");
        return false;
    }
    AssemblairInlineOperand op;
    memset(&op, 0, sizeof(op));
    op.role = default_role;
    op.bind = AIR_ASM_BIND_NONE;
    op.reg_class = AIR_ASM_CLASS_GPR;
    op.fixed_reg = -1;
    op.tied_to = -1;

    size_t clen = strlen(constraint);
    if (clen == 0 || clen >= ASSEMBLAIR_INLINE_CONSTRAINT_CAP) {
        inline_set_err(err, err_cap, "invalid constraint length");
        return false;
    }
    memcpy(op.constraint, constraint, clen + 1);

    const char *p = constraint;
    if (*p == '=') {
        op.role = AIR_ASM_ROLE_OUTPUT;
        ++p;
    } else if (*p == '+') {
        op.role = AIR_ASM_ROLE_INOUT;
        ++p;
    }
    while (*p == '&' || *p == '%' || *p == '*') {
        if (*p == '&') {
            if (op.role == AIR_ASM_ROLE_INPUT) {
                inline_set_err(err, err_cap, "early-clobber '&' is only valid on outputs");
                return false;
            }
            op.early_clobber = true;
        }
        ++p;
    }
    if (!*p) {
        inline_set_err(err, err_cap, "constraint '%s' missing operand class", constraint);
        return false;
    }

    if (isdigit((unsigned char)*p)) {
        if (op.role != AIR_ASM_ROLE_INPUT) {
            inline_set_err(err, err_cap, "tied-operand digit '%s' is only valid on inputs", constraint);
            return false;
        }
        char *end = NULL;
        long idx = strtol(p, &end, 10);
        if (!end || *end != '\0' || idx < 0 || idx > 63) {
            inline_set_err(err, err_cap, "invalid tied operand index '%s'", p);
            return false;
        }
        op.tied_to = (int)idx;
        op.bind = AIR_ASM_BIND_REG;
        op.reg_class = AIR_ASM_CLASS_ANY;
        *out = op;
        return true;
    }

    /* Classic HolyC only supports implicit operand contracts unless using
     * ASSEMBLAIR_DIALECT_HOLYC_EXT or ASSEMBLAIR_DIALECT_GNU. */
    (void)dialect;
    switch (*p) {
    case 'r':
    case 'q':
    case 'R':
        op.bind = AIR_ASM_BIND_REG;
        op.reg_class = AIR_ASM_CLASS_GPR;
        break;
    case 'x':
    case 'v':
    case 'f':
        op.bind = AIR_ASM_BIND_REG;
        op.reg_class = AIR_ASM_CLASS_FPR;
        break;
    case 'm':
    case 'o':
    case 'V':
    case 'p':
        op.bind = AIR_ASM_BIND_MEM;
        op.reg_class = AIR_ASM_CLASS_ANY;
        break;
    case 'i':
    case 'n':
    case 'I':
    case 'J':
    case 'K':
    case 'N':
        op.bind = AIR_ASM_BIND_IMM;
        op.reg_class = AIR_ASM_CLASS_ANY;
        break;
    case 'g':
        op.bind = AIR_ASM_BIND_REG;
        op.reg_class = AIR_ASM_CLASS_ANY;
        break;
    case 'a': op.bind = AIR_ASM_BIND_FIXED_REG; op.fixed_reg = 0; break; /* RAX */
    case 'c': op.bind = AIR_ASM_BIND_FIXED_REG; op.fixed_reg = 1; break; /* RCX */
    case 'd': op.bind = AIR_ASM_BIND_FIXED_REG; op.fixed_reg = 2; break; /* RDX */
    case 'b': op.bind = AIR_ASM_BIND_FIXED_REG; op.fixed_reg = 3; break; /* RBX */
    case 'S': op.bind = AIR_ASM_BIND_FIXED_REG; op.fixed_reg = 6; break; /* RSI */
    case 'D': op.bind = AIR_ASM_BIND_FIXED_REG; op.fixed_reg = 7; break; /* RDI */
    default:
        inline_set_err(err, err_cap, "unsupported inline-asm constraint '%s'", constraint);
        return false;
    }

    *out = op;
    return true;
}

static bool split_top_level(const char *s, size_t len, char delim,
                            size_t *starts, size_t *lens, size_t max_parts,
                            size_t *out_count) {
    size_t count = 0;
    size_t start = 0;
    bool in_quote = false;
    int paren = 0;
    int bracket = 0;
    for (size_t i = 0; i <= len; ++i) {
        bool at_end = (i == len);
        char c = at_end ? '\0' : s[i];
        if (!at_end) {
            if (c == '\\' && in_quote && i + 1 < len) {
                ++i;
                continue;
            }
            if (c == '"') {
                in_quote = !in_quote;
                continue;
            }
            if (!in_quote) {
                if (c == '(') ++paren;
                else if (c == ')' && paren > 0) --paren;
                else if (c == '[') ++bracket;
                else if (c == ']' && bracket > 0) --bracket;
            }
        }
        if (at_end || (!in_quote && paren == 0 && bracket == 0 && c == delim)) {
            if (count >= max_parts) return false;
            starts[count] = start;
            lens[count] = i - start;
            ++count;
            start = i + 1;
        }
    }
    *out_count = count;
    return true;
}

static bool parse_operand_list(AssemblairInlineDialect dialect,
                               const char *sec, size_t sec_len,
                               AirAsmOperandRole default_role,
                               AssemblairInlineOperand **out_ops,
                               size_t *out_count,
                               char *err, size_t err_cap) {
    size_t ts = 0, tl = 0;
    trim_span(sec, sec_len, &ts, &tl);
    if (tl == 0) return true;

    enum { MAX_OPS = 32 };
    size_t starts[MAX_OPS], lens[MAX_OPS];
    size_t n = 0;
    if (!split_top_level(sec + ts, tl, ',', starts, lens, MAX_OPS, &n)) {
        inline_set_err(err, err_cap, "too many inline-asm operands (max %d)", MAX_OPS);
        return false;
    }

    AssemblairInlineOperand *ops = (AssemblairInlineOperand *)calloc(n, sizeof(*ops));
    if (!ops) {
        inline_set_err(err, err_cap, "out of memory");
        return false;
    }

    for (size_t i = 0; i < n; ++i) {
        size_t os = 0, ol = 0;
        trim_span(sec + ts + starts[i], lens[i], &os, &ol);
        const char *p = sec + ts + starts[i] + os;
        const char *end = p + ol;

        char name[ASSEMBLAIR_INLINE_NAME_CAP] = {0};
        if (p < end && *p == '[') {
            ++p;
            const char *close = (const char *)memchr(p, ']', (size_t)(end - p));
            if (!close) {
                free(ops);
                inline_set_err(err, err_cap, "unterminated symbolic operand name");
                return false;
            }
            size_t nlen = (size_t)(close - p);
            if (nlen == 0 || nlen >= sizeof(name)) {
                free(ops);
                inline_set_err(err, err_cap, "invalid symbolic operand name length");
                return false;
            }
            memcpy(name, p, nlen);
            name[nlen] = '\0';
            p = close + 1;
            while (p < end && isspace((unsigned char)*p)) ++p;
        }

        if (p >= end || *p != '"') {
            free(ops);
            inline_set_err(err, err_cap, "expected quoted constraint string");
            return false;
        }
        ++p;
        const char *qend = (const char *)memchr(p, '"', (size_t)(end - p));
        if (!qend) {
            free(ops);
            inline_set_err(err, err_cap, "unterminated constraint string");
            return false;
        }
        size_t clen = (size_t)(qend - p);
        char cbuf[ASSEMBLAIR_INLINE_CONSTRAINT_CAP];
        if (clen == 0 || clen >= sizeof(cbuf)) {
            free(ops);
            inline_set_err(err, err_cap, "invalid constraint string length");
            return false;
        }
        memcpy(cbuf, p, clen);
        cbuf[clen] = '\0';

        if (!assemblair_inline_parse_constraint(dialect, cbuf, default_role, &ops[i], err, err_cap)) {
            free(ops);
            return false;
        }
        if (name[0]) memcpy(ops[i].name, name, sizeof(ops[i].name));

        /* Scan optional parenthesized expression for HolyC '&local'/'SF' markers. */
        const char *expr = qend + 1;
        while (expr < end && isspace((unsigned char)*expr)) ++expr;
        if (expr < end && *expr == '(') {
            const char *ec = expr + 1;
            while (ec < end && isspace((unsigned char)*ec)) ++ec;
            if (ec < end && *ec == '&') ops[i].is_local_addr = true;
            if (strstr(expr, "SF")) ops[i].is_sf_relative = true;
        }
    }

    *out_ops = ops;
    *out_count = n;
    return true;
}

static bool parse_clobber_list(const char *sec, size_t sec_len,
                               char ***out_clobbers, size_t *out_count,
                               char *err, size_t err_cap) {
    size_t ts = 0, tl = 0;
    trim_span(sec, sec_len, &ts, &tl);
    if (tl == 0) return true;

    enum { MAX_CLOBBERS = 64 };
    size_t starts[MAX_CLOBBERS], lens[MAX_CLOBBERS];
    size_t n = 0;
    if (!split_top_level(sec + ts, tl, ',', starts, lens, MAX_CLOBBERS, &n)) {
        inline_set_err(err, err_cap, "too many clobber entries (max %d)", MAX_CLOBBERS);
        return false;
    }

    char **list = (char **)calloc(n, sizeof(char *));
    if (!list) {
        inline_set_err(err, err_cap, "out of memory");
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        size_t cs = 0, cl = 0;
        trim_span(sec + ts + starts[i], lens[i], &cs, &cl);
        const char *p = sec + ts + starts[i] + cs;
        if (cl >= 2 && p[0] == '"' && p[cl - 1] == '"') {
            p += 1;
            cl -= 2;
        }
        if (cl == 0) {
            for (size_t j = 0; j < i; ++j) free(list[j]);
            free(list);
            inline_set_err(err, err_cap, "empty clobber entry");
            return false;
        }
        list[i] = dup_range(p, cl);
        if (!list[i]) {
            for (size_t j = 0; j < i; ++j) free(list[j]);
            free(list);
            inline_set_err(err, err_cap, "out of memory");
            return false;
        }
    }
    *out_clobbers = list;
    *out_count = n;
    return true;
}

static bool parse_goto_label_list(const char *sec, size_t sec_len,
                                  AssemblairInlineGotoLabel **out_labels,
                                  size_t *out_count,
                                  char *err, size_t err_cap) {
    size_t ts = 0, tl = 0;
    trim_span(sec, sec_len, &ts, &tl);
    if (tl == 0) return true;

    enum { MAX_LABELS = 32 };
    size_t starts[MAX_LABELS], lens[MAX_LABELS];
    size_t n = 0;
    if (!split_top_level(sec + ts, tl, ',', starts, lens, MAX_LABELS, &n)) {
        inline_set_err(err, err_cap, "too many asm goto labels (max %d)", MAX_LABELS);
        return false;
    }

    AssemblairInlineGotoLabel *labels =
        (AssemblairInlineGotoLabel *)calloc(n, sizeof(*labels));
    if (!labels) {
        inline_set_err(err, err_cap, "out of memory");
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        size_t ls = 0, ll = 0;
        trim_span(sec + ts + starts[i], lens[i], &ls, &ll);
        if (ll == 0 || ll >= ASSEMBLAIR_INLINE_NAME_CAP) {
            free(labels);
            inline_set_err(err, err_cap, "invalid asm goto label name");
            return false;
        }
        memcpy(labels[i].name, sec + ts + starts[i] + ls, ll);
        labels[i].name[ll] = '\0';
    }
    *out_labels = labels;
    *out_count = n;
    return true;
}

static bool template_requests_intel(const char *tpl, size_t len) {
    (void)len;
    return strstr(tpl, ".intel_syntax") != NULL;
}

static bool template_requests_att(const char *tpl, size_t len) {
    (void)len;
    return strstr(tpl, ".att_syntax") != NULL;
}

bool assemblair_inline_parse_block(AssemblairInlineDialect dialect,
                                   const char *src, size_t src_len,
                                   AssemblairInlineBlock *out,
                                   char *err, size_t err_cap) {
    if (!out || (src_len > 0 && !src)) {
        inline_set_err(err, err_cap, "invalid argument to inline asm parser");
        return false;
    }
    if (dialect != ASSEMBLAIR_DIALECT_HOLYC &&
        dialect != ASSEMBLAIR_DIALECT_GNU &&
        dialect != ASSEMBLAIR_DIALECT_HOLYC_EXT) {
        inline_set_err(err, err_cap, "invalid inline-asm dialect %d", (int)dialect);
        return false;
    }

    AssemblairInlineBlock blk;
    assemblair_inline_block_init(&blk, dialect);

    size_t pos = 0;
    while (pos < src_len && isspace((unsigned char)src[pos])) ++pos;

    /* Consume optional leading qualifiers shared by GNU and HOLYC_EXT. */
    for (;;) {
        size_t kw = pos;
        while (kw < src_len && (isalnum((unsigned char)src[kw]) || src[kw] == '_')) ++kw;
        size_t klen = kw - pos;
        if (klen == 8 && memcmp(src + pos, "volatile", 8) == 0) {
            blk.explicit_volatile = true;
        } else if (klen == 10 && memcmp(src + pos, "__volatile", 10) == 0) {
            blk.explicit_volatile = true;
        } else if (klen == 11 && memcmp(src + pos, "nonvolatile", 11) == 0) {
            blk.explicit_non_volatile = true;
        } else if (klen == 13 && memcmp(src + pos, "__nonvolatile", 13) == 0) {
            blk.explicit_non_volatile = true;
        } else if (klen == 7 && memcmp(src + pos, "barrier", 7) == 0) {
            blk.memory_barrier = true;
        } else if (klen == 4 && memcmp(src + pos, "goto", 4) == 0) {
            blk.effects.has_control_flow = true;
        } else {
            break;
        }
        pos = kw;
        while (pos < src_len && isspace((unsigned char)src[pos])) ++pos;
    }

    const char *body = src + pos;
    size_t body_len = src_len - pos;

    if (dialect == ASSEMBLAIR_DIALECT_HOLYC) {
        blk.template_text = dup_range(body, body_len);
        if (!blk.template_text) {
            inline_set_err(err, err_cap, "out of memory");
            assemblair_inline_block_dispose(&blk);
            return false;
        }
        blk.template_len = body_len;
        blk.use_intel_syntax = !template_requests_att(blk.template_text, blk.template_len);
        blk.explicit_volatile = true;
    } else {
        size_t starts[5] = {0}, lens[5] = {0};
        size_t nsec = 0;
        if (!split_top_level(body, body_len, ':', starts, lens, 5, &nsec)) {
            inline_set_err(err, err_cap, "too many ':' sections in inline-asm block");
            assemblair_inline_block_dispose(&blk);
            return false;
        }
        size_t ts = 0, tl = 0;
        trim_span(body + starts[0], lens[0], &ts, &tl);
        blk.template_text = dup_range(body + starts[0] + ts, tl);
        if (!blk.template_text) {
            inline_set_err(err, err_cap, "out of memory");
            assemblair_inline_block_dispose(&blk);
            return false;
        }
        blk.template_len = tl;

        if (template_requests_intel(blk.template_text, blk.template_len)) {
            blk.use_intel_syntax = true;
        } else if (template_requests_att(blk.template_text, blk.template_len)) {
            blk.use_intel_syntax = false;
        }

        if (nsec >= 2 &&
            !parse_operand_list(dialect, body + starts[1], lens[1],
                                AIR_ASM_ROLE_OUTPUT,
                                &blk.outputs, &blk.output_count, err, err_cap)) {
            assemblair_inline_block_dispose(&blk);
            return false;
        }
        if (nsec >= 3 &&
            !parse_operand_list(dialect, body + starts[2], lens[2],
                                AIR_ASM_ROLE_INPUT,
                                &blk.inputs, &blk.input_count, err, err_cap)) {
            assemblair_inline_block_dispose(&blk);
            return false;
        }
        if (nsec >= 4 &&
            !parse_clobber_list(body + starts[3], lens[3],
                                &blk.clobbers, &blk.clobber_count, err, err_cap)) {
            assemblair_inline_block_dispose(&blk);
            return false;
        }
        if (nsec >= 5 &&
            !parse_goto_label_list(body + starts[4], lens[4],
                                   &blk.goto_labels, &blk.goto_label_count, err, err_cap)) {
            assemblair_inline_block_dispose(&blk);
            return false;
        }
    }

    if (!assemblair_inline_compute_effects(&blk, err, err_cap)) {
        assemblair_inline_block_dispose(&blk);
        return false;
    }

    *out = blk;
    return true;
}

static bool is_directive_or_empty(const char *line) {
    while (*line && isspace((unsigned char)*line)) ++line;
    if (*line == '\0' || *line == '.') return true;
    /* Classic HolyC inline annotations/comments. */
    if (line[0] == '/' && line[1] == '/') return true;
    if (*line == '#') return true;
    return false;
}

static bool is_pure_label_line(const char *line) {
    while (*line && isspace((unsigned char)*line)) ++line;
    const char *colon = strchr(line, ':');
    if (!colon) return false;
    const char *after = colon + 1;
    while (*after && isspace((unsigned char)*after)) ++after;
    return *after == '\0';
}

bool assemblair_inline_compute_effects(AssemblairInlineBlock *blk,
                                       char *err, size_t err_cap) {
    if (!blk) {
        inline_set_err(err, err_cap, "null inline-asm block");
        return false;
    }
    AssemblairInlineEffects eff;
    memset(&eff, 0, sizeof(eff));
    eff.has_memory_barrier = blk->memory_barrier;
    eff.has_control_flow = (blk->goto_label_count > 0) || blk->effects.has_control_flow;

    /* Policy by dialect: classic HolyC is always volatile; GNU is volatile when
     * explicitly marked, has no outputs, or is asm goto; HOLYC_EXT allows
     * explicit non-volatile scheduling when safe. */
    if (blk->dialect == ASSEMBLAIR_DIALECT_HOLYC) {
        eff.is_volatile = true;
    } else if (blk->dialect == ASSEMBLAIR_DIALECT_GNU) {
        eff.is_volatile = blk->explicit_volatile ||
                          blk->output_count == 0 ||
                          blk->goto_label_count > 0;
    } else {
        eff.is_volatile = blk->explicit_volatile || !blk->explicit_non_volatile;
    }

    for (size_t i = 0; i < blk->output_count; ++i) {
        const AssemblairInlineOperand *op = &blk->outputs[i];
        if (op->bind == AIR_ASM_BIND_MEM || op->is_local_addr || op->is_sf_relative) {
            eff.writes_mem = true;
            if (op->role == AIR_ASM_ROLE_INOUT) eff.reads_mem = true;
        }
        if (op->bind == AIR_ASM_BIND_FIXED_REG && op->fixed_reg >= 0 && op->fixed_reg < 16) {
            uint32_t bit = 1u << (unsigned)op->fixed_reg;
            eff.writes_gpr_mask |= bit;
            if (op->role == AIR_ASM_ROLE_INOUT) eff.reads_gpr_mask |= bit;
        }
    }
    for (size_t i = 0; i < blk->input_count; ++i) {
        const AssemblairInlineOperand *op = &blk->inputs[i];
        if (op->bind == AIR_ASM_BIND_MEM || op->is_local_addr || op->is_sf_relative) {
            eff.reads_mem = true;
        }
        if (op->bind == AIR_ASM_BIND_FIXED_REG && op->fixed_reg >= 0 && op->fixed_reg < 16) {
            eff.reads_gpr_mask |= (1u << (unsigned)op->fixed_reg);
        }
    }

    for (size_t i = 0; i < blk->clobber_count; ++i) {
        const char *c = blk->clobbers[i];
        if (!c) continue;
        if (ascii_ieq(c, "memory")) {
            eff.reads_mem = true;
            eff.writes_mem = true;
            eff.has_memory_barrier = true;
        } else if (ascii_ieq(c, "cc") || ascii_ieq(c, "flags") || ascii_ieq(c, "rflags")) {
            eff.writes_flags = true;
        } else {
            int gpr = parse_gpr_clobber_name(c);
            if (gpr >= 0) {
                eff.clobbers_gpr_mask |= (1u << (unsigned)gpr);
                eff.writes_gpr_mask |= (1u << (unsigned)gpr);
            } else {
                int fpr = parse_fpr_clobber_name(c);
                if (fpr >= 0 && fpr < 32) {
                    eff.clobbers_fpr_mask |= (1u << (unsigned)fpr);
                    eff.writes_fpr_mask |= (1u << (unsigned)fpr);
                } else {
                    eff.is_opaque = true;
                }
            }
        }
    }

    /* Scan individual template lines using the typed parser and effect model
     * to refine register/flag/memory/flow masks whenever statements fall in
     * the modeled subset. */
    AssemblairDialect active_dialect =
        blk->use_intel_syntax ? ASSEMBLAIR_HOLYC_X64 : ASSEMBLAIR_ATT;
    if (blk->template_text && blk->template_len > 0) {
        size_t pos = 0;
        while (pos < blk->template_len) {
            const char *line = blk->template_text + pos;
            const char *nl = (const char *)memchr(line, '\n', blk->template_len - pos);
            size_t llen = nl ? (size_t)(nl - line) : (blk->template_len - pos);
            pos = nl ? (size_t)(nl - blk->template_text) + 1 : blk->template_len;

            size_t ts = 0, tl = 0;
            trim_span(line, llen, &ts, &tl);
            if (tl == 0 || tl >= 1024) continue;

            char buf[1024];
            memcpy(buf, line + ts, tl);
            buf[tl] = '\0';

            if (strncmp(buf, ".intel_syntax", 13) == 0) {
                active_dialect = ASSEMBLAIR_HOLYC_X64;
                continue;
            }
            if (strncmp(buf, ".att_syntax", 11) == 0) {
                active_dialect = ASSEMBLAIR_ATT;
                continue;
            }
            if (is_directive_or_empty(buf) || is_pure_label_line(buf)) continue;

            /* Strip inline leading label if present (e.g. "loop: add rax, 1"). */
            char *stmt = buf;
            char *colon = strchr(stmt, ':');
            if (colon && !strchr(stmt, '"')) stmt = colon + 1;

            AssemblairInsn insn;
            AssemblairEffects ie;
            if (assemblair_parse(active_dialect, stmt, &insn) == ASSEMBLAIR_OK &&
                assemblair_effects(&insn, &ie)) {
                eff.reads_gpr_mask |= ie.gpr_read;
                eff.writes_gpr_mask |= ie.gpr_write;
                eff.reads_fpr_mask |= ie.fpr_read;
                eff.writes_fpr_mask |= ie.fpr_write;
                eff.reads_flags = eff.reads_flags || (ie.flags_read != 0);
                eff.writes_flags = eff.writes_flags || (ie.flags_write != 0);
                eff.reads_mem = eff.reads_mem || ie.memory_read;
                eff.writes_mem = eff.writes_mem || ie.memory_write;
                eff.has_memory_barrier = eff.has_memory_barrier || ie.has_memory_barrier;
                if (ie.opaque) eff.is_opaque = true;
                if (ie.flow != ASSEMBLAIR_FLOW_NEXT) eff.has_control_flow = true;
            } else {
                eff.is_opaque = true;
            }
        }
    }

    blk->effects = eff;
    return true;
}

/* Collect the modeled template instructions exactly as the effect scan does.
 * Any unmodeled line makes the whole block unmodeled, so a partial list is
 * never handed to the contract checker. */
static bool collect_template_insns(const AssemblairInlineBlock *blk,
                                   AssemblairInsn *insns, size_t cap, size_t *count) {
    size_t n = 0;
    AssemblairDialect active_dialect =
        blk->use_intel_syntax ? ASSEMBLAIR_HOLYC_X64 : ASSEMBLAIR_ATT;
    if (blk->template_text && blk->template_len > 0) {
        size_t pos = 0;
        while (pos < blk->template_len) {
            const char *line = blk->template_text + pos;
            const char *nl = (const char *)memchr(line, '\n', blk->template_len - pos);
            size_t llen = nl ? (size_t)(nl - line) : (blk->template_len - pos);
            pos = nl ? (size_t)(nl - blk->template_text) + 1 : blk->template_len;
            size_t ts = 0, tl = 0;
            trim_span(line, llen, &ts, &tl);
            if (tl == 0 || tl >= 1024) continue;
            char buf[1024];
            memcpy(buf, line + ts, tl);
            buf[tl] = '\0';
            if (strncmp(buf, ".intel_syntax", 13) == 0) { active_dialect = ASSEMBLAIR_HOLYC_X64; continue; }
            if (strncmp(buf, ".att_syntax", 11) == 0) { active_dialect = ASSEMBLAIR_ATT; continue; }
            if (is_directive_or_empty(buf) || is_pure_label_line(buf)) continue;
            char *stmt = buf;
            char *colon = strchr(stmt, ':');
            if (colon && !strchr(stmt, '"')) stmt = colon + 1;
            AssemblairInsn insn;
            AssemblairEffects effects;
            if (assemblair_parse(active_dialect, stmt, &insn) != ASSEMBLAIR_OK ||
                !assemblair_effects(&insn, &effects))
                return false;
            if (n == cap) return false;
            insns[n++] = insn;
        }
    }
    *count = n;
    return true;
}

/* Check an already parsed block against the contract its own effects imply.
 * This is the default-contract path: the masks are inferred from the typed
 * instructions instead of written by the user, so a block that the effect
 * model cannot describe is reported as unmodeled rather than rejected. */
AssemblairContractStatus assemblair_inline_check(const AssemblairInlineBlock *blk,
                                                 AssemblairContractSummary *out,
                                                 AssemblairContractIssue *issue) {
    if (!blk) return ASSEMBLAIR_CONTRACT_INVALID;
    AssemblairInsn *insns = calloc(ASSEMBLAIR_CONTRACT_MAX_INSNS, sizeof *insns);
    if (!insns) return ASSEMBLAIR_CONTRACT_INVALID;
    size_t count = 0;
    AssemblairContractStatus status;
    if (!collect_template_insns(blk, insns, ASSEMBLAIR_CONTRACT_MAX_INSNS, &count)) {
        status = ASSEMBLAIR_CONTRACT_UNMODELED;
    } else {
        /* RSP/RBP are not allocatable contract operands; a block that
           touches them reports STACK_WRITE or GPR_READ instead. */
        const uint16_t no_stack = (uint16_t)~((1u << 4) | (1u << 5));
        AssemblairContract c = {
            .gpr_inputs = (uint16_t)blk->effects.reads_gpr_mask & no_stack,
            .gpr_outputs = (uint16_t)blk->effects.writes_gpr_mask & no_stack,
            .gpr_clobbers = 0,
            /* Legacy text has no XMM operand binding, so vector reads and
             * writes stay permissive here and the AIR side keeps every XMM
             * as a barrier. Only an explicit seventh mask narrows it. */
            .fpr_inputs = UINT16_MAX,
            .fpr_outputs = 0,
            .fpr_clobbers = UINT16_MAX,
            .flags_inputs = blk->effects.reads_flags ? ASSEMBLAIR_STATUS_FLAGS : 0,
            .flags_writes = blk->effects.writes_flags ? ASSEMBLAIR_STATUS_FLAGS : 0,
            .memory = (uint8_t)((blk->effects.reads_mem ? ASSEMBLAIR_MEMORY_READ : 0) |
                               (blk->effects.writes_mem ? ASSEMBLAIR_MEMORY_WRITE : 0)),
            .flow = ASSEMBLAIR_FLOW_NEXT,
        };
        status = assemblair_check_contract(insns, count, &c, out, issue);
    }
    free(insns);
    return status;
}

bool air_assemblair_unify_reg_constraints(const AssemblairInlineBlock *blk,
                                          uint32_t available_gpr_mask,
                                          uint32_t available_fpr_mask,
                                          const AirAsmRegHint *var_hints,
                                          size_t var_hint_count,
                                          AssemblairRegAllocConstraints *out,
                                          char *err, size_t err_cap) {
    if (!blk || !out) {
        inline_set_err(err, err_cap, "invalid argument to reg constraint unification");
        return false;
    }
    const uint32_t default_gprs = 0xFFEFu; /* x86-64 RAX..R15 excluding RSP (bit 4) */
    const uint32_t default_fprs = 0xFFFFu; /* XMM0..XMM15 */

    AssemblairRegAllocConstraints rc;
    memset(&rc, 0, sizeof(rc));
    rc.allowed_gpr_mask = available_gpr_mask ? (available_gpr_mask & default_gprs) : default_gprs;
    rc.allowed_fpr_mask = available_fpr_mask ? (available_fpr_mask & default_fprs) : default_fprs;
    rc.clobbered_gpr_mask = blk->effects.clobbers_gpr_mask;
    rc.clobbered_fpr_mask = blk->effects.clobbers_fpr_mask;
    rc.forbidden_gpr_mask = rc.clobbered_gpr_mask;
    rc.forbidden_fpr_mask = rc.clobbered_fpr_mask;

    /* Pinned fixed-register constraints reserve those architectural GPRs. */
    for (size_t i = 0; i < blk->output_count; ++i) {
        const AssemblairInlineOperand *op = &blk->outputs[i];
        if (op->bind == AIR_ASM_BIND_FIXED_REG && op->fixed_reg >= 0 && op->fixed_reg < 16) {
            rc.pinned_gpr_mask |= (1u << (unsigned)op->fixed_reg);
        }
        if (op->bind == AIR_ASM_BIND_MEM || op->hint == AIR_ASM_HINT_NOREG || op->is_local_addr) {
            if (i < 32) rc.spill_required_mask |= (1u << (unsigned)i);
        }
    }
    for (size_t i = 0; i < blk->input_count; ++i) {
        const AssemblairInlineOperand *op = &blk->inputs[i];
        size_t slot = blk->output_count + i;
        if (op->bind == AIR_ASM_BIND_FIXED_REG && op->fixed_reg >= 0 && op->fixed_reg < 16) {
            rc.pinned_gpr_mask |= (1u << (unsigned)op->fixed_reg);
        }
        if (op->bind == AIR_ASM_BIND_MEM || op->hint == AIR_ASM_HINT_NOREG || op->is_local_addr) {
            if (slot < 32) rc.spill_required_mask |= (1u << (unsigned)slot);
        }
    }

    /* Apply external HolyC reg/noreg variable hints uniformly. */
    for (size_t i = 0; i < var_hint_count && i < 32; ++i) {
        if (var_hints[i] == AIR_ASM_HINT_NOREG) {
            rc.spill_required_mask |= (1u << (unsigned)i);
        }
    }

    rc.allowed_gpr_mask &= ~rc.forbidden_gpr_mask;
    rc.allowed_fpr_mask &= ~rc.forbidden_fpr_mask;
    rc.must_preserve_flags = blk->effects.reads_flags || blk->effects.writes_flags;
    rc.memory_barrier = blk->effects.has_memory_barrier;
    rc.schedulable = !blk->effects.is_volatile &&
                     !blk->effects.has_control_flow &&
                     !blk->effects.is_opaque;

    *out = rc;
    return true;
}

bool air_assemblair_emit_inline(const AssemblairInlineBlock *blk,
                                const AssemblairInlineEmitOptions *opts,
                                AssemblairInlineEmitResult *out,
                                char *err, size_t err_cap) {
    if (!blk || !out) {
        inline_set_err(err, err_cap, "invalid argument to air_assemblair_emit_inline");
        return false;
    }
    memset(out, 0, sizeof(*out));
    /* This result carries only bytes, with no way to bind a C successor or
     * request output writeback along its edge. Never substitute local labels
     * for external successors in this byte-only emitter. */
    if (blk->goto_label_count) {
        inline_set_err(err, err_cap, "asm goto requires a caller with a control-flow graph");
        return false;
    }

    AssemblairRegAllocConstraints rc;
    if (!air_assemblair_unify_reg_constraints(
            blk,
            opts ? opts->available_gpr_mask : 0u,
            opts ? opts->available_fpr_mask : 0u,
            opts ? opts->var_hints : NULL,
            opts ? opts->var_hint_count : 0u,
            &rc, err, err_cap)) {
        return false;
    }

    AssemblairTarget target =
        blk->use_intel_syntax ? ASSEMBLAIR_TARGET_HOLYC : ASSEMBLAIR_TARGET_ATT;
    AssemblairAssembleOptions aopts = {
        .has_inline_dialect = true,
        .inline_dialect = (int)blk->dialect,
        .accept_syntax_directives = true,
    };

    AssemblairImage img = {0};
    if (!assemblair_assemble_source_ex(target, "<inline-asm>",
                                       blk->template_text ? blk->template_text : "",
                                       blk->template_len,
                                       &aopts, &img, err, err_cap)) {
        return false;
    }

    /* Stream encoded instruction bytes directly through AIR's typed X64Stream
     * machine-code emitter so inline blocks share AIR's bounds-checked buffer
     * management rather than inventing a parallel ad-hoc encoder. */
    X64Stream stream = {0};
    size_t emit_len = img.size;
    if (emit_len > 0) {
        if (!x64_ensure(&stream, (unsigned)emit_len)) {
            assemblair_image_free(&img);
            free(stream.bytes);
            inline_set_err(err, err_cap, "AIR X64Stream allocation failed");
            return false;
        }
        size_t off = 0;
        while (off < emit_len) {
            size_t chunk = emit_len - off;
            if (chunk > 8) chunk = 8;
            uint64_t bits = 0;
            for (size_t k = 0; k < chunk; ++k) {
                bits |= ((uint64_t)img.bytes[off + k]) << (8u * k);
            }
            x64_put(&stream, bits, (unsigned)chunk);
            if (stream.failed) {
                assemblair_image_free(&img);
                free(stream.bytes);
                inline_set_err(err, err_cap, "AIR X64Stream emit overflow");
                return false;
            }
            off += chunk;
        }
    }
    assemblair_image_free(&img);

    out->bytes = stream.bytes;
    out->size = stream.len;
    out->effects = blk->effects;
    out->reg_constraints = rc;
    out->used_air_emitter = true;
    return true;
}
