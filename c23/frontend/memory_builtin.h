#ifndef AIR_C23_MEMORY_BUILTIN_H
#  define AIR_C23_MEMORY_BUILTIN_H
#  include <stdbool.h>
#  include <stddef.h>
#  include <string.h>

typedef enum {
  BM_COPY, BM_MOVE, BM_SET, BM_CMP, BM_COPY_INLINE, BM_SET_INLINE, BM_STRLEN,
  BM_CHR
} MemBuiltin;

/* Match the suffix following "__builtin_". */
static inline int memory_name_suffix(const char *s) {
  if (s[0] == 's')
  return !strcmp(s, "strlen") ? BM_STRLEN : -1;
  if (s[0] != 'm' || s[1] != 'e' || s[2] != 'm')
  return -1;
  s += 3;
  switch (s[0]) {
    case 'c' :
    if (s[1] == 'p' && s[2] == 'y')
    return !s[3] ? BM_COPY : !strcmp(s + 3, "_inline") ? BM_COPY_INLINE : -1;
    if (s[1] == 'm' && s[2] == 'p' && !s[3])
    return BM_CMP;
    if (s[1] == 'h' && s[2] == 'r' && !s[3])
    return BM_CHR;
    return -1;
    case 'm' :
    return !strcmp(s, "move") ? BM_MOVE : -1;
    case 's' :
    if (s[1] == 'e' && s[2] == 't')
    return !s[3] ? BM_SET : !strcmp(s + 3, "_inline") ? BM_SET_INLINE : -1;
    return -1;
    default :
    return -1;
  }
}

static inline int memory_name(const char *s) {
  if (strncmp(s, "__builtin_", 10))
  return -1;
  return memory_name_suffix(s + 10);
}

static inline bool fe_memory_builtin_suffix(const char *s) {
  return memory_name_suffix(s) >= 0;
}

static inline bool fe_memory_builtin(const char *name) {
  return memory_name(name) >= 0;
}
#endif
