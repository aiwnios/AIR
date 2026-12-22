#pragma once
#include <stdint.h>

/* Private host-only protocol between airdb and the freshly launched Aiwnios
 * it traces. Not a file format or an independently reachable debug service. */
#define AIRDB_JIT_WIRE_MAGIC UINT32_C(0x41444231)
#define AIRDB_JIT_WIRE_REQUEST UINT32_C(0x41495231)
#define AIRDB_JIT_ROW_CAP 512u
#define AIRDB_JIT_CODE_CAP (64u * 1024u)
#define AIRDB_JIT_NAME_CAP 128u
#define AIRDB_JIT_SOURCE_CAP 4096u

typedef struct {
  uint32_t offset, line;
} AirdbJitRow;
typedef struct {
  uint32_t magic, count;
  uint64_t base;
  uint32_t size, reserved;
  char source[AIRDB_JIT_SOURCE_CAP], name[AIRDB_JIT_NAME_CAP];
  AirdbJitRow rows[AIRDB_JIT_ROW_CAP];
} AirdbJitMap;

/* Optional companion packet after a normal map, never a replacement for it.
 * Only integer-field records through one proven noreg pointer are described.
 * These are independent parser facts, not IDs from the debuggee's sidecar. */
#define AIRDB_JIT_LOCAL_MAGIC UINT32_C(0x41444c31)
#define AIRDB_JIT_LOCAL_CAP 8u
#define AIRDB_JIT_FIELD_CAP 8u
#define AIRDB_JIT_IDENT_CAP 64u
#define AIRDB_JIT_RECORD_CAP 256u
typedef struct {
  char name[AIRDB_JIT_IDENT_CAP];
  uint32_t offset, raw; /* HolyC integer raw IDs: odd signed, even unsigned */
} AirdbJitField;
typedef struct {
  uint32_t magic, count;
  uint64_t base;
  uint64_t live_word; /* aligned, read-only lifetime witness in this launched child */
  uint32_t size, lo, hi, bytes;
  int32_t rbp_disp, x64_reg;
  char name[AIRDB_JIT_IDENT_CAP], record[AIRDB_JIT_IDENT_CAP];
  AirdbJitField fields[AIRDB_JIT_FIELD_CAP];
} AirdbJitLocalMap;
