#ifndef AIR_C23_MATH_BUILTIN_H
#  define AIR_C23_MATH_BUILTIN_H
#  include <string.h>
#  include <stdbool.h>

static inline bool fe_float_width_suffix(const char *s, unsigned *width) {
  unsigned bits = !*s ? 64 : s[1] ? 0 : *s == 'f' ? 32 : *s == 'l' ? 80 : 0;
  if (width) *width = bits;
  return bits != 0;
}

/* Glibc's GCC 4 math macros use these exact spellings. A zero width
   marks the type-generic signbit, the others denote fixed signatures. */
static inline bool fe_signbit_suffix(const char *s,unsigned *width) {
  unsigned w;
  if(!strcmp(s,"signbit"))w=0;
  else if(!strcmp(s,"signbitf"))w=32;
  else if(!strcmp(s,"signbitl"))w=80;
  else if(!strcmp(s,"signbitf128"))w=128;
  else return false;
  if(width)*width=w;
  return true;
}
enum { FE_FCMP_NONE, FE_FCMP_GT, FE_FCMP_GE, FE_FCMP_LT, FE_FCMP_LE,
       FE_FCMP_LG, FE_FCMP_UNORDERED };
enum { FE_FCMP_GUARD = 16, FE_FCMP_NAN_BITS = 32 };
static inline unsigned fe_quiet_cmp_suffix(const char *s) {
  if(!strcmp(s,"isgreater"))return FE_FCMP_GT;
  if(!strcmp(s,"isgreaterequal"))return FE_FCMP_GE;
  if(!strcmp(s,"isless"))return FE_FCMP_LT;
  if(!strcmp(s,"islessequal"))return FE_FCMP_LE;
  if(!strcmp(s,"islessgreater"))return FE_FCMP_LG;
  if(!strcmp(s,"isunordered"))return FE_FCMP_UNORDERED;
  return FE_FCMP_NONE;
}

/* Hosted math entry points with same-precision real arguments/results.
   The target's libm controls rounding, traps and errno as for a normal call. */
static inline unsigned fe_math_builtin_suffix(const char *s, unsigned *width) {
  const char *tail;
  unsigned arity;
  if (s[0] == 'l') {
    if (s[1] != 'o' || s[2] != 'g')
    return 0;
    tail = s + 3;
    if (tail[0] == '2')
    tail += 1;
    else if (tail[0] == '1' && tail[1] == '0')
    tail += 2;
    arity = 1;
  } else if (s[0] == 'n') {
    if (strncmp(s, "nextafter", 9))
    return 0;
    tail = s + 9;
    arity = 2;
  } else {
    return 0;
  }
  return fe_float_width_suffix(tail, width) ? arity : 0;
}

static inline unsigned fe_math_builtin(const char *spelling, unsigned *width) {
  if (strncmp(spelling, "__builtin_", 10))
  return 0;
  return fe_math_builtin_suffix(spelling + 10, width);
}
#endif
