#undef NDEBUG
/* Error-path tests for elf_dbg_open on minimal hand-built ELF64 images.
 *
 * Case 1 (no symbol table, no DWARF line table): the failure diagnostic must
 * not read the ElfDbg after elf_dbg_close() freed it.
 * Case 2 (section name table not NUL-terminated at end of file): the section
 * name scan must stay inside the string table / file image.
 *
 * Both are silent without a sanitizer, so this test is run under ASan in the
 * sanitizer configuration and as a plain regression test otherwise. */
#include "elf_debug.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put16(unsigned char *p, uint16_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void put32(unsigned char *p, uint32_t v) {
  for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void put64(unsigned char *p, uint64_t v) {
  for (unsigned i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* Header + one real .shstrtab section (index 1). The section name table bytes
 * are supplied verbatim and placed at the end of the file. */
static size_t build_elf(unsigned char *buf, const char *shstr, size_t shstr_len) {
  memset(buf, 0, 64 + 2 * 64 + shstr_len);
  buf[0] = 0x7f; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
  buf[4] = 2; /* ELFCLASS64 */
  buf[5] = 1; /* ELFDATA2LSB */
  buf[6] = 1; /* EV_CURRENT */
  put16(buf + 16, 2);  /* ET_EXEC */
  put16(buf + 18, 62); /* EM_X86_64 */
  put32(buf + 20, 1);
  put64(buf + 40, 64);  /* e_shoff */
  put16(buf + 52, 64);  /* e_ehsize */
  put16(buf + 58, 64);  /* e_shentsize */
  put16(buf + 60, 2);   /* e_shnum */
  put16(buf + 62, 1);   /* e_shstrndx */

  unsigned char *sh1 = buf + 64 + 64;
  put32(sh1 + 0, 1);  /* sh_name -> ".shstrtab" / ".debug_" */
  put32(sh1 + 4, 3);  /* SHT_STRTAB */
  put64(sh1 + 24, 64 + 2 * 64);
  put64(sh1 + 32, shstr_len);

  memcpy(buf + 64 + 2 * 64, shstr, shstr_len);
  return 64 + 2 * 64 + shstr_len;
}

static void write_file(const char *path, const unsigned char *buf, size_t len) {
  FILE *f = fopen(path, "wb");
  assert(f);
  assert(fwrite(buf, 1, len, f) == len);
  assert(fclose(f) == 0);
}

int main(void) {
  unsigned char buf[512];
  const char *why = NULL;

  const char *tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  char path[256];

  /* Case 1: well-formed but no symtab and no .debug_line. */
  {
    const char shstr[] = "\0.shstrtab";
    size_t len = build_elf(buf, shstr, sizeof shstr - 1);
    snprintf(path, sizeof path, "%s/airdb_elf_errors_1.elf", tmp);
    write_file(path, buf, len);
    ElfDbg *db = elf_dbg_open(path, &why);
    assert(!db);
    assert(why && strstr(why, "stripped"));
    remove(path);
  }

  /* Case 2: section name runs to EOF without a NUL terminator. */
  {
    const char shstr[] = "\0.debug_";
    size_t len = build_elf(buf, shstr, sizeof shstr - 1);
    snprintf(path, sizeof path, "%s/airdb_elf_errors_2.elf", tmp);
    write_file(path, buf, len);
    ElfDbg *db = elf_dbg_open(path, &why);
    assert(!db);
    assert(why && strstr(why, "stripped"));
    remove(path);
  }

  puts("AIRDB_ELF_ERRORS_PASS: close error path and section-name bounds");
  return 0;
}
