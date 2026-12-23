#include "../ias_cfi.h"
#include "../ias_elf.h"
#include <assert.h>
#include <elf.h>
#include <string.h>

static void apply(struct IasCfi *c, const char *op, const char *arg,
                  uint32_t section, uint64_t pc, int result) {
    const char *error = NULL;
    assert(ias_cfi_apply(c, op, arg, section, pc, &error) == result);
    assert(result ? error != NULL : error == NULL);
}
static void reject_cases(void) {
    const unsigned char *bytes;
    const struct IasCfiReloc *relocs;
    size_t n, nr;
    const char *error;
    assert(!ias_cfi_finish(NULL, &bytes, &n, &relocs, &nr, &error));
    assert(!bytes && !n && !relocs && !nr && !error);
    struct IasCfi *c = ias_cfi_new();
    assert(c);
    apply(c, ".cfi_endproc", "", 0, 0, -1);
    apply(c, ".cfi_startproc", "simple", 0, 0, 1);
    apply(c, ".cfi_personality", "0,symbol", 0, 0, 1);
    apply(c, ".cfi_startproc", "", 0, 0, 0);
    apply(c, ".cfi_startproc", "", 0, 0, -1);
    apply(c, ".cfi_endproc", "", 1, 0, -1);
    apply(c, ".cfi_restore_state", "", 0, 0, -1);
    apply(c, ".cfi_def_cfa", "rsp,", 0, 0, -1);
    apply(c, ".cfi_offset", "rbp, 7", 0, 0, -1);
    apply(c, ".cfi_escape", "0x0", 0, 0, 1);
    apply(c, ".cfi_adjust_cfa_offset", "9223372036854775807", 0, 0, -1);
    assert(ias_cfi_finish(c, &bytes, &n, &relocs, &nr, &error) == -1 && error);
    ias_cfi_free(c);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    reject_cases();
    struct IasCfi *c = ias_cfi_new();
    assert(c);
    apply(c, ".cfi_startproc", "", 0, 0, 0);
    apply(c, ".cfi_adjust_cfa_offset", "24", 0, 4, 0);
    apply(c, ".cfi_remember_state", "", 0, 4, 0);
    apply(c, ".cfi_adjust_cfa_offset", "8", 0, 9, 0);
    apply(c, ".cfi_restore_state", "", 0, 9, 0);
    apply(c, ".cfi_adjust_cfa_offset", "-24", 0, 13, 0);
    apply(c, ".cfi_endproc", "", 0, 14, 0);
    apply(c, ".cfi_startproc", "", 1, 1, 0);
    apply(c, ".cfi_def_cfa_offset", "16", 1, 2, 0);
    apply(c, ".cfi_rel_offset", "%rbp, 0", 1, 2, 0);
    apply(c, ".cfi_def_cfa_register", "%rbp", 1, 5, 0);
    apply(c, ".cfi_register", "%rax, %rdx", 1, 5, 0);
    apply(c, ".cfi_undefined", "%rax", 1, 69, 0);
    apply(c, ".cfi_same_value", "%rdx", 1, 325, 0);
    apply(c, ".cfi_def_cfa", "%rsp,8", 1, 65861, 0);
    apply(c, ".cfi_restore", "%rbp", 1, 65861, 0);
    apply(c, ".cfi_endproc", "", 1, 65862, 0);

    const unsigned char *frames;
    const struct IasCfiReloc *fix;
    size_t nframes, nfix;
    const char *error;
    assert(!ias_cfi_finish(c, &frames, &nframes, &fix, &nfix, &error) && !error);
    assert(nfix == 2 && nframes > 24 && nframes % 8 == 0);
    assert(fix[0].code_section == 0 && fix[0].addend == 0 && fix[0].offset == 0x20);
    assert(fix[1].code_section == 1 && fix[1].addend == 1);
    assert(!ias_cfi_finish(c, &frames, &nframes, &fix, &nfix, &error));

    static const unsigned char thunk[] = {
        0x48,0x83,0xec,0x18, 0xe8,0,0,0,0, 0x48,0x83,0xc4,0x18,0xc3
    };
    static const unsigned char distant[65862] = {[0]=0x90,[1]=0x55,[2]=0x48,[3]=0x89,[4]=0xe5,[65861]=0xc3};
    const struct IasElfSection sections[] = {
        {".text", SHT_PROGBITS, SHF_ALLOC|SHF_EXECINSTR, 16,0,thunk,sizeof thunk},
        {".text.cfi_sample", SHT_PROGBITS, SHF_ALLOC|SHF_EXECINSTR, 1,0,distant,sizeof distant},
        {".eh_frame", SHT_PROGBITS, SHF_ALLOC, 8,0,frames,nframes},
        {".note.GNU-stack", SHT_PROGBITS, 0, 1,0,NULL,0},
    };
    const struct IasElfSymbol symbols[] = {
        {"ias_frame",0,STB_GLOBAL,STT_FUNC,STV_DEFAULT,0,sizeof thunk},
        {"probe_unwind",IAS_ELF_UNDEF,STB_GLOBAL,STT_NOTYPE,STV_DEFAULT,0,0},
        {NULL,0,STB_LOCAL,STT_SECTION,STV_DEFAULT,0,0},
        {NULL,1,STB_LOCAL,STT_SECTION,STV_DEFAULT,0,0},
    };
    const struct IasElfReloc rels[] = {
        {0,1,R_X86_64_PLT32,5,-4, 0},
        {2,2,R_X86_64_PC32,fix[0].offset,fix[0].addend, 0},
        {2,3,R_X86_64_PC32,fix[1].offset,fix[1].addend, 0},
    };
    char err[128];
    FILE *out = fopen(argv[1], "wb");
    assert(out && !ias_elf_write(out, sections, 4, symbols, 4, rels, 3, err, sizeof err));
    assert(!fclose(out));
    ias_cfi_free(c);
    return 0;
}
