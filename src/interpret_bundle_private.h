#ifndef AIR_INTERNAL_INTERPRET_BUNDLE_H
#define AIR_INTERNAL_INTERPRET_BUNDLE_H
#include "air/interpret.h"

typedef struct {
  AirFunction fn;
  AirType *arg_types;
  AirType ret_type;
  unsigned max_local;
} BundleFunction;

struct AirScalarBundle {
  size_t nfuncs;
  BundleFunction *funcs;
};

#endif
