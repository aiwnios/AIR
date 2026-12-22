#pragma once
#include <stdint.h>

/* One retirement entry per STK_ adapter.  The pilot accepts fixed I64-returning
 * exports whose arguments are 8-byte integer or single-indirection pointer
 * scalars (arity 1 or 2), because those travel in ordinary integer argument
 * registers on x64 SysV.  The native target must not inspect the guest frame
 * or call back into HolyC.  The ordinary binder still registers the typed STK
 * adapter as the public symbol; this side table only proves the direct edge. */
typedef struct {
  const char *name;
  int64_t (*legacy_stk)(int64_t *);
  void *native; /* int64_t(int64_t, ...) taking exactly `arity` scalars */
  uint8_t arity;
} AiwnX64HostI64Export;

extern const AiwnX64HostI64Export aiwn_x64_host_i64_exports[];
