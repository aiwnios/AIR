#ifndef AIR_TEXT_H
#define AIR_TEXT_H

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { AIR_TEXT_MAX_BYTES = 4 * 1024 * 1024 };

typedef enum {
  AIR_TEXT_V3 = 30,
  AIR_TEXT_V3_1 = 31
} AirTextVersion;

/* Static version line, including its terminating newline. NULL for an
 * unsupported version. A producer must emit this before the fn record. */
const char *air_text_version_header(AirTextVersion version);

/* Format one numbered scalar load/store record (newline and NUL terminated).
 * The caller supplies the version line, function, block and all other
 * records; this is not a general function exporter. Function arrays must
 * be readable for their declared counts. Only canonical memory modes and
 * local operands are accepted. AIR 3 cannot encode volatile memory.
 * Source/debug locations are not encoded in AIR text records.
 *
 * Returns bytes excluding the NUL, or 0 if the record is not representable.
 * Calling with out == NULL queries the required length. With an output
 * buffer, cap must be strictly greater than the returned length for text
 * to be written. The buffer is unchanged on invalid input or short capacity. */
size_t air_text_format_memory_record(char *out, size_t cap, AirTextVersion version,
                                     const AirFunction *function, unsigned block,
                                     unsigned value);

/* Text spellings for all value opcodes and block terminators. */
const char *air_opcode_name(AirOp op);
const char *air_exit_name(AirExit exit);

typedef struct AirTextProgram AirTextProgram;

typedef struct {
  unsigned line;        /* 1-based, or 0 for an error outside the input. */
  const char *message;   /* Static string; NULL after success. */
} AirTextError;

/* Parse AIR 3 or explicitly versioned AIR 3.1 from exactly size bytes.
 * No NUL terminator is required, and the parser doesn't retain source.
 * Returns owned IR or NULL. error can be NULL. Does not read files,
 * emit code, or execute it. */
AirTextProgram *air_text_parse(const char *source, size_t size, AirTextError *error);

/* Borrow the parsed IR until the program is freed. Use air_compile for
 * in-place compilation or air_compile_copy to preserve it. AIR passes may
 * mutate its arrays; the program still owns them. */
AirFunction *air_text_function(AirTextProgram *program);
/* Borrow the function name from the fn declaration for the same lifetime. */
const char *air_text_name(const AirTextProgram *program);
void air_text_free(AirTextProgram *program);

#ifdef __cplusplus
}
#endif

#endif
