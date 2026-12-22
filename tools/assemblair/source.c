#include "source.h"
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char name[ASSEMBLAIR_NAME_CAP];
    uint64_t offset;
    unsigned line;
    AssemblairSectionKind section;
    bool used;
} LabelEntry;

typedef struct {
    LabelEntry *entries;
    size_t cap;
    size_t count;
} LabelTable;

typedef struct {
    uint64_t insn_off;
    unsigned insn_size;
    unsigned line;
    AssemblairTargetFixup fixup;
} PendingFixup;

typedef struct {
    uint8_t *data;
    size_t size;
    size_t cap;
} ByteBuf;

typedef struct {
    PendingFixup *data;
    size_t size;
    size_t cap;
} FixupVec;

typedef struct {
    AssemblairLabel *data;
    size_t size;
    size_t cap;
} LabelVec;

typedef struct {
    char name[ASSEMBLAIR_NAME_CAP];
    unsigned line; /* 0 for CLI --extern, >0 for source .extern */
    bool referenced;
    size_t out_index;
} ExternDecl;

typedef struct {
    ExternDecl *data;
    size_t size;
    size_t cap;
} ExternDeclVec;

typedef struct {
    size_t *slots; /* 0 = empty, else decl_index + 1 */
    size_t cap;
    size_t count;
} ExternTable;

typedef struct {
    AssemblairTargetFixupKind kind;
    uint64_t offset;
    int64_t addend;
    size_t decl_index;
} PendingReloc;

typedef struct {
    PendingReloc *data;
    size_t size;
    size_t cap;
} RelocVec;

static void set_err(char *err, size_t err_cap, const char *fmt, ...) {
    if (!err || !err_cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
}

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

static bool is_label_delim(char c) {
    return is_space(c) || c == ',' || c == '(' || c == '[' || c == ':';
}

static uint64_t fnv1a_hash(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static bool label_table_grow(LabelTable *t, size_t new_cap) {
    if (new_cap == 0 || new_cap > SIZE_MAX / sizeof(LabelEntry)) return false;
    LabelEntry *next = (LabelEntry *)calloc(new_cap, sizeof(LabelEntry));
    if (!next) return false;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < t->cap; ++i) {
        if (!t->entries[i].used) continue;
        size_t idx = (size_t)(fnv1a_hash(t->entries[i].name) & mask);
        while (next[idx].used) idx = (idx + 1) & mask;
        next[idx] = t->entries[i];
    }
    free(t->entries);
    t->entries = next;
    t->cap = new_cap;
    return true;
}

static const LabelEntry *label_table_find(const LabelTable *t, const char *name) {
    if (!t->cap) return NULL;
    size_t mask = t->cap - 1;
    size_t idx = (size_t)(fnv1a_hash(name) & mask);
    while (t->entries[idx].used) {
        if (!strcmp(t->entries[idx].name, name)) return &t->entries[idx];
        idx = (idx + 1) & mask;
    }
    return NULL;
}

static bool label_table_insert(LabelTable *t, const char *name, uint64_t offset,
                               unsigned line, AssemblairSectionKind section) {
    if (t->cap == 0) {
        if (!label_table_grow(t, 64)) return false;
    } else if (t->count + 1 > t->cap / 2) {
        if (t->cap > SIZE_MAX / 2 || !label_table_grow(t, t->cap * 2)) return false;
    }
    size_t mask = t->cap - 1;
    size_t idx = (size_t)(fnv1a_hash(name) & mask);
    while (t->entries[idx].used) idx = (idx + 1) & mask;
    size_t n = strlen(name);
    memcpy(t->entries[idx].name, name, n + 1);
    t->entries[idx].offset = offset;
    t->entries[idx].line = line;
    t->entries[idx].section = section;
    t->entries[idx].used = true;
    t->count++;
    return true;
}

static void label_table_free(LabelTable *t) {
    free(t->entries);
    t->entries = NULL;
    t->cap = 0;
    t->count = 0;
}

static bool byte_buf_append(ByteBuf *b, const uint8_t *src, size_t n) {
    if (n > SIZE_MAX - b->size) return false;
    size_t need = b->size + n;
    if (need > b->cap) {
        size_t next_cap = b->cap ? b->cap : 256;
        while (next_cap < need) {
            if (next_cap > SIZE_MAX / 2) {
                next_cap = need;
                break;
            }
            next_cap *= 2;
        }
        uint8_t *next = (uint8_t *)realloc(b->data, next_cap);
        if (!next) return false;
        b->data = next;
        b->cap = next_cap;
    }
    if (n) memcpy(b->data + b->size, src, n);
    b->size = need;
    return true;
}

static bool fixup_vec_push(FixupVec *v, const PendingFixup *item) {
    if (v->size == v->cap) {
        size_t next_cap = v->cap ? v->cap : 32;
        if (v->cap) {
            if (next_cap > SIZE_MAX / 2) return false;
            next_cap *= 2;
        }
        if (next_cap > SIZE_MAX / sizeof(PendingFixup)) return false;
        PendingFixup *next = (PendingFixup *)realloc(v->data, next_cap * sizeof(PendingFixup));
        if (!next) return false;
        v->data = next;
        v->cap = next_cap;
    }
    v->data[v->size++] = *item;
    return true;
}

static bool label_vec_push(LabelVec *v, const char *name, uint64_t offset,
                           unsigned line, AssemblairSectionKind section) {
    if (v->size == v->cap) {
        size_t next_cap = v->cap ? v->cap : 32;
        if (v->cap) {
            if (next_cap > SIZE_MAX / 2) return false;
            next_cap *= 2;
        }
        if (next_cap > SIZE_MAX / sizeof(AssemblairLabel)) return false;
        AssemblairLabel *next = (AssemblairLabel *)realloc(v->data, next_cap * sizeof(AssemblairLabel));
        if (!next) return false;
        v->data = next;
        v->cap = next_cap;
    }
    AssemblairLabel *dst = &v->data[v->size++];
    size_t n = strlen(name);
    memcpy(dst->name, name, n + 1);
    dst->offset = offset;
    dst->line = line;
    dst->section = section;
    return true;
}

static bool extern_table_grow(ExternTable *t, const ExternDeclVec *decls, size_t new_cap) {
    if (new_cap == 0 || new_cap > SIZE_MAX / sizeof(size_t)) return false;
    size_t *next = (size_t *)calloc(new_cap, sizeof(size_t));
    if (!next) return false;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < t->cap; ++i) {
        if (!t->slots[i]) continue;
        size_t decl_idx = t->slots[i] - 1;
        size_t idx = (size_t)(fnv1a_hash(decls->data[decl_idx].name) & mask);
        while (next[idx]) idx = (idx + 1) & mask;
        next[idx] = t->slots[i];
    }
    free(t->slots);
    t->slots = next;
    t->cap = new_cap;
    return true;
}

static bool extern_table_find(const ExternTable *t, const ExternDeclVec *decls,
                              const char *name, size_t *out_decl_idx) {
    if (!t->cap) return false;
    size_t mask = t->cap - 1;
    size_t idx = (size_t)(fnv1a_hash(name) & mask);
    while (t->slots[idx]) {
        size_t decl_idx = t->slots[idx] - 1;
        if (!strcmp(decls->data[decl_idx].name, name)) {
            if (out_decl_idx) *out_decl_idx = decl_idx;
            return true;
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

static bool extern_decl_insert(ExternTable *t, ExternDeclVec *decls,
                               const char *name, unsigned line) {
    if (decls->size == decls->cap) {
        size_t next_cap = decls->cap ? decls->cap : 16;
        if (decls->cap) {
            if (next_cap > SIZE_MAX / 2) return false;
            next_cap *= 2;
        }
        if (next_cap > SIZE_MAX / sizeof(ExternDecl)) return false;
        ExternDecl *next = (ExternDecl *)realloc(decls->data, next_cap * sizeof(ExternDecl));
        if (!next) return false;
        decls->data = next;
        decls->cap = next_cap;
    }
    if (t->cap == 0) {
        if (!extern_table_grow(t, decls, 32)) return false;
    } else if (t->count + 1 > t->cap / 2) {
        if (t->cap > SIZE_MAX / 2 || !extern_table_grow(t, decls, t->cap * 2)) return false;
    }
    size_t decl_idx = decls->size;
    ExternDecl *d = &decls->data[decls->size++];
    size_t n = strlen(name);
    memcpy(d->name, name, n + 1);
    d->line = line;
    d->referenced = false;
    d->out_index = 0;

    size_t mask = t->cap - 1;
    size_t idx = (size_t)(fnv1a_hash(name) & mask);
    while (t->slots[idx]) idx = (idx + 1) & mask;
    t->slots[idx] = decl_idx + 1;
    t->count++;
    return true;
}

static void extern_table_free(ExternTable *t) {
    free(t->slots);
    t->slots = NULL;
    t->cap = 0;
    t->count = 0;
}

static bool reloc_vec_push(RelocVec *v, const PendingReloc *item) {
    if (v->size == v->cap) {
        size_t next_cap = v->cap ? v->cap : 32;
        if (v->cap) {
            if (next_cap > SIZE_MAX / 2) return false;
            next_cap *= 2;
        }
        if (next_cap > SIZE_MAX / sizeof(PendingReloc)) return false;
        PendingReloc *next = (PendingReloc *)realloc(v->data, next_cap * sizeof(PendingReloc));
        if (!next) return false;
        v->data = next;
        v->cap = next_cap;
    }
    v->data[v->size++] = *item;
    return true;
}

static const char *section_name(AssemblairSectionKind sec) {
    switch (sec) {
    case ASSEMBLAIR_SEC_TEXT: return ".text";
    case ASSEMBLAIR_SEC_RODATA: return ".rodata";
    case ASSEMBLAIR_SEC_DATA: return ".data";
    case ASSEMBLAIR_SEC_BSS: return ".bss";
    default: return "<invalid>";
    }
}

static bool byte_buf_append_fill(ByteBuf *b, uint64_t count, uint8_t fill) {
    uint8_t chunk[4096];
    if (count == 0) return true;
    memset(chunk, fill, count < sizeof(chunk) ? (size_t)count : sizeof(chunk));
    while (count > 0) {
        size_t n = count < sizeof(chunk) ? (size_t)count : sizeof(chunk);
        if (!byte_buf_append(b, chunk, n)) return false;
        count -= n;
    }
    return true;
}

static void put_le64(uint8_t *p, uint64_t v, unsigned width) {
    for (unsigned i = 0; i < width; ++i) {
        p[i] = (uint8_t)((v >> (8u * i)) & 0xffu);
    }
}

static bool is_digit_char(char c) {
    return c >= '0' && c <= '9';
}

static int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a strict decimal (0 or [1-9][0-9]*) or hex (0x[0-9a-fA-F]+) literal,
   with optional unary '+' or '-' directly attached to the digits. Rejects
   leading-zero octal, binary prefixes, character literals, and expressions. */
static bool parse_int_literal(const char **pp, bool *out_neg, uint64_t *out_mag,
                              const char **out_err) {
    const char *p = *pp;
    while (*p && is_space(*p)) p++;
    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
    } else if (*p == '+') {
        p++;
    }
    if (!*p || !is_digit_char(*p)) {
        *out_err = "expected integer literal (symbolic expressions are not supported)";
        return false;
    }
    uint64_t base = 10;
    uint64_t val = 0;
    if (p[0] == '0') {
        if (p[1] == 'x' || p[1] == 'X') {
            base = 16;
            p += 2;
            if (!*p || hex_digit_val(*p) < 0) {
                *out_err = "malformed hexadecimal integer literal";
                return false;
            }
        } else if (is_digit_char(p[1])) {
            *out_err = "octal integer literals are not supported";
            return false;
        } else if (p[1] == 'b' || p[1] == 'B') {
            *out_err = "binary integer literals are not supported";
            return false;
        }
    }
    while (*p) {
        int d = hex_digit_val(*p);
        if (d < 0 || (uint64_t)d >= base) break;
        if (val > (UINT64_MAX - (uint64_t)d) / base) {
            *out_err = "integer literal out of 64-bit range";
            return false;
        }
        val = val * base + (uint64_t)d;
        p++;
    }
    if (*p && !is_space(*p) && *p != ',') {
        *out_err = "unsupported expression or trailing token after integer literal";
        return false;
    }
    *out_neg = neg;
    *out_mag = val;
    *pp = p;
    return true;
}

static bool check_int_width(bool neg, uint64_t mag, unsigned width,
                            uint64_t *out_raw) {
    uint64_t max_pos = 0;
    uint64_t max_neg = 0;
    switch (width) {
    case 1: max_pos = UINT64_C(0xff); max_neg = UINT64_C(0x80); break;
    case 2: max_pos = UINT64_C(0xffff); max_neg = UINT64_C(0x8000); break;
    case 4: max_pos = UINT64_C(0xffffffff); max_neg = UINT64_C(0x80000000); break;
    case 8: max_pos = UINT64_MAX; max_neg = UINT64_C(0x8000000000000000); break;
    default: return false;
    }
    if (neg) {
        if (mag > max_neg) return false;
        *out_raw = UINT64_C(0) - mag;
    } else {
        if (mag > max_pos) return false;
        *out_raw = mag;
    }
    return true;
}

static bool parse_nonneg_u64(const char **pp, uint64_t *out_val, const char **out_err) {
    bool neg = false;
    uint64_t mag = 0;
    if (!parse_int_literal(pp, &neg, &mag, out_err)) return false;
    if (neg) {
        *out_err = "negative integer is not allowed";
        return false;
    }
    *out_val = mag;
    return true;
}

static bool parse_section_name_token(const char *s, AssemblairSectionKind *out_sec) {
    if (!strcmp(s, ".text")) { *out_sec = ASSEMBLAIR_SEC_TEXT; return true; }
    if (!strcmp(s, ".rodata")) { *out_sec = ASSEMBLAIR_SEC_RODATA; return true; }
    if (!strcmp(s, ".data")) { *out_sec = ASSEMBLAIR_SEC_DATA; return true; }
    if (!strcmp(s, ".bss")) { *out_sec = ASSEMBLAIR_SEC_BSS; return true; }
    return false;
}

static bool parse_section_spec(const char *args, AssemblairSectionKind *out_sec,
                               const char **out_err) {
    const char *p = args;
    while (*p && is_space(*p)) p++;
    if (!*p) {
        *out_err = "missing section name after .section";
        return false;
    }
    if (*p == '"') {
        *out_err = "quoted section names are not supported";
        return false;
    }
    const char *name_start = p;
    while (*p && !is_space(*p) && *p != ',') p++;
    size_t name_len = (size_t)(p - name_start);
    if (name_len == 0 || name_len >= 32) {
        *out_err = "unsupported section name";
        return false;
    }
    char name[32];
    memcpy(name, name_start, name_len);
    name[name_len] = '\0';
    AssemblairSectionKind sec = ASSEMBLAIR_SEC_TEXT;
    if (!parse_section_name_token(name, &sec)) {
        *out_err = "unsupported section name (only .text, .rodata, .data, .bss)";
        return false;
    }
    while (*p && is_space(*p)) p++;
    if (!*p) {
        *out_sec = sec;
        return true;
    }
    if (*p != ',') {
        *out_err = "unexpected trailing token after .section name";
        return false;
    }
    p++;
    while (*p && is_space(*p)) p++;
    if (*p != '"') {
        *out_err = "expected quoted section flags after .section name";
        return false;
    }
    p++;
    unsigned flag_mask = 0;
    while (*p && *p != '"') {
        unsigned bit = 0;
        if (*p == 'a') bit = 1u;
        else if (*p == 'w') bit = 2u;
        else if (*p == 'x') bit = 4u;
        else {
            *out_err = "unsupported section flag (only canonical a/w/x flags allowed)";
            return false;
        }
        if (flag_mask & bit) {
            *out_err = "duplicate section flag";
            return false;
        }
        flag_mask |= bit;
        p++;
    }
    if (*p != '"') {
        *out_err = "unterminated section flags string";
        return false;
    }
    p++;
    unsigned expected_flags = 0;
    switch (sec) {
    case ASSEMBLAIR_SEC_TEXT: expected_flags = 1u | 4u; break;   /* ax */
    case ASSEMBLAIR_SEC_RODATA: expected_flags = 1u; break;      /* a */
    case ASSEMBLAIR_SEC_DATA: expected_flags = 1u | 2u; break;   /* aw */
    case ASSEMBLAIR_SEC_BSS: expected_flags = 1u | 2u; break;    /* aw */
    default: *out_err = "unsupported section"; return false;
    }
    if (flag_mask != expected_flags) {
        *out_err = "section flags do not match canonical attributes for section";
        return false;
    }
    while (*p && is_space(*p)) p++;
    if (!*p) {
        *out_sec = sec;
        return true;
    }
    if (*p != ',') {
        *out_err = "unexpected trailing token after .section flags";
        return false;
    }
    p++;
    while (*p && is_space(*p)) p++;
    if (*p != '@' && *p != '%') {
        *out_err = "expected @ or % prefix for section type";
        return false;
    }
    p++;
    const char *type_start = p;
    while (*p && !is_space(*p) && *p != ',') p++;
    size_t type_len = (size_t)(p - type_start);
    if (type_len == 0 || type_len >= 32) {
        *out_err = "unsupported section type";
        return false;
    }
    char type_name[32];
    memcpy(type_name, type_start, type_len);
    type_name[type_len] = '\0';
    const char *expected_type = (sec == ASSEMBLAIR_SEC_BSS) ? "nobits" : "progbits";
    if (strcmp(type_name, expected_type) != 0) {
        *out_err = "section type does not match canonical type for section";
        return false;
    }
    while (*p && is_space(*p)) p++;
    if (*p) {
        *out_err = "unexpected trailing token or extra argument after .section type";
        return false;
    }
    *out_sec = sec;
    return true;
}

static bool append_text_align_pad(AssemblairTarget target, ByteBuf *code,
                                  uint64_t pad, bool has_fill, uint8_t fill) {
    if (pad == 0) return true;
    if (has_fill) return byte_buf_append_fill(code, pad, fill);
    if (target == ASSEMBLAIR_TARGET_ATT || target == ASSEMBLAIR_TARGET_HOLYC) {
        return byte_buf_append_fill(code, pad, 0x90);
    }
    if ((code->size % 4) == 0 && (pad % 4) == 0) {
        static const uint8_t a64_nop[4] = { 0x1f, 0x20, 0x03, 0xd5 };
        static const uint8_t rv64_nop[4] = { 0x13, 0x00, 0x00, 0x00 };
        const uint8_t *nop = (target == ASSEMBLAIR_TARGET_AARCH64) ? a64_nop : rv64_nop;
        uint64_t count = pad / 4;
        for (uint64_t i = 0; i < count; ++i) {
            if (!byte_buf_append(code, nop, 4)) return false;
        }
        return true;
    }
    return byte_buf_append_fill(code, pad, 0x00);
}

static uint64_t current_sec_size(AssemblairSectionKind cur_sec,
                                 const ByteBuf *code,
                                 const ByteBuf *rodata_buf,
                                 const ByteBuf *data_buf,
                                 uint64_t bss_size) {
    switch (cur_sec) {
    case ASSEMBLAIR_SEC_TEXT: return (uint64_t)code->size;
    case ASSEMBLAIR_SEC_RODATA: return (uint64_t)rodata_buf->size;
    case ASSEMBLAIR_SEC_DATA: return (uint64_t)data_buf->size;
    case ASSEMBLAIR_SEC_BSS: return bss_size;
    default: return 0;
    }
}

static ByteBuf *current_sec_buf(AssemblairSectionKind cur_sec,
                                ByteBuf *code,
                                ByteBuf *rodata_buf,
                                ByteBuf *data_buf) {
    switch (cur_sec) {
    case ASSEMBLAIR_SEC_TEXT: return code;
    case ASSEMBLAIR_SEC_RODATA: return rodata_buf;
    case ASSEMBLAIR_SEC_DATA: return data_buf;
    default: return NULL;
    }
}

bool assemblair_source_supports_dialect(AssemblairTarget target, int inline_dialect) {
    /* Inline dialect values: 0 = HOLYC, 1 = GNU, 2 = HOLYC_EXT. */
    if (inline_dialect < 0 || inline_dialect > 2) return false;
    if (inline_dialect == 1) {
        return target == ASSEMBLAIR_TARGET_ATT || target == ASSEMBLAIR_TARGET_HOLYC ||
               target == ASSEMBLAIR_TARGET_AARCH64 || target == ASSEMBLAIR_TARGET_RV64 ||
               target == ASSEMBLAIR_TARGET_S390X || target == ASSEMBLAIR_TARGET_E2K;
    }
    /* Classic and extended HolyC inline asm are x86-64 dialects. */
    return target == ASSEMBLAIR_TARGET_HOLYC || target == ASSEMBLAIR_TARGET_ATT;
}

static size_t strip_comment_ex(AssemblairTarget target, bool unified,
                               const char *line, size_t len) {
    bool hash_comment = unified || target == ASSEMBLAIR_TARGET_ATT ||
                        target == ASSEMBLAIR_TARGET_RV64 || target == ASSEMBLAIR_TARGET_S390X;
    for (size_t i = 0; i < len; ++i) {
        if (hash_comment && line[i] == '#') return i;
        if (line[i] == '/' && i + 1 < len && line[i + 1] == '/') return i;
    }
    return len;
}

bool assemblair_assemble_source_ex(AssemblairTarget target, const char *filename,
                                   const char *source, size_t source_len,
                                   const AssemblairAssembleOptions *opts,
                                   AssemblairImage *out,
                                   char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!out) {
        set_err(err, err_cap, "internal error: null output image");
        return false;
    }
    *out = (AssemblairImage){0};
    if (target != ASSEMBLAIR_TARGET_ATT && target != ASSEMBLAIR_TARGET_HOLYC &&
        target != ASSEMBLAIR_TARGET_AARCH64 && target != ASSEMBLAIR_TARGET_RV64 &&
        target != ASSEMBLAIR_TARGET_S390X && target != ASSEMBLAIR_TARGET_E2K) {
        set_err(err, err_cap, "invalid target");
        return false;
    }
    if (source_len > 0 && !source) {
        set_err(err, err_cap, "internal error: null source buffer");
        return false;
    }
    const char *file = (filename && filename[0]) ? filename : "<input>";
    bool allow_externs = opts ? opts->allow_externs : false;
    bool allow_sections = opts ? opts->allow_sections : false;
    bool has_inline_dialect = opts ? opts->has_inline_dialect : false;
    bool accept_syntax_directives = opts ? (opts->accept_syntax_directives || opts->has_inline_dialect) : false;
    if (has_inline_dialect && !assemblair_source_supports_dialect(target, opts->inline_dialect)) {
        set_err(err, err_cap, "%s: unsupported inline-asm dialect %d for target",
                file, opts->inline_dialect);
        return false;
    }
    AssemblairTarget active_target = target;
    if (opts && !opts->allow_externs && opts->extern_symbol_count > 0) {
        set_err(err, err_cap, "%s: external symbol declarations require --elf", file);
        return false;
    }
    if (opts && opts->extern_symbol_count > 0 && !opts->extern_symbols) {
        set_err(err, err_cap, "%s: internal error: null external symbol list", file);
        return false;
    }

    /* Reject embedded NUL bytes up front with exact line tracking. */
    if (source_len > 0) {
        unsigned line_no = 1;
        for (size_t i = 0; i < source_len; ++i) {
            if (source[i] == '\0') {
                set_err(err, err_cap, "%s:%u: embedded NUL byte in source", file, line_no);
                return false;
            }
            if (source[i] == '\n') {
                if (line_no < UINT_MAX) line_no++;
            }
        }
    }

    LabelTable labels = {0};
    LabelVec label_vec = {0};
    ExternTable externs = {0};
    ExternDeclVec extern_decls = {0};
    RelocVec pending_relocs = {0};
    AssemblairExtern *used_externs = NULL;
    AssemblairReloc *out_relocs = NULL;
    ByteBuf code = {0};
    ByteBuf rodata_buf = {0};
    ByteBuf data_buf = {0};
    uint64_t text_align = 0;
    uint64_t rodata_align = 0;
    uint64_t data_align = 0;
    uint64_t bss_size = 0;
    uint64_t bss_align = 0;
    bool rodata_present = false;
    bool data_present = false;
    bool bss_present = false;
    AssemblairSectionKind cur_sec = ASSEMBLAIR_SEC_TEXT;
    FixupVec fixups = {0};
    bool ok = false;

    if (opts && opts->extern_symbol_count > 0) {
        for (size_t i = 0; i < opts->extern_symbol_count; ++i) {
            const char *sym = opts->extern_symbols[i];
            if (!assemblair_valid_label_name(sym)) {
                set_err(err, err_cap, "%s: invalid external symbol '%s'", file, sym ? sym : "");
                goto cleanup;
            }
            if (extern_table_find(&externs, &extern_decls, sym, NULL)) {
                set_err(err, err_cap, "%s: duplicate external symbol '%s'", file, sym);
                goto cleanup;
            }
            if (!extern_decl_insert(&externs, &extern_decls, sym, 0)) {
                set_err(err, err_cap, "%s: out of memory", file);
                goto cleanup;
            }
        }
    }

    /* Pass 1: parse lines, record label offsets, encode instructions / placeholders. */
    size_t pos = 0;
    unsigned line_no = 1;
    while (pos < source_len) {
        const char *line = source + pos;
        const char *nl = (const char *)memchr(line, '\n', source_len - pos);
        size_t line_len = nl ? (size_t)(nl - line) : (source_len - pos);
        pos = nl ? (size_t)(nl - source) + 1 : source_len;

        size_t clean_len = strip_comment_ex(active_target, accept_syntax_directives, line, line_len);
        size_t start = 0;
        while (start < clean_len && is_space(line[start])) start++;
        while (clean_len > start && is_space(line[clean_len - 1])) clean_len--;
        size_t trimmed_len = clean_len - start;

        if (trimmed_len == 0) {
            if (line_no < UINT_MAX) line_no++;
            continue;
        }
        if (trimmed_len >= 1024) {
            set_err(err, err_cap, "%s:%u: statement too long", file, line_no);
            goto cleanup;
        }

        char buf[1024];
        memcpy(buf, line + start, trimmed_len);
        buf[trimmed_len] = '\0';

        char *p = buf;
        bool had_label = false;
        /* Consume one or more leading labels on this line (e.g. "a: b: insn"). */
        for (;;) {
            char *scan = p;
            while (*scan && !is_label_delim(*scan)) scan++;
            if (*scan != ':') break;

            size_t l_len = (size_t)(scan - p);
            if (l_len >= ASSEMBLAIR_NAME_CAP) {
                set_err(err, err_cap, "%s:%u: invalid label '%.*s'", file, line_no,
                        64, p);
                goto cleanup;
            }
            char label[ASSEMBLAIR_NAME_CAP];
            memcpy(label, p, l_len);
            label[l_len] = '\0';
            if (!assemblair_valid_label_name(label)) {
                set_err(err, err_cap, "%s:%u: invalid label '%s'", file, line_no, label);
                goto cleanup;
            }
            const LabelEntry *prev = label_table_find(&labels, label);
            if (prev) {
                set_err(err, err_cap,
                        "%s:%u: duplicate label '%s' (previously defined at line %u)",
                        file, line_no, label, prev->line);
                goto cleanup;
            }
            size_t ext_idx = 0;
            if (extern_table_find(&externs, &extern_decls, label, &ext_idx)) {
                unsigned ext_line = extern_decls.data[ext_idx].line;
                if (ext_line > 0) {
                    set_err(err, err_cap,
                            "%s:%u: label '%s' conflicts with .extern declaration at line %u",
                            file, line_no, label, ext_line);
                } else {
                    set_err(err, err_cap,
                            "%s:%u: label '%s' conflicts with external symbol declaration",
                            file, line_no, label);
                }
                goto cleanup;
            }
            uint64_t cur_off = current_sec_size(cur_sec, &code, &rodata_buf, &data_buf, bss_size);
            if (!label_table_insert(&labels, label, cur_off, line_no, cur_sec) ||
                !label_vec_push(&label_vec, label, cur_off, line_no, cur_sec)) {
                set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                goto cleanup;
            }
            had_label = true;
            p = scan + 1;
            while (*p && is_space(*p)) p++;
        }

        if (!*p) {
            if (line_no < UINT_MAX) line_no++;
            continue;
        }
        if (*p == '.') {
            if (strncmp(p, ".extern", 7) == 0 && (p[7] == '\0' || is_space(p[7]))) {
                if (!allow_externs) {
                    set_err(err, err_cap, "%s:%u: .extern declarations require --elf",
                            file, line_no);
                    goto cleanup;
                }
                if (had_label) {
                    set_err(err, err_cap,
                            "%s:%u: .extern cannot follow a label on the same line",
                            file, line_no);
                    goto cleanup;
                }
                char *q = p + 7;
                while (*q && is_space(*q)) q++;
                if (!*q) {
                    set_err(err, err_cap, "%s:%u: missing symbol name after .extern",
                            file, line_no);
                    goto cleanup;
                }
                char *tok_end = q;
                while (*tok_end && !is_space(*tok_end)) tok_end++;
                char *tail = tok_end;
                while (*tail && is_space(*tail)) tail++;
                if (*tail) {
                    set_err(err, err_cap,
                            "%s:%u: unexpected trailing token after .extern symbol",
                            file, line_no);
                    goto cleanup;
                }
                size_t s_len = (size_t)(tok_end - q);
                if (s_len >= ASSEMBLAIR_NAME_CAP) {
                    set_err(err, err_cap, "%s:%u: invalid external symbol '%.*s'",
                            file, line_no, 64, q);
                    goto cleanup;
                }
                char sym[ASSEMBLAIR_NAME_CAP];
                memcpy(sym, q, s_len);
                sym[s_len] = '\0';
                if (!assemblair_valid_label_name(sym)) {
                    set_err(err, err_cap, "%s:%u: invalid external symbol '%s'",
                            file, line_no, sym);
                    goto cleanup;
                }
                const LabelEntry *prev_lbl = label_table_find(&labels, sym);
                if (prev_lbl) {
                    set_err(err, err_cap,
                            "%s:%u: external symbol '%s' conflicts with local label at line %u",
                            file, line_no, sym, prev_lbl->line);
                    goto cleanup;
                }
                if (extern_table_find(&externs, &extern_decls, sym, NULL)) {
                    set_err(err, err_cap, "%s:%u: duplicate external symbol '%s'",
                            file, line_no, sym);
                    goto cleanup;
                }
                if (!extern_decl_insert(&externs, &extern_decls, sym, line_no)) {
                    set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                    goto cleanup;
                }
                if (line_no < UINT_MAX) line_no++;
                continue;
            }
            if (accept_syntax_directives &&
                (active_target == ASSEMBLAIR_TARGET_ATT || active_target == ASSEMBLAIR_TARGET_HOLYC)) {
                if (strncmp(p, ".intel_syntax", 13) == 0 && (p[13] == '\0' || is_space(p[13]))) {
                    char *q = p + 13;
                    while (*q && is_space(*q)) q++;
                    if (*q && !(strncmp(q, "noprefix", 8) == 0 &&
                                (q[8] == '\0' || is_space(q[8])))) {
                        set_err(err, err_cap, "%s:%u: unsupported .intel_syntax modifier '%s'",
                                file, line_no, q);
                        goto cleanup;
                    }
                    active_target = ASSEMBLAIR_TARGET_HOLYC;
                    if (line_no < UINT_MAX) line_no++;
                    continue;
                }
                if (strncmp(p, ".att_syntax", 11) == 0 && (p[11] == '\0' || is_space(p[11]))) {
                    char *q = p + 11;
                    while (*q && is_space(*q)) q++;
                    if (*q && !(strncmp(q, "prefix", 6) == 0 &&
                                (q[6] == '\0' || is_space(q[6])))) {
                        set_err(err, err_cap, "%s:%u: unsupported .att_syntax modifier '%s'",
                                file, line_no, q);
                        goto cleanup;
                    }
                    active_target = ASSEMBLAIR_TARGET_ATT;
                    if (line_no < UINT_MAX) line_no++;
                    continue;
                }
            }
            if (!allow_sections) {
                set_err(err, err_cap, "%s:%u: directives are not supported", file, line_no);
                goto cleanup;
            }

            char *dir_end = p;
            while (*dir_end && !is_space(*dir_end)) dir_end++;
            size_t dir_len = (size_t)(dir_end - p);
            char dir[64];
            if (dir_len >= sizeof(dir)) {
                set_err(err, err_cap, "%s:%u: unsupported directive '%.*s'",
                        file, line_no, 63, p);
                goto cleanup;
            }
            memcpy(dir, p, dir_len);
            dir[dir_len] = '\0';
            char *args = dir_end;
            while (*args && is_space(*args)) args++;

            AssemblairSectionKind new_sec = ASSEMBLAIR_SEC_TEXT;
            if (parse_section_name_token(dir, &new_sec)) {
                if (had_label) {
                    set_err(err, err_cap, "%s:%u: %s cannot follow a label on the same line",
                            file, line_no, dir);
                    goto cleanup;
                }
                if (*args) {
                    set_err(err, err_cap, "%s:%u: unexpected trailing token after %s",
                            file, line_no, dir);
                    goto cleanup;
                }
                cur_sec = new_sec;
                if (new_sec == ASSEMBLAIR_SEC_RODATA) rodata_present = true;
                else if (new_sec == ASSEMBLAIR_SEC_DATA) data_present = true;
                else if (new_sec == ASSEMBLAIR_SEC_BSS) bss_present = true;
                if (line_no < UINT_MAX) line_no++;
                continue;
            }

            if (!strcmp(dir, ".section")) {
                if (had_label) {
                    set_err(err, err_cap,
                            "%s:%u: .section cannot follow a label on the same line",
                            file, line_no);
                    goto cleanup;
                }
                const char *sec_err = NULL;
                if (!parse_section_spec(args, &new_sec, &sec_err)) {
                    set_err(err, err_cap, "%s:%u: %s", file, line_no,
                            sec_err ? sec_err : "unsupported section specification");
                    goto cleanup;
                }
                cur_sec = new_sec;
                if (new_sec == ASSEMBLAIR_SEC_RODATA) rodata_present = true;
                else if (new_sec == ASSEMBLAIR_SEC_DATA) data_present = true;
                else if (new_sec == ASSEMBLAIR_SEC_BSS) bss_present = true;
                if (line_no < UINT_MAX) line_no++;
                continue;
            }

            unsigned data_width = 0;
            if (!strcmp(dir, ".byte")) data_width = 1;
            else if (!strcmp(dir, ".2byte") || !strcmp(dir, ".short")) data_width = 2;
            else if (!strcmp(dir, ".4byte") || !strcmp(dir, ".long") || !strcmp(dir, ".int")) data_width = 4;
            else if (!strcmp(dir, ".8byte") || !strcmp(dir, ".quad")) data_width = 8;
            if (data_width > 0) {
                if (cur_sec == ASSEMBLAIR_SEC_BSS) {
                    set_err(err, err_cap,
                            "%s:%u: initialized data directive '%s' is not allowed in .bss; use .zero/.space/.skip",
                            file, line_no, dir);
                    goto cleanup;
                }
                if (!*args) {
                    set_err(err, err_cap, "%s:%u: missing integer value after %s",
                            file, line_no, dir);
                    goto cleanup;
                }
                ByteBuf *dst = current_sec_buf(cur_sec, &code, &rodata_buf, &data_buf);
                const char *q = args;
                for (;;) {
                    bool neg = false;
                    uint64_t mag = 0;
                    const char *num_err = NULL;
                    if (!parse_int_literal(&q, &neg, &mag, &num_err)) {
                        set_err(err, err_cap, "%s:%u: %s: %s", file, line_no, dir,
                                num_err ? num_err : "invalid integer literal");
                        goto cleanup;
                    }
                    uint64_t raw = 0;
                    if (!check_int_width(neg, mag, data_width, &raw)) {
                        set_err(err, err_cap, "%s:%u: integer value out of %u-byte range for %s",
                                file, line_no, data_width, dir);
                        goto cleanup;
                    }
                    if ((uint64_t)dst->size > ASSEMBLAIR_MAX_SECTION_SIZE - data_width) {
                        set_err(err, err_cap, "%s:%u: %s section size limit exceeded",
                                file, line_no, section_name(cur_sec));
                        goto cleanup;
                    }
                    uint8_t le[8];
                    put_le64(le, raw, data_width);
                    if (!byte_buf_append(dst, le, data_width)) {
                        set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                        goto cleanup;
                    }
                    while (*q && is_space(*q)) q++;
                    if (!*q) break;
                    if (*q != ',') {
                        set_err(err, err_cap, "%s:%u: expected ',' between %s values",
                                file, line_no, dir);
                        goto cleanup;
                    }
                    q++;
                    while (*q && is_space(*q)) q++;
                    if (!*q) {
                        set_err(err, err_cap, "%s:%u: trailing ',' after %s value",
                                file, line_no, dir);
                        goto cleanup;
                    }
                }
                if (line_no < UINT_MAX) line_no++;
                continue;
            }

            if (!strcmp(dir, ".zero") || !strcmp(dir, ".space") || !strcmp(dir, ".skip")) {
                if (!*args) {
                    set_err(err, err_cap, "%s:%u: missing byte count after %s",
                            file, line_no, dir);
                    goto cleanup;
                }
                const char *q = args;
                uint64_t count = 0;
                const char *num_err = NULL;
                if (!parse_nonneg_u64(&q, &count, &num_err)) {
                    set_err(err, err_cap, "%s:%u: %s: %s", file, line_no, dir,
                            num_err ? num_err : "invalid byte count");
                    goto cleanup;
                }
                bool has_fill = false;
                uint64_t fill_val = 0;
                while (*q && is_space(*q)) q++;
                if (*q == ',') {
                    q++;
                    has_fill = true;
                    if (!parse_nonneg_u64(&q, &fill_val, &num_err)) {
                        set_err(err, err_cap, "%s:%u: %s fill: %s", file, line_no, dir,
                                num_err ? num_err : "invalid fill byte");
                        goto cleanup;
                    }
                    if (fill_val > 255u) {
                        set_err(err, err_cap, "%s:%u: %s fill byte out of range (0..255)",
                                file, line_no, dir);
                        goto cleanup;
                    }
                    while (*q && is_space(*q)) q++;
                }
                if (*q) {
                    set_err(err, err_cap, "%s:%u: unexpected trailing token after %s",
                            file, line_no, dir);
                    goto cleanup;
                }
                uint64_t cur_sz = current_sec_size(cur_sec, &code, &rodata_buf, &data_buf, bss_size);
                if (count > ASSEMBLAIR_MAX_SECTION_SIZE ||
                    cur_sz > ASSEMBLAIR_MAX_SECTION_SIZE - count) {
                    set_err(err, err_cap, "%s:%u: %s section size limit exceeded",
                            file, line_no, section_name(cur_sec));
                    goto cleanup;
                }
                if (cur_sec == ASSEMBLAIR_SEC_BSS) {
                    if (has_fill && fill_val != 0) {
                        set_err(err, err_cap,
                                "%s:%u: non-zero fill is not allowed in .bss",
                                file, line_no);
                        goto cleanup;
                    }
                    bss_size += count;
                } else {
                    ByteBuf *dst = current_sec_buf(cur_sec, &code, &rodata_buf, &data_buf);
                    if (!byte_buf_append_fill(dst, count, (uint8_t)fill_val)) {
                        set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                        goto cleanup;
                    }
                }
                if (line_no < UINT_MAX) line_no++;
                continue;
            }

            if (!strcmp(dir, ".balign") || !strcmp(dir, ".p2align")) {
                bool is_p2 = (dir[1] == 'p');
                if (!*args) {
                    set_err(err, err_cap, "%s:%u: missing alignment value after %s",
                            file, line_no, dir);
                    goto cleanup;
                }
                const char *q = args;
                uint64_t align_arg = 0;
                const char *num_err = NULL;
                if (!parse_nonneg_u64(&q, &align_arg, &num_err)) {
                    set_err(err, err_cap, "%s:%u: %s: %s", file, line_no, dir,
                            num_err ? num_err : "invalid alignment value");
                    goto cleanup;
                }
                uint64_t align = 0;
                if (is_p2) {
                    if (align_arg > 12u) {
                        set_err(err, err_cap, "%s:%u: .p2align exponent out of range (0..12)",
                                file, line_no);
                        goto cleanup;
                    }
                    align = UINT64_C(1) << align_arg;
                } else {
                    if (align_arg == 0 || align_arg > ASSEMBLAIR_ELF_MAX_ALIGN ||
                        (align_arg & (align_arg - 1)) != 0) {
                        set_err(err, err_cap,
                                "%s:%u: .balign must be a power of two in 1..4096",
                                file, line_no);
                        goto cleanup;
                    }
                    align = align_arg;
                }
                bool has_fill = false;
                uint64_t fill_val = 0;
                while (*q && is_space(*q)) q++;
                if (*q == ',') {
                    q++;
                    has_fill = true;
                    if (!parse_nonneg_u64(&q, &fill_val, &num_err)) {
                        set_err(err, err_cap, "%s:%u: %s fill: %s", file, line_no, dir,
                                num_err ? num_err : "invalid fill byte");
                        goto cleanup;
                    }
                    if (fill_val > 255u) {
                        set_err(err, err_cap, "%s:%u: %s fill byte out of range (0..255)",
                                file, line_no, dir);
                        goto cleanup;
                    }
                    while (*q && is_space(*q)) q++;
                }
                if (*q) {
                    set_err(err, err_cap, "%s:%u: unexpected trailing token after %s",
                            file, line_no, dir);
                    goto cleanup;
                }
                if (cur_sec == ASSEMBLAIR_SEC_BSS && has_fill && fill_val != 0) {
                    set_err(err, err_cap, "%s:%u: non-zero fill is not allowed in .bss",
                            file, line_no);
                    goto cleanup;
                }
                uint64_t cur_sz = current_sec_size(cur_sec, &code, &rodata_buf, &data_buf, bss_size);
                uint64_t rem = cur_sz % align;
                uint64_t pad = rem ? (align - rem) : 0;
                if (cur_sz > ASSEMBLAIR_MAX_SECTION_SIZE - pad) {
                    set_err(err, err_cap, "%s:%u: %s section size limit exceeded",
                            file, line_no, section_name(cur_sec));
                    goto cleanup;
                }
                if (cur_sec == ASSEMBLAIR_SEC_BSS) {
                    bss_size += pad;
                    if (align > bss_align) bss_align = align;
                } else if (cur_sec == ASSEMBLAIR_SEC_TEXT) {
                    if (!append_text_align_pad(target, &code, pad, has_fill, (uint8_t)fill_val)) {
                        set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                        goto cleanup;
                    }
                    if (align > text_align) text_align = align;
                } else if (cur_sec == ASSEMBLAIR_SEC_RODATA) {
                    if (!byte_buf_append_fill(&rodata_buf, pad, (uint8_t)fill_val)) {
                        set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                        goto cleanup;
                    }
                    if (align > rodata_align) rodata_align = align;
                } else {
                    if (!byte_buf_append_fill(&data_buf, pad, (uint8_t)fill_val)) {
                        set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                        goto cleanup;
                    }
                    if (align > data_align) data_align = align;
                }
                if (line_no < UINT_MAX) line_no++;
                continue;
            }

            if (!strcmp(dir, ".word")) {
                set_err(err, err_cap,
                        "%s:%u: unsupported directive '.word' (use .2byte/.short or .4byte/.long)",
                        file, line_no);
            } else if (!strcmp(dir, ".align")) {
                set_err(err, err_cap,
                        "%s:%u: unsupported directive '.align' (use .balign or .p2align)",
                        file, line_no);
            } else {
                set_err(err, err_cap, "%s:%u: unsupported directive '%s'",
                        file, line_no, dir);
            }
            goto cleanup;
        }

        if (cur_sec != ASSEMBLAIR_SEC_TEXT) {
            set_err(err, err_cap, "%s:%u: instructions are only supported in .text",
                    file, line_no);
            goto cleanup;
        }
        if ((target == ASSEMBLAIR_TARGET_AARCH64 || target == ASSEMBLAIR_TARGET_RV64) &&
            (code.size % 4) != 0) {
            set_err(err, err_cap, "%s:%u: instruction in .text must be 4-byte aligned",
                    file, line_no);
            goto cleanup;
        }

        uint8_t insn_bytes[ASSEMBLAIR_TARGET_INSN_CAP];
        unsigned insn_size = 0;
        AssemblairTargetFixup fixup = {0};
        char target_err[256] = {0};
        if (!assemblair_target_assemble(active_target, p, insn_bytes, &insn_size, &fixup,
                                        target_err, sizeof target_err)) {
            set_err(err, err_cap, "%s:%u: %s", file, line_no,
                    target_err[0] ? target_err : "malformed or unsupported instruction");
            goto cleanup;
        }
        if (insn_size == 0 || insn_size > ASSEMBLAIR_TARGET_INSN_CAP) {
            set_err(err, err_cap, "%s:%u: internal error: invalid instruction size %u",
                    file, line_no, insn_size);
            goto cleanup;
        }
        if (allow_sections && (uint64_t)code.size > ASSEMBLAIR_MAX_SECTION_SIZE - insn_size) {
            set_err(err, err_cap, "%s:%u: .text section size limit exceeded",
                    file, line_no);
            goto cleanup;
        }

        uint64_t insn_off = (uint64_t)code.size;
        if (!byte_buf_append(&code, insn_bytes, insn_size)) {
            set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
            goto cleanup;
        }
        if (fixup.kind != ASSEMBLAIR_FIXUP_NONE) {
            PendingFixup pf = {
                .insn_off = insn_off,
                .insn_size = insn_size,
                .line = line_no,
                .fixup = fixup,
            };
            if (!fixup_vec_push(&fixups, &pf)) {
                set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
                goto cleanup;
            }
        }

        if (line_no < UINT_MAX) line_no++;
    }

    /* Pass 2: resolve local-label fixups and collect validated external relocations. */
    for (size_t i = 0; i < fixups.size; ++i) {
        const PendingFixup *pf = &fixups.data[i];
        const LabelEntry *lbl = label_table_find(&labels, pf->fixup.symbol);
        if (lbl) {
            if (lbl->section != ASSEMBLAIR_SEC_TEXT) {
                set_err(err, err_cap,
                        "%s:%u: cross-section reference from .text to label '%s' in %s is not supported",
                        file, pf->line, pf->fixup.symbol, section_name(lbl->section));
                goto cleanup;
            }
            char target_err[256] = {0};
            if (!assemblair_target_apply_fixup(code.data + pf->insn_off, pf->insn_size,
                                               pf->insn_off, lbl->offset, &pf->fixup,
                                               target_err, sizeof target_err)) {
                set_err(err, err_cap, "%s:%u: label '%s': %s", file, pf->line,
                        pf->fixup.symbol,
                        target_err[0] ? target_err : "fixup out of range or misaligned");
                goto cleanup;
            }
            continue;
        }
        size_t ext_idx = 0;
        if (!extern_table_find(&externs, &extern_decls, pf->fixup.symbol, &ext_idx)) {
            set_err(err, err_cap, "%s:%u: undefined local label '%s'",
                    file, pf->line, pf->fixup.symbol);
            goto cleanup;
        }
        uint64_t reloc_off = 0;
        int64_t reloc_addend = 0;
        char target_err[256] = {0};
        if (!assemblair_target_external_reloc_supported(target, &pf->fixup,
                                                        pf->insn_size, pf->insn_off,
                                                        &reloc_off, &reloc_addend,
                                                        target_err, sizeof target_err)) {
            set_err(err, err_cap, "%s:%u: external symbol '%s': %s", file, pf->line,
                    pf->fixup.symbol,
                    target_err[0] ? target_err : "external relocation not supported");
            goto cleanup;
        }
        extern_decls.data[ext_idx].referenced = true;
        PendingReloc pr = {
            .kind = pf->fixup.kind,
            .offset = reloc_off,
            .addend = reloc_addend,
            .decl_index = ext_idx,
        };
        if (!reloc_vec_push(&pending_relocs, &pr)) {
            set_err(err, err_cap, "%s:%u: out of memory", file, line_no);
            goto cleanup;
        }
    }

    size_t used_extern_count = 0;
    for (size_t i = 0; i < extern_decls.size; ++i) {
        if (extern_decls.data[i].referenced) used_extern_count++;
    }
    if (used_extern_count > 0) {
        if (used_extern_count > SIZE_MAX / sizeof(AssemblairExtern)) {
            set_err(err, err_cap, "%s: out of memory", file);
            goto cleanup;
        }
        used_externs = (AssemblairExtern *)calloc(used_extern_count, sizeof(AssemblairExtern));
        if (!used_externs) {
            set_err(err, err_cap, "%s: out of memory", file);
            goto cleanup;
        }
        size_t out_i = 0;
        for (size_t i = 0; i < extern_decls.size; ++i) {
            if (!extern_decls.data[i].referenced) continue;
            extern_decls.data[i].out_index = out_i;
            memcpy(used_externs[out_i].name, extern_decls.data[i].name, ASSEMBLAIR_NAME_CAP);
            out_i++;
        }
    }
    if (pending_relocs.size > 0) {
        if (pending_relocs.size > SIZE_MAX / sizeof(AssemblairReloc)) {
            set_err(err, err_cap, "%s: out of memory", file);
            goto cleanup;
        }
        out_relocs = (AssemblairReloc *)calloc(pending_relocs.size, sizeof(AssemblairReloc));
        if (!out_relocs) {
            set_err(err, err_cap, "%s: out of memory", file);
            goto cleanup;
        }
        for (size_t i = 0; i < pending_relocs.size; ++i) {
            const PendingReloc *pr = &pending_relocs.data[i];
            out_relocs[i] = (AssemblairReloc){
                .kind = pr->kind,
                .offset = pr->offset,
                .addend = pr->addend,
                .extern_index = extern_decls.data[pr->decl_index].out_index,
            };
        }
    }

    out->bytes = code.data;
    out->size = code.size;
    out->labels = label_vec.data;
    out->label_count = label_vec.size;
    out->externs = used_externs;
    out->extern_count = used_extern_count;
    out->relocs = out_relocs;
    out->reloc_count = pending_relocs.size;
    out->text_align = text_align;
    out->rodata = (AssemblairSectionData){
        .bytes = rodata_buf.data,
        .size = (uint64_t)rodata_buf.size,
        .align = rodata_align,
        .present = rodata_present,
    };
    out->data = (AssemblairSectionData){
        .bytes = data_buf.data,
        .size = (uint64_t)data_buf.size,
        .align = data_align,
        .present = data_present,
    };
    out->bss = (AssemblairSectionData){
        .bytes = NULL,
        .size = bss_size,
        .align = bss_align,
        .present = bss_present,
    };
    code.data = NULL;
    code.size = 0;
    code.cap = 0;
    rodata_buf.data = NULL;
    rodata_buf.size = 0;
    rodata_buf.cap = 0;
    data_buf.data = NULL;
    data_buf.size = 0;
    data_buf.cap = 0;
    label_vec.data = NULL;
    label_vec.size = 0;
    label_vec.cap = 0;
    used_externs = NULL;
    out_relocs = NULL;
    ok = true;

cleanup:
    free(code.data);
    free(rodata_buf.data);
    free(data_buf.data);
    free(fixups.data);
    free(label_vec.data);
    free(pending_relocs.data);
    free(extern_decls.data);
    free(used_externs);
    free(out_relocs);
    extern_table_free(&externs);
    label_table_free(&labels);
    return ok;
}

bool assemblair_assemble_source(AssemblairTarget target, const char *filename,
                                const char *source, size_t source_len,
                                AssemblairImage *out,
                                char *err, size_t err_cap) {
    return assemblair_assemble_source_ex(target, filename, source, source_len,
                                         NULL, out, err, err_cap);
}

void assemblair_image_free(AssemblairImage *img) {
    if (!img) return;
    free(img->bytes);
    free(img->rodata.bytes);
    free(img->data.bytes);
    free(img->labels);
    free(img->externs);
    free(img->relocs);
    img->bytes = NULL;
    img->size = 0;
    img->labels = NULL;
    img->label_count = 0;
    img->externs = NULL;
    img->extern_count = 0;
    img->relocs = NULL;
    img->reloc_count = 0;
    img->text_align = 0;
    img->rodata = (AssemblairSectionData){0};
    img->data = (AssemblairSectionData){0};
    img->bss = (AssemblairSectionData){0};
}
