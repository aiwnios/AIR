#ifndef AIR_HOLYC_BATCH_H
#define AIR_HOLYC_BATCH_H

#include <stdbool.h>
#include <string.h>

/* Internal native build-tree invocation contract; neither a public
 * compiler ABI nor an entry point for running untrusted source. */
#define AIR_HOLYC_BATCH_FLAG "aircc-jit"
#define AIR_HOLYC_CLASSIC_BRIDGE_FLAG "aircc-templeos-bridge"
#define AIR_HOLYC_REGVA_FLAG "aircc-aiwn-sysv"
#define AIR_HOLYC_PROJECT_FLAG "aircc-project"
#define AIR_HOLYC_PROJECT_LETTER "U"
#define AIR_HOLYC_PROJECT_PREFIX AIR_HOLYC_PROJECT_LETTER ":/"
#define AIR_HOLYC_BATCH_PATH_LIMIT 500 /* leaves room for 512-byte VFS joins */

static inline bool air_holyc_batch_include(const char *path, bool directories) {
  if (!path || !*path) return false;
  for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.' ||
          *p == ' ' || (directories && *p == '/')))
      return false;
  return true;
}

static inline bool air_holyc_batch_source_suffix(const char *path) {
  const char *suffix = strrchr(path, '.');
  return suffix && (!strcmp(suffix, ".HC") || !strcmp(suffix, ".hc"));
}

#endif
