#ifndef AIR_C23_MEMORY_BUILTIN_H
#  define AIR_C23_MEMORY_BUILTIN_H
#  include <stdbool.h>
#  include <stddef.h>
#  include <string.h>

/* Existing parser operation IDs; no new CIR/AIR semantic representation. */
typedef enum {
  BM_COPY, BM_MOVE, BM_SET, BM_CMP, BM_COPY_INLINE, BM_SET_INLINE, BM_STRLEN,
  BM_CHR, BM_COUNT
} MemBuiltin;

typedef enum {
  MEM_COPY, MEM_MOVE, MEM_FILL, MEM_COMPARE, MEM_LENGTH, MEM_SEARCH
} MemBuiltinKind;

typedef enum {
  MEM_RET_DST, MEM_RET_VOID, MEM_RET_ORDER, MEM_RET_SIZE, MEM_RET_MATCH
} MemBuiltinResult;

typedef enum {
  MEM_DISJOINT,  /* explicit memcpy promises nonoverlap */
  MEM_SNAPSHOT,  /* memmove and aggregate-copy contract */
  MEM_NO_COPY
} MemBuiltinOverlap;

typedef enum {
  MEM_READ_ONLY, MEM_WRITE_ONLY, MEM_READ_WRITE
} MemBuiltinEffect;

typedef struct {
  const char *suffix, *standard_symbol, *native_symbol;
  MemBuiltinKind kind;
  MemBuiltinResult result;
  MemBuiltinOverlap overlap;
  MemBuiltinEffect effect;
  bool counted;      /* finite size_t byte count */
  bool byte_arg;     /* second operand is a C int byte value, not pointer */
  bool inline_only;  /* must not lower to a runtime call */
} MemBuiltinSpec;

/* One authoritative explicit spelling/ABI/semantic contract. The lowering
 * still owns cost choices and range proofs; aggregate copies are not inferred
 * from symbol spelling and retain their distinct snapshot permission. */
static inline const MemBuiltinSpec *memory_builtin_spec(unsigned op) {
  static const MemBuiltinSpec specs[BM_COUNT] = {
    [BM_COPY]={"memcpy","memcpy","__aircc_memcpy_v1",
       MEM_COPY,MEM_RET_DST,MEM_DISJOINT,MEM_READ_WRITE,true,false,false},
    [BM_MOVE]={"memmove","memmove","__aircc_memmove_v1",
       MEM_MOVE,MEM_RET_DST,MEM_SNAPSHOT,MEM_READ_WRITE,true,false,false},
    [BM_SET]={"memset","memset","__aircc_memset_v1",
       MEM_FILL,MEM_RET_DST,MEM_NO_COPY,MEM_WRITE_ONLY,true,true,false},
    [BM_CMP]={"memcmp","memcmp",NULL,
       MEM_COMPARE,MEM_RET_ORDER,MEM_NO_COPY,MEM_READ_ONLY,true,false,false},
    [BM_COPY_INLINE]={"memcpy_inline",NULL,NULL,
       MEM_COPY,MEM_RET_VOID,MEM_DISJOINT,MEM_READ_WRITE,true,false,true},
    [BM_SET_INLINE]={"memset_inline",NULL,NULL,
       MEM_FILL,MEM_RET_VOID,MEM_NO_COPY,MEM_WRITE_ONLY,true,true,true},
    [BM_STRLEN]={"strlen","strlen",NULL,
       MEM_LENGTH,MEM_RET_SIZE,MEM_NO_COPY,MEM_READ_ONLY,false,false,false},
    [BM_CHR]={"memchr","memchr",NULL,
       MEM_SEARCH,MEM_RET_MATCH,MEM_NO_COPY,MEM_READ_ONLY,true,true,false}
  };
  return op < BM_COUNT ? &specs[op] : NULL;
}

/* Match the suffix following "__builtin_". Keep common unrelated builtins
 * outside the table lookup; the table supplies the exact spelling. */
static inline int memory_name_suffix(const char *s) {
  if(s[0]=='s')
    return !strcmp(s,memory_builtin_spec(BM_STRLEN)->suffix)?BM_STRLEN:-1;
  if(s[0]!='m'||s[1]!='e'||s[2]!='m')return -1;
  for(unsigned i=0;i<BM_COUNT;i++)
    if(i!=BM_STRLEN&&!strcmp(s,memory_builtin_spec(i)->suffix))return (int)i;
  return -1;
}
static inline bool fe_memory_builtin_suffix(const char *s) {
  return memory_name_suffix(s) >= 0;
}

#endif
