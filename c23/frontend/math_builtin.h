#ifndef AIR_C23_MATH_BUILTIN_H
#  define AIR_C23_MATH_BUILTIN_H
#  include <string.h>
#  include <stdbool.h>

static inline bool fe_float_width_suffix(const char *s, unsigned *width) {
  unsigned bits = !*s ? 64 : s[1] ? 0 : *s == 'f' ? 32 : *s == 'l' ? 80 : 0;
  if (width) *width = bits;
  return bits != 0;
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
