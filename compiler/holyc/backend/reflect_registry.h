#ifndef AIR_HOLYC_REFLECT_REGISTRY_H
#define AIR_HOLYC_REFLECT_REGISTRY_H
#include "air/reflect.h"
#include <stdbool.h>

struct HcCHashClass;

/* Register an already-resolved class from the loaded HolyC compiler. Never
 * pass a C bootstrap class: the guest records have a different packed ABI.
 * The caller may supply the root's union keyword; nested guest records do
 * not retain it. Names and metadata are copied into the caller's registry. */
AirReflectTypeId air_holyc_reflect_class(AirReflectRegistry *reg,
    const struct HcCHashClass *cls, bool root_is_union);
#endif
