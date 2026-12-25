/* Host-independent statement and source-file assembler. No ELF parser, linker,
 * subprocess or host code execution. A successful one-statement result
 * explicitly names any fixup; source-file mode emits raw .text bytes or,
 * with --elf, a relocatable little-endian ELF64 object via IAS's ELF writer. */
#include "assemblair.h"
#include "elf_emit.h"
#include "ias.h"
#include "source.h"
#include "targets.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static void print_usage(void) {
    fputs("usage: assemblair (att|holyc|aarch64|rv64|s390x|e2k) 'one instruction'\n"
          "       assemblair (att|holyc|aarch64|rv64|s390x|e2k) <source> -o <output>\n"
          "       assemblair (att|holyc|aarch64|rv64) <source> --elf [--export <symbol>] [--extern <symbol>]... -o <output>\n"
          "       assemblair (att|aarch64|rv64) <source> --gas -o <output>\n",
          stderr);
}

static bool is_option_token(const char *s) {
    return !strcmp(s, "-o") || !strcmp(s, "--elf") || !strcmp(s, "--gas") ||
           !strcmp(s, "--export") || !strcmp(s, "--extern");
}

static bool parse_target(const char *name, AssemblairTarget *out) {
    if (!strcmp(name, "att")) { *out = ASSEMBLAIR_TARGET_ATT; return true; }
    if (!strcmp(name, "holyc")) { *out = ASSEMBLAIR_TARGET_HOLYC; return true; }
    if (!strcmp(name, "aarch64")) { *out = ASSEMBLAIR_TARGET_AARCH64; return true; }
    if (!strcmp(name, "rv64")) { *out = ASSEMBLAIR_TARGET_RV64; return true; }
    if (!strcmp(name, "s390x")) { *out = ASSEMBLAIR_TARGET_S390X; return true; }
    if (!strcmp(name, "e2k")) { *out = ASSEMBLAIR_TARGET_E2K; return true; }
    return false;
}

static bool read_all_stream(FILE *fp, char **out_buf, size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return false;
    for (;;) {
        if (len == cap) {
            if (cap > SIZE_MAX / 2) { free(buf); return false; }
            size_t next_cap = cap * 2;
            char *next = (char *)realloc(buf, next_cap);
            if (!next) { free(buf); return false; }
            buf = next;
            cap = next_cap;
        }
        size_t avail = cap - len;
        size_t got = fread(buf + len, 1, avail, fp);
        len += got;
        if (got < avail) {
            if (ferror(fp)) { free(buf); return false; }
            break;
        }
    }
    *out_buf = buf;
    *out_len = len;
    return true;
}

static int run_gas_file(AssemblairTarget target, const char *in_path,
                        const char *out_path) {
    bool use_stdin = !strcmp(in_path, "-");
    const char *display_name = use_stdin ? "<stdin>" : in_path;
#ifdef _WIN32
    if (use_stdin && _setmode(_fileno(stdin), _O_BINARY) < 0) {
        fputs("<stdin>: cannot read binary input\n", stderr);
        return 1;
    }
#endif
    FILE *in_fp = use_stdin ? stdin : fopen(in_path, "rb");
    if (!in_fp) {
        fprintf(stderr, "%s: cannot read input\n", in_path);
        return 1;
    }
    FILE *out_fp = fopen(out_path, "wb");
    if (!out_fp) {
        if (!use_stdin) fclose(in_fp);
        fprintf(stderr, "%s: cannot write output\n", out_path);
        return 1;
    }
    unsigned flags = target == ASSEMBLAIR_TARGET_AARCH64 ? AIR_IAS_TARGET_AARCH64
                   : target == ASSEMBLAIR_TARGET_RV64 ? AIR_IAS_TARGET_RV64
                   : AIR_IAS_TARGET_X64;
    char err[512] = {0};
    int rc = air_ias_assemble(in_fp, out_fp, display_name, flags, err, sizeof err);
    if (!use_stdin) fclose(in_fp);
    int close_rc = fclose(out_fp);
    if (rc != 0) {
        remove(out_path);
        fprintf(stderr, "%s\n", err[0] ? err : "GAS assembly failed");
        return 1;
    }
    if (close_rc != 0) {
        remove(out_path);
        fprintf(stderr, "%s: cannot write output\n", out_path);
        return 1;
    }
    return 0;
}

static int run_source_file(AssemblairTarget target, const char *in_path,
                           const char *out_path, bool emit_elf,
                           const char *export_sym,
                           const char *const *extern_syms,
                           size_t extern_count) {
    bool use_stdin = !strcmp(in_path, "-");
    const char *display_name = use_stdin ? "<stdin>" : in_path;
#ifdef _WIN32
    // Keep CRLF and control bytes consistent with an input opened as "rb".
    if (use_stdin && _setmode(_fileno(stdin), _O_BINARY) < 0) {
        fputs("<stdin>: cannot read binary input\n",stderr);
        return 1;
    }
#endif
    FILE *in_fp = use_stdin ? stdin : fopen(in_path, "rb");
    if (!in_fp) {
        fprintf(stderr, "%s: cannot read input\n", in_path);
        return 1;
    }

    char *src = NULL;
    size_t src_len = 0;
    bool read_ok = read_all_stream(in_fp, &src, &src_len);
    if (!use_stdin && fclose(in_fp) != 0) read_ok = false;
    if (!read_ok) {
        free(src);
        fprintf(stderr, "%s: cannot read input\n", in_path);
        return 1;
    }

    AssemblairImage img = {0};
    AssemblairAssembleOptions opts = {
        .allow_externs = emit_elf,
        .extern_symbols = extern_syms,
        .extern_symbol_count = extern_count,
        .allow_sections = emit_elf,
    };
    char err[512] = {0};
    bool ok = assemblair_assemble_source_ex(target, display_name, src, src_len,
                                            &opts, &img, err, sizeof err);
    free(src);
    if (!ok) {
        fprintf(stderr, "%s\n", err[0] ? err : "assembly failed");
        assemblair_image_free(&img);
        return 1;
    }

    if (emit_elf && !assemblair_elf_validate(target, display_name, &img,
                                             export_sym, err, sizeof err)) {
        fprintf(stderr, "%s\n", err[0] ? err : "ELF validation failed");
        assemblair_image_free(&img);
        return 1;
    }

    FILE *out_fp = fopen(out_path, "wb");
    if (!out_fp) {
        assemblair_image_free(&img);
        fprintf(stderr, "%s: cannot write output\n", out_path);
        return 1;
    }
    bool write_ok = true;
    if (emit_elf) {
        if (!assemblair_elf_write(target, display_name, &img, export_sym,
                                  out_fp, err, sizeof err)) {
            fprintf(stderr, "%s\n", err[0] ? err : "ELF emission failed");
            fclose(out_fp);
            assemblair_image_free(&img);
            return 1;
        }
    } else if (img.size > 0 && fwrite(img.bytes, 1, img.size, out_fp) != img.size) {
        write_ok = false;
    }
    if (fclose(out_fp) != 0) write_ok = false;
    assemblair_image_free(&img);
    if (!write_ok) {
        fprintf(stderr, "%s: cannot write output\n", out_path);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    AssemblairTarget target;
    if (argc < 3 || !parse_target(argv[1], &target)) {
        print_usage();
        return 2;
    }
    if (argc > 3) {
        const char *in_path = NULL;
        const char *out_path = NULL;
        const char *export_sym = NULL;
        const char **extern_syms = NULL;
        size_t extern_count = 0;
        size_t extern_cap = 0;
        bool emit_elf = false;
        bool gas_mode = false;
        for (int i = 2; i < argc; ++i) {
            const char *arg = argv[i];
            if (!strcmp(arg, "-o")) {
                if (out_path || i + 1 >= argc) { free(extern_syms); print_usage(); return 2; }
                const char *val = argv[++i];
                if (!val[0] || is_option_token(val)) { free(extern_syms); print_usage(); return 2; }
                out_path = val;
            } else if (!strcmp(arg, "--elf")) {
                if (emit_elf) { free(extern_syms); print_usage(); return 2; }
                emit_elf = true;
            } else if (!strcmp(arg, "--gas")) {
                if (gas_mode) { free(extern_syms); print_usage(); return 2; }
                gas_mode = true;
            } else if (!strcmp(arg, "--export")) {
                if (export_sym || i + 1 >= argc) { free(extern_syms); print_usage(); return 2; }
                const char *val = argv[++i];
                if (!val[0]) { free(extern_syms); print_usage(); return 2; }
                export_sym = val;
            } else if (!strcmp(arg, "--extern")) {
                if (i + 1 >= argc) { free(extern_syms); print_usage(); return 2; }
                const char *val = argv[++i];
                if (!val[0] || is_option_token(val)) { free(extern_syms); print_usage(); return 2; }
                if (extern_count == extern_cap) {
                    size_t next_cap = extern_cap ? extern_cap * 2 : 8;
                    if (extern_cap > SIZE_MAX / 2 || next_cap > SIZE_MAX / sizeof(*extern_syms)) {
                        free(extern_syms);
                        fputs("out of memory\n", stderr);
                        return 1;
                    }
                    const char **next = (const char **)realloc(
                        (void *)extern_syms, next_cap * sizeof(*extern_syms));
                    if (!next) {
                        free(extern_syms);
                        fputs("out of memory\n", stderr);
                        return 1;
                    }
                    extern_syms = next;
                    extern_cap = next_cap;
                }
                extern_syms[extern_count++] = val;
            } else if (arg[0] == '-' && arg[1] != '\0') {
                free(extern_syms);
                print_usage();
                return 2;
            } else {
                if (in_path || !arg[0]) { free(extern_syms); print_usage(); return 2; }
                in_path = arg;
            }
        }
        if (!in_path || !out_path) {
            free(extern_syms);
            print_usage();
            return 2;
        }
        if (gas_mode) {
            if (emit_elf || export_sym || extern_count > 0) {
                free(extern_syms);
                fputs("--gas cannot be combined with --elf, --export, or --extern\n", stderr);
                print_usage();
                return 2;
            }
            if (target != ASSEMBLAIR_TARGET_ATT && target != ASSEMBLAIR_TARGET_AARCH64 &&
                target != ASSEMBLAIR_TARGET_RV64) {
                free(extern_syms);
                fprintf(stderr, "--gas is not supported for %s\n", argv[1]);
                return 2;
            }
            free(extern_syms);
            return run_gas_file(target, in_path, out_path);
        }
        if (export_sym && !emit_elf) {
            free(extern_syms);
            fputs("--export requires --elf\n", stderr);
            print_usage();
            return 2;
        }
        if (emit_elf && (target == ASSEMBLAIR_TARGET_S390X || target == ASSEMBLAIR_TARGET_E2K)) {
            free(extern_syms);
            fprintf(stderr,"--elf is not supported for %s; use raw output\n",argv[1]);
            return 2;
        }
        if (extern_count > 0 && !emit_elf) {
            free(extern_syms);
            fputs("--extern requires --elf\n", stderr);
            print_usage();
            return 2;
        }
        int rc = run_source_file(target, in_path, out_path, emit_elf, export_sym,
                                 extern_syms, extern_count);
        free(extern_syms);
        return rc;
    }
    if (is_option_token(argv[2])) {
        print_usage();
        return 2;
    }
    if (target == ASSEMBLAIR_TARGET_S390X) {
        uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP];
        unsigned size;
        AssemblairTargetFixup fixup;
        char err[160];
        if (!assemblair_target_assemble(target, argv[2], bytes, &size, &fixup, err, sizeof err)) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        if (fixup.kind != ASSEMBLAIR_FIXUP_NONE) {
            fputs("s390x symbolic operands require source-file mode\n", stderr);
            return 1;
        }
        for (unsigned i = 0; i < size; ++i) printf("%02x", (unsigned)bytes[i]);
        putchar('\n');
        return ferror(stdout) ? 1 : 0;
    }
    if (target==ASSEMBLAIR_TARGET_E2K) {
        uint8_t bytes[ASSEMBLAIR_TARGET_INSN_CAP];
        unsigned n;
        char err[128];
        if (!assemblair_e2k(argv[2],bytes,&n,NULL,err,sizeof err)) {
            fprintf(stderr,"%s\n",err);
            return 1;
        }
        for (unsigned i=0;i<n;++i) printf("%02x",(unsigned)bytes[i]);
        putchar('\n');
        return ferror(stdout)?1:0;
    }
    if (!strcmp(argv[1],"aarch64") || !strcmp(argv[1],"rv64")) {
        uint32_t word;
        bool ok=argv[1][0]=='a'?assemblair_aarch64(argv[2],&word):assemblair_rv64(argv[2],&word);
        if (!ok) {
            fputs("malformed or unsupported instruction\n",stderr);
            return 1;
        }
        for (unsigned i=0;i<4;++i) printf("%02x",(unsigned)((word>>(8*i))&255));
        putchar('\n');
        return ferror(stdout)?1:0;
    }
    AssemblairInsn insn;
    AssemblairCode code;
    AssemblairStatus status=assemblair_parse(!strcmp(argv[1],"att")?
                                  ASSEMBLAIR_ATT:ASSEMBLAIR_HOLYC_X64,argv[2],&insn);
    if (status==ASSEMBLAIR_OK) status=assemblair_encode(&insn,&code);
    if (status!=ASSEMBLAIR_OK) {
        fputs(status==ASSEMBLAIR_BAD_INPUT?"malformed instruction\n":"unsupported instruction\n",stderr);
        return 1;
    }
    for (unsigned j=0; j<code.size; ++j) printf("%02x",(unsigned)code.bytes[j]);
    if (code.fixup.kind!=ASSEMBLAIR_NO_FIXUP)
        printf("\t%s offset=%u symbol=%s addend=%" PRId64,
               code.fixup.kind==ASSEMBLAIR_PC_REL32?"pc32":"plt32",
               code.fixup.offset,code.fixup.symbol,code.fixup.addend);
    putchar('\n');
    return ferror(stdout)?1:0;
}
