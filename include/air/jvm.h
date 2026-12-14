#ifndef AIR_JVM_H
#define AIR_JVM_H
#include "air.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Emits one public static method directly into a Java class file. Class names
 * are slash-separated ASCII identifiers; method names are single identifiers.
 * All AIR integers, including predicates, use the JVM long ABI; floats use
 * float or double according to the AIR value type. No native address space.
 * Input is borrowed, not optimized or modified. Caller supplies an empty code
 * buffer and releases successful output with air_machine_code_dispose(). */
int air_compile_jvm(const AirFunction *f, const char *class_name,
                    const char *method_name, AirMachineCode *code,
                    AirCompileError *error);

/* Explicitly opt into native scalar load/store and bounded private frames.
 * Generated classes that use memory require air.runtime.NativeMemory.
 * Only compile trusted input and pass live, in-bounds caller addresses,
 * which are not covered by the private frame's bounds checks. Otherwise the
 * JVM may crash or process memory may be corrupted. No native calls or host
 * symbols are implicitly resolved. Segment loads require explicit per-thread
 * bindings via air.runtime.TaskContext. Frame addresses cannot escape. */
int air_compile_jvm_unsafe(const AirFunction *f, const char *class_name,
                           const char *method_name, AirMachineCode *code,
                           AirCompileError *error);
typedef struct { unsigned value, index; } AirJvmBinding;
/* Half-open AIR block interval. Earlier entries have precedence. The catch
 * block starts with an empty operand stack; the JVM exception is discarded. */
typedef struct {
  unsigned first, end, handler;
  const char *type; /* JVM internal name of the caught Throwable subclass */
} AirJvmExceptionRegion;
typedef struct {
  const char *name;
  const AirFunction *function;
  const AirJvmBinding *calls;   /* AIR_CALL value -> method index */
  size_t ncalls;
  const AirJvmBinding *globals; /* zero-offset data/short address value -> global index */
  size_t nglobals;
  unsigned returns_void; /* Emit JVM V; AIR_RET's integer operand is a dummy. */
  const AirJvmBinding *addresses; /* data/short address value -> import array index */
  size_t naddresses;
  const AirJvmBinding *blobs; /* AIR_DATA_ADDR value -> module blob index */
  size_t nblobs;
  const unsigned *managed_calls; /* fixed indirect AIR_CALL value IDs, disjoint from calls */
  size_t nmanaged_calls;
  const AirJvmExceptionRegion *exceptions;
  size_t nexceptions;
} AirJvmMethod;
typedef struct { const char *name; uint64_t initial; } AirJvmGlobal;

/* Emits one class with direct static calls and shared 64-bit integer fields.
 * Symbolic addresses cannot escape their call or 8-byte load/store. Direct
 * calls may be short or use a symbolic AIR_DATA_ADDR/AIR_SHORT_ADDR operand.
 * Every call must be explicitly bound. A managed_calls[] site accepts only
 * a matching registered Java handle, never a native address. Managed calls
 * need the Java 22+ runtime but do not require native-memory opt-in. A void
 * direct call has no usable result; its value ID may only be used as the
 * dummy AIR_RET in a void method.
 * native_memory also permits the raw
 * load/store and bounded private frames described above, not native calls.
 * All inputs are borrowed; successful output is owned as in air_compile_jvm. */
int air_compile_jvm_module(const char *class_name,
                           const AirJvmMethod *methods, size_t nmethods,
                           const AirJvmGlobal *globals, size_t nglobals,
                           int native_memory, AirMachineCode *code,
                           AirCompileError *error);
/* Like air_compile_jvm_module, with an ordered list of zero-parameter method
 * indices. After initializing global fields, JVM class initialization calls
 * these methods in order (duplicates are allowed) and discards results.
 * An empty list is identical to air_compile_jvm_module. Normal JVM class
 * initialization governs one-time execution and exception propagation. */
int air_compile_jvm_module_init(const char *class_name,
                                const AirJvmMethod *methods, size_t nmethods,
                                const AirJvmGlobal *globals, size_t nglobals,
                                const unsigned *initializers, size_t ninitializers,
                                int native_memory, AirMachineCode *code,
                                AirCompileError *error);
typedef struct {
  const char *class_name;  /* External JVM class, slash-separated internal name. */
  const char *method_name; /* Accessible static method of that class. */
  const char *descriptor;  /* J/F/D arguments; optional final [J copies a private packed argv. J/F/D/V result. */
  uint64_t frame_borrow_args; /* Bit i permits a synchronous, bounds-checked borrow of word arg i. Never retain it. */
} AirJvmImport;

/* Checked scalar memory ABI. The embedder provides a trusted Java class that
 * checks each access against the active guest before any dereference. The class
 * implements loadI8/U8/I16/U16/I32/U32/64/F32/F64, store8/16/32/64/F32/F64,
 * allocateFrame(size,padding) and freeFrame with the NativeMemory descriptors.
 * No global/address/blob providers, indirect calls, packed argv, native segment
 * accesses, atomics or bulk memory operations. Imports remain explicitly trusted. */
int air_compile_jvm_module_checked(const char *class_name,
                                   const AirJvmMethod *methods,size_t nmethods,
                                   const AirJvmImport *imports,size_t nimports,
                                   const char *memory_class,AirMachineCode *out,AirCompileError *error);

/* Like air_compile_jvm_module_init, with explicitly trusted Java static
 * imports. Call binding indices first select local methods, then imports:
 * index nmethods+i names imports[i]. Initializers still select only local
 * methods. With native_memory, addresses[] can bind data/short address values
 * to ()J imports. Those indices are relative to imports[], without the local
 * method count. The import supplies a live native base address and the host
 * owns its bounds and lifetime. AIR_DATA_ADDR adds its byte addend to that base.
 * Import classes are resolved by the JVM, not by AIR; no reflection or host
 * address lookup is emitted. Inputs are borrowed. */
int air_compile_jvm_module_linked(const char *class_name,
                                  const AirJvmMethod *methods, size_t nmethods,
                                  const AirJvmGlobal *globals, size_t nglobals,
                                  const unsigned *initializers, size_t ninitializers,
                                  const AirJvmImport *imports, size_t nimports,
                                  int native_memory, AirMachineCode *code,
                                  AirCompileError *error);
typedef struct { const uint8_t *bytes; size_t size; unsigned alignment; } AirJvmBlob;

/* Each explicitly bound blob becomes independent native storage for this
 * Java class (including its class loader). AIR copies bytes into the classfile;
 * addresses are created lazily by air.runtime.ModuleBlobs, not by the compiler.
 * Requires native-memory opt-in. The caller must keep the generated Class
 * reachable until every user of its escaped raw addresses has stopped.
 * AIR_DATA_ADDR's byte addend must identify a byte of the bound blob. */
int air_compile_jvm_module_with_data(const char *class_name,
                                     const AirJvmMethod *methods, size_t nmethods,
                                     const AirJvmGlobal *globals, size_t nglobals,
                                     const unsigned *initializers, size_t ninitializers,
                                     const AirJvmImport *imports, size_t nimports,
                                     const AirJvmBlob *blobs, size_t nblobs,
                                     int native_memory, AirMachineCode *code,
                                     AirCompileError *error);
#ifdef __cplusplus
}
#endif
#endif
