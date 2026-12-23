#ifndef AIR_C23_STRING_BUILTIN_H
#define AIR_C23_STRING_BUILTIN_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Explicit spellings with native libc signatures, shared by parsing and
 * __has_builtin. strlen uses the independent freestanding memory lowering. */
typedef struct {
    const char *symbol;
    bool bounded, pointer_result;
} FeStringBuiltin;

static inline const FeStringBuiltin *fe_string_builtin(const char *name) {
    static const char prefix[] = "__builtin_";
    static const FeStringBuiltin builtins[] = {
        {"strcmp", false, false},
        {"strncmp", true, false},
        {"strcasecmp", false, false},
        {"strncasecmp", true, false},
        {"strstr", false, true},
    };
    if (strncmp(name, "__builtin_str", sizeof "__builtin_str" - 1))
        return NULL;
    const char *symbol = name + sizeof prefix - 1;
    for (size_t i = 0; i < sizeof builtins / sizeof *builtins; ++i)
        if (!strcmp(symbol, builtins[i].symbol))
            return &builtins[i];
    return NULL;
}

#endif
