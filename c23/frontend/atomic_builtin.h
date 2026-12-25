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

static inline const char *fe_gnu_atomic_fetch_suffix(const char *s,
                                                     bool *return_new) {
  return fe_gnu_atomic_fetch_len(s, strlen(s), return_new);
}

/* Share the exact supported GNU fetch spellings with __has_builtin. */
static inline const char *fe_gnu_atomic_fetch(const char *name,
                                              bool *return_new) {
  if (strncmp(name, "__atomic_", 9))
  return NULL;
  return fe_gnu_atomic_fetch_suffix(name + 9, return_new);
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

static inline const FeSyncBuiltin *fe_sync_builtin_suffix(const char *s) {
  return fe_sync_builtin_len(s, strlen(s));
}

static inline const FeSyncBuiltin *fe_sync_builtin(const char *name) {
  if (strncmp(name, "__sync_", 7))
  return NULL;
  return fe_sync_builtin_suffix(name + 7);
}

/* The GNU fixed-mode entry points deliberately take a void pointer.
   Match only exact public operation names and supported widths. */
typedef struct {
  unsigned width;
  const char *op;
  const FeSyncBuiltin *sync;
  bool fetch, return_new;
} FeSizedAtomic;

static inline FeSizedAtomic fe_sized_atomic_suffix(const char *s, bool sync) {
  FeSizedAtomic b = {0};
  size_t len = strlen(s);
  unsigned width = 0;
  size_t stem_len = 0;
  if (len >= 3 && s[len - 2] == '_') {
    switch (s[len - 1]) {
      case '1' :
      width = 1;
      break;
      case '2' :
      width = 2;
      break;
      case '4' :
      width = 4;
      break;
      case '8' :
      width = 8;
      break;
      default :
      return b;
    }
    stem_len = len - 2;
  } else if (len >= 4 && s[len - 3] == '_' && s[len - 2] == '1' &&
             s[len - 1] == '6') {
    width = 16;
    stem_len = len - 3;
  } else {
    return b;
  }
  if (sync) {
    /* AIR's native legacy sync operations only support <= 64 bits. */
    if (width == 16)
    return b;
    const FeSyncBuiltin *sb = fe_sync_builtin_len(s, stem_len);
    if (!sb || sb->kind == FE_SYNC_FENCE)
    return b;
    b.sync = sb;
    b.op = sb->op;
  } else {
    b.op = fe_gnu_atomic_fetch_len(s, stem_len, &b.return_new);
    if (b.op) {
      b.fetch = true;
    } else {
      switch (stem_len) {
        case 4 :
        if (!memcmp(s, "load", 4))
        b.op = "load";
        break;
        case 5 :
        if (!memcmp(s, "store", 5))
        b.op = "store";
        break;
        case 8 :
        if (!memcmp(s, "exchange", 8))
        b.op = "exchange";
        break;
        case 16 :
        if (!memcmp(s, "compare_exchange", 16))
        b.op = "compare_exchange";
        break;
        default :
        break;
      }
      if (!b.op)
      return b;
    }
  }
  b.width = width;
  return b;
}

static inline FeSizedAtomic fe_sized_atomic(const char *name) {
  if (!strncmp(name, "__sync_", 7))
  return fe_sized_atomic_suffix(name + 7, true);
  if (!strncmp(name, "__atomic_", 9))
  return fe_sized_atomic_suffix(name + 9, false);
  FeSizedAtomic b = {0};
  return b;
}
#endif
