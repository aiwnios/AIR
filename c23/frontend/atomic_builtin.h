#ifndef AIR_C23_ATOMIC_BUILTIN_H
#  define AIR_C23_ATOMIC_BUILTIN_H
#  include <stdbool.h>
#  include <stddef.h>
#  include <string.h>

static inline int fe_atomic_rmw_index(const char *s, size_t len) {
  switch (len) {
    case 2 :
    return (s[0] == 'o' && s[1] == 'r') ? 3 : -1;
    case 3 :
    if (s[0] == 'a') {
      if (s[1] == 'd' && s[2] == 'd')
      return 0;
      if (s[1] == 'n' && s[2] == 'd')
      return 2;
    } else if (s[0] == 's' && s[1] == 'u' && s[2] == 'b') {
      return 1;
    } else if (s[0] == 'x' && s[1] == 'o' && s[2] == 'r') {
      return 4;
    }
    return -1;
    case 4 :
    return !memcmp(s, "nand", 4) ? 5 : -1;
    default :
    return -1;
  }
}

/* Match the suffix following "__atomic_" of known length. */
static inline const char *fe_gnu_atomic_fetch_len(const char *s, size_t len,
                                                  bool *return_new) {
  static const char *const canonical[] = {
    "fetch_add", "fetch_sub", "fetch_and", "fetch_or", "fetch_xor", "fetch_nand"
  };
  if (len < 8 || len > 10)
  return NULL;
  int idx;
  bool is_new;
  if (s[0] == 'f') {
    if (memcmp(s, "fetch_", 6))
    return NULL;
    idx = fe_atomic_rmw_index(s + 6, len - 6);
    is_new = false;
  } else {
    if (memcmp(s + len - 6, "_fetch", 6))
    return NULL;
    idx = fe_atomic_rmw_index(s, len - 6);
    is_new = true;
  }
  if (idx < 0)
  return NULL;
  if (return_new)
  *return_new = is_new;
  return canonical[idx];
}

typedef enum {
  FE_SYNC_FETCH, FE_SYNC_FETCH_NEW, FE_SYNC_VALUE_CAS, FE_SYNC_BOOL_CAS,
  FE_SYNC_EXCHANGE, FE_SYNC_RELEASE, FE_SYNC_FENCE
} FeSyncKind;

typedef struct {
  const char *name, *op;
  FeSyncKind kind;
  unsigned operands;
} FeSyncBuiltin;

/* Match the suffix following "__sync_" of known length. */
static inline const FeSyncBuiltin *fe_sync_builtin_len(const char *s,
                                                       size_t len) {
  static const FeSyncBuiltin list[] = {
    {"fetch_and_add", "fetch_add", FE_SYNC_FETCH, 2},
    {"fetch_and_sub", "fetch_sub", FE_SYNC_FETCH, 2},
    {"fetch_and_and", "fetch_and", FE_SYNC_FETCH, 2},
    {"fetch_and_or", "fetch_or", FE_SYNC_FETCH, 2},
    {"fetch_and_xor", "fetch_xor", FE_SYNC_FETCH, 2},
    {"fetch_and_nand", "fetch_nand", FE_SYNC_FETCH, 2},
    {"add_and_fetch", "fetch_add", FE_SYNC_FETCH_NEW, 2},
    {"sub_and_fetch", "fetch_sub", FE_SYNC_FETCH_NEW, 2},
    {"and_and_fetch", "fetch_and", FE_SYNC_FETCH_NEW, 2},
    {"or_and_fetch", "fetch_or", FE_SYNC_FETCH_NEW, 2},
    {"xor_and_fetch", "fetch_xor", FE_SYNC_FETCH_NEW, 2},
    {"nand_and_fetch", "fetch_nand", FE_SYNC_FETCH_NEW, 2},
    {
      "val_compare_and_swap", "sync_value_cas", FE_SYNC_VALUE_CAS, 3
    },
    {
      "bool_compare_and_swap", "sync_bool_cas", FE_SYNC_BOOL_CAS, 3
    },
    {"lock_test_and_set", "exchange", FE_SYNC_EXCHANGE, 2},
    {"lock_release", "store", FE_SYNC_RELEASE, 1},
    {"synchronize", "thread_fence", FE_SYNC_FENCE, 0},
  };
  if (len < 11)
  return NULL;
  if (len <= 14) {
    if (s[0] == 'f' && len >= 12 && !memcmp(s, "fetch_and_", 10)) {
      int idx = fe_atomic_rmw_index(s + 10, len - 10);
      return idx >= 0 ? &list[idx] : NULL;
    }
    if (len >= 12 && !memcmp(s + len - 10, "_and_fetch", 10)) {
      int idx = fe_atomic_rmw_index(s, len - 10);
      return idx >= 0 ? &list[6 + idx] : NULL;
    }
  }
  switch (s[0]) {
    case 'v' :
    return (len == 20 && !memcmp(s, "val_compare_and_swap", 20)) ? &list[12]
    : NULL;
    case 'b' :
    return (len == 21 && !memcmp(s, "bool_compare_and_swap", 21)) ? &list[13]
    : NULL;
    case 'l' :
    if (len == 17 && !memcmp(s, "lock_test_and_set", 17))
    return &list[14];
    if (len == 12 && !memcmp(s, "lock_release", 12))
    return &list[15];
    return NULL;
    case 's' :
    return (len == 11 && !memcmp(s, "synchronize", 11)) ? &list[16] : NULL;
    default :
    return NULL;
  }
}

/* The parser and __has_builtin must accept exactly the same widths.
   Strip a fixed-mode suffix in place, keeping the original spelling intact. */
static inline unsigned fe_atomic_width(const char *s, size_t *len) {
  size_t n = *len;
  if (n >= 3 && s[n-2] == '_' && strchr("1248", s[n-1])) {
    *len -= 2;
    return s[n-1] - '0';
  }
  if (n >= 4 && !memcmp(s+n-3, "_16", 3)) {
    *len -= 3;
    return 16;
  }
  return 0;
}

static inline const FeSyncBuiltin *fe_sync_suffix(const char *s, unsigned *width) {
  size_t len = strlen(s);
  *width = fe_atomic_width(s, &len);
  if (*width == 16) return NULL;
  const FeSyncBuiltin *b = fe_sync_builtin_len(s, len);
  return *width && b && b->kind == FE_SYNC_FENCE ? NULL : b;
}

typedef enum {
  FE_ATOMIC_FORM_NONE, FE_ATOMIC_FORM_N, FE_ATOMIC_FORM_GENERIC, FE_ATOMIC_FORM_FETCH,
  FE_ATOMIC_FORM_FETCH_NEW, FE_ATOMIC_FORM_LOCK_FREE, FE_ATOMIC_FORM_CLEAR, FE_ATOMIC_FORM_TEST_SET
} FeAtomicForm;

static inline const char *fe_atomic_access(const char *s, size_t len) {
  switch (len) {
    case 4: return !memcmp(s, "load", 4) ? "load" : NULL;
    case 5: return !memcmp(s, "store", 5) ? "store" : NULL;
    case 8: return !memcmp(s, "exchange", 8) ? "exchange" : NULL;
    case 16: return !memcmp(s, "compare_exchange", 16) ? "compare_exchange" : NULL;
    default: return NULL;
  }
}

/* Fixed-width GNU operations use the scalar (_n) calling convention.
   Only unsuffixed names can denote a generic operation, fence or flag. */
static inline FeAtomicForm fe_atomic_suffix(const char *s, const char **op, unsigned *width) {
  size_t len = strlen(s);
  *width = fe_atomic_width(s, &len);
  bool return_new;
  *op = fe_gnu_atomic_fetch_len(s, len, &return_new);
  if (*op) return return_new ? FE_ATOMIC_FORM_FETCH_NEW : FE_ATOMIC_FORM_FETCH;
  bool scalar = !*width && len >= 2 && s[len-2] == '_' && s[len-1] == 'n';
  *op = fe_atomic_access(s, scalar ? len-2 : len);
  if (*op) return *width || scalar ? FE_ATOMIC_FORM_N : FE_ATOMIC_FORM_GENERIC;
  if (*width) return FE_ATOMIC_FORM_NONE;
  switch (s[0]) {
    case 'a': return !strcmp(s, "always_lock_free") ? FE_ATOMIC_FORM_LOCK_FREE : FE_ATOMIC_FORM_NONE;
    case 'i': return !strcmp(s, "is_lock_free") ? FE_ATOMIC_FORM_LOCK_FREE : FE_ATOMIC_FORM_NONE;
    case 'c': return !strcmp(s, "clear") ? FE_ATOMIC_FORM_CLEAR : FE_ATOMIC_FORM_NONE;
    case 't':
      if (!strcmp(s, "test_and_set")) return FE_ATOMIC_FORM_TEST_SET;
      if (strcmp(s, "thread_fence")) return FE_ATOMIC_FORM_NONE;
      break;
    case 's':
      if (strcmp(s, "signal_fence")) return FE_ATOMIC_FORM_NONE;
      break;
    default: return FE_ATOMIC_FORM_NONE;
  }
  *op = s;
  return FE_ATOMIC_FORM_N;
}
#endif
