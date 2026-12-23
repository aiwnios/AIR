/* Controlled inputs: interleaved local/global and interleaved relocation
   sections deliberately exercise both index remappings. */
#include "../ias_elf.h"
#include <assert.h>
#include <elf.h>
#include <string.h>

static struct IasElfSection sections[] = {
    {".text", SHT_PROGBITS, SHF_ALLOC|SHF_EXECINSTR, 16, 0,
     /* mov data(%rip),%edi; jmp foreign_add@PLT */
     (const unsigned char *)"\x8b\x3d\0\0\0\0\xe9\0\0\0\0", 11},
    {".data", SHT_PROGBITS, SHF_ALLOC|SHF_WRITE, 8, 0,
     (const unsigned char *)"\0\0\0\0\0\0\0\0\x2a\0\0\0", 12},
    {".rodata.str1.1", SHT_PROGBITS, SHF_ALLOC|SHF_MERGE|SHF_STRINGS, 1, 1,
     (const unsigned char *)"hello", 6},
    {".bss", SHT_NOBITS, SHF_ALLOC|SHF_WRITE, 32, 0, NULL, 64},
    {".note.GNU-stack", SHT_PROGBITS, 0, 1, 0, NULL, 0},
    {".tdata", SHT_PROGBITS, SHF_TLS|SHF_ALLOC|SHF_WRITE, 4, 0,
     (const unsigned char *)"\x17\0\0\0", 4},
};
static struct IasElfSymbol symbols[] = {
    {"ias_entry", 0, STB_GLOBAL, STT_FUNC, STV_DEFAULT, 0, 11},
    {"foreign_add", IAS_ELF_UNDEF, STB_GLOBAL, STT_NOTYPE, STV_DEFAULT, 0, 0},
    {"local_data", 1, STB_LOCAL, STT_OBJECT, STV_HIDDEN, 8, 4},
    {"ias_str", 1, STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 0, 8},
    {NULL, 2, STB_LOCAL, STT_SECTION, STV_DEFAULT, 0, 0},
    {"ias_bss", 3, STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 0, 64},
    {"ias_abs", IAS_ELF_ABS, STB_LOCAL, STT_NOTYPE, STV_DEFAULT, 123, 0},
    {"ias_common", IAS_ELF_COMMON, STB_GLOBAL, STT_OBJECT, STV_DEFAULT, 16, 16},
    {"ias_optional", IAS_ELF_UNDEF, STB_WEAK, STT_NOTYPE, STV_DEFAULT, 0, 0},
    {"ias_tls", 5, STB_GLOBAL, STT_TLS, STV_DEFAULT, 0, 4}
};
static struct IasElfReloc rels[] = {
    {0, 2, R_X86_64_PC32, 2, -4, 0}, {1, 4, R_X86_64_64, 0, 1, 0},
    {0, 1, R_X86_64_PLT32, 7, -4, 0},
};
#define LEN(x) (sizeof(x) / sizeof((x)[0]))
static int emit(FILE *f, char *error) {
    return ias_elf_write(f, sections, LEN(sections), symbols, LEN(symbols),
                         rels, LEN(rels), error, 128);
}
static void reject(void) {
    char error[128] = {0};
    FILE *f = tmpfile();
    assert(f && emit(f, error) == -1 && error[0] && ftell(f) == 0);
    assert(!fclose(f));
}
int main(int argc, char **argv) {
    assert(argc == 2);
    char err[128];
    FILE *out = fopen(argv[1], "wb");
    assert(out && emit(out, err) == 0 && !*err && fclose(out) == 0);
    out = tmpfile();
    assert(out && ias_elf_write(out,NULL,0,NULL,0,NULL,0,err,sizeof err)==0 && !fclose(out));
    rels[0].offset = 8; reject(); rels[0].offset = 2;
    rels[0].symbol = 99; reject(); rels[0].symbol = 2;
    rels[0].section = 99; reject(); rels[0].section = 0;
    rels[0].type = 255; reject(); rels[0].type = R_X86_64_PC32;
    rels[0].section = 3; reject(); rels[0].section = 0;
    sections[0].align = 3; reject(); sections[0].align = 16;
    symbols[2].section = -4; reject(); symbols[2].section = 1;
    symbols[2].visibility = 4; reject(); symbols[2].visibility = STV_HIDDEN;
    symbols[4].bind = STB_GLOBAL; reject(); symbols[4].bind = STB_LOCAL;
    sections[0].data = NULL; reject();
    return 0;
}
