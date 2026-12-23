#include "elf_emit.h"
#include "../../c23/ias/ias_elf.h"
#include "../../c23/ias/ias_elf_wire.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Not part of the production whitelist: exercise rejection of familiar
 * wire relocation values even when the host has no <elf.h>. */
enum {
    R_AARCH64_CONDBR19 = 280,
    R_RISCV_BRANCH = 16, R_RISCV_CALL = 18, R_RISCV_CALL_PLT = 19
};

static const char *g_tmpdir = NULL;
static unsigned g_tmp_seq = 0;

static void fail(const char *msg, int line) {
    fprintf(stderr, "FAIL (line %d): %s\n", line, msg);
    exit(1);
}

#define CHECK(cond) do { if (!(cond)) fail(#cond, __LINE__); } while (0)

static FILE *open_scratch(char *path_out, size_t path_cap) {
    int n = snprintf(path_out, path_cap, "%s/assemblair_test_elf_unit_%u.o",
                     g_tmpdir, ++g_tmp_seq);
    CHECK(n > 0 && (size_t)n < path_cap);
    FILE *fp = fopen(path_out, "wb+");
    CHECK(fp != NULL);
    return fp;
}

static uint8_t *slurp_and_remove(FILE *fp, const char *path, size_t *out_len) {
    CHECK(fflush(fp) == 0);
    CHECK(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    CHECK(sz >= 0);
    CHECK(fseek(fp, 0, SEEK_SET) == 0);
    uint8_t *buf = NULL;
    if (sz > 0) {
        buf = (uint8_t *)malloc((size_t)sz);
        CHECK(buf != NULL);
        CHECK(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    }
    CHECK(fclose(fp) == 0);
    remove(path);
    *out_len = (size_t)sz;
    return buf;
}

static long file_size_and_remove(FILE *fp, const char *path) {
    CHECK(fflush(fp) == 0);
    CHECK(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    CHECK(fclose(fp) == 0);
    remove(path);
    return sz;
}

static uint16_t read_u16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void check_ehdr(const uint8_t *buf, size_t len, uint16_t machine, uint32_t flags) {
    CHECK(len >= 64);
    CHECK(buf[0] == 0x7f && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F');
    CHECK(buf[EI_CLASS] == ELFCLASS64);
    CHECK(buf[EI_DATA] == ELFDATA2LSB);
    CHECK(buf[EI_VERSION] == EV_CURRENT);
    CHECK(buf[EI_OSABI] == ELFOSABI_NONE);
    CHECK(buf[EI_ABIVERSION] == 0);
    CHECK(read_u16le(buf + 16) == ET_REL);
    CHECK(read_u16le(buf + 18) == machine);
    CHECK(read_u32le(buf + 20) == EV_CURRENT);
    CHECK(read_u32le(buf + 48) == flags);
}

static void test_ias_elf_write_ex_targets(void) {
    static const uint8_t x64_code[] = { 0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3 };
    static const uint8_t a64_code[] = { 0x40, 0x05, 0x80, 0xd2, 0xc0, 0x03, 0x5f, 0xd6 };
    static const uint8_t rv64_code[] = { 0x13, 0x05, 0xa0, 0x02, 0x67, 0x80, 0x00, 0x00 };

    const struct {
        struct IasElfTarget target;
        const uint8_t *code;
        size_t code_len;
        uint64_t align;
    } cases[] = {
        { { EM_X86_64, ELFOSABI_NONE, 0, 0 }, x64_code, sizeof x64_code, 16 },
        { { EM_AARCH64, ELFOSABI_NONE, 0, 0 }, a64_code, sizeof a64_code, 4 },
        { { EM_RISCV, ELFOSABI_NONE, 0, EF_RISCV_FLOAT_ABI_DOUBLE }, rv64_code, sizeof rv64_code, 4 },
    };

    char path[512];
    char err[256];

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct IasElfSection secs[2] = {
            { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, cases[i].align, 0,
              cases[i].code, cases[i].code_len },
            { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
        };
        struct IasElfSymbol sym = {
            .name = "fn",
            .section = 0,
            .bind = STB_GLOBAL,
            .type = STT_FUNC,
            .visibility = STV_DEFAULT,
            .value = 0,
            .size = 0,
        };
        FILE *fp = open_scratch(path, sizeof path);
        err[0] = '\0';
        int rc = ias_elf_write_ex(fp, &cases[i].target, secs, 2, &sym, 1,
                                  NULL, 0, err, sizeof err);
        CHECK(rc == 0);
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, cases[i].target.machine, cases[i].target.flags);
        free(buf);
    }

    /* Byte-for-byte identity between ias_elf_write and ias_elf_write_ex for x86-64. */
    struct IasElfSection secs[2] = {
        { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 16, 0, x64_code, sizeof x64_code },
        { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
    };
    struct IasElfSymbol sym = { "fn", 0, STB_GLOBAL, STT_FUNC, STV_DEFAULT, 0, 0 };
    struct IasElfTarget x64_target = { EM_X86_64, ELFOSABI_NONE, 0, 0 };

    FILE *f1 = open_scratch(path, sizeof path);
    CHECK(ias_elf_write(f1, secs, 2, &sym, 1, NULL, 0, err, sizeof err) == 0);
    size_t len1 = 0;
    uint8_t *buf1 = slurp_and_remove(f1, path, &len1);

    FILE *f2 = open_scratch(path, sizeof path);
    CHECK(ias_elf_write_ex(f2, &x64_target, secs, 2, &sym, 1, NULL, 0, err, sizeof err) == 0);
    size_t len2 = 0;
    uint8_t *buf2 = slurp_and_remove(f2, path, &len2);

    CHECK(len1 == len2);
    CHECK(memcmp(buf1, buf2, len1) == 0);
    free(buf1);
    free(buf2);

    /* Valid relocations on EM_X86_64 (and byte-for-byte identity with ias_elf_write). */
    {
        static const uint8_t call_code[] = { 0xe8, 0x00, 0x00, 0x00, 0x00, 0xc3 };
        struct IasElfSection rsecs[2] = {
            { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 16, 0, call_code, sizeof call_code },
            { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
        };
        struct IasElfSymbol rsyms[2] = {
            { "fn", 0, STB_GLOBAL, STT_FUNC, STV_DEFAULT, 0, 0 },
            { "ext", IAS_ELF_UNDEF, STB_GLOBAL, STT_NOTYPE, STV_DEFAULT, 0, 0 },
        };
        struct IasElfReloc rrel = { 0, 1, R_X86_64_PLT32, 1, -4, 0};

        FILE *ra = open_scratch(path, sizeof path);
        CHECK(ias_elf_write(ra, rsecs, 2, rsyms, 2, &rrel, 1, err, sizeof err) == 0);
        size_t lena = 0;
        uint8_t *bufa = slurp_and_remove(ra, path, &lena);

        FILE *rb = open_scratch(path, sizeof path);
        CHECK(ias_elf_write_ex(rb, &x64_target, rsecs, 2, rsyms, 2, &rrel, 1, err, sizeof err) == 0);
        size_t lenb = 0;
        uint8_t *bufb = slurp_and_remove(rb, path, &lenb);

        CHECK(lena == lenb);
        CHECK(memcmp(bufa, bufb, lena) == 0);
        check_ehdr(bufb, lenb, EM_X86_64, 0);
        free(bufa);
        free(bufb);
    }

    /* Valid relocations on EM_AARCH64 (R_AARCH64_CALL26 and R_AARCH64_JUMP26). */
    {
        static const uint8_t a64_rel_code[] = {
            0x00, 0x00, 0x00, 0x94,
            0x00, 0x00, 0x00, 0x14,
        };
        struct IasElfSection rsecs[2] = {
            { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 4, 0, a64_rel_code, sizeof a64_rel_code },
            { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
        };
        struct IasElfSymbol rsyms[2] = {
            { "fn", 0, STB_GLOBAL, STT_FUNC, STV_DEFAULT, 0, 0 },
            { "ext", IAS_ELF_UNDEF, STB_GLOBAL, STT_NOTYPE, STV_DEFAULT, 0, 0 },
        };
        struct IasElfReloc rrels[2] = {
            { 0, 1, R_AARCH64_CALL26, 0, 0, 0},
            { 0, 1, R_AARCH64_JUMP26, 4, 0, 0},
        };
        struct IasElfTarget a64_target = { EM_AARCH64, ELFOSABI_NONE, 0, 0 };
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(ias_elf_write_ex(fp, &a64_target, rsecs, 2, rsyms, 2, rrels, 2, err, sizeof err) == 0);
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_AARCH64, 0);
        free(buf);
    }

    /* Valid relocation on EM_RISCV (R_RISCV_JAL). */
    {
        static const uint8_t rv_rel_code[] = { 0xef, 0x00, 0x00, 0x00 };
        struct IasElfSection rsecs[2] = {
            { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 4, 0, rv_rel_code, sizeof rv_rel_code },
            { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
        };
        struct IasElfSymbol rsyms[2] = {
            { "fn", 0, STB_GLOBAL, STT_FUNC, STV_DEFAULT, 0, 0 },
            { "ext", IAS_ELF_UNDEF, STB_GLOBAL, STT_NOTYPE, STV_DEFAULT, 0, 0 },
        };
        struct IasElfReloc rrel = { 0, 1, R_RISCV_JAL, 0, 0, 0};
        struct IasElfTarget rv_target = { EM_RISCV, ELFOSABI_NONE, 0, EF_RISCV_FLOAT_ABI_DOUBLE };
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(ias_elf_write_ex(fp, &rv_target, rsecs, 2, rsyms, 2, &rrel, 1, err, sizeof err) == 0);
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_RISCV, EF_RISCV_FLOAT_ABI_DOUBLE);
        free(buf);
    }

    /* Multi-section AMD64 byte-for-byte identity between ias_elf_write and ias_elf_write_ex. */
    {
        static const uint8_t call_code[] = { 0xe8, 0x00, 0x00, 0x00, 0x00, 0xc3 };
        static const uint8_t ro_data[] = { 0x2a, 0x00, 0x00, 0x00 };
        static const uint8_t rw_data[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
        struct IasElfSection msecs[5] = {
            { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 32, 0, call_code, sizeof call_code },
            { ".rodata", SHT_PROGBITS, SHF_ALLOC, 8, 0, ro_data, sizeof ro_data },
            { ".data", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, 16, 0, rw_data, sizeof rw_data },
            { ".bss", SHT_NOBITS, SHF_ALLOC | SHF_WRITE, 64, 0, NULL, 128 },
            { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
        };
        struct IasElfSymbol msyms[6] = {
            { "local_lbl", 0, STB_LOCAL, STT_NOTYPE, STV_DEFAULT, 0, 0 },
            { "fn", 0, STB_GLOBAL, STT_FUNC, STV_DEFAULT, 0, 0 },
            { "ro_sym", 1, STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 0, 0 },
            { "rw_sym", 2, STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 4, 0 },
            { "bss_sym", 3, STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 64, 0 },
            { "ext", IAS_ELF_UNDEF, STB_GLOBAL, STT_NOTYPE, STV_DEFAULT, 0, 0 },
        };
        struct IasElfReloc mrel = { 0, 5, R_X86_64_PLT32, 1, -4, 0};

        FILE *ma = open_scratch(path, sizeof path);
        CHECK(ias_elf_write(ma, msecs, 5, msyms, 6, &mrel, 1, err, sizeof err) == 0);
        size_t lena = 0;
        uint8_t *bufa = slurp_and_remove(ma, path, &lena);

        FILE *mb = open_scratch(path, sizeof path);
        CHECK(ias_elf_write_ex(mb, &x64_target, msecs, 5, msyms, 6, &mrel, 1, err, sizeof err) == 0);
        size_t lenb = 0;
        uint8_t *bufb = slurp_and_remove(mb, path, &lenb);

        CHECK(lena == lenb);
        CHECK(memcmp(bufa, bufb, lena) == 0);
        check_ehdr(bufb, lenb, EM_X86_64, 0);
        free(bufa);
        free(bufb);
    }
}

static void test_ias_elf_write_ex_rejects(void) {
    static const uint8_t code[] = { 0x00, 0x00, 0x00, 0x00 };
    struct IasElfSection secs[2] = {
        { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 4, 0, code, sizeof code },
        { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
    };
    struct IasElfSymbol sym = { "fn", 0, STB_GLOBAL, STT_FUNC, STV_DEFAULT, 0, 0 };
    struct IasElfReloc rel = { 0, 0, 1, 0, 0, 0};

    char path[512];
    char err[256];

    /* target == NULL */
    {
        FILE *fp = open_scratch(path, sizeof path);
        err[0] = '\0';
        CHECK(ias_elf_write_ex(fp, NULL, secs, 2, &sym, 1, NULL, 0, err, sizeof err) != 0);
        CHECK(err[0] != '\0');
        CHECK(file_size_and_remove(fp, path) == 0);
    }

    const struct IasElfTarget bad_targets[] = {
        { 999, ELFOSABI_NONE, 0, 0 },                   /* invalid machine */
        { EM_X86_64, 3, 0, 0 },                         /* non-zero osabi */
        { EM_X86_64, ELFOSABI_NONE, 1, 0 },             /* non-zero abi_version */
        { EM_X86_64, ELFOSABI_NONE, 0, 1 },             /* non-zero flags for x64 */
        { EM_AARCH64, ELFOSABI_NONE, 0, 1 },            /* non-zero flags for aarch64 */
        { EM_RISCV, ELFOSABI_NONE, 0, 0x80000000u },    /* reserved flags for riscv */
    };
    for (size_t i = 0; i < sizeof(bad_targets) / sizeof(bad_targets[0]); ++i) {
        FILE *fp = open_scratch(path, sizeof path);
        err[0] = '\0';
        CHECK(ias_elf_write_ex(fp, &bad_targets[i], secs, 2, &sym, 1,
                               NULL, 0, err, sizeof err) != 0);
        CHECK(err[0] != '\0');
        CHECK(file_size_and_remove(fp, path) == 0);
    }

    /* Unsupported relocation types, misaligned offsets, and OOB offsets on AArch64 and RV64. */
    {
        static const uint8_t code8[8] = { 0 };
        struct IasElfSection secs8[2] = {
            { ".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 4, 0, code8, sizeof code8 },
            { ".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0 },
        };
        struct IasElfTarget a64_target = { EM_AARCH64, ELFOSABI_NONE, 0, 0 };
        struct IasElfTarget rv_target = { EM_RISCV, ELFOSABI_NONE, 0, EF_RISCV_FLOAT_ABI_DOUBLE };

        const uint32_t bad_a64_types[] = { 1, R_AARCH64_CONDBR19 };
        for (size_t i = 0; i < sizeof(bad_a64_types) / sizeof(bad_a64_types[0]); ++i) {
            struct IasElfReloc r = { 0, 0, bad_a64_types[i], 0, 0, 0};
            FILE *fp = open_scratch(path, sizeof path);
            err[0] = '\0';
            CHECK(ias_elf_write_ex(fp, &a64_target, secs8, 2, &sym, 1, &r, 1, err, sizeof err) != 0);
            CHECK(err[0] != '\0');
            CHECK(file_size_and_remove(fp, path) == 0);
        }

        const uint32_t bad_rv_types[] = { 1, R_RISCV_BRANCH, R_RISCV_CALL, R_RISCV_CALL_PLT };
        for (size_t i = 0; i < sizeof(bad_rv_types) / sizeof(bad_rv_types[0]); ++i) {
            struct IasElfReloc r = { 0, 0, bad_rv_types[i], 0, 0, 0};
            FILE *fp = open_scratch(path, sizeof path);
            err[0] = '\0';
            CHECK(ias_elf_write_ex(fp, &rv_target, secs8, 2, &sym, 1, &r, 1, err, sizeof err) != 0);
            CHECK(err[0] != '\0');
            CHECK(file_size_and_remove(fp, path) == 0);
        }

        /* Misaligned offset (2) on AArch64 and non-RVC RV64 */
        {
            struct IasElfReloc ra = { 0, 0, R_AARCH64_JUMP26, 2, 0, 0};
            FILE *fp = open_scratch(path, sizeof path);
            err[0] = '\0';
            CHECK(ias_elf_write_ex(fp, &a64_target, secs8, 2, &sym, 1, &ra, 1, err, sizeof err) != 0);
            CHECK(err[0] != '\0');
            CHECK(file_size_and_remove(fp, path) == 0);

            struct IasElfReloc rr = { 0, 0, R_RISCV_JAL, 2, 0, 0};
            fp = open_scratch(path, sizeof path);
            err[0] = '\0';
            CHECK(ias_elf_write_ex(fp, &rv_target, secs8, 2, &sym, 1, &rr, 1, err, sizeof err) != 0);
            CHECK(err[0] != '\0');
            CHECK(file_size_and_remove(fp, path) == 0);
        }

        /* Out-of-bounds offsets on AArch64 and RV64 */
        {
            struct IasElfReloc ra = { 0, 0, R_AARCH64_CALL26, 8, 0, 0};
            FILE *fp = open_scratch(path, sizeof path);
            err[0] = '\0';
            CHECK(ias_elf_write_ex(fp, &a64_target, secs8, 2, &sym, 1, &ra, 1, err, sizeof err) != 0);
            CHECK(err[0] != '\0');
            CHECK(file_size_and_remove(fp, path) == 0);

            struct IasElfReloc rr = { 0, 0, R_RISCV_JAL, 8, 0, 0};
            fp = open_scratch(path, sizeof path);
            err[0] = '\0';
            CHECK(ias_elf_write_ex(fp, &rv_target, secs8, 2, &sym, 1, &rr, 1, err, sizeof err) != 0);
            CHECK(err[0] != '\0');
            CHECK(file_size_and_remove(fp, path) == 0);
        }
    }
}

static void test_assemblair_elf_valid(void) {
    char path[512];
    char err[256];

    /* 1. Empty image (0 bytes, 0 labels). */
    {
        AssemblairImage img = { 0 };
        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_ATT, "empty.s", &img, NULL,
                                      err, sizeof err));
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_ATT, "empty.s", &img, NULL,
                                   fp, err, sizeof err));
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_X86_64, 0);
        free(buf);
    }

    /* 2. Local labels only. */
    {
        uint8_t bytes[] = { 0x90, 0xc3 };
        AssemblairLabel labels[] = {
            { "helper", 0, 1 },
            { "done", 1, 2 },
        };
        AssemblairImage img = { bytes, sizeof bytes, labels, 2 };
        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_HOLYC, "local.hc", &img, NULL,
                                      err, sizeof err));
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_HOLYC, "local.hc", &img, NULL,
                                   fp, err, sizeof err));
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_X86_64, 0);
        free(buf);
    }

    /* 3. Exported function at offset 0. */
    {
        uint8_t bytes[] = { 0xc0, 0x03, 0x5f, 0xd6 };
        AssemblairLabel labels[] = {
            { "entry", 0, 1 },
        };
        AssemblairImage img = { bytes, sizeof bytes, labels, 1 };
        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_AARCH64, "a64.s", &img, "entry",
                                      err, sizeof err));
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_AARCH64, "a64.s", &img, "entry",
                                   fp, err, sizeof err));
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_AARCH64, 0);
        free(buf);
    }

    /* 4. Exported function at non-zero offset + multiple labels at same offset. */
    {
        uint8_t bytes[] = { 0x67, 0x80, 0x00, 0x00, 0x67, 0x80, 0x00, 0x00 };
        AssemblairLabel labels[] = {
            { "helper", 0, 1 },
            { "entry", 4, 2 },
            { "alias", 4, 2 },
        };
        AssemblairImage img = { bytes, sizeof bytes, labels, 3 };
        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_RV64, "rv64.s", &img, "entry",
                                      err, sizeof err));
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_RV64, "rv64.s", &img, "entry",
                                   fp, err, sizeof err));
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_RISCV, EF_RISCV_FLOAT_ABI_DOUBLE);
        free(buf);
    }

    /* 5. Valid externs + relocs on all targets. */
    {
        uint8_t x64_bytes[] = { 0xe8, 0x00, 0x00, 0x00, 0x00, 0xc3 };
        AssemblairLabel lbls[] = { { "entry", 0, 1 } };
        AssemblairExtern exts[] = { { "ext_fn" } };
        AssemblairReloc rels[] = { { ASSEMBLAIR_FIXUP_X64_PLT32, 1, -4, 0 } };
        AssemblairImage img = { x64_bytes, sizeof x64_bytes, lbls, 1, exts, 1, rels, 1 };
        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_ATT, "ext_x64.s", &img, "entry", err, sizeof err));
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_ATT, "ext_x64.s", &img, "entry", fp, err, sizeof err));
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_X86_64, 0);
        free(buf);

        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_HOLYC, "ext_hc.hc", &img, "entry", err, sizeof err));
        fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_HOLYC, "ext_hc.hc", &img, "entry", fp, err, sizeof err));
        buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_X86_64, 0);
        free(buf);
    }
    {
        uint8_t a64_bytes[] = { 0x00, 0x00, 0x00, 0x94, 0x00, 0x00, 0x00, 0x14 };
        AssemblairLabel lbls[] = { { "entry", 0, 1 } };
        AssemblairExtern exts[] = { { "ext_a" }, { "ext_b" } };
        AssemblairReloc rels[] = {
            { ASSEMBLAIR_FIXUP_AARCH64_CALL26, 0, 0, 0 },
            { ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, 4, 0, 1 },
        };
        AssemblairImage img = { a64_bytes, sizeof a64_bytes, lbls, 1, exts, 2, rels, 2 };
        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_AARCH64, "ext_a64.s", &img, "entry", err, sizeof err));
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_AARCH64, "ext_a64.s", &img, "entry", fp, err, sizeof err));
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_AARCH64, 0);
        free(buf);
    }
    {
        uint8_t rv_bytes[] = { 0xef, 0x00, 0x00, 0x00 };
        AssemblairLabel lbls[] = { { "entry", 0, 1 } };
        AssemblairExtern exts[] = { { "ext_rv" } };
        AssemblairReloc rels[] = { { ASSEMBLAIR_FIXUP_RV64_JAL21, 0, 0, 0 } };
        AssemblairImage img = { rv_bytes, sizeof rv_bytes, lbls, 1, exts, 1, rels, 1 };
        CHECK(assemblair_elf_validate(ASSEMBLAIR_TARGET_RV64, "ext_rv.s", &img, "entry", err, sizeof err));
        FILE *fp = open_scratch(path, sizeof path);
        CHECK(assemblair_elf_write(ASSEMBLAIR_TARGET_RV64, "ext_rv.s", &img, "entry", fp, err, sizeof err));
        size_t len = 0;
        uint8_t *buf = slurp_and_remove(fp, path, &len);
        check_ehdr(buf, len, EM_RISCV, EF_RISCV_FLOAT_ABI_DOUBLE);
        free(buf);
    }
}

static void expect_invalid(AssemblairTarget target, const char *file,
                           const AssemblairImage *img, const char *export_sym) {
    char err[256] = { 0 };
    CHECK(!assemblair_elf_validate(target, file, img, export_sym, err, sizeof err));
    CHECK(err[0] != '\0');

    char path[512];
    FILE *fp = open_scratch(path, sizeof path);
    err[0] = '\0';
    CHECK(!assemblair_elf_write(target, file, img, export_sym, fp, err, sizeof err));
    CHECK(err[0] != '\0');
    CHECK(file_size_and_remove(fp, path) == 0);
}

static void test_assemblair_elf_invalid(void) {
    uint8_t bytes[] = { 0x90, 0xc3 };
    AssemblairLabel ok_lbl[] = { { "fn", 0, 1 } };
    AssemblairImage ok_img = { bytes, sizeof bytes, ok_lbl, 1 };

    /* Bad target */
    expect_invalid((AssemblairTarget)99, "t.s", &ok_img, NULL);

    /* NULL img */
    expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", NULL, NULL);

    /* Non-zero size with NULL bytes */
    {
        AssemblairImage img = { NULL, 4, NULL, 0 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img, NULL);
    }

    /* Non-zero label_count with NULL labels */
    {
        AssemblairImage img = { bytes, sizeof bytes, NULL, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img, NULL);
    }

    /* Invalid label name */
    {
        AssemblairLabel bad_lbl[] = { { "123bad", 0, 1 } };
        AssemblairImage img = { bytes, sizeof bytes, bad_lbl, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img, NULL);
    }

    /* Out-of-bounds label offset */
    {
        AssemblairLabel oob_lbl[] = { { "oob", 3, 1 } };
        AssemblairImage img = { bytes, sizeof bytes, oob_lbl, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img, NULL);
    }

    /* Duplicate labels */
    {
        AssemblairLabel dup_lbl[] = { { "dup", 0, 1 }, { "dup", 1, 2 } };
        AssemblairImage img = { bytes, sizeof bytes, dup_lbl, 2 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img, NULL);
    }

    /* Bad export symbol name */
    expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &ok_img, "123bad");
    expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &ok_img, ".");

    /* Undefined export symbol */
    expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &ok_img, "missing");

    /* NULL out stream */
    {
        char err[256] = { 0 };
        CHECK(!assemblair_elf_write(ASSEMBLAIR_TARGET_ATT, "t.s", &ok_img, "fn",
                                    NULL, err, sizeof err));
        CHECK(err[0] != '\0');
    }

    /* External symbol / relocation validation errors */
    {
        uint8_t code8[8] = { 0 };
        AssemblairLabel lbl[] = { { "fn", 0, 1 } };
        AssemblairExtern ext[] = { { "ext" } };
        AssemblairReloc ok_rel[] = { { ASSEMBLAIR_FIXUP_X64_PLT32, 0, -4, 0 } };

        /* Non-zero extern_count with NULL externs */
        AssemblairImage null_ext = { code8, sizeof code8, lbl, 1, NULL, 1, NULL, 0 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &null_ext, NULL);

        /* Non-zero reloc_count with NULL relocs */
        AssemblairImage null_rel = { code8, sizeof code8, lbl, 1, ext, 1, NULL, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &null_rel, NULL);

        /* Invalid extern name */
        AssemblairExtern bad_ext[] = { { "123bad" } };
        AssemblairImage img_bad_ext = { code8, sizeof code8, lbl, 1, bad_ext, 1, NULL, 0 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img_bad_ext, NULL);

        /* Duplicate extern names */
        AssemblairExtern dup_ext[] = { { "ext" }, { "ext" } };
        AssemblairImage img_dup_ext = { code8, sizeof code8, lbl, 1, dup_ext, 2, NULL, 0 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img_dup_ext, NULL);

        /* Conflicting local label and extern name */
        AssemblairExtern conflict_ext[] = { { "fn" } };
        AssemblairImage img_conflict = { code8, sizeof code8, lbl, 1, conflict_ext, 1, NULL, 0 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img_conflict, NULL);

        /* --export naming an extern (not defined locally) */
        AssemblairImage img_exp_ext = { code8, sizeof code8, lbl, 1, ext, 1, ok_rel, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img_exp_ext, "ext");

        /* Out-of-range extern_index */
        AssemblairReloc bad_idx[] = { { ASSEMBLAIR_FIXUP_X64_PLT32, 0, -4, 1 } };
        AssemblairImage img_bad_idx = { code8, sizeof code8, lbl, 1, ext, 1, bad_idx, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img_bad_idx, NULL);

        /* Unsupported fixup kind for target */
        AssemblairReloc x64_mem[] = { { ASSEMBLAIR_FIXUP_X64_REL32, 0, -4, 0 } };
        AssemblairImage img_x64_mem = { code8, sizeof code8, lbl, 1, ext, 1, x64_mem, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img_x64_mem, NULL);

        AssemblairReloc a64_cond[] = { { ASSEMBLAIR_FIXUP_AARCH64_COND19, 0, 0, 0 } };
        AssemblairImage img_a64_cond = { code8, sizeof code8, lbl, 1, ext, 1, a64_cond, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_AARCH64, "t.s", &img_a64_cond, NULL);

        AssemblairReloc rv_br[] = { { ASSEMBLAIR_FIXUP_RV64_BRANCH13, 0, 0, 0 } };
        AssemblairImage img_rv_br = { code8, sizeof code8, lbl, 1, ext, 1, rv_br, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_RV64, "t.s", &img_rv_br, NULL);

        /* Non-zero addend on AArch64 / RV64 */
        AssemblairReloc a64_add[] = { { ASSEMBLAIR_FIXUP_AARCH64_CALL26, 0, 4, 0 } };
        AssemblairImage img_a64_add = { code8, sizeof code8, lbl, 1, ext, 1, a64_add, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_AARCH64, "t.s", &img_a64_add, NULL);

        AssemblairReloc rv_add[] = { { ASSEMBLAIR_FIXUP_RV64_JAL21, 0, 4, 0 } };
        AssemblairImage img_rv_add = { code8, sizeof code8, lbl, 1, ext, 1, rv_add, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_RV64, "t.s", &img_rv_add, NULL);

        /* Misaligned / OOB reloc offset */
        AssemblairReloc a64_mis[] = { { ASSEMBLAIR_FIXUP_AARCH64_BRANCH26, 2, 0, 0 } };
        AssemblairImage img_a64_mis = { code8, sizeof code8, lbl, 1, ext, 1, a64_mis, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_AARCH64, "t.s", &img_a64_mis, NULL);

        AssemblairReloc rv_mis[] = { { ASSEMBLAIR_FIXUP_RV64_JAL21, 2, 0, 0 } };
        AssemblairImage img_rv_mis = { code8, sizeof code8, lbl, 1, ext, 1, rv_mis, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_RV64, "t.s", &img_rv_mis, NULL);

        AssemblairReloc x64_oob[] = { { ASSEMBLAIR_FIXUP_X64_PLT32, 5, -4, 0 } };
        AssemblairImage img_x64_oob = { code8, sizeof code8, lbl, 1, ext, 1, x64_oob, 1 };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "t.s", &img_x64_oob, NULL);
    }
}

static uint64_t read_u64le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static void test_assemblair_elf_sections_valid(void) {
    static const uint8_t x64_code[] = { 0xc3 };
    static const uint8_t a64_code[] = { 0xc0, 0x03, 0x5f, 0xd6 };
    static const uint8_t rv_code[] = { 0x67, 0x80, 0x00, 0x00 };
    static uint8_t ro_bytes[] = { 0x2a, 0x00, 0x00, 0x00, 0xaa, 0xbb, 0xcc, 0xdd };
    static uint8_t rw_bytes[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                  0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10 };

    const struct {
        AssemblairTarget target;
        uint16_t machine;
        uint32_t flags;
        const uint8_t *code;
        size_t code_len;
        const char *tag;
    } targets[] = {
        { ASSEMBLAIR_TARGET_ATT, EM_X86_64, 0, x64_code, sizeof x64_code, "x64" },
        { ASSEMBLAIR_TARGET_AARCH64, EM_AARCH64, 0, a64_code, sizeof a64_code, "a64" },
        { ASSEMBLAIR_TARGET_RV64, EM_RISCV, EF_RISCV_FLOAT_ABI_DOUBLE, rv_code, sizeof rv_code, "rv64" },
    };

    const struct {
        const char *export_sym;
        const char *expected_sec;
        uint64_t expected_val;
    } exports[] = {
        { "ro_sym", ".rodata", 4 },
        { "rw_sym", ".data", 8 },
        { "bss_sym", ".bss", 128 },
    };

    char path[512];
    char err[256];

    for (size_t t = 0; t < sizeof(targets) / sizeof(targets[0]); ++t) {
        AssemblairLabel labels[] = {
            { "fn", 0, 1, ASSEMBLAIR_SEC_TEXT },
            { "ro_sym", 4, 2, ASSEMBLAIR_SEC_RODATA },
            { "rw_sym", 8, 3, ASSEMBLAIR_SEC_DATA },
            { "bss_sym", 128, 4, ASSEMBLAIR_SEC_BSS },
        };
        AssemblairImage img = {
            .bytes = (uint8_t *)targets[t].code,
            .size = targets[t].code_len,
            .labels = labels,
            .label_count = 4,
            .externs = NULL,
            .extern_count = 0,
            .relocs = NULL,
            .reloc_count = 0,
            .text_align = 32,
            .rodata = { ro_bytes, sizeof ro_bytes, 8, true },
            .data = { rw_bytes, sizeof rw_bytes, 16, true },
            .bss = { NULL, 65536, 64, true },
        };

        for (size_t e = 0; e < sizeof(exports) / sizeof(exports[0]); ++e) {
            err[0] = '\0';
            CHECK(assemblair_elf_validate(targets[t].target, targets[t].tag, &img,
                                          exports[e].export_sym, err, sizeof err));
            FILE *fp = open_scratch(path, sizeof path);
            CHECK(assemblair_elf_write(targets[t].target, targets[t].tag, &img,
                                       exports[e].export_sym, fp, err, sizeof err));
            size_t len = 0;
            uint8_t *buf = slurp_and_remove(fp, path, &len);
            check_ehdr(buf, len, targets[t].machine, targets[t].flags);
            CHECK(len < 4096);

            uint64_t e_shoff = read_u64le(buf + 40);
            uint16_t e_shentsize = read_u16le(buf + 58);
            uint16_t e_shnum = read_u16le(buf + 60);
            uint16_t e_shstrndx = read_u16le(buf + 62);
            CHECK(e_shentsize == 64);
            CHECK(e_shstrndx < e_shnum);
            CHECK(e_shoff + (uint64_t)e_shnum * 64 <= len);

            const uint8_t *shstr_sh = buf + e_shoff + (size_t)e_shstrndx * 64;
            const char *shstr = (const char *)(buf + read_u64le(shstr_sh + 24));

            int sec_text = -1, sec_ro = -1, sec_rw = -1, sec_bss = -1;
            int sec_symtab = -1, sec_strtab = -1;
            for (uint16_t i = 0; i < e_shnum; ++i) {
                const uint8_t *sh = buf + e_shoff + (size_t)i * 64;
                const char *sname = shstr + read_u32le(sh);
                uint32_t stype = read_u32le(sh + 4);
                uint64_t sflags = read_u64le(sh + 8);
                uint64_t ssize = read_u64le(sh + 32);
                uint64_t salign = read_u64le(sh + 48);
                if (!strcmp(sname, ".text")) {
                    sec_text = i;
                    CHECK(stype == SHT_PROGBITS && sflags == (SHF_ALLOC | SHF_EXECINSTR) && salign == 32);
                } else if (!strcmp(sname, ".rodata")) {
                    sec_ro = i;
                    CHECK(stype == SHT_PROGBITS && sflags == SHF_ALLOC && salign == 8 && ssize == sizeof ro_bytes);
                } else if (!strcmp(sname, ".data")) {
                    sec_rw = i;
                    CHECK(stype == SHT_PROGBITS && sflags == (SHF_ALLOC | SHF_WRITE) && salign == 16 && ssize == sizeof rw_bytes);
                } else if (!strcmp(sname, ".bss")) {
                    sec_bss = i;
                    CHECK(stype == SHT_NOBITS && sflags == (SHF_ALLOC | SHF_WRITE) && salign == 64 && ssize == 65536);
                } else if (!strcmp(sname, ".symtab")) {
                    sec_symtab = i;
                } else if (!strcmp(sname, ".strtab")) {
                    sec_strtab = i;
                }
            }
            CHECK(sec_text > 0 && sec_ro > 0 && sec_rw > 0 && sec_bss > 0);
            CHECK(sec_symtab > 0 && sec_strtab > 0);

            int want_shndx = -1;
            if (!strcmp(exports[e].expected_sec, ".rodata")) want_shndx = sec_ro;
            else if (!strcmp(exports[e].expected_sec, ".data")) want_shndx = sec_rw;
            else if (!strcmp(exports[e].expected_sec, ".bss")) want_shndx = sec_bss;
            CHECK(want_shndx > 0);

            const uint8_t *sym_sh = buf + e_shoff + (size_t)sec_symtab * 64;
            const uint8_t *str_sh = buf + e_shoff + (size_t)sec_strtab * 64;
            const uint8_t *symtab = buf + read_u64le(sym_sh + 24);
            uint64_t symtab_sz = read_u64le(sym_sh + 32);
            const char *strtab = (const char *)(buf + read_u64le(str_sh + 24));
            bool found = false;
            for (uint64_t off = 0; off < symtab_sz; off += 24) {
                const uint8_t *sym = symtab + off;
                const char *name = strtab + read_u32le(sym);
                if (!strcmp(name, exports[e].export_sym)) {
                    uint8_t st_info = sym[4];
                    uint8_t st_other = sym[5];
                    uint16_t st_shndx = read_u16le(sym + 6);
                    uint64_t st_value = read_u64le(sym + 8);
                    uint64_t st_size = read_u64le(sym + 16);
                    CHECK((st_info >> 4) == STB_GLOBAL);
                    CHECK((st_info & 0xf) == STT_OBJECT);
                    CHECK((st_other & 0x3) == STV_DEFAULT);
                    CHECK(st_shndx == (uint16_t)want_shndx);
                    CHECK(st_value == exports[e].expected_val);
                    CHECK(st_size == 0);
                    found = true;
                }
            }
            CHECK(found);
            free(buf);
        }
    }
}

static void test_assemblair_elf_sections_invalid(void) {
    uint8_t text_bytes[16] = { 0 };
    uint8_t ro_bytes[4] = { 1, 2, 3, 4 };
    uint8_t rw_bytes[4] = { 5, 6, 7, 8 };

    /* Invalid lbl->section (>= ASSEMBLAIR_SEC_COUNT) */
    {
        AssemblairLabel bad_sec[] = { { "bad", 0, 1, ASSEMBLAIR_SEC_COUNT } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = bad_sec, .label_count = 1,
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }

    /* Label referencing absent .rodata / .data / .bss */
    {
        AssemblairLabel ro_lbl[] = { { "r", 0, 1, ASSEMBLAIR_SEC_RODATA } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = ro_lbl, .label_count = 1,
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }
    {
        AssemblairLabel rw_lbl[] = { { "d", 0, 1, ASSEMBLAIR_SEC_DATA } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = rw_lbl, .label_count = 1,
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }
    {
        AssemblairLabel bss_lbl[] = { { "b", 0, 1, ASSEMBLAIR_SEC_BSS } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = bss_lbl, .label_count = 1,
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }

    /* Label offset out of bounds of its own section (even when within .text's size of 16) */
    {
        AssemblairLabel oob_ro[] = { { "r", 5, 1, ASSEMBLAIR_SEC_RODATA } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = oob_ro, .label_count = 1,
            .rodata = { ro_bytes, sizeof ro_bytes, 0, true },
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }
    {
        AssemblairLabel oob_rw[] = { { "d", 5, 1, ASSEMBLAIR_SEC_DATA } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = oob_rw, .label_count = 1,
            .data = { rw_bytes, sizeof rw_bytes, 0, true },
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }
    {
        AssemblairLabel oob_bss[] = { { "b", 5, 1, ASSEMBLAIR_SEC_BSS } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = oob_bss, .label_count = 1,
            .bss = { NULL, 4, 0, true },
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }

    /* Non-NULL bss.bytes (present == true and present == false) */
    {
        AssemblairImage img1 = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .bss = { rw_bytes, 4, 0, true },
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img1, NULL);

        AssemblairImage img2 = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .bss = { rw_bytes, 0, 0, false },
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img2, NULL);
    }

    /* Non-zero size / align / non-NULL bytes on !present .rodata / .data / .bss */
    {
        AssemblairImage ro_sz = { .bytes = text_bytes, .size = 4, .rodata = { NULL, 4, 0, false } };
        AssemblairImage ro_al = { .bytes = text_bytes, .size = 4, .rodata = { NULL, 0, 4, false } };
        AssemblairImage ro_by = { .bytes = text_bytes, .size = 4, .rodata = { ro_bytes, 0, 0, false } };
        AssemblairImage rw_sz = { .bytes = text_bytes, .size = 4, .data = { NULL, 4, 0, false } };
        AssemblairImage rw_al = { .bytes = text_bytes, .size = 4, .data = { NULL, 0, 4, false } };
        AssemblairImage rw_by = { .bytes = text_bytes, .size = 4, .data = { rw_bytes, 0, 0, false } };
        AssemblairImage bss_sz = { .bytes = text_bytes, .size = 4, .bss = { NULL, 4, 0, false } };
        AssemblairImage bss_al = { .bytes = text_bytes, .size = 4, .bss = { NULL, 0, 4, false } };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &ro_sz, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &ro_al, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &ro_by, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &rw_sz, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &rw_al, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &rw_by, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &bss_sz, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &bss_al, NULL);
    }

    /* Non-power-of-two alignment (3) and > ASSEMBLAIR_ELF_MAX_ALIGN (8192) on all sections */
    {
        const uint64_t bad_aligns[] = { 3, ASSEMBLAIR_ELF_MAX_ALIGN * 2 };
        for (size_t i = 0; i < 2; ++i) {
            uint64_t a = bad_aligns[i];
            AssemblairImage it = { .bytes = text_bytes, .size = 4, .text_align = a };
            AssemblairImage ir = { .bytes = text_bytes, .size = 4, .rodata = { ro_bytes, 4, a, true } };
            AssemblairImage id = { .bytes = text_bytes, .size = 4, .data = { rw_bytes, 4, a, true } };
            AssemblairImage ib = { .bytes = text_bytes, .size = 4, .bss = { NULL, 4, a, true } };
            expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &it, NULL);
            expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &ir, NULL);
            expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &id, NULL);
            expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &ib, NULL);
        }
    }

    /* Section size > ASSEMBLAIR_MAX_SECTION_SIZE on .text / .rodata / .data / .bss */
    {
        uint64_t over = ASSEMBLAIR_MAX_SECTION_SIZE + 1;
        AssemblairImage it = { .bytes = text_bytes, .size = (size_t)over };
        AssemblairImage ir = { .bytes = text_bytes, .size = 4, .rodata = { ro_bytes, over, 0, true } };
        AssemblairImage id = { .bytes = text_bytes, .size = 4, .data = { rw_bytes, over, 0, true } };
        AssemblairImage ib = { .bytes = text_bytes, .size = 4, .bss = { NULL, over, 0, true } };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &it, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &ir, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &id, NULL);
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &ib, NULL);
    }

    /* Duplicate label across different sections (.text and .data) */
    {
        AssemblairLabel dups[] = {
            { "dup", 0, 1, ASSEMBLAIR_SEC_TEXT },
            { "dup", 0, 2, ASSEMBLAIR_SEC_DATA },
        };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = dups, .label_count = 2,
            .data = { rw_bytes, sizeof rw_bytes, 0, true },
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }

    /* Label in .data conflicting with extern symbol */
    {
        AssemblairLabel lbls[] = { { "ext_sym", 0, 1, ASSEMBLAIR_SEC_DATA } };
        AssemblairExtern exts[] = { { "ext_sym" } };
        AssemblairImage img = {
            .bytes = text_bytes, .size = sizeof text_bytes,
            .labels = lbls, .label_count = 1,
            .externs = exts, .extern_count = 1,
            .data = { rw_bytes, sizeof rw_bytes, 0, true },
        };
        expect_invalid(ASSEMBLAIR_TARGET_ATT, "sec.s", &img, NULL);
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1] && argv[1][0]) {
        g_tmpdir = argv[1];
    } else {
        const char *env = getenv("TMPDIR");
        g_tmpdir = (env && env[0]) ? env : "/tmp";
    }

    test_ias_elf_write_ex_targets();
    test_ias_elf_write_ex_rejects();
    test_assemblair_elf_valid();
    test_assemblair_elf_invalid();
    test_assemblair_elf_sections_valid();
    test_assemblair_elf_sections_invalid();

    printf("test_elf_unit: PASS\n");
    return 0;
}
