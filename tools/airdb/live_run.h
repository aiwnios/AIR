#pragma once
#include "live_registers.h"
#include <sys/types.h>

typedef enum { AIRDB_LAUNCH, AIRDB_BREAKPOINT, AIRDB_STEP, AIRDB_EXIT } AirdbEventKind;

/* Symbolized stack frame captured at a breakpoint or step stop.
 * Unsymbolized host/libc frames still carry their raw pc with empty strings. */
typedef struct {
  uint64_t pc;
  const char *source, *function;
  uint32_t line, function_offset;
} AirdbFrame;

typedef struct {
  AirdbEventKind kind;
  pid_t pid;
  const char *source, *function;
  uint32_t line, function_offset, instructions;
  const AirdbRegisters *registers; /* Borrowed only for the report callback. */
  const AirdbFrame *frames;        /* Borrowed only for the report callback. */
  unsigned frame_count;
} AirdbEvent;

typedef void (*AirdbReport)(const AirdbEvent *event);

int airdb_live_run(const char *exe, const char *boot, const char *script, const char *source,
                   const char *function, uint32_t line, int show_registers, int show_backtrace,
                   AirdbReport report, const char **error);

int airdb_live_run_elf(const char *exe, const char *source, const char *function, uint32_t line,
                       int show_registers, int show_backtrace,
                       AirdbReport report, const char **error);

int airdb_live_repl_elf(const char *exe, const char *source, const char *function, uint32_t line,
                        const char **error);

int airdb_live_repl_holyc(const char *exe, const char *boot, const char *script,
                          const char *source, const char *function, uint32_t line,
                          const char **error);
