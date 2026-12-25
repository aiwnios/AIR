#ifndef AIR_C23_OVERFLOW_BUILTIN_H
#  define AIR_C23_OVERFLOW_BUILTIN_H

#  include <stdbool.h>
#  include <stddef.h>
#  include <string.h>

typedef enum { C_OV_ADD, C_OV_SUB, C_OV_MUL } CirOverflow;

/* Type-generic GNU overflow checks keep the original mathematical operand
   types. Typed GCC aliases are ordinary conversions to their explicit
   prototype's arithmetic type, e.g. saddl takes two long arguments. */
static inline bool overflow_name_suffix(const char *name,
                                        CirOverflow *operation,
                                        unsigned *type_rank,
                                        bool *unsigned_type) {
  bool typed = name[0] == 's' || name[0] == 'u';
  /* Generic sub_overflow starts with s too. */
  if (name[0] == 's' && name[1] == 'u' && name[2] == 'b' && name[3] == '_')
  typed = false;
  bool unsigned_alias = typed && name[0] == 'u';
  if (typed)
  ++name;
  CirOverflow op;
  switch (name[0]) {
    case 'a' :
    if (name[1] != 'd' || name[2] != 'd')
    return false;
    op = C_OV_ADD;
    break;
    case 's' :
    if (name[1] != 'u' || name[2] != 'b')
    return false;
    op = C_OV_SUB;
    break;
    case 'm' :
    if (name[1] != 'u' || name[2] != 'l')
    return false;
    op = C_OV_MUL;
    break;
    default :
    return false;
  }
  name += 3;
  unsigned rank = 3;
  while (typed && *name == 'l') {
    ++rank;
    ++name;
  }
  if (rank > 5 || strcmp(name, "_overflow"))
  return false;
  if (operation)
  *operation = op;
  if (type_rank)
  *type_rank = typed ? rank : 0;
  if (unsigned_type)
  *unsigned_type = unsigned_alias;
  return true;
}

static inline bool overflow_name(const char *spelling, CirOverflow *operation,
                                 unsigned *type_rank, bool *unsigned_type) {
  if (strncmp(spelling, "__builtin_", 10))
  return false;
  return overflow_name_suffix(spelling + 10, operation, type_rank,
                              unsigned_type);
}

static inline bool fe_overflow_builtin_suffix(const char *s) {
  return overflow_name_suffix(s, NULL, NULL, NULL);
}

static inline bool fe_overflow_builtin(const char *name) {
  return overflow_name(name, NULL, NULL, NULL);
}

#endif
