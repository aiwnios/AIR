#ifndef AIR_BC_VM_H
#define AIR_BC_VM_H

/* AIRBC Profile 4 — Fully Computable General-Purpose VM (AirBcVm).
 *
 * Profiles 1–3 intentionally restrict execution to bounded pure scalar IR or
 * direct-call bundles without host interaction. Profile 4 lifts those limits
 * into a portable bytecode execution engine that runs in pure C11 everywhere
 * (including WASM/Emscripten) while exposing a tiering hook so native hosts
 * (x86-64, AArch64, RV64, s390x, E2K) can transparently JIT-compile hot
 * functions via the existing AIR backend. */

#include "interpret.h"
#include "posit.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  AIR_VM_DEFAULT_MEM_BYTES = 16u * 1024u * 1024u, /* 16 MiB linear guest space */
  AIR_VM_DEFAULT_STACK_BYTES = 1024u * 1024u,     /* 1 MiB top-down guest stack */
  AIR_VM_DEFAULT_MAX_DEPTH = 1024u,
  AIR_VM_DEFAULT_HOT_THRESHOLD = 1000u,
  AIR_VM_MAX_JMP_BUFS = 256u
};

/* Execution tier policy selected at VM creation or per CLI invocation. */
typedef enum {
  AIR_VM_MODE_AUTO = 0,      /* Interpret cold code; JIT when hot & supported */
  AIR_VM_MODE_INTERPRET = 1, /* Force pure C11 interpreter (WASM-safe) */
  AIR_VM_MODE_JIT = 2        /* Request JIT compilation immediately if available */
} AirVmExecMode;

/* Forward declaration for callbacks. */
typedef struct AirBcVm AirBcVm;

/* Signature of a JIT-compiled entry point installed in func_table[].
 * The callee receives the VM pointer so it can access guest memory, host
 * imports, and unwind state using the same contract as interpreted frames. */
typedef AirInterpretStatus (*AirVmCompiledFn)(AirBcVm *vm,
                                              const uint64_t *args,
                                              size_t argc,
                                              uint64_t *result);

/* Host-FFI import callback. Guest pointers are passed as uint64_t offsets
 * into vm->mem_base; the host translates and bounds-checks them via
 * air_vm_read/write/ptr. */
typedef AirInterpretStatus (*AirVmHostFn)(AirBcVm *vm,
                                          void *user_ctx,
                                          const uint64_t *args,
                                          size_t argc,
                                          uint64_t *result);

/* Named host-FFI import slot registered before or after loading functions. */
typedef struct {
  const char *name;
  AirVmHostFn fn;
  void *user_ctx;
} AirVmHostImport;

/* Optional native JIT tiering compiler hook. Returning AIR_INTERPRET_OK with
 * *entry_out != NULL installs the compiled function in the VM's cache; any
 * other return leaves the function executing in the interpreter so fallback is
 * always total and lossless. */
typedef AirInterpretStatus (*AirVmJitCompiler)(void *jit_ctx,
                                               const AirFunction *fn,
                                               unsigned func_idx,
                                               AirVmCompiledFn *entry_out,
                                               void **jit_handle_out);
typedef void (*AirVmJitFreeFn)(void *jit_ctx, void *jit_handle);

/* Per-function entry in the VM's indirect call table. */
typedef struct {
  const AirFunction *fn;       /* Borrowed or owned depending on owner_bundle */
  const char *name;            /* Optional owned NUL-terminated symbol name */
  AirType *arg_types;          /* Optional owned signature array (argc items) */
  AirType ret_type;
  uint64_t exec_count;         /* Incremented on each invocation for tiering */
  uint64_t hot_threshold;      /* Invocations before JIT hook is consulted */
  AirVmCompiledFn compiled_entry;
  void *jit_handle;            /* Opaque handle passed to jit_free on dispose */
  uint8_t is_vararg;
  uint8_t jit_attempted;       /* Prevents repeatedly retrying failed compiles */
  /* Host-import binding (AIR_VM_IMPORT_NONE when the entry is ordinary AIR).
   * A bound entry dispatches AIR_CALL to imports[import_idx] instead of
   * interpreting a body; fn may be NULL for a pure import stub. */
  int import_idx;
  unsigned argc;               /* Declared arity when fn is NULL */
  unsigned max_local;          /* Max values in one block; sizes the scratch area */
  int8_t *arity;               /* Per-value air_mode_arity(), cached for dispatch */
  uint8_t uses_va_start;       /* Contains AIR_SYSV_VA_START; reserve va area */
  unsigned frame_total;        /* Host stack bytes reserved per activation */
  unsigned pin_bytes;          /* Pin home bytes inside frame_total */
  unsigned va_gp, va_sse, va_stack; /* Fixed-arg register classification */
} AirVmFuncEntry;

enum { AIR_VM_IMPORT_NONE = -1, AIR_VM_CODE_STRIDE = 16 };

/* Saved virtual-var slot captured by air_vm_setjmp. */
typedef struct {
  uint64_t word;
  uint8_t initialized;
} AirVmSlot;

/* Saved execution frame snapshot for structured setjmp/longjmp unwinding.
 * Storing the snapshot inside the VM rather than inside guest memory keeps
 * host pointers and frame invariants safe from guest memory corruption. */
typedef struct {
  uint8_t active;
  uint64_t env_guest_addr;
  unsigned depth;
  unsigned block_idx;
  unsigned next_val;
  unsigned call_dst;
  uint64_t guest_sp;
  uint64_t stack_mark;
  AirVmSlot *slots;
  unsigned nslots;
} AirVmJmpBuf;

/* Free-list header prepended to every guest heap allocation. Kept in guest
 * memory at an 8-byte-aligned offset so free/coalesce needs no side table. */
enum { AIR_VM_ALLOC_MAGIC = 0x41564D48u }; /* "AVMH" */

/* Configuration passed to air_vm_create. Zeroed fields pick safe defaults. */
typedef struct {
  size_t mem_bytes;            /* Linear guest space size (0 -> 16 MiB) */
  size_t stack_bytes;          /* Guest stack reservation at top of memory */
  unsigned max_depth;          /* Call-stack frame cap (0 -> 1024) */
  uint64_t hot_threshold;      /* Calls before JIT promotion (0 -> 1000) */
  AirVmExecMode mode;          /* AUTO / INTERPRET / JIT */
  AirVmJitCompiler jit_compile;/* Optional native JIT backend callback */
  AirVmJitFreeFn jit_free;     /* Optional releaser for jit_handle */
  void *jit_ctx;
} AirVmConfig;

/* Shared, reference-counted state for one guest address space. A single
 * AirBcVm owns it in the classic single-threaded use; air_vm_create_thread()
 * attaches more per-thread VMs to the same memory, function table, imports
 * and heap. Configuration of the shared tables must happen before threads
 * start (or be externally serialized). */
typedef struct AirVmShared {
  /* Linear guest address space: [0, heap_limit) heap, [heap_limit, mem_size)
   * top-down call/alloca stack for the primary thread. Address 0 is guest
   * NULL. */
  uint8_t *mem_base;
  size_t mem_size;
  size_t heap_base;
  size_t heap_top;
  size_t heap_limit;
  size_t heap_ceiling;        /* heap_limit minus thread stack carves */
  size_t stack_carved;        /* stack windows taken below heap_limit */
  size_t free_head;           /* Guest offset of the first free block, or SIZE_MAX */
  size_t stack_bytes;

  /* Indirect call function table (indexed by func_idx). */
  AirVmFuncEntry *func_table;
  size_t nfuncs;
  size_t func_cap;

  /* Named host-FFI import table. */
  AirVmHostImport *imports;
  size_t nimports;
  size_t import_cap;

  /* Synthetic code window for indirect calls (0 = raw-index legacy mode). */
  uint64_t code_base;
  uint64_t *data_bases;        /* data_bases[data_idx] = guest base, 0 unmapped */
  size_t ndata;
  size_t data_cap;
  uint64_t *tls_offsets;       /* tls_offsets[tls_idx] = offset from FS base */
  size_t ntls;
  size_t tls_cap;

  /* Threading state owned by the VM implementation. */
  unsigned refcount;          /* AirBcVm handles + explicit shared owners */
  unsigned nthreads;          /* Live AirBcVm handles attached */
  void *alloc_lock;           /* Mutex guarding the heap and shared tables */
  void *sync_lock;            /* Mutex guarding the blocking-primitive table */
  void *sync_table;           /* Internal AirVmSync array */
  size_t nsync;
  size_t sync_cap;
  void *atomic_locks;         /* Striped locks for unaligned guest atomics */
  void *jit_lock;             /* Serializes compilation and publication */
  AirVmJitFreeFn jit_free;    /* Releases published jit_handles */
  void *jit_ctx;
} AirVmShared;

/* Opaque-friendly per-thread VM handle. The first fields mirror shared
 * configuration for embedders and JIT stubs; they are refreshed by the
 * registration APIs and must be treated as read-only. */
struct AirBcVm {
  AirVmShared *shared;

  /* Immutable views of the shared address space (memory configuration never
   * changes after creation). */
  uint8_t *mem_base;
  size_t mem_size;
  size_t heap_base;
  size_t heap_limit;
  size_t stack_bytes;

  /* Call/import/data views, refreshed on registration. */
  AirVmFuncEntry *func_table;
  size_t nfuncs;
  AirVmHostImport *imports;
  size_t nimports;
  uint64_t code_base;
  uint64_t *data_bases;
  size_t ndata;

  /* Per-thread stack state. */
  uint64_t guest_sp;
  uint64_t stack_floor;        /* Lowest address this thread's stack may use */
  int owns_stack_window;      /* Stack window carved below heap_limit */
  size_t stack_carve_end;     /* shared->stack_carved after this thread's carve */

  /* Tiering configuration. */
  AirVmExecMode mode;
  uint64_t hot_threshold;
  AirVmJitCompiler jit_compile;
  AirVmJitFreeFn jit_free;
  void *jit_ctx;

  /* Active call stack & unwind table for setjmp/longjmp and HolyC try/catch. */
  void *frames;                /* Internal AirVmFrame array */
  unsigned max_depth;
  unsigned depth;
  AirVmJmpBuf jmp_bufs[AIR_VM_MAX_JMP_BUFS];
  uint64_t unwind_val;
  uint64_t unwind_env;
  uint8_t unwinding;

  /* Execution accounting. */
  uint64_t fuel_remaining;
  uint64_t last_jit_hits;
  uint64_t last_interp_calls;

  uint64_t seg_base_fs;        /* Guest base for AIR_SEG_LOAD / x64 FS accesses */
  uint64_t seg_base_gs;        /* Guest base for x64 GS accesses */

  /* Blocking-primitive objects referenced by this thread. Their per-thread
   * reference is dropped (and unused objects destroyed) on thread exit. */
  void *sync_refs;
  size_t nsync_refs;
  size_t sync_refs_cap;

  /* Spawned-thread handle state (air_vm_spawn / air_vm_join). */
  void *os_thread;             /* Internal thread handle */
  int thread_started;
  uint64_t thread_result;
  AirInterpretStatus thread_status;
  unsigned thread_entry;
  uint64_t *thread_args;
  size_t thread_argc;
  uint64_t thread_fuel;
  uint64_t thread_fuel_used;

  /* Human-readable detail for the last failed execution (empty on success). */
  char diagnostic[192];
};

/* Returns 1 when the host architecture has an AIR native JIT backend
 * (x86-64, AArch64, RV64, s390x, E2K) and 0 on portable/WASM targets. */
int air_vm_host_supports_jit(void);

/* Lifecycle. air_vm_create() makes a single-threaded VM with its own shared
 * address space; air_vm_free() releases that handle (and the address space
 * with the last handle). */
AirBcVm *air_vm_create(const AirVmConfig *config, AirInterpretStatus *error);
void air_vm_free(AirBcVm *vm);

/* Multi-threaded execution. air_vm_shared_create() returns an address space
 * with one explicit owner reference; air_vm_create_thread() attaches a
 * per-thread VM (own stack, TLS segment bases, unwind table, fuel). The
 * shared address space, heap, function table and import table are common.
 * Threads must synchronize with guest atomics or the blocking primitives
 * below. air_vm_shared_release() drops the explicit owner reference. */
AirVmShared *air_vm_shared_create(const AirVmConfig *config, AirInterpretStatus *error);
AirBcVm *air_vm_create_thread(AirVmShared *shared, const AirVmConfig *config,
                              AirInterpretStatus *error);
void air_vm_shared_release(AirVmShared *shared);
unsigned air_vm_thread_count(const AirBcVm *vm);

/* Run entry on a new operating-system thread sharing parent's address space.
 * The caller owns the returned handle and must air_vm_join() it (which also
 * releases it) or air_vm_free() it. The argument vector is copied. Spawning
 * requires a build with threads (C11 threads or pthreads); wasm builds
 * return AIR_INTERPRET_UNSUPPORTED. */
AirInterpretStatus air_vm_spawn(AirBcVm *parent, unsigned entry,
                                const uint64_t *args, size_t argc,
                                uint64_t fuel, AirBcVm **thread_out);
AirInterpretStatus air_vm_join(AirBcVm *thread, uint64_t *result, uint64_t *fuel_used);
const char *air_vm_diagnostic(const AirBcVm *vm);

/* Blocking primitives are pre-registered as host imports on every VM:
 *   __air_futex_wait(u32 *addr, u32 expected) -> 0 woken / 1 not equal
 *   __air_futex_wake(u32 *addr, u32 count)     -> woken count
 *   __air_mutex_lock(mtx *, int try)           -> 0 acquired / 1 busy
 *   __air_mutex_unlock(mtx *)
 *   __air_cond_wait(cond *, mtx *)
 *   __air_cond_signal(cond *) / __air_cond_broadcast(cond *)
 *   __air_thread_yield()
 * Objects are host mutex/condition pairs keyed by guest address; guest
 * storage is not interpreted beyond the futex word. */

/* Register a function in func_table. Returns its index in *idx_out (if
 * non-NULL). The AirFunction must remain valid for the VM's lifetime. */
AirInterpretStatus air_vm_add_function(AirBcVm *vm,
                                       const AirFunction *fn,
                                       const char *name,
                                       const AirType *arg_types,
                                       AirType ret_type,
                                       unsigned *idx_out);

/* Load all functions from a decoded immutable AirScalarBundle. */
AirInterpretStatus air_vm_load_bundle(AirBcVm *vm,
                                      const AirScalarBundle *bundle);

/* Look up a registered function index by symbol name. Returns -1 if absent. */
int air_vm_find_function(const AirBcVm *vm, const char *name);

/* Register or replace a named host-FFI import. */
AirInterpretStatus air_vm_register_import(AirBcVm *vm,
                                          const char *name,
                                          AirVmHostFn fn,
                                          void *user_ctx,
                                          unsigned *idx_out);
int air_vm_find_import(const AirBcVm *vm, const char *name);
AirInterpretStatus air_vm_call_import(AirBcVm *vm,
                                      unsigned import_idx,
                                      const uint64_t *args,
                                      size_t argc,
                                      uint64_t *result);

/* Bind an existing function-table entry (or a new import stub) to a host
 * import so guest AIR_CALL instructions can reach host services. These are
 * API extensions: no AIRBC wire format carries import bindings, and all
 * existing bundles decode and execute unchanged. */
AirInterpretStatus air_vm_bind_import(AirBcVm *vm,
                                      unsigned func_idx,
                                      const char *import_name);
AirInterpretStatus air_vm_bind_import_idx(AirBcVm *vm,
                                          unsigned func_idx,
                                          unsigned import_idx);
int air_vm_function_import(const AirBcVm *vm, unsigned func_idx);
AirInterpretStatus air_vm_add_import_function(AirBcVm *vm,
                                              const char *name,
                                              const char *import_name,
                                              unsigned argc,
                                              int is_vararg,
                                              AirType ret_type,
                                              unsigned *idx_out);

/* Guest data segments backing AIR_DATA_ADDR / AIR_SHORT_ADDR. data_idx is
 * the instruction's aux value; unmapped indices keep the historical raw
 * `imm` operand. air_vm_add_data allocates zeroed guest memory, copies the
 * initializer and maps it in one step. */
AirInterpretStatus air_vm_map_data(AirBcVm *vm, unsigned data_idx, uint64_t guest_addr);
AirInterpretStatus air_vm_add_data(AirBcVm *vm,
                                   const void *bytes,
                                   size_t len,
                                   size_t align,
                                   unsigned *data_idx_out,
                                   uint64_t *addr_out);
int air_vm_data_base(const AirBcVm *vm, unsigned data_idx, uint64_t *base_out);

/* Map an ELF TLS symbol index (AIR_CALL.x64_tls_gd / tls_gd_data_idx) to an
 * offset from the guest FS segment base. Unmapped TLS indices report
 * AIR_INTERPRET_UNSUPPORTED from the call. */
AirInterpretStatus air_vm_map_tls(AirBcVm *vm, unsigned tls_idx, uint64_t offset);
int air_vm_tls_offset(const AirBcVm *vm, unsigned tls_idx, uint64_t *offset_out);
/* Resolve a TLS symbol to fs_base + offset for IE/LE-style uses. Returns 0
 * when the FS base or the symbol mapping is missing. */
int air_vm_tls_addr(const AirBcVm *vm, unsigned tls_idx, uint64_t *addr_out);

/* Synthetic function code addresses for indirect AIR_CALL operands. base
 * must be nonzero and AIR_VM_CODE_STRIDE-aligned; passing 0 disables the
 * mapping and restores raw-index semantics. */
AirInterpretStatus air_vm_set_code_base(AirBcVm *vm, uint64_t base);
uint64_t air_vm_function_code_addr(const AirBcVm *vm, unsigned func_idx);

/* Guest segment bases for AIR_SEG_LOAD (FS) and AIR_X64_SEG_LOAD/STORE
 * (is_gs selects FS=0/GS=1). Zero clears the base; accesses then report
 * AIR_INTERPRET_UNSUPPORTED instead of touching host TLS. */
AirInterpretStatus air_vm_set_segment_base(AirBcVm *vm, int is_gs, uint64_t base);

/* Guest memory allocator (bump with free-list reuse and coalescing). */
AirInterpretStatus air_vm_alloc(AirBcVm *vm,
                                size_t size,
                                size_t align,
                                uint64_t *guest_addr_out);
AirInterpretStatus air_vm_free_mem(AirBcVm *vm, uint64_t guest_addr);

/* Bounds-checked guest memory access primitives (little-endian). */
AirInterpretStatus air_vm_read(const AirBcVm *vm,
                               uint64_t addr,
                               void *dst,
                               size_t len);
AirInterpretStatus air_vm_write(AirBcVm *vm,
                                uint64_t addr,
                                const void *src,
                                size_t len);
AirInterpretStatus air_vm_load_scalar(const AirBcVm *vm,
                                      uint64_t addr,
                                      unsigned width,
                                      int is_signed,
                                      int is_volatile,
                                      uint64_t *out);
AirInterpretStatus air_vm_store_scalar(AirBcVm *vm,
                                       uint64_t addr,
                                       unsigned width,
                                       int is_volatile,
                                       uint64_t val);
AirInterpretStatus air_vm_memcpy(AirBcVm *vm,
                                 uint64_t dst,
                                 uint64_t src,
                                 size_t len);
AirInterpretStatus air_vm_memset(AirBcVm *vm,
                                 uint64_t dst,
                                 uint8_t byte,
                                 size_t len);
AirInterpretStatus air_vm_memcmp(const AirBcVm *vm,
                                 uint64_t lhs,
                                 uint64_t rhs,
                                 size_t len,
                                 int *cmp_out);

/* First match of needle in [src, src+len) in guest memory, or 0. */
AirInterpretStatus air_vm_memchr(const AirBcVm *vm,
                                 uint64_t src,
                                 uint8_t needle,
                                 size_t len,
                                 uint64_t *match_out);

/* Bytes before the first NUL, read one byte at a time and never past it. */
AirInterpretStatus air_vm_strlen(const AirBcVm *vm,
                                 uint64_t src,
                                 uint64_t *len_out);

/* Structured setjmp / longjmp frame unwinding for HolyC try/catch.
 * air_vm_setjmp returns 0 on initial capture and signals AIR_INTERPRET_OK;
 * when air_vm_longjmp unwinds to it, the target frame resumes with the
 * non-zero unwind value (0 is normalized to 1 per C semantics). */
AirInterpretStatus air_vm_setjmp(AirBcVm *vm,
                                 uint64_t env_guest_addr,
                                 uint64_t *val_out);
AirInterpretStatus air_vm_longjmp(AirBcVm *vm,
                                  uint64_t env_guest_addr,
                                  uint64_t val);

/* Exact 2022-standard Posit32/Posit64 kernels wired directly to air/posit.h. */
uint32_t air_vm_posit32_add(uint32_t a, uint32_t b);
uint32_t air_vm_posit32_sub(uint32_t a, uint32_t b);
uint32_t air_vm_posit32_mul(uint32_t a, uint32_t b);
uint32_t air_vm_posit32_div(uint32_t a, uint32_t b);
uint64_t air_vm_posit64_add(uint64_t a, uint64_t b);
uint64_t air_vm_posit64_sub(uint64_t a, uint64_t b);
uint64_t air_vm_posit64_mul(uint64_t a, uint64_t b);
uint64_t air_vm_posit64_div(uint64_t a, uint64_t b);

/* Execute function index `entry` with `args[0..argc-1]` and program-wide
 * fuel budget (0 means unlimited in Profile 4). On success *result is set. */
AirInterpretStatus air_vm_exec(AirBcVm *vm,
                               unsigned entry,
                               const uint64_t *args,
                               size_t argc,
                               uint64_t fuel,
                               uint64_t *result,
                               uint64_t *fuel_used);

#ifdef __cplusplus
}
#endif

#endif
