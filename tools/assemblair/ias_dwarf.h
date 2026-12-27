#ifndef AIR_C23_IAS_DWARF_H
#define AIR_C23_IAS_DWARF_H
#include <stddef.h>
#include <stdint.h>

struct IasDwarfFile { uint32_t number; const char *path; };
struct IasDwarfLine { uint32_t section, file, line, column; uint64_t address; };
struct IasDwarfSection { uint32_t section; uint64_t size; };
struct IasDwarfFunc {
  const char *name;
  uint32_t section, external;
  uint64_t address, size;
};

enum IasDwarfPart {
  IAS_DWARF_LINE, IAS_DWARF_INFO, IAS_DWARF_ABBREV, IAS_DWARF_RANGES, IAS_DWARF_NPARTS
};
extern const char *const ias_dwarf_names[IAS_DWARF_NPARTS];
struct IasDwarfBlob { unsigned char *data; size_t size; };
/* from: debug part containing the field.
 * to_debug: if true, section is the destination debug part; otherwise it is
 * the caller's section id. width 4 -> R_X86_64_32; width 8 -> R_X86_64_64.
 * Both relocations use the destination section symbol and explicit addend. */
struct IasDwarfReloc { uint32_t from, section, to_debug, width; uint64_t site, addend; };
struct IasDwarfTable {
  struct IasDwarfBlob parts[IAS_DWARF_NPARTS];
  struct IasDwarfReloc *relocs;
  size_t nrelocs;
};
/* All .file IDs must be dense from 1, in arbitrary input order. Rows for
 * each section must be in non-decreasing section-relative address order.
 * Line 0 and addresses at section end are representable. Generates no debug
 * parts for zero rows. Caller must dispose successful output. Returns 0/-1. */
int ias_dwarf_lines(const struct IasDwarfFile *, size_t,
                    const struct IasDwarfLine *, size_t,
                    const struct IasDwarfSection *, size_t,
                    struct IasDwarfTable *, char *error, size_t cap);
int ias_dwarf_lines_with_funcs(const struct IasDwarfFile *, size_t,
                               const struct IasDwarfLine *, size_t,
                               const struct IasDwarfSection *, size_t,
                               const struct IasDwarfFunc *, size_t,
                               struct IasDwarfTable *, char *error, size_t cap);
void ias_dwarf_dispose(struct IasDwarfTable *);
#endif
