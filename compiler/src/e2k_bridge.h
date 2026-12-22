#ifndef AIR_E2K_BRIDGE_H
#define AIR_E2K_BRIDGE_H

/* Private e2k64 guest ABI. The gateway is the only native frame between
 * guest entry and exit. All code reached by guest CT, including thunks,
 * inherits that frame. No C function may be called by CT alone.
 *
 * r0..7: scalar argument words (including doubles); r0: result.
 * r8: return PC, r9: &argv[8] if present, r10: AirE2kEntry *.
 * r11: guest frame pointer, r12: guest stack pointer, r13..15: scratch.
 * g16/g17: guest TLS selectors (tls[0]/tls[1]), mirrored in the host thread; never use g12/g13.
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
#define AIR_E2K_TLS0 16
#define AIR_E2K_TLS1 17
/* Compatibility aliases for callers still using Fs/Gs slot names. */
#define AIR_E2K_FS AIR_E2K_TLS0
#define AIR_E2K_GS AIR_E2K_TLS1

/* Experimental linkage bypass. A low-pressure non-leaf mirrors its
 * canonical [FP,LR] in r25/r24. Native calls, restored contexts and
 * full-pool guest callees (even leaves) may invalidate both. They set
 * pred31 to request a refill at a mirrored caller's continuation. */
#ifndef AIR_E2K_LINK_BYPASS
#define AIR_E2K_LINK_BYPASS 0
#endif
#if AIR_E2K_LINK_BYPASS
#define AIR_E2K_MIRROR_LR 24
#define AIR_E2K_MIRROR_FP 25
#define AIR_E2K_RESEED 31
#define AIR_E2K_E_SENTINEL 136
#endif

/* Profiling is a separate build. Production code has no counter writes,
 * profile-only host calls or frame walks on the hot path. */
#ifndef AIR_E2K_PROFILE
#define AIR_E2K_PROFILE 0
#endif
#if AIR_E2K_PROFILE
#define AIR_E2K_T_SAMPLE 152
#define AIR_E2K_T_SAVES 160
#define AIR_E2K_T_TASK_SAVES 168
#define AIR_E2K_T_JUMPS 176
#define AIR_E2K_T_TRANSFERS 184
#define AIR_E2K_T_POLLS 192
#define AIR_E2K_T_STOPS 200
#define AIR_E2K_DEPTH_LAST 32
#endif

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
#if AIR_E2K_LINK_BYPASS
#define AIR_E2K_E_SAVED_G 152
#else
#define AIR_E2K_E_SAVED_G 136
#endif
#define AIR_E2K_T_TLS0 0
#define AIR_E2K_T_TLS1 8
#define AIR_E2K_T_FS AIR_E2K_T_TLS0
#define AIR_E2K_T_GS AIR_E2K_T_TLS1
#define AIR_E2K_T_PENDING 16
#define AIR_E2K_T_EVENTS 112
#define AIR_E2K_T_POLL 120
#define AIR_E2K_T_STOP 128
#define AIR_E2K_T_POLLING 136
#define AIR_E2K_T_OWNER 144
#define AIR_E2K_TASK_OWNER 88
#define AIR_E2K_TASK_TLS0 96
#define AIR_E2K_TASK_FS AIR_E2K_TASK_TLS0
#define AIR_E2K_C_PC 0
#define AIR_E2K_C_SP 8
#define AIR_E2K_C_FP 16
#define AIR_E2K_C_SCOPE 24
#define AIR_E2K_C_STACK_HI 32
#define AIR_E2K_C_G26 40

#if !defined(__ASSEMBLER__) && !defined(AIR_E2K_ASM)
#include <stddef.h>
#include <stdint.h>

typedef struct AirE2kEntry AirE2kEntry;

/* No pointers into a save pad. Unwinding runtimes copy this by value and
 * free the old pad. Zero scope denotes a never-entered task. TLS selectors
 * are omitted intentionally: the scheduler selects tls[0] before resuming. */
typedef struct {
  uint64_t pc, sp, fp, scope, stack_hi;
  uint64_t g[6]; /* Callee-saved guest local globals %g26..%g31 */
} AirE2kContext;

/* Only the scheduler can reattach a detached task. A generic exception
 * pad intentionally does not carry the additional scheduler provenance. */
typedef struct {
  AirE2kContext guest;
  uint64_t owner, task;
} AirE2kTaskContext;

#if AIR_E2K_PROFILE
/* The assembler updates the leading six words. Other counters are
 * maintained in C. Only the owner thread reads/writes its statistics. */
typedef struct {
  uint64_t saves, task_saves, jumps, transfers, polls, stops;
  uint64_t entries, callbacks, active_peak, ffi;
  uint64_t ffi_max_depth, ffi_max_stack, incomplete_walks;
  uint64_t switches, fresh, rebinds, rejected, propagated, stale;
  uint64_t depth[AIR_E2K_DEPTH_LAST + 1]; /* final bin includes deeper chains */
} AirE2kProfile;
#endif

typedef struct {
  /* Host-mirrored guest TLS selector bank (mapped to %g16/%g17 on entry).
   * Anonymous fs/gs aliases preserve source compatibility for C runtimes. */
  union {
    uint64_t tls[2];
    struct {
      uint64_t fs, gs;
    };
  };
  AirE2kContext pending; /* nonzero pc: propagate through native returns */
  AirE2kEntry *active;
  uint64_t events; /* atomic through air_e2k_request/take_events */
  void (*poll)(AirE2kEntry *);
  uint64_t stop, polling; /* owner thread only */
  uint64_t owner; /* unique for this host thread, independent of TLS reuse */
#if AIR_E2K_PROFILE
  void (*sample)(AirE2kEntry *);
  AirE2kProfile stats;
#endif
} AirE2kThread;

struct AirE2kEntry {
  AirE2kThread *thread;
  uint64_t scope, leave, pc, sp, fp;
  const int64_t *tail;
  AirE2kEntry *parent;
  int64_t words[AIR_E2K_ARG_WORDS]; /* incoming args, then STK_* scratch */
  uint64_t stack_hi; /* follows the current task across stack switches */
#if AIR_E2K_LINK_BYPASS
  uint64_t sentinel[2]; /* original profiling FP and native leave PC */
#endif
  uint64_t saved_g[6]; /* %g26..%g31 preserved across native C calls */
  /* The root mapping is reused by later C entries, never by a detached
   * task. Its native scope is immutable even while task scopes change. */
  uint64_t native_scope, native_lo, native_top;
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
/* Native return hook for the scheduler only. Before launching a gateway,
 * set entry->native_lo to the first usable byte of its own stack mapping.
 * [low, high) is the task's *separate* allocation, not the C data stack.
 * A success queues the transfer; the host must return normally. */
int air_e2k_task_restore(AirE2kEntry *entry, const void *pad,
                         uint64_t low, uint64_t high);
/* PC of the native gate's guest caller at depth zero; higher depths
 * follow guest frames. The caller supplies the mapped guest stack range. */
uint64_t air_e2k_caller(const AirE2kEntry *entry, size_t depth,
                        uint64_t stack_lo, uint64_t stack_hi);

/* The only C-callable symbol in e2k_gateway.S. The other symbols denote
 * *guest* addresses, not C entry points, even when taken from C. */
int64_t air_e2k_gateway(AirE2kEntry *entry);
extern const unsigned char air_e2k_guest_leave[], air_e2k_native_call[];
extern const unsigned char air_e2k_guest_task_save[];
extern const unsigned char air_e2k_guest_setjmp[], air_e2k_guest_longjmp[];
extern const unsigned char air_e2k_guest_call[], air_e2k_guest_call_args[];
extern const unsigned char air_e2k_guest_bp[], air_e2k_guest_zero[];
extern const unsigned char air_e2k_native_thunk[];
#endif
#endif
