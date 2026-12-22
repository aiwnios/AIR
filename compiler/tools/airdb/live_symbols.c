#include "live_symbols.h"
#include <sys/socket.h>

int airdb_read_map(int socket, const char *source, const char *function, AirdbJitMap *m) {
  return recv(socket,m,sizeof *m,MSG_DONTWAIT | MSG_TRUNC) == sizeof *m &&
         airdb_jit_map_valid(m) && !strcmp(m->source,source) && !strcmp(m->name,function);
}
