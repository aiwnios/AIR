/* GNU-style scalar SystemZ source operands, using AIR's native field encoders.
 * No relaxation or ELF policy: the caller resolves named local-label deltas. */
#include "targets.h"
#include "target_scan.h"
#include "../../include/air/emitters/s390x_fields.h"
#include <stdio.h>

#ifndef ASSEMBLAIR_S390X_GENERATED_TABLE
#define ASSEMBLAIR_S390X_GENERATED_TABLE 1
#endif

typedef enum { RR, RRE, RRF_A, RI, RIL, RIL_U, RX, RXY, RSY, SHORT_PC, LONG_PC, BCR, BRC, BRCL } Form;
/* Data bank and first-register constraint are independent of the wire format. */
enum { EVEN_R1 = 0x40, FPR_DATA = 0x80 };
typedef struct { const char *name; unsigned form; uint8_t op, ext; } Mnemonic;

static const Mnemonic instructions[] = {
#if ASSEMBLAIR_S390X_GENERATED_TABLE
#include "s390x_scalar_rows.inc"
#else
    /* Frozen pre-generated coverage for explicit fallback builds. */
    {"bcr", BCR, 0x07, 0}, {"brc", BRC, 0xa7, 4}, {"brcl", BRCL, 0xc0, 4},
    {"lr", RR, 0x18, 0}, {"ar", RR, 0x1a, 0}, {"sr", RR, 0x1b, 0},
    {"cr", RR, 0x19, 0}, {"basr", RR, 0x0d, 0},
    {"lgr", RRE, 0xb9, 0x04}, {"agr", RRE, 0xb9, 0x08},
    {"sgr", RRE, 0xb9, 0x09}, {"msgr", RRE, 0xb9, 0x0c},
    {"cgr", RRE, 0xb9, 0x20}, {"clgr", RRE, 0xb9, 0x21},
    {"ltgr", RRE, 0xb9, 0x02}, {"lgfr", RRE, 0xb9, 0x14},
    {"llgfr", RRE, 0xb9, 0x16}, {"ngr", RRE, 0xb9, 0x80},
    {"ogr", RRE, 0xb9, 0x81}, {"xgr", RRE, 0xb9, 0x82},
    {"lghi", RI, 0xa7, 9}, {"aghi", RI, 0xa7, 0xb},
    {"mghi", RI, 0xa7, 0xd}, {"cghi", RI, 0xa7, 0xf},
    {"lgfi", RIL, 0xc0, 1}, {"agfi", RIL, 0xc2, 8},
    {"cgfi", RIL, 0xc2, 0xc}, {"clgfi", RIL_U, 0xc2, 0xe},
    {"llilf", RIL_U, 0xc0, 0xf}, {"iihf", RIL_U, 0xc0, 8},
    {"iilf", RIL_U, 0xc0, 9},
    {"lay", RXY, 0xe3, 0x71}, {"lg", RXY, 0xe3, 4}, {"stg", RXY, 0xe3, 0x24},
    {"lgb", RXY, 0xe3, 0x77}, {"llgc", RXY, 0xe3, 0x90},
    {"lgh", RXY, 0xe3, 0x15}, {"llgh", RXY, 0xe3, 0x91},
    {"lgf", RXY, 0xe3, 0x14}, {"llgf", RXY, 0xe3, 0x16},
    {"stcy", RXY, 0xe3, 0x72}, {"sthy", RXY, 0xe3, 0x70}, {"sty", RXY, 0xe3, 0x50},
    {"lmg", RSY, 0xeb, 4}, {"stmg", RSY, 0xeb, 0x24},
    {"sllg", RSY, 0xeb, 0xd}, {"srlg", RSY, 0xeb, 0xc}, {"srag", RSY, 0xeb, 0xa},
    {"bras", SHORT_PC, 0xa7, 5}, {"brct", SHORT_PC, 0xa7, 6},
    {"brctg", SHORT_PC, 0xa7, 7}, {"brasl", LONG_PC, 0xc0, 5},
    {"larl", LONG_PC, 0xc0, 0},
#endif
};

static const Mnemonic *instruction(const char *name) {
    size_t count = sizeof instructions / sizeof instructions[0];
#if ASSEMBLAIR_S390X_GENERATED_TABLE
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int order = strcmp(name, instructions[mid].name);
        if (!order) return &instructions[mid];
        if (order < 0) hi = mid;
        else lo = mid + 1;
    }
#else
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(name, instructions[i].name)) return &instructions[i];
#endif
    return NULL;
}

static const struct { const char *suffix; unsigned mask; } jump_masks[] = {
    {"", 15}, {"e", 8}, {"ne", 7}, {"l", 4}, {"h", 2}, {"le", 12},
    {"he", 10}, {"o", 1}, {"no", 14},
};

/* Keep aliases in the standalone dialect, not in the ISA metadata. They
 * supply only a condition mask and select the canonical descriptor, including
 * its relative field size. HolyC's different alias policy is independent. */
static const char *control_alias(const char *name, int *implicit_mask) {
    *implicit_mask = -1;
    if (!strcmp(name, "br")) {
        *implicit_mask = 15;
        return "bcr";
    }
    if (!strcmp(name, "nopr")) {
        *implicit_mask = 0;
        return "bcr";
    }
    if (name[0] != 'j') return name;
    bool wide = name[1] == 'g';
    const char *suffix = name + 1 + wide;
    for (size_t i = 0; i < sizeof jump_masks / sizeof jump_masks[0]; ++i) {
        if (!strcmp(suffix, jump_masks[i].suffix)) {
            *implicit_mask = (int)jump_masks[i].mask;
            return wide ? "brcl" : "brc";
        }
    }
    return NULL;
}

static int reg_in_bank(AsmScan *s, char bank) {
    char word[16];
    return asm_take(s, '%') && asm_word(s, word) ? asm_regnum(word, bank, 15) : -1;
}

static int reg(AsmScan *s) {
    return reg_in_bank(s, 'r');
}

static int mask(AsmScan *s) {
    int64_t n;
    return asm_num(s, false, &n) && n >= 0 && n <= 15 ? (int)n : -1;
}

/* RX/RXY's optional registers are index then base; a single register
 * means base. RSY has no index field. r0 encodes the architected no-base or
 * no-index value in these addressing fields, not the contents of GPR 0. */
static bool memory(AsmScan *s, bool indexed, bool short_disp, int64_t *disp,
                   unsigned *index, unsigned *base) {
    *index = *base = 0;
    if (!asm_num(s, false, disp)) return false;
    if (short_disp ? *disp < 0 || *disp > 4095 : !s390x_disp20_ok(*disp)) return false;
    if (!asm_take(s, '(')) return true;
    int r1 = reg(s);
    if (r1 < 0) return false;
    if (indexed && asm_take(s, ',')) {
        int r2 = reg(s);
        if (r2 < 0) return false;
        *index = (unsigned)r1;
        *base = (unsigned)r2;
    } else {
        *base = (unsigned)r1;
    }
    return asm_take(s, ')');
}

static bool pcrel(AsmScan *s, bool wide, int64_t *half, AssemblairTargetFixup *f) {
    if (asm_label(s, f->symbol)) {
        asm_space(s);
        if ((*s->p == '+' || *s->p == '-') && !asm_num(s, false, &f->addend)) return false;
        f->kind = wide ? ASSEMBLAIR_FIXUP_S390X_PC32DBL : ASSEMBLAIR_FIXUP_S390X_PC16DBL;
        f->field_offset = 2;
        *half = 0;
        return true;
    }
    int64_t d;
    if (!asm_num(s, false, &d) || !asm_range(d, wide ? 33 : 17, 2)) return false;
    *half = d / 2;
    return true;
}

bool assemblair_s390x(const char *text, uint8_t *bytes, unsigned *size,
                      AssemblairTargetFixup *fixup, char *err, size_t err_cap) {
    AsmScan s = {text};
    char name[16];
    uint8_t encoded[6];
    AirS390xCode code = {.bytes = encoded, .cap = sizeof encoded, .fixed = 1};
    AssemblairTargetFixup f = {0};
    int a, b;
    int64_t n;
    unsigned x, base;
    if (!asm_word(&s, name)) goto malformed;

    int implicit_mask;
    const char *canonical = control_alias(name, &implicit_mask);
    const Mnemonic *m = canonical ? instruction(canonical) : NULL;
    if (!m) goto unsupported;
    Form form = (Form)(m->form & ~(FPR_DATA | EVEN_R1));
    char bank = (m->form & FPR_DATA) ? 'f' : 'r';
    if (implicit_mask >= 0) {
        a = implicit_mask;
    } else {
        a = (form == BCR || form == BRC || form == BRCL) ? mask(&s) : reg_in_bank(&s, bank);
        if (a < 0 || !asm_take(&s, ',')) goto malformed;
    }
    if ((m->form & EVEN_R1) && (a & 1)) goto bad_pair;
    switch (form) {
    case BCR: case RR: case RRE:
        /* Bare NOPR (but not an explicit BCR mask) can omit the register. */
        b = form == BCR && implicit_mask == 0 && asm_done(&s) ? 0 : reg_in_bank(&s, bank);
        if (b < 0) goto malformed;
        if (form == RRE) s390x_rre(&code, (uint16_t)((unsigned)m->op << 8 | m->ext),
                                   (unsigned)a, (unsigned)b);
        else s390x_rr(&code, m->op, (unsigned)a, (unsigned)b);
        break;
    case RRF_A: {
        int c;
        b = reg_in_bank(&s, bank);
        if (b < 0 || !asm_take(&s, ',') || (c = reg_in_bank(&s, bank)) < 0) goto malformed;
        s390x_emit32(&code, s390x_pack_rrf_3((uint16_t)((unsigned)m->op << 8 | m->ext),
                                           (unsigned)a, (unsigned)b, (unsigned)c));
        break;
    }
    case RI: case RIL: case RIL_U:
        if (!asm_num(&s, false, &n)) goto malformed;
        if (form == RI) {
            if (!asm_range(n, 16, 1)) goto malformed;
            s390x_ri(&code, m->op, (unsigned)a, m->ext, (int16_t)n);
        } else {
            if (form == RIL ? !asm_range(n, 32, 1) : n < 0 || n > UINT32_MAX)
                goto malformed;
            s390x_ril(&code, m->op, (unsigned)a, m->ext, (uint32_t)n);
        }
        break;
    case RX: case RXY:
        if (!memory(&s, true, form == RX, &n, &x, &base)) goto malformed;
        if (form == RX) s390x_rx(&code, m->op, (unsigned)a, x, base, (uint16_t)n);
        else s390x_rxy(&code, m->op, m->ext, (unsigned)a, x, base, (int32_t)n);
        break;
    case RSY:
        b = reg(&s);
        if (b < 0 || !asm_take(&s, ',') || !memory(&s, false, false, &n, &x, &base)) goto malformed;
        s390x_rsy(&code, m->op, m->ext, (unsigned)a, (unsigned)b, base, (int32_t)n);
        break;
    case BRC: case BRCL: case SHORT_PC: case LONG_PC: {
        bool wide = form == LONG_PC || form == BRCL;
        if (!pcrel(&s, wide, &n, &f)) goto bad_pc;
        if (wide) s390x_ril(&code, m->op, (unsigned)a, m->ext, (uint32_t)n);
        else s390x_ri(&code, m->op, (unsigned)a, m->ext, (int16_t)n);
        break;
    }
    }
    goto finish;
unsupported:
    if (err && err_cap) snprintf(err, err_cap, "unsupported s390x instruction");
    return false;
bad_pc:
    if (err && err_cap) snprintf(err, err_cap, "invalid s390x PC-relative target (range or alignment)");
    return false;
bad_pair:
    if (err && err_cap) snprintf(err, err_cap, "s390x first operand must name an even GPR pair");
    return false;
malformed:
    if (err && err_cap) snprintf(err, err_cap, "invalid s390x operand or immediate");
    return false;
finish:
    if (!asm_done(&s) || code.failed || !code.len) goto malformed;
    memcpy(bytes, encoded, code.len);
    *size = code.len;
    *fixup = f;
    return true;
}

bool assemblair_s390x_apply_fixup(uint8_t *bytes, unsigned size, int64_t delta,
                                  AssemblairTargetFixupKind kind, char *err, size_t err_cap) {
    if (kind == ASSEMBLAIR_FIXUP_S390X_PC32DBL && size == 6 && s390x_patch_relative(bytes, delta))
        return true;
    if (kind == ASSEMBLAIR_FIXUP_S390X_PC16DBL && size == 4 && asm_range(delta, 17, 2)) {
        uint16_t half = (uint16_t)(delta / 2);
        bytes[2] = (uint8_t)(half >> 8);
        bytes[3] = (uint8_t)half;
        return true;
    }
    if (err && err_cap) snprintf(err, err_cap, "s390x displacement out of range or misaligned");
    return false;
}
