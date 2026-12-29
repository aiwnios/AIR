/* Private, opt-in phase diagnostics; normal code uses no clocks or I/O. */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline clock_t air_x64_phase_begin(void) {
  static int cached = -1;
  int enabled = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (enabled < 0) {
    const char *opt = getenv("AIR_X64_PHASE_STATS");
    enabled = opt && !strcmp(opt, "1");
    __atomic_store_n(&cached, enabled, __ATOMIC_RELEASE);
  }
  return enabled ? clock() : (clock_t)-1;
}

static inline void air_x64_phase_end(clock_t start, const char *stage,
    const char *name, unsigned nb, unsigned nv, unsigned work, unsigned changed) {
  if (start == (clock_t)-1) return;
  clock_t end = clock();
  if (end == (clock_t)-1) return;
  fprintf(stderr, "air-x64-phase %s fn=%s nb=%u nv=%u work=%u changed=%u cpu_us=%.1f\n",
          stage, name ? name : "-", nb, nv, work, changed,
          ((double)end-(double)start)*(1000000.0/CLOCKS_PER_SEC));
}
