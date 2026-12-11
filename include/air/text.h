#ifndef AIR_TEXT_H
#define AIR_TEXT_H

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { AIR_TEXT_MAX_BYTES = 4 * 1024 * 1024 };

/* Text spellings for all value opcodes and block terminators. */
const char *air_opcode_name(AirOp op);
const char *air_exit_name(AirExit exit);

typedef struct AirTextProgram AirTextProgram;

typedef struct {
  unsigned line;        /* 1-based, or 0 for an error outside the input. */
  const char *message;   /* Static string; NULL after success. */
} AirTextError;

/* Parse AIR 3 from exactly size bytes. No NUL terminator is
 * required, and the parser doesn't retain source. Returns owned IR or
 * NULL. error can be NULL. Does not read files, emit code, or execute it. */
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
