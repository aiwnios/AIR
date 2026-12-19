#ifndef AIR_C23_DEBUG_FLAGS_H
#define AIR_C23_DEBUG_FLAGS_H

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* These common GCC/Clang spellings do not select a debug mode in AIR.
 * Keep the list explicit so typos and other formats are still diagnosed. */
static bool air_c23_ignored_debug_option(const char *arg) {
    static const char *const flags[] = {
        "-g1", "-g2", "-g3", "-ggdb", "-ggdb0", "-ggdb1", "-ggdb2", "-ggdb3",
        "-gdwarf", "-gdwarf-2", "-gdwarf-3", "-gdwarf-4", "-gdwarf-5",
        "-gline-tables-only", "-gmlt",
    };
    if (arg[0] != '-' || arg[1] != 'g') return false;
    for (size_t i = 0; i < sizeof flags / sizeof *flags; ++i)
        if (!strcmp(arg, flags[i])) return true;
    return false;
}

static void air_c23_warn_debug_options(const char *program, const char *first) {
    if (first)
        fprintf(stderr, "%s: warning: ignoring unsupported debug options (first: %s); use -g or -g0\n",
                program, first);
}

#endif
