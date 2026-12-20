/* A single AMD64 SysV CIE shared by ordinary FDEs. Personality functions,
   nondefault encodings and language-specific exception data are not inferred.
   This writer runs after (or during fixed-width) instruction layout. */
#include "ias_cfi.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    DW_CFA_advance_loc1 = 0x02, DW_CFA_advance_loc2 = 0x03,
    DW_CFA_advance_loc4 = 0x04, DW_CFA_undefined = 0x07,
    DW_CFA_same_value = 0x08, DW_CFA_register = 0x09,
    DW_CFA_remember_state = 0x0a, DW_CFA_restore_state = 0x0b,
    DW_CFA_def_cfa = 0x0c, DW_CFA_def_cfa_register = 0x0d,
    DW_CFA_def_cfa_offset = 0x0e, DW_CFA_offset_extended_sf = 0x11,
    DW_CFA_def_cfa_sf = 0x12, DW_CFA_def_cfa_offset_sf = 0x13,
    MAX_STATE_DEPTH = 64
};

struct IasCfi {
    unsigned char *data;
    size_t size, cap, fde, last_fde;
    struct IasCfiReloc *reloc;
    size_t nreloc, capreloc;
    int64_t cfa_offset, offsets[MAX_STATE_DEPTH];
    uint64_t start, pc;
    uint32_t section;
    unsigned depth, active, finished;
};

struct IasCfi *ias_cfi_new(void) { return calloc(1, sizeof(struct IasCfi)); }

void ias_cfi_free(struct IasCfi *c) {
    if (!c) return;
    free(c->data);
    free(c->reloc);
    free(c);
}

static int diagnostic(const char **out, int rc, const char *why) {
    if (out) *out = why;
    return rc;
}

static int reserve(struct IasCfi *c, size_t n) {
    /* DWARF32 records and 32-bit backwards CIE deltas. */
    if (n > UINT32_MAX - c->size) return -1;
    size_t need = c->size + n;
    if (need > c->cap) {
        size_t cap = c->cap < 64 ? 64 : c->cap;
        while (cap < need) cap = cap > UINT32_MAX / 2 ? need : cap * 2;
        unsigned char *p = realloc(c->data, cap);
        if (!p) return -1;
        c->data = p;
        c->cap = cap;
    }
    return 0;
}
static void put32(unsigned char *p, uint32_t x) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(x >> (8 * i));
}
static void byte(struct IasCfi *c, unsigned v) { c->data[c->size++] = (unsigned char)v; }
static void uleb(struct IasCfi *c, uint64_t x) {
    do {
        unsigned b = (unsigned)x & 127;
        x >>= 7;
        byte(c, b | (x ? 128 : 0));
    } while (x);
}
static void sleb(struct IasCfi *c, int64_t x) {
    for (;;) {
        unsigned b = (unsigned)x & 127;
        /* Floor division by 128, independent of signed right shift. */
        x = x / 128 - (x < 0 && b != 0);
        if ((x == 0 && !(b & 64)) || (x == -1 && (b & 64))) {
            byte(c, b);
            return;
        }
        byte(c, b | 128);
    }
}
static void advance(struct IasCfi *c, uint64_t offset) {
    uint32_t delta = (uint32_t)(offset - c->pc);
    if (!delta) return;
    c->pc = offset;
    if (delta <= 63) byte(c, 0x40 | delta);
    else if (delta <= 255) {
        byte(c, DW_CFA_advance_loc1);
        byte(c, delta);
    } else if (delta <= 65535) {
        byte(c, DW_CFA_advance_loc2);
        byte(c, delta);
        byte(c, delta >> 8);
    } else {
        byte(c, DW_CFA_advance_loc4);
        put32(c->data + c->size, delta);
        c->size += 4;
    }
}

static const char *ws(const char *p) {
    while (isspace((unsigned char)*p)) ++p;
    return p;
}
static int number(const char **p, int64_t *value) {
    char *end;
    const char *s = ws(*p);
    errno = 0;
    long long n = strtoll(s, &end, 0);
    if (end == s || errno == ERANGE || n < INT64_MIN || n > INT64_MAX) return -1;
    *value = n;
    *p = ws(end);
    return 0;
}
static int regno(const char **p, uint32_t *reg) {
    static const char *const gp[] = {
        "rax","rdx","rcx","rbx","rsi","rdi","rbp","rsp",
        "r8","r9","r10","r11","r12","r13","r14","r15","rip"
    };
    const char *s = ws(*p), *e;
    if (*s != '%' && (*s == '+' || *s == '-' || isdigit((unsigned char)*s))) {
        int64_t n;
        if (number(&s, &n) || n < 0 || n > UINT32_MAX) return -1;
        *reg = (uint32_t)n; *p = s;
        return 0;
    }
    if (*s == '%') ++s;
    for (e = s; isalnum((unsigned char)*e); ++e) {}
    for (unsigned i = 0; i < sizeof gp / sizeof gp[0]; ++i) {
        if ((size_t)(e - s) == strlen(gp[i]) && !memcmp(gp[i], s, (size_t)(e - s))) {
            *reg = i; *p = ws(e);
            return 0;
        }
    }
    if (e - s >= 4 && e - s <= 5 && !memcmp(s, "xmm", 3)) {
        const char *x = s + 3;
        unsigned n = 0;
        while (x != e && isdigit((unsigned char)*x)) n = n * 10 + (unsigned)(*x++ - '0');
        if (x == e && n <= 15) {
            *reg = 17 + n; *p = ws(e);
            return 0;
        }
    }
    return -1;
}

static int start(struct IasCfi *c, uint32_t section, uint64_t pc) {
    static const unsigned char cie[] = {
        20,0,0,0, 0,0,0,0,       /* DWARF32 length, CIE id */
        1,'z','R',0, 1,0x78,16, /* version 1, alignment 1/-8, RIP */
        1,0x1b,                 /* DW_EH_PE_pcrel | DW_EH_PE_sdata4 */
        0x0c,7,8, 0x90,1, 0,0   /* CFA=rsp+8, RIP=[CFA-8], nops */
    };
    if (pc > INT64_MAX || c->size > UINT32_MAX - sizeof cie - 17 ||
        reserve(c, sizeof cie + 17)) return -1;
    if (c->nreloc == c->capreloc) {
        if (c->capreloc > SIZE_MAX / 2 / sizeof *c->reloc) return -1;
        size_t cap = c->capreloc ? c->capreloc * 2 : 8;
        struct IasCfiReloc *r = realloc(c->reloc, cap * sizeof *r);
        if (!r) return -1;
        c->reloc = r;
        c->capreloc = cap;
    }
    if (!c->size) {
        memcpy(c->data, cie, sizeof cie);
        c->size = sizeof cie;
    }
    c->fde = c->size;
    memset(c->data + c->fde, 0, 17); /* length, CIE, start, range, aug length */
    put32(c->data + c->fde + 4, (uint32_t)c->fde + 4);
    c->reloc[c->nreloc++] = (struct IasCfiReloc){section, c->fde + 8, (int64_t)pc};
    c->size += 17;
    c->active = 1;
    c->section = section;
    c->start = c->pc = pc;
    c->cfa_offset = 8;
    c->depth = 0;
    return 0;
}

/* Return exact operands accepted by the ordinary GNU CFI directives, but no
   arbitrary expressions or DWARF escapes. Initialize the modeled CFA offset
   at the shared CIE value and save/restore it with the rule state. */
int ias_cfi_apply(struct IasCfi *c, const char *op, const char *args,
                  uint32_t section, uint64_t offset, const char **error) {
    enum {
        DEF, DEF_OFF, DEF_REG, ADJ_OFF, OFFSET, REL_OFFSET,
        RESTORE, UNDEFINED, SAME, REGISTER, REMEMBER, RESTORE_STATE
    };
    static const struct { const char *name; int has_reg, has_value; } ops[] = {
        [DEF] = {".cfi_def_cfa", 1,1},
        [DEF_OFF] = {".cfi_def_cfa_offset", 0,1},
        [DEF_REG] = {".cfi_def_cfa_register", 1,0},
        [ADJ_OFF] = {".cfi_adjust_cfa_offset", 0,1},
        [OFFSET] = {".cfi_offset", 1,1},
        [REL_OFFSET] = {".cfi_rel_offset", 1,1},
        [RESTORE] = {".cfi_restore", 1,0},
        [UNDEFINED] = {".cfi_undefined", 1,0},
        [SAME] = {".cfi_same_value", 1,0},
        [REGISTER] = {".cfi_register", 1,0},
        [REMEMBER] = {".cfi_remember_state", 0,0},
        [RESTORE_STATE] = {".cfi_restore_state", 0,0},
    };
    if (error) *error = NULL;
    if (!c || !op || c->finished) return diagnostic(error, -1, "invalid CFI state");
    const char *p = ws(args ? args : "");
    if (!strcmp(op, ".cfi_startproc")) {
        if (c->active) return diagnostic(error, -1, "nested .cfi_startproc");
        if (*p) return diagnostic(error, 1, "unsupported .cfi_startproc form");
        if (start(c, section, offset)) return diagnostic(error, -1, "CFI section too large or out of memory");
        return 0;
    }
    const int end = !strcmp(op, ".cfi_endproc");
    size_t i = 0;
    if (!end) {
        for (; i < sizeof ops / sizeof ops[0]; ++i) if (!strcmp(op, ops[i].name)) break;
        if (i == sizeof ops / sizeof ops[0]) return diagnostic(error, 1, "unsupported CFI directive");
    }
    if (!c->active || section != c->section || offset < c->pc ||
        offset - c->start > INT32_MAX)
        return diagnostic(error, -1, "CFI location outside the active function");
    if (end) {
        if (*p || c->depth) return diagnostic(error, -1, "invalid or unbalanced .cfi_endproc");
        if (reserve(c, 3)) return diagnostic(error, -1, "CFI section too large or out of memory");
        while (c->size % 4) byte(c, 0);
        put32(c->data + c->fde, (uint32_t)(c->size - c->fde - 4));
        put32(c->data + c->fde + 12, (uint32_t)(offset - c->start));
        c->active = 0;
        c->last_fde = c->fde;
        return 0;
    }

    uint32_t reg = 0, reg2 = 0;
    int64_t v = 0;
    if ((ops[i].has_reg && regno(&p, &reg)) ||
        (ops[i].has_reg && (ops[i].has_value || i == REGISTER) && *p++ != ',') ||
        (ops[i].has_value && number(&p, &v)) ||
        (i == REGISTER && regno(&p, &reg2)) || *p)
        return diagnostic(error, -1, "invalid CFI operands");
    if (i == ADJ_OFF) {
        if ((c->cfa_offset > 0 && v > INT64_MAX - c->cfa_offset) ||
            (c->cfa_offset < 0 && v < INT64_MIN - c->cfa_offset))
            return diagnostic(error, -1, "CFA offset overflow");
        v += c->cfa_offset;
    } else if (i == REL_OFFSET) {
        if ((c->cfa_offset < 0 && v > INT64_MAX + c->cfa_offset) ||
            (c->cfa_offset > 0 && v < INT64_MIN + c->cfa_offset))
            return diagnostic(error, -1, "CFI relative offset overflow");
        v -= c->cfa_offset;
    }
    if (((i == DEF || i == DEF_OFF || i == ADJ_OFF) && v < 0 && v % 8) ||
        ((i == OFFSET || i == REL_OFFSET) && v % 8))
        return diagnostic(error, -1, "CFI offset is not a multiple of 8");
    if ((i == REMEMBER && c->depth == MAX_STATE_DEPTH) ||
        (i == RESTORE_STATE && !c->depth))
        return diagnostic(error, -1, "CFI state stack overflow or underflow");
    if (reserve(c, 32)) return diagnostic(error, -1, "CFI section too large or out of memory");
    advance(c, offset);
    switch (i) {
    case DEF:
        byte(c, v < 0 ? DW_CFA_def_cfa_sf : DW_CFA_def_cfa); uleb(c, reg);
        if (v < 0) sleb(c, v / -8); else uleb(c, (uint64_t)v);
        c->cfa_offset = v;
        break;
    case DEF_OFF: case ADJ_OFF:
        if (v < 0) { byte(c, DW_CFA_def_cfa_offset_sf); sleb(c, v / -8); }
        else { byte(c, DW_CFA_def_cfa_offset); uleb(c, (uint64_t)v); }
        c->cfa_offset = v;
        break;
    case DEF_REG: byte(c, DW_CFA_def_cfa_register); uleb(c, reg); break;
    case OFFSET: case REL_OFFSET:
        if (v <= 0 && reg <= 63) { byte(c, 0x80 | reg); uleb(c, (uint64_t)(v / -8)); }
        else { byte(c, DW_CFA_offset_extended_sf); uleb(c, reg); sleb(c, v / -8); }
        break;
    case RESTORE:
        if (reg <= 63) byte(c, 0xc0 | reg); else { byte(c, 0x06); uleb(c, reg); }
        break;
    case UNDEFINED: byte(c, DW_CFA_undefined); uleb(c, reg); break;
    case SAME: byte(c, DW_CFA_same_value); uleb(c, reg); break;
    case REGISTER: byte(c, DW_CFA_register); uleb(c, reg); uleb(c, reg2); break;
    case REMEMBER:
        byte(c, DW_CFA_remember_state); c->offsets[c->depth++] = c->cfa_offset; break;
    case RESTORE_STATE:
        byte(c, DW_CFA_restore_state); c->cfa_offset = c->offsets[--c->depth]; break;
    }
    return 0;
}

int ias_cfi_finish(struct IasCfi *c, const unsigned char **bytes, size_t *size,
                   const struct IasCfiReloc **relocs, size_t *num_relocs,
                   const char **error) {
    if (error) *error = NULL;
    if (c && c->active) return diagnostic(error, -1, "missing .cfi_endproc");
    if (c && c->size && !c->finished) {
        if (reserve(c, 7)) return diagnostic(error, -1, "CFI section too large or out of memory");
        while (c->size % 8) byte(c, 0);
        put32(c->data + c->last_fde, (uint32_t)(c->size - c->last_fde - 4));
        c->finished = 1;
    }
    *bytes = c ? c->data : NULL;
    *size = c ? c->size : 0;
    *relocs = c ? c->reloc : NULL;
    *num_relocs = c ? c->nreloc : 0;
    return 0;
}
