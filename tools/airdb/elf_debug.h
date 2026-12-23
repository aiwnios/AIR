#pragma once
#include <stddef.h>
#include <stdint.h>

#if defined(AIR_ENABLE_REFLECTION)
#include "air/reflect.h"
#endif
#include "air/scalar_storage.h"

/* Offline and live ELF64 + DWARF32 reader for C23/native targets.
 * .debug_line supplies addresses and source rows; .debug_info supplies
 * typed declarations, projected onto the same AirReflectDebugLocal query the
 * legacy HCRT reader and the JIT debug metadata use. An optional .air.reflect
 * section provides full type/member/enum/function metadata. Keeps airdb
 * self-contained (no libelf/libdw runtime dependency) while rejecting
 * stripped or -g0 binaries cleanly instead of guessing symbols. */
typedef struct ElfDbg ElfDbg;

/* Where a DWARF local lives at a stop.  `legacy_*` fields on
 * AirReflectDebugLocal stay populated for older consumers, but the REPL uses
 * this richer form so DW_OP_fbreg / DW_OP_call_frame_cfa resolve through the
 * unwound CFA instead of assuming %rbp. */
typedef enum {
  ELF_LOC_NONE = 0,
  ELF_LOC_REGISTER, /* value is in DWARF register `reg` */
  ELF_LOC_BREG,     /* address = register `reg` + offset */
  ELF_LOC_FBREG,    /* address = frame base + offset */
  ELF_LOC_CFA,      /* address = CFA + offset */
  ELF_LOC_LOCLIST,  /* PC-dependent: evaluate list_offset for the stop PC */
} ElfDbgLocKind;

typedef struct {
  uint8_t kind;
  int16_t reg; /* DWARF register number for REGISTER/BREG */
  int64_t offset;
  uint32_t size;       /* byte size of the local's type (0 when unknown) */
  uint8_t is_signed;   /* integer type is signed */
  uint64_t list_offset; /* DWARF5 .debug_loclists entry offset */
  uint64_t list_end;    /* end of the owning contribution, or section */
  uint64_t addr_base;   /* DW_AT_addr_base needed by startx entries */
  uint64_t base_addr;   /* CU DW_AT_low_pc: default base for offset pairs */
} ElfDbgLocalLoc;

typedef struct {
  const char *name;
  uint64_t addr;
  uint64_t size;
  const char *source; /* First mapped file for this function, or "" if unmapped. */
  uint32_t first_line;
  uint32_t last_line;
  uint32_t mapped_lines;
  AirReflectDebugLocal *locals; /* owned by ElfDbg; empty without .debug_info */
  ElfDbgLocalLoc *local_locs;   /* parallel to locals */
  size_t nlocals;
  ElfDbgLocalLoc frame_base;    /* DW_AT_frame_base of the subprogram */
} ElfDbgFunction;

typedef struct {
  size_t functions;
  size_t functions_with_lines;
  size_t line_rows;
  size_t files;
  size_t reflect_types;
  size_t reflect_funcs;
  uint16_t elf_type; /* ET_EXEC (2) or ET_DYN (3) */
  uint64_t phdr_vaddr;
} ElfDbgStats;

ElfDbg *elf_dbg_open(const char *path, const char **why);
void elf_dbg_close(ElfDbg *db);
ElfDbgStats elf_dbg_stats(const ElfDbg *db);
#if defined(AIR_ENABLE_REFLECTION)
const AirReflectRegistry *elf_dbg_reflect(const ElfDbg *db);
#endif

const ElfDbgFunction *elf_dbg_function(const ElfDbg *db, const char *name);
int elf_dbg_exact_line(const ElfDbg *db, const char *source_opt,
                       const char *function, uint32_t line,
                       uint64_t *out_addr, uint32_t *out_fn_offset,
                       const char **out_source);
int elf_dbg_pc(const ElfDbg *db, uint64_t addr,
               const char **out_function, const char **out_source,
               uint32_t *out_line, uint32_t *out_fn_offset);

/* Borrow the .eh_frame bytes and their static virtual address.  Returns 0
 * when the image has no usable .eh_frame (then only the %rbp chain works). */
int elf_dbg_eh_frame(const ElfDbg *db, const uint8_t **data, size_t *size,
                     uint64_t *addr);

/* Resolve a local's location at a static virtual PC.  Location lists
 * (.debug_loclists) pick the entry covering pc; every other kind is copied
 * unchanged.  Returns 0 when no entry covers pc. */
int elf_dbg_local_at(const ElfDbg *db, const ElfDbgLocalLoc *base, uint64_t pc,
                     ElfDbgLocalLoc *out);
