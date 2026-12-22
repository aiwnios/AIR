#ifndef AIR_INTERNAL_INTERPRET_H
#define AIR_INTERNAL_INTERPRET_H
#include "air/interpret.h"

/* Run a scalar function whose IR already passed air_scalar_validate_memory()
 * for the same `guest_bytes`. Every argument/memory check and the execution
 * semantics are identical to air_interpret_memory(); only the O(values)
 * validation walk is skipped. Callers must own that proof (for example a
 * decoded AIRBC program that was validated when it was decoded). */
AirInterpretStatus air_interpret_memory_prevalidated(const AirFunction *f,
                                                     const uint64_t *args, size_t argc,
                                                     uint64_t fuel, size_t guest_bytes,
                                                     uint64_t *result);

#endif
