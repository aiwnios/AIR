#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct HcrtDb HcrtDb;
/* All strings and views belong to the database; invalid after hcrt_close. */
typedef struct {
  const char *name, *source, *help;
  uint32_t first_line, last_line, module_pc, extent, frame_size, nlocals, mapped_lines;
  const uint8_t *rows, *locals, *locals_end;
} HcrtFunction;
typedef struct {
  const char *name, *type;
  int32_t legacy_register, legacy_offset;
  uint32_t pointer_stars, total_elements;
} HcrtLocal;
typedef struct { const uint8_t *next, *end; unsigned remaining; } HcrtLocals;
typedef struct { size_t functions, with_lines, help_files, archive_bytes, debug_bytes; } HcrtStats;

/* File paths use the host's native representation; HCRT strings do not. */
#ifdef _WIN32
typedef wchar_t HcrtPathChar;
#else
typedef char HcrtPathChar;
#endif
HcrtDb *hcrt_open(const HcrtPathChar *bin, const HcrtPathChar *dbg, const char **error);
void hcrt_close(HcrtDb *db);
HcrtStats hcrt_stats(const HcrtDb *db);
const HcrtFunction *hcrt_function(const HcrtDb *db, const char *name);
const HcrtFunction *hcrt_pc(const HcrtDb *db, uint32_t module_pc);
/* -1 outside the span; 0 if the legacy map has no row; 1 for an exact row. */
int hcrt_line(const HcrtFunction *f, uint32_t line, uint32_t *function_offset);
/* Returns 0 outside the function's recorded extent, otherwise the nearest
 * real source row using the same tie rule as the legacy SrcLineNum. */
uint32_t hcrt_offset(const HcrtFunction *f, uint32_t function_offset);
HcrtLocals hcrt_locals(const HcrtFunction *f);
int hcrt_next_local(HcrtLocals *it, HcrtLocal *local);
