#pragma once
#include <stdlib.h>
#include <string.h>

/* Resolved placement flags live for one compile request/cohort. The legacy
 * environment is interpreted only at request entry, never by row solvers.
 * A subsequent request (including in the same process) resolves anew. */
typedef unsigned AirCsrRequestFlags;
enum {
  AIR_CSR_CANONICAL = 1u << 0,
  AIR_CSR_CROSS = 1u << 1,
  AIR_CSR_TRACE = 1u << 2,
  AIR_CSR_PHASE = 1u << 3,
  AIR_CSR_TRUE_COHORT = 1u << 4,
  AIR_CSR_COHORT_TRACE = 1u << 5
};

static inline AirCsrRequestFlags air_csr_request_flags(void) {
  AirCsrRequestFlags flags = 0;
  const char *mode = getenv("AIR_NATIVE_CSR_ROWS");
  if (mode) {
    if (!strcmp(mode, "1")) flags = AIR_CSR_CANONICAL;
    else if (!strcmp(mode, "2")) flags = AIR_CSR_CANONICAL | AIR_CSR_CROSS;
  }
  if (flags) {
    if (getenv("AIR_NATIVE_CSR_ROWS_TRACE")) flags |= AIR_CSR_TRACE;
    const char *cohort = getenv("AIR_NATIVE_TRUE_COHORT");
    if (cohort && !strcmp(cohort, "1")) {
      flags |= AIR_CSR_TRUE_COHORT;
      if (getenv("AIR_NATIVE_TRUE_COHORT_TRACE")) flags |= AIR_CSR_COHORT_TRACE;
    }
  }
#ifdef AIR_CSR_PHASE_TRACE
  if (getenv("AIR_NATIVE_CSR_ROWS_PHASE")) flags |= AIR_CSR_PHASE;
#endif
  return flags;
}
