# Native GNU scalar `_n` atomics

`__atomic_load_n`, `__atomic_store_n`, `__atomic_exchange_n` and
`__atomic_compare_exchange_n` use the existing typed C IR atomics. Native
Linux x86-64 accepts naturally aligned 1-, 2-, 4- and 8-byte integer,
boolean and pointer storage. The GNU spellings work on ordinary and atomic
objects; a load may use read-only storage. Generic (non-`_n`) operations,
overlarge objects, known underaligned fields and target-specific memory
order extensions are not implemented here.

The native lowering conservatively strengthens both constant and runtime
orders to sequential consistency, as permitted by GNU's atomic builtin
contract. It evaluates runtime orders and the weak flag once; x86 performs
a strong CAS even when the flag requests weak behavior, and writes the
observed value through `expected` only on failure. Invalid compile-time
orders and compare-exchange pairs are rejected. The accepted pairs include
GNU's release-success/acquire-failure case, as checked against GCC. C11/C23
`<stdatomic.h>` continues to use the same lowering.

Run the CTest `air_c23_native_gnu_n_atomic` or invoke
`sh check.sh /path/to/aircc gcc`. It runs scalar, mixed GCC/AIR and threaded
CAS controls at `-O0` and `-O2`, checks emitted `lock cmpxchg` and memory
`xchg`, and rejects unresolved external atomic helpers. The independent
native bootstrap check compiles the original `src/pgo.c` and `src/tier.c`
without alternate frontend paths or source substitutions.
