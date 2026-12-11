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

/* Explicitly opt into native scalar load/store. Generated classes that use
 * memory require air.runtime.NativeMemory at runtime. Only compile trusted
 * input and pass live, in-bounds native addresses to generated methods.
 * Otherwise the JVM may crash or process memory may be corrupted. No native
 * calls, host symbols or frame addresses are supported. */
int air_compile_jvm_unsafe(const AirFunction *f, const char *class_name,
                           const char *method_name, AirMachineCode *code,
                           AirCompileError *error);
#ifdef __cplusplus
}
#endif
#endif
