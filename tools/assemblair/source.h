#ifndef AIR_ASSEMBLAIR_SOURCE_H
#define AIR_ASSEMBLAIR_SOURCE_H

#include "assemblair_ir.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    ASSEMBLAIR_TARGET_ATT = 0,
    ASSEMBLAIR_TARGET_HOLYC,
    ASSEMBLAIR_TARGET_AARCH64,
    ASSEMBLAIR_TARGET_RV64,
    ASSEMBLAIR_TARGET_S390X,
    ASSEMBLAIR_TARGET_E2K,
} AssemblairTarget;

typedef enum {
    ASSEMBLAIR_FIXUP_NONE = 0,
    ASSEMBLAIR_FIXUP_X64_REL32,        /* RIP-relative memory, local only */
    ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, /* B: local or ELF R_AARCH64_JUMP26 */
    ASSEMBLAIR_FIXUP_AARCH64_COND19,   /* B.cond/CBZ/CBNZ: local only */
    ASSEMBLAIR_FIXUP_RV64_BRANCH13,    /* conditional branch: local only */
    ASSEMBLAIR_FIXUP_RV64_JAL21,       /* JAL: local or ELF R_RISCV_JAL */
    ASSEMBLAIR_FIXUP_S390X_PC16DBL, /* signed 16-bit halfword delta, byte field offset 2 */
    ASSEMBLAIR_FIXUP_S390X_PC32DBL, /* signed 32-bit halfword delta, byte field offset 2 */
    ASSEMBLAIR_FIXUP_E2K_PCREL28,      /* signed 28-bit in 8-byte units; bundle-relative */
    ASSEMBLAIR_FIXUP_X64_PLT32,        /* direct x64 call/jmp: local or ELF R_X86_64_PLT32 */
    ASSEMBLAIR_FIXUP_AARCH64_CALL26,   /* BL: local or ELF R_AARCH64_CALL26 */
} AssemblairTargetFixupKind;

/* Separate from the x64 typed statement's architectural 15-byte limit. */
enum { ASSEMBLAIR_TARGET_INSN_CAP = 64 };

typedef struct {
    AssemblairTargetFixupKind kind;
    unsigned field_offset; /* byte offset within instruction (0 for packed target fields) */
    int64_t addend;        /* byte addend, including x64 PC bias; 0 for AArch64/RV64/E2K */
    char symbol[ASSEMBLAIR_NAME_CAP];
} AssemblairTargetFixup;

#define ASSEMBLAIR_MAX_SECTION_SIZE (UINT64_C(16) * 1024u * 1024u)
#define ASSEMBLAIR_ELF_MAX_ALIGN UINT64_C(4096)

typedef enum {
    ASSEMBLAIR_SEC_TEXT = 0,
    ASSEMBLAIR_SEC_RODATA = 1,
    ASSEMBLAIR_SEC_DATA = 2,
    ASSEMBLAIR_SEC_BSS = 3,
    ASSEMBLAIR_SEC_COUNT = 4,
} AssemblairSectionKind;

typedef struct {
    char name[ASSEMBLAIR_NAME_CAP];
    uint64_t offset;
    unsigned line;
    AssemblairSectionKind section;
} AssemblairLabel;

typedef struct {
    char name[ASSEMBLAIR_NAME_CAP];
} AssemblairExtern;

typedef struct {
    AssemblairTargetFixupKind kind;
    uint64_t offset;     /* byte offset in .text where relocation applies */
    int64_t addend;      /* ELF RELA addend */
    size_t extern_index; /* index into AssemblairImage.externs */
} AssemblairReloc;

typedef struct {
    uint8_t *bytes;   /* NULL for .bss (SHT_NOBITS) or empty sections */
    uint64_t size;    /* byte size (logical size for .bss) */
    uint64_t align;   /* 0 = default, else power-of-two <= ASSEMBLAIR_ELF_MAX_ALIGN */
    bool present;     /* true if section was explicitly selected in source */
} AssemblairSectionData;

typedef struct {
    uint8_t *bytes;
    size_t size;
    AssemblairLabel *labels;
    size_t label_count;
    AssemblairExtern *externs;
    size_t extern_count;
    AssemblairReloc *relocs;
    size_t reloc_count;
    uint64_t text_align;
    AssemblairSectionData rodata;
    AssemblairSectionData data;
    AssemblairSectionData bss;
} AssemblairImage;

typedef struct {
    bool allow_externs;
    const char *const *extern_symbols;
    size_t extern_symbol_count;
    bool allow_sections;
    /* Optional inline-assembly dialect tag (AssemblairInlineDialect value).
     * When has_inline_dialect is true, source.c accepts both GAS and HolyC
     * comments/syntax directives seamlessly under that dialect's policy. */
    bool has_inline_dialect;
    int inline_dialect;
    bool accept_syntax_directives;
} AssemblairAssembleOptions;

bool assemblair_source_supports_dialect(AssemblairTarget target, int inline_dialect);

static inline bool assemblair_valid_label_name(const char *s) {
    if (!s) return false;
    const char *end = (const char *)memchr(s, 0, ASSEMBLAIR_NAME_CAP);
    if (!end || end == s) return false;
    unsigned char c0 = (unsigned char)s[0];
    bool head0 = (c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') ||
                 c0 == '_' || c0 == '.';
    if (!head0 || (end == s + 1 && c0 == '.')) return false;
    for (const char *p = s + 1; p < end; ++p) {
        unsigned char c = (unsigned char)*p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$';
        if (!ok) return false;
    }
    return true;
}

bool assemblair_target_assemble(AssemblairTarget target, const char *stmt,
                                uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP], unsigned *size,
                                AssemblairTargetFixup *fixup,
                                char *err, size_t err_cap);

bool assemblair_target_apply_fixup(uint8_t *insn_bytes, unsigned insn_size,
                                   uint64_t insn_off, uint64_t target_off,
                                   const AssemblairTargetFixup *fixup,
                                   char *err, size_t err_cap);

bool assemblair_target_external_reloc_supported(AssemblairTarget target,
                                                const AssemblairTargetFixup *fixup,
                                                unsigned insn_size,
                                                uint64_t insn_off,
                                                uint64_t *out_reloc_off,
                                                int64_t *out_addend,
                                                char *err, size_t err_cap);

bool assemblair_assemble_source_ex(AssemblairTarget target, const char *filename,
                                   const char *source, size_t source_len,
                                   const AssemblairAssembleOptions *opts,
                                   AssemblairImage *out,
                                   char *err, size_t err_cap);

bool assemblair_assemble_source(AssemblairTarget target, const char *filename,
                                const char *source, size_t source_len,
                                AssemblairImage *out,
                                char *err, size_t err_cap);

void assemblair_image_free(AssemblairImage *img);

#endif
