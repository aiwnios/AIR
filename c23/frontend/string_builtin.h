#ifndef AIR_C23_STRING_BUILTIN_H
#  define AIR_C23_STRING_BUILTIN_H

#  include <stdbool.h>
#  include <stddef.h>
#  include <string.h>

/* Explicit spellings with native libc signatures, shared by parsing and
 * __has_builtin. strlen uses the independent freestanding memory lowering. */
typedef struct {
  const char *symbol;
  bool bounded, pointer_result;
} FeStringBuiltin;

/* Match the suffix following "__builtin_". */
static inline const FeStringBuiltin *fe_string_builtin_suffix(const char *s) {
  static const FeStringBuiltin builtins[] = {
    {"strcmp", false, false},
    {"strncmp", true, false},
    {"strcasecmp", false, false},
    {"strncasecmp", true, false},
    {"strstr", false, true},
  };
  if (s[0] != 's' || s[1] != 't' || s[2] != 'r')
  return NULL;
  s += 3;
  switch (s[0]) {
    case 'c' :
    if (s[1] == 'm' && s[2] == 'p' && !s[3])
    return &builtins[0];
    if (!strcmp(s, "casecmp"))
    return &builtins[2];
    return NULL;
    case 'n' :
    if (!strcmp(s, "ncmp"))
    return &builtins[1];
    if (!strcmp(s, "ncasecmp"))
    return &builtins[3];
    return NULL;
    case 's' :
    return (s[1] == 't' && s[2] == 'r' && !s[3]) ? &builtins[4] : NULL;
    default :
    return NULL;
  }
}

static inline const FeStringBuiltin *fe_string_builtin(const char *name) {
  if (strncmp(name, "__builtin_", 10))
  return NULL;
  return fe_string_builtin_suffix(name + 10);
}

#endif
