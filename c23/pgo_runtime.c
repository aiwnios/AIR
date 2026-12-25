/* Native C AOT PGO runtime linked into -fprofile-generate executables.
 * Collects per-TU AirPgoTuRec descriptors concatenated by the ELF linker into
 * [__start___air_pgo_recs, __stop___air_pgo_recs) and merges them atomically
 * into an AIPGO001 v2 profile on process exit (AIR_PGO_OUT overrides path). */
#include "air/pgo.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
  const char *name;
  uint64_t cfg_hash;
  uint64_t nblocks;
  uint64_t *counts;
  uint64_t build_id;
  const char *default_path;
} AirPgoTuRec;

/* Anchor symbol pulled by -Wl,-u,__air_pgo_rt_anchor so the destructor is
 * always linked when -fprofile-generate is passed at link time. */
const int __air_pgo_rt_anchor = 1;

extern const AirPgoTuRec __start___air_pgo_recs[] __attribute__((weak));
extern const AirPgoTuRec __stop___air_pgo_recs[] __attribute__((weak));

__attribute__((destructor))
static void __air_pgo_flush_at_exit(void) {
  if (!__start___air_pgo_recs || !__stop___air_pgo_recs ||
      __start___air_pgo_recs >= __stop___air_pgo_recs)
    return;
  const char *out_path = getenv("AIR_PGO_OUT");
  uint64_t build_id = 0;
  for (const AirPgoTuRec *r = __start___air_pgo_recs; r < __stop___air_pgo_recs; r++) {
    if (!out_path && r->default_path && *r->default_path)
      out_path = r->default_path;
    if (!build_id && r->build_id)
      build_id = r->build_id;
  }
  if (!out_path || !*out_path)
    out_path = "default.airpgo";

  AirPgoProfile prof;
  air_pgo_profile_init(&prof);
  air_pgo_profile_set_build_id(&prof, build_id);
  for (const AirPgoTuRec *r = __start___air_pgo_recs; r < __stop___air_pgo_recs; r++) {
    if (!r->name || !r->counts || !r->nblocks ||
        r->nblocks > AIR_PGO_MAX_INSTRUMENT_BLOCKS)
      continue;
    (void)air_pgo_profile_add_ex(&prof, r->name, r->cfg_hash, r->counts,
                                 (unsigned)r->nblocks, NULL);
  }
  if (prof.count > 0 && !air_pgo_profile_merge_save(&prof, out_path)) {
    fprintf(stderr, "air-pgo: warning: failed to save profile to %s\n", out_path);
  }
  air_pgo_profile_free(&prof);
}
