#ifndef AIR_C23_POSIT_RUNTIME_H
#define AIR_C23_POSIT_RUNTIME_H
#include <stdbool.h>
#include <string.h>

/* Private x86-64 ELF compiler support ABI. AIR's public bit-oriented C API
   is not used as a dynamic link surface for C23 arithmetic. */
#define C23_POSIT_RT_PREFIX "__aircc_posit"
#define C23_POSIT_RT_SYMBOL(width, op) C23_POSIT_RT_PREFIX #width "_" #op "_v1"
#define C23_POSIT_RT_ARCHIVE "libaircc-posit.a"

static inline bool aircc_posit_runtime_name(const char *name) {
  return name&&name[0]=='_'&&
         !strncmp(name,C23_POSIT_RT_PREFIX,sizeof(C23_POSIT_RT_PREFIX)-1);
}
#endif
