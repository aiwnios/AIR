#ifndef AIR_C23_IAS_H
#define AIR_C23_IAS_H
#include <stdio.h>
#include <stdint.h>
enum {
  AIR_IAS_KEEP_LOCALS = 1u,
  AIR_IAS_NOEXECSTACK = 8u, /* add a non-exec stack note if absent */
  AIR_IAS_RAW_DEBUG = 16u, /* synthesize raw source instruction rows */
  AIR_IAS_FIXED_BRANCHES = 4u, /* inline measurement: match fixed final spans */
  /* Only the inline verifier's disposable measurement object, never final
     assembly. */
  AIR_IAS_MEASURE_SIDE_DATA = 2u,
  /* Output ISA.  The text is AIR's own assembly in every case; this selects
     the ELF machine, header flags and relocation vocabulary. */
  AIR_IAS_TARGET_MASK = 0x300u,
  AIR_IAS_TARGET_X64 = 0,
  AIR_IAS_TARGET_AARCH64 = 1u << 8,
  AIR_IAS_TARGET_RV64 = 2u << 8
};
/* No output is written before parsing and local resolution succeed. 0: OK,
 * 1: a construct is not implemented, -1: malformed input or I/O error. */
/* Trusted expected layout from AIR's independent inline measurement.
 * Verify before publishing final object bytes instead of assembling the
 * entire translation unit twice solely to read back its span symbols. */
typedef struct { unsigned serial, length, alignment, phase; } AirIasSpanProof;
/* Compiler-only binary channel, never decoded from assembly source. Offsets
 * are byte positions at line boundaries in the accompanying metadata stream.
 * Runs have .byte semantics (including alignment); relocations insert a
 * zeroed four-byte field with an explicit symbol-relative ELF fixup. */
typedef enum {
  AIR_IAS_PC32=1, AIR_IAS_PLT32, AIR_IAS_ABS32, AIR_IAS_ABS32S, AIR_IAS_TLSGD,
  AIR_IAS_TPOFF32, AIR_IAS_GOTTPOFF, AIR_IAS_REX_GOTPCRELX
} AirIasReloc32;
struct AirIasChunk;
typedef struct AirIasStream {
  struct AirIasChunk *chunks;
  size_t count, capacity;
  unsigned char *data;
  size_t used, allocated;
} AirIasStream;
int air_ias_stream_bytes(AirIasStream *s,size_t text_at,const void *bytes,size_t n);
int air_ias_stream_reloc32(AirIasStream *s,size_t text_at,AirIasReloc32 type,
                           const char *name,int64_t addend);
int air_ias_stream_join(AirIasStream *s,size_t text_base,const AirIasStream *part);
void air_ias_stream_dispose(AirIasStream *s);
int air_ias_assemble_stream(FILE *metadata, const AirIasStream *stream,
                     FILE *out, const char *input_name, unsigned flags,
                     const AirIasSpanProof *proofs, size_t count,
                     char *error, size_t error_cap);
int air_ias_assemble_checked(FILE *in, FILE *out, const char *input_name,
                     unsigned flags, const AirIasSpanProof *proofs, size_t count,
                     char *error, size_t error_cap);
int air_ias_assemble(FILE *in, FILE *out, const char *input_name,
                     unsigned flags, char *error, size_t error_cap);
#endif
