#ifndef AIR_E2K_BRIDGE_H
#define AIR_E2K_BRIDGE_H

/* Private e2k64 guest ABI. The gateway is the only native frame between
 * guest entry and exit. All code reached by guest CT, including thunks,
 * inherits that frame. No C function may be called by CT alone.
 *
 * r0..7: scalar argument words (including doubles); r0: result.
 * r8: return PC, r9: &argv[8] if present, r10: AirE2kEntry *.
 * r11: guest frame pointer, r12: guest stack pointer, r13..15: scratch.
 * g16/g17: Fs/Gs, mirrored in the host thread; never use g12/g13.
 * Other registers are caller-clobbered. On a non-leaf path, save the
 * incoming r8 at [fp+8] and the caller's r11 at [fp]. After any call or
 * context resume, re-establish WD/BN before reloading the live set.
 * Widths (including the C call's WBS) in an instruction count pairs. */
#define AIR_E2K_ARG_WORDS 8
#define AIR_E2K_FIRST_TEMP 16
#define AIR_E2K_LINK 8
#define AIR_E2K_TAIL 9
#define AIR_E2K_ENTRY 10
#define AIR_E2K_FP 11
#define AIR_E2K_SP 12
#define AIR_E2K_NATIVE_TARGET 13
#define AIR_E2K_NATIVE_ARGS 16
#define AIR_E2K_FS 16
#define AIR_E2K_GS 17

/* Shared with e2k_gateway.S. Offsets in bytes; keep expressions simple
 * so both gas and the lcc preprocessor accept them. */
#define AIR_E2K_E_THREAD 0
#define AIR_E2K_E_SCOPE 8
#define AIR_E2K_E_LEAVE 16
#define AIR_E2K_E_PC 24
#define AIR_E2K_E_SP 32
#define AIR_E2K_E_FP 40
#define AIR_E2K_E_TAIL 48
#define AIR_E2K_E_WORDS 64
#define AIR_E2K_E_STACK_HI 128
#define AIR_E2K_T_FS 0
#define AIR_E2K_T_GS 8
#define AIR_E2K_T_PENDING 16
#define AIR_E2K_T_EVENTS 64
#define AIR_E2K_T_POLL 72
#define AIR_E2K_T_STOP 80
#define AIR_E2K_T_POLLING 88
#define AIR_E2K_C_PC 0
#define AIR_E2K_C_SP 8
#define AIR_E2K_C_FP 16
#define AIR_E2K_C_SCOPE 24
#define AIR_E2K_C_STACK_HI 32

#if !defined(__ASSEMBLER__) && !defined(AIR_E2K_ASM)
#include <stddef.h>
#include <stdint.h>

typedef struct AirE2kEntry AirE2kEntry;

/* No pointers into a save pad. A HolyC exception copies this by value and
 * frees the old pad. Zero scope denotes a never-entered task. Fs/Gs are
 * intentionally absent: the scheduler selects Fs before restoring a task. */
typedef struct {
  uint64_t pc, sp, fp, scope, stack_hi;
} AirE2kContext;

typedef struct {
  uint64_t fs, gs;
  AirE2kContext pending; /* nonzero pc: propagate through native returns */
  AirE2kEntry *active;
  uint64_t events; /* atomic through air_e2k_request/take_events */
  void (*poll)(AirE2kEntry *);
  uint64_t stop, polling; /* owner thread only */

} AirE2kThread;

struct AirE2kEntry {
  AirE2kThread *thread;
  uint64_t scope, leave, pc, sp, fp;
  const int64_t *tail;
  AirE2kEntry *parent;
  int64_t words[AIR_E2K_ARG_WORDS]; /* incoming args, then STK_* scratch */
  uint64_t stack_hi; /* follows the current task across stack switches */
};

typedef struct {
  uint64_t caller_fp, return_pc;
} AirE2kFrame;

AirE2kThread *air_e2k_thread(void);
enum {
  AIR_E2K_EVENT_INTERRUPT = 1,
  AIR_E2K_EVENT_STOP = 2,
  AIR_E2K_EVENT_PROFILE = 4
};
/* The host publishes the thread object under its own lifetime lock.
 * Post from a peer, consume on the owner at a native-return safepoint. */
void air_e2k_request(AirE2kThread *thread, uint64_t events);
uint64_t air_e2k_take_events(AirE2kThread *thread);
/* argv and entry are borrowed until end. A callback gets a new entry;
 * no two active native invocations may share one. */
int air_e2k_entry_begin(AirE2kEntry *entry, AirE2kThread *thread,
                        uint64_t pc, uint64_t sp, uint64_t fp, uint64_t leave,
                        size_t argc, const int64_t *argv);
enum {
  AIR_E2K_ENTRY_INVALID = -1,
  AIR_E2K_ENTRY_DONE = 0,
  AIR_E2K_ENTRY_UNWIND = 1
};
/* A callback returning UNWIND must permit its host caller to return to
 * air_e2k_native_call normally. Do not start a second callback meanwhile. */
int air_e2k_entry_end(AirE2kEntry *entry);
void air_e2k_make_context(void *dest, uint64_t pc, uint64_t sp);
/* PC of the native gate's guest caller at depth zero; higher depths
 * follow guest frames. The caller supplies the mapped guest stack range. */
uint64_t air_e2k_caller(const AirE2kEntry *entry, size_t depth,
                        uint64_t stack_lo, uint64_t stack_hi);

/* The only C-callable symbol in e2k_gateway.S. The other symbols denote
 * *guest* addresses, not C entry points, even when taken from C. */
int64_t air_e2k_gateway(AirE2kEntry *entry);
extern const unsigned char air_e2k_guest_leave[], air_e2k_native_call[];
extern const unsigned char air_e2k_guest_setjmp[], air_e2k_guest_longjmp[];
extern const unsigned char air_e2k_guest_call[], air_e2k_guest_call_args[];
extern const unsigned char air_e2k_guest_bp[], air_e2k_guest_zero[];
extern const unsigned char air_e2k_native_thunk[];
#endif
#endif
