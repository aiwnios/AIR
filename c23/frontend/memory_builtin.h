#ifndef AIR_C23_MEMORY_BUILTIN_H
#define AIR_C23_MEMORY_BUILTIN_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef enum { BM_COPY, BM_MOVE, BM_SET, BM_CMP, BM_COPY_INLINE, BM_SET_INLINE, BM_STRLEN, BM_CHR } MemBuiltin;
static inline int memory_name(const char *s){
    static const char *const names[]={"__builtin_memcpy","__builtin_memmove","__builtin_memset",
        "__builtin_memcmp","__builtin_memcpy_inline","__builtin_memset_inline","__builtin_strlen",
        "__builtin_memchr"};
    for(size_t i=0;i<sizeof names/sizeof(*names);i++)if(!strcmp(s,names[i]))return (int)i;
    return -1;
}
static inline bool fe_memory_builtin(const char *name){return memory_name(name)>=0;}
#endif
