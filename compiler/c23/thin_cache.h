#ifndef AIR_C23_THIN_CACHE_H
#define AIR_C23_THIN_CACHE_H
#include <stddef.h>

typedef struct { const void *data; size_t len; } AirThinCacheBytes;

typedef struct {
  AirThinCacheBytes preprocessed, own_summary, imports, backend_identity;
  const char *const *argv;
  size_t argc;
} AirThinCacheKey;

/* Private Linux x86-64 cache. Never use a shared or untrusted directory.
 * The caller must pass the exact preprocessed input consumed by replay,
 * effective ordered codegen/assembly arguments, and an identity describing
 * every other codegen input (tool binaries/dependencies, architecture, env,
 * working directory, logical source path, etc.). A build ID alone does not
 * cover unrecorded dependencies. Do not cache a non-hermetic backend.
 *
 * The cache directory must already exist, be owned by this user, and have
 * no group/other access. Entries contain the input bytes as well as native
 * code; the caller owns directory creation, retention and size policy.
 * get: 1 hit (caller frees *object), 0 absent/invalid, -1 cache unavailable.
 * put: 0 stored, -1 invalid/failed. Cache failure must not change native
 * output or turn a successful original compile into a failure.
 */
int air_thin_cache_get(const char *dir,const AirThinCacheKey *key,
                       unsigned char **object,size_t *len);
int air_thin_cache_put(const char *dir,const AirThinCacheKey *key,
                       const void *object,size_t len);
#endif
