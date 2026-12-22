#pragma once
#include "jit_debug_map.h"
int airdb_read_map(int socket, const char *source, const char *function, AirdbJitMap *m);
