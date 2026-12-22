#pragma once
#include "live_registers.h"
#include <stddef.h>
#include <sys/types.h>

typedef enum {
  AIRDB_BACKEND_UNSUPPORTED = 0,
  AIRDB_BACKEND_LINUX_PTRACE = 1,
  AIRDB_BACKEND_MACOS_MACH = 2,
  AIRDB_BACKEND_BSD_PTRACE = 3,
  AIRDB_BACKEND_WIN32_DEBUG = 4,
} AirdbBackendKind;

/* Internal launched-child handle. It can only be obtained with trace_spawn or
 * trace_spawn_elf; this debugger has no attach API or user-supplied PID. */
typedef struct {
  pid_t pid;
  int socket, status;
  uint64_t deadline;
  AirdbArch arch;
} TraceChild;

AirdbBackendKind trace_backend_kind(void);
const char *trace_backend_name(void);

int trace_spawn(TraceChild *p, const char *exe, const char *boot, const char *script,
                const char *source, const char *function, const char **error);
int trace_spawn_elf(TraceChild *p, const char *exe, const char **error);
int trace_pie_load_bias(TraceChild *p, uint64_t phdr_vaddr, uint64_t *out_bias);
/* -1 on failure/timeout, 0 when reaped, or the child's stop signal. */
int trace_wait(TraceChild *p);
int trace_continue(TraceChild *p);
int trace_instruction(TraceChild *p);
int trace_get_regs(TraceChild *p, AirdbRegisters *out);
int trace_step_pc(TraceChild *p, uint64_t *pc, AirdbRegisters *snapshot);
int trace_rewind_breakpoint(TraceChild *p, uint64_t pc, AirdbRegisters *snapshot);
int trace_breakpoint(TraceChild *p, uint64_t pc, unsigned long *original);
int trace_restore(TraceChild *p, uint64_t pc, unsigned long original);
int trace_read_u64(TraceChild *p, uint64_t addr, uint64_t *out);
size_t trace_read_mem(TraceChild *p, uint64_t addr, void *buf, size_t len);
size_t trace_list_threads(TraceChild *p, pid_t *tids, size_t max_tids);
void trace_close(TraceChild *p);
