#include "elf_emit.h"
#include "../../c23/ias/ias_elf.h"
#include "../../c23/ias/ias_elf_wire.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t err_cap, const char *fmt, ...) {
    if (!err || !err_cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
}

static bool map_target(AssemblairTarget target, struct IasElfTarget *out_target,
                       uint64_t *out_text_align) {
    switch (target) {
    case ASSEMBLAIR_TARGET_ATT:
    case ASSEMBLAIR_TARGET_HOLYC:
        *out_target = (struct IasElfTarget){
            .machine = EM_X86_64,
            .osabi = ELFOSABI_NONE,
            .abi_version = 0,
            .flags = 0,
        };
        *out_text_align = 16;
        return true;
    case ASSEMBLAIR_TARGET_AARCH64:
        *out_target = (struct IasElfTarget){
            .machine = EM_AARCH64,
            .osabi = ELFOSABI_NONE,
            .abi_version = 0,
            .flags = 0,
        };
        *out_text_align = 4;
        return true;
    case ASSEMBLAIR_TARGET_RV64:
        *out_target = (struct IasElfTarget){
            .machine = EM_RISCV,
            .osabi = ELFOSABI_NONE,
            .abi_version = 0,
            .flags = EF_RISCV_FLOAT_ABI_DOUBLE,
        };
        *out_text_align = 4;
        return true;
    default:
        return false;
    }
}

static uint64_t fnv1a_hash(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static bool map_reloc_type(AssemblairTarget target, AssemblairTargetFixupKind kind,
                           uint32_t *out_elf_type, uint64_t *out_width,
                           uint64_t *out_align, bool *out_zero_addend) {
    switch (target) {
    case ASSEMBLAIR_TARGET_ATT:
    case ASSEMBLAIR_TARGET_HOLYC:
        if (kind == ASSEMBLAIR_FIXUP_X64_PLT32) {
            *out_elf_type = R_X86_64_PLT32;
            *out_width = 4;
            *out_align = 1;
            *out_zero_addend = false;
            return true;
        }
        return false;
    case ASSEMBLAIR_TARGET_AARCH64:
        if (kind == ASSEMBLAIR_FIXUP_AARCH64_BRANCH26) {
            *out_elf_type = R_AARCH64_JUMP26;
            *out_width = 4;
            *out_align = 4;
            *out_zero_addend = true;
            return true;
        }
        if (kind == ASSEMBLAIR_FIXUP_AARCH64_CALL26) {
            *out_elf_type = R_AARCH64_CALL26;
            *out_width = 4;
            *out_align = 4;
            *out_zero_addend = true;
            return true;
        }
        return false;
    case ASSEMBLAIR_TARGET_RV64:
        if (kind == ASSEMBLAIR_FIXUP_RV64_JAL21) {
            *out_elf_type = R_RISCV_JAL;
            *out_width = 4;
            *out_align = 4;
            *out_zero_addend = true;
            return true;
        }
        return false;
    default:
        return false;
    }
}

static bool is_valid_align(uint64_t a) {
    return a == 0 || (a <= ASSEMBLAIR_ELF_MAX_ALIGN && (a & (a - 1)) == 0);
}

static uint64_t section_size_for(const AssemblairImage *img, AssemblairSectionKind sec) {
    switch (sec) {
    case ASSEMBLAIR_SEC_TEXT: return (uint64_t)img->size;
    case ASSEMBLAIR_SEC_RODATA: return img->rodata.size;
    case ASSEMBLAIR_SEC_DATA: return img->data.size;
    case ASSEMBLAIR_SEC_BSS: return img->bss.size;
    default: return 0;
    }
}

static bool section_present_for(const AssemblairImage *img, AssemblairSectionKind sec) {
    switch (sec) {
    case ASSEMBLAIR_SEC_TEXT: return true;
    case ASSEMBLAIR_SEC_RODATA: return img->rodata.present;
    case ASSEMBLAIR_SEC_DATA: return img->data.present;
    case ASSEMBLAIR_SEC_BSS: return img->bss.present;
    default: return false;
    }
}

static bool validate_section_data(const char *file, const char *name,
                                  const AssemblairSectionData *sec,
                                  bool is_nobits, char *err, size_t err_cap) {
    if (is_nobits && sec->bytes != NULL) {
        set_err(err, err_cap, "%s: internal error: %s section must not have materialized bytes",
                file, name);
        return false;
    }
    if (!sec->present) {
        if (sec->size != 0 || sec->bytes != NULL || sec->align != 0) {
            set_err(err, err_cap, "%s: internal error: absent %s section has non-zero metadata",
                    file, name);
            return false;
        }
        return true;
    }
    if (sec->size > ASSEMBLAIR_MAX_SECTION_SIZE) {
        set_err(err, err_cap, "%s: %s section exceeds maximum size", file, name);
        return false;
    }
    if (!is_nobits && sec->size > 0 && sec->bytes == NULL) {
        set_err(err, err_cap, "%s: internal error: null %s section bytes", file, name);
        return false;
    }
    if (!is_valid_align(sec->align)) {
        set_err(err, err_cap, "%s: invalid alignment for %s section", file, name);
        return false;
    }
    return true;
}

static bool validate_internal(AssemblairTarget target, const char *filename,
                              const AssemblairImage *img,
                              const char *export_symbol,
                              struct IasElfTarget *out_target,
                              uint64_t *out_text_align,
                              char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    const char *file = (filename && filename[0]) ? filename : "<input>";

    if (!map_target(target, out_target, out_text_align)) {
        set_err(err, err_cap, "%s: invalid target", file);
        return false;
    }
    if (!img) {
        set_err(err, err_cap, "%s: internal error: null image", file);
        return false;
    }
    if (img->size > 0 && !img->bytes) {
        set_err(err, err_cap, "%s: internal error: null image bytes", file);
        return false;
    }
    if ((uint64_t)img->size > ASSEMBLAIR_MAX_SECTION_SIZE) {
        set_err(err, err_cap, "%s: .text section exceeds maximum size", file);
        return false;
    }
    if (!is_valid_align(img->text_align)) {
        set_err(err, err_cap, "%s: invalid alignment for .text section", file);
        return false;
    }
    if (!validate_section_data(file, ".rodata", &img->rodata, false, err, err_cap) ||
        !validate_section_data(file, ".data", &img->data, false, err, err_cap) ||
        !validate_section_data(file, ".bss", &img->bss, true, err, err_cap)) {
        return false;
    }
    if (img->label_count > 0 && !img->labels) {
        set_err(err, err_cap, "%s: internal error: null image labels", file);
        return false;
    }
    if (img->extern_count > 0 && !img->externs) {
        set_err(err, err_cap, "%s: internal error: null image external symbols", file);
        return false;
    }
    if (img->reloc_count > 0 && !img->relocs) {
        set_err(err, err_cap, "%s: internal error: null image relocations", file);
        return false;
    }
    if (img->extern_count > SIZE_MAX - img->label_count) {
        set_err(err, err_cap, "%s: too many symbols", file);
        return false;
    }
    size_t total_syms = img->label_count + img->extern_count;
    if (total_syms == SIZE_MAX || total_syms >= UINT32_MAX) {
        set_err(err, err_cap, "%s: too many symbols", file);
        return false;
    }

    if (export_symbol != NULL && !assemblair_valid_label_name(export_symbol)) {
        set_err(err, err_cap, "%s: invalid exported symbol '%s'", file, export_symbol);
        return false;
    }

    /* Validate labels and externs (name, bounds, uniqueness across both) in O(n). */
    size_t *slots = NULL;
    size_t cap = 0;
    if (total_syms > 0) {
        cap = 16;
        while (cap / 2 < total_syms) {
            if (cap > SIZE_MAX / 2) {
                set_err(err, err_cap, "%s: too many symbols", file);
                return false;
            }
            cap *= 2;
        }
        if (cap > SIZE_MAX / sizeof(size_t)) {
            set_err(err, err_cap, "%s: out of memory", file);
            return false;
        }
        slots = (size_t *)calloc(cap, sizeof(size_t));
        if (!slots) {
            set_err(err, err_cap, "%s: out of memory", file);
            return false;
        }
    }

    size_t mask = cap ? (cap - 1) : 0;
    bool found_export = (export_symbol == NULL);
    for (size_t i = 0; i < img->label_count; ++i) {
        const AssemblairLabel *lbl = &img->labels[i];
        if (!assemblair_valid_label_name(lbl->name)) {
            free(slots);
            set_err(err, err_cap, "%s: invalid label name", file);
            return false;
        }
        if ((unsigned)lbl->section >= (unsigned)ASSEMBLAIR_SEC_COUNT) {
            free(slots);
            set_err(err, err_cap, "%s: label '%s' has invalid section", file, lbl->name);
            return false;
        }
        if (lbl->section != ASSEMBLAIR_SEC_TEXT && !section_present_for(img, lbl->section)) {
            free(slots);
            set_err(err, err_cap, "%s: label '%s' references absent section", file, lbl->name);
            return false;
        }
        if (lbl->offset > section_size_for(img, lbl->section)) {
            free(slots);
            set_err(err, err_cap, "%s: label '%s' offset out of bounds", file, lbl->name);
            return false;
        }
        size_t idx = (size_t)(fnv1a_hash(lbl->name) & mask);
        while (slots[idx] != 0) {
            size_t prev_idx = slots[idx] - 1;
            if (strcmp(img->labels[prev_idx].name, lbl->name) == 0) {
                free(slots);
                set_err(err, err_cap, "%s: duplicate label '%s'", file, lbl->name);
                return false;
            }
            idx = (idx + 1) & mask;
        }
        slots[idx] = i + 1;

        if (!found_export && strcmp(lbl->name, export_symbol) == 0) {
            found_export = true;
        }
    }
    for (size_t i = 0; i < img->extern_count; ++i) {
        const AssemblairExtern *ext = &img->externs[i];
        if (!assemblair_valid_label_name(ext->name)) {
            free(slots);
            set_err(err, err_cap, "%s: invalid external symbol name", file);
            return false;
        }
        size_t idx = (size_t)(fnv1a_hash(ext->name) & mask);
        while (slots[idx] != 0) {
            size_t prev_sym = slots[idx] - 1;
            const char *prev_name = (prev_sym < img->label_count)
                ? img->labels[prev_sym].name
                : img->externs[prev_sym - img->label_count].name;
            if (strcmp(prev_name, ext->name) == 0) {
                free(slots);
                if (prev_sym < img->label_count) {
                    set_err(err, err_cap,
                            "%s: external symbol '%s' conflicts with local label",
                            file, ext->name);
                } else {
                    set_err(err, err_cap, "%s: duplicate external symbol '%s'",
                            file, ext->name);
                }
                return false;
            }
            idx = (idx + 1) & mask;
        }
        slots[idx] = img->label_count + i + 1;
    }
    free(slots);

    if (!found_export) {
        set_err(err, err_cap, "%s: exported symbol '%s' is not defined",
                file, export_symbol);
        return false;
    }

    for (size_t i = 0; i < img->reloc_count; ++i) {
        const AssemblairReloc *r = &img->relocs[i];
        if (r->extern_index >= img->extern_count) {
            set_err(err, err_cap, "%s: internal error: relocation symbol index out of range", file);
            return false;
        }
        uint32_t elf_type = 0;
        uint64_t width = 0;
        uint64_t align = 1;
        bool zero_addend = false;
        if (!map_reloc_type(target, r->kind, &elf_type, &width, &align, &zero_addend)) {
            set_err(err, err_cap, "%s: unsupported external relocation kind for target", file);
            return false;
        }
        if (zero_addend && r->addend != 0) {
            set_err(err, err_cap, "%s: non-zero relocation addend unsupported for target", file);
            return false;
        }
        if (r->offset > (uint64_t)img->size || width > (uint64_t)img->size - r->offset) {
            set_err(err, err_cap, "%s: relocation offset out of bounds", file);
            return false;
        }
        if (align > 1 && (r->offset % align) != 0) {
            set_err(err, err_cap, "%s: misaligned relocation offset", file);
            return false;
        }
    }
    return true;
}

bool assemblair_elf_validate(AssemblairTarget target, const char *filename,
                             const AssemblairImage *img,
                             const char *export_symbol,
                             char *err, size_t err_cap) {
    struct IasElfTarget elf_target = {0};
    uint64_t text_align = 0;
    return validate_internal(target, filename, img, export_symbol,
                             &elf_target, &text_align, err, err_cap);
}

bool assemblair_elf_write(AssemblairTarget target, const char *filename,
                          const AssemblairImage *img,
                          const char *export_symbol,
                          FILE *out, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    const char *file = (filename && filename[0]) ? filename : "<input>";

    if (!out) {
        set_err(err, err_cap, "%s: internal error: null output stream", file);
        return false;
    }

    struct IasElfTarget elf_target = {0};
    uint64_t text_align = 0;
    if (!validate_internal(target, filename, img, export_symbol,
                           &elf_target, &text_align, err, err_cap)) {
        return false;
    }

    int32_t sec_to_elf_idx[ASSEMBLAIR_SEC_COUNT];
    for (int i = 0; i < (int)ASSEMBLAIR_SEC_COUNT; ++i) {
        sec_to_elf_idx[i] = -1;
    }

    struct IasElfSection secs[5];
    size_t sec_count = 0;
    sec_to_elf_idx[ASSEMBLAIR_SEC_TEXT] = (int32_t)sec_count;
    secs[sec_count++] = (struct IasElfSection){
        .name = ".text",
        .type = SHT_PROGBITS,
        .flags = SHF_ALLOC | SHF_EXECINSTR,
        .align = (img->text_align > text_align) ? img->text_align : text_align,
        .entsize = 0,
        .data = img->bytes,
        .size = (uint64_t)img->size,
    };
    if (img->rodata.present) {
        sec_to_elf_idx[ASSEMBLAIR_SEC_RODATA] = (int32_t)sec_count;
        secs[sec_count++] = (struct IasElfSection){
            .name = ".rodata",
            .type = SHT_PROGBITS,
            .flags = SHF_ALLOC,
            .align = img->rodata.align ? img->rodata.align : 1,
            .entsize = 0,
            .data = img->rodata.bytes,
            .size = img->rodata.size,
        };
    }
    if (img->data.present) {
        sec_to_elf_idx[ASSEMBLAIR_SEC_DATA] = (int32_t)sec_count;
        secs[sec_count++] = (struct IasElfSection){
            .name = ".data",
            .type = SHT_PROGBITS,
            .flags = SHF_ALLOC | SHF_WRITE,
            .align = img->data.align ? img->data.align : 1,
            .entsize = 0,
            .data = img->data.bytes,
            .size = img->data.size,
        };
    }
    if (img->bss.present) {
        sec_to_elf_idx[ASSEMBLAIR_SEC_BSS] = (int32_t)sec_count;
        secs[sec_count++] = (struct IasElfSection){
            .name = ".bss",
            .type = SHT_NOBITS,
            .flags = SHF_ALLOC | SHF_WRITE,
            .align = img->bss.align ? img->bss.align : 1,
            .entsize = 0,
            .data = NULL,
            .size = img->bss.size,
        };
    }
    secs[sec_count++] = (struct IasElfSection){
        .name = ".note.GNU-stack",
        .type = SHT_PROGBITS,
        .flags = 0,
        .align = 1,
        .entsize = 0,
        .data = NULL,
        .size = 0,
    };

    size_t total_syms = img->label_count + img->extern_count;
    struct IasElfSymbol *syms = NULL;
    if (total_syms > 0) {
        if (total_syms > SIZE_MAX / sizeof(struct IasElfSymbol)) {
            set_err(err, err_cap, "%s: out of memory", file);
            return false;
        }
        syms = (struct IasElfSymbol *)calloc(total_syms, sizeof(struct IasElfSymbol));
        if (!syms) {
            set_err(err, err_cap, "%s: out of memory", file);
            return false;
        }
        for (size_t i = 0; i < img->label_count; ++i) {
            const AssemblairLabel *lbl = &img->labels[i];
            bool is_export = (export_symbol != NULL &&
                              strcmp(lbl->name, export_symbol) == 0);
            syms[i] = (struct IasElfSymbol){
                .name = lbl->name,
                .section = sec_to_elf_idx[lbl->section],
                .bind = is_export ? STB_GLOBAL : STB_LOCAL,
                .type = is_export
                    ? (lbl->section == ASSEMBLAIR_SEC_TEXT ? STT_FUNC : STT_OBJECT)
                    : STT_NOTYPE,
                .visibility = STV_DEFAULT,
                .value = lbl->offset,
                .size = 0,
            };
        }
        for (size_t i = 0; i < img->extern_count; ++i) {
            const AssemblairExtern *ext = &img->externs[i];
            syms[img->label_count + i] = (struct IasElfSymbol){
                .name = ext->name,
                .section = IAS_ELF_UNDEF,
                .bind = STB_GLOBAL,
                .type = STT_NOTYPE,
                .visibility = STV_DEFAULT,
                .value = 0,
                .size = 0,
            };
        }
    }

    struct IasElfReloc *rels = NULL;
    if (img->reloc_count > 0) {
        if (img->reloc_count > SIZE_MAX / sizeof(struct IasElfReloc)) {
            free(syms);
            set_err(err, err_cap, "%s: out of memory", file);
            return false;
        }
        rels = (struct IasElfReloc *)calloc(img->reloc_count, sizeof(struct IasElfReloc));
        if (!rels) {
            free(syms);
            set_err(err, err_cap, "%s: out of memory", file);
            return false;
        }
        for (size_t i = 0; i < img->reloc_count; ++i) {
            const AssemblairReloc *r = &img->relocs[i];
            uint32_t elf_type = 0;
            uint64_t width = 0;
            uint64_t align = 1;
            bool zero_addend = false;
            if (!map_reloc_type(target, r->kind, &elf_type, &width, &align, &zero_addend)) {
                free(rels);
                free(syms);
                set_err(err, err_cap, "%s: unsupported external relocation kind for target", file);
                return false;
            }
            rels[i] = (struct IasElfReloc){
                .section = 0,
                .symbol = (uint32_t)(img->label_count + r->extern_index),
                .type = elf_type,
                .offset = r->offset,
                .addend = r->addend,
            };
        }
    }

    char ias_err[256] = {0};
    int rc = ias_elf_write_ex(out, &elf_target, secs, sec_count, syms, total_syms,
                              rels, img->reloc_count, ias_err, sizeof ias_err);
    free(rels);
    free(syms);
    if (rc != 0) {
        set_err(err, err_cap, "%s: ELF emission failed: %s",
                file, ias_err[0] ? ias_err : "unknown error");
        return false;
    }
    return true;
}
