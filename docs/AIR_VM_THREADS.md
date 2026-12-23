# AirBcVm multi-threaded execution

`AirBcVm` can run several guest threads over one shared guest address space.
The single-threaded path is unchanged and remains the default for
`air_vm_create()`.

## State split

```
AirVmShared   (reference-counted, one per guest address space)
  mem_base, mem_size, heap_base/top/limit, free list
  func_table, imports, data_bases, code_base
  heap lock, blocking-primitive table lock, striped atomic locks
  refcount, nthreads

AirBcVm       (one per guest thread)
  shared
  frames, depth, guest_sp, stack_floor
  jmp_bufs, unwinding
  fuel_remaining, tiering counters
  seg_base_fs/gs
```

`air_vm_create()` builds a shared space and attaches one thread.
`air_vm_shared_create()` returns an address space with one explicit owner
reference; `air_vm_create_thread()` attaches another thread; the last release
frees memory, tables and locks. The first attached thread owns the top-down
stack reservation `[heap_limit, mem_size)`; later threads get a private
`stack_bytes` window carved from the shared heap. Each thread checks frame
growth against its own `stack_floor`.

## Memory model

Guest code sees the C11 model:

- Naturally aligned 1/2/4/8-byte `AIR_ATOMIC_RMW`, `AIR_ATOMIC_CAS`,
  `AIR_X64_ATOMIC_EXCHANGE`, `AIR_X64_ATOMIC_LOAD` and `AIR_BITOP` use
  `__atomic` operations with `memory_order_seq_cst`.
- Unaligned explicit atomics take a striped lock
  (`(addr >> 3) & 63`). Two overlapping unaligned atomics can still race; only
  naturally aligned atomics are fully independent.
- Plain `AIR_LOAD`/`AIR_STORE` become relaxed atomics for aligned words in
  multi-threaded mode and keep the original `memcpy` path when one thread is
  attached. Volatile accesses keep their acquire/release fences.
- Bulk `memcpy`/`memset`/`memcmp` are not atomic, exactly like C.

The heap and shared tables are guarded by `AirVmShared.alloc_lock`;
registration of functions/imports/data must happen before threads start (or be
externally serialized) because per-thread `AirBcVm` views are refreshed by the
registration APIs.

## Spawning

```c
AirInterpretStatus air_vm_spawn(AirBcVm *parent, unsigned entry,
                                const uint64_t *args, size_t argc,
                                uint64_t fuel, AirBcVm **thread_out);
AirInterpretStatus air_vm_join(AirBcVm *thread, uint64_t *result,
                               uint64_t *fuel_used);
```

`air_vm_spawn` copies the arguments, creates a thread handle sharing the
parent's address space, and starts it on `entry`. `air_vm_join` waits, copies
the result and the thread's consumed fuel, releases the handle and returns the
thread's execution status.
`air_vm_free` joins a still-running handle first, so the handle cannot be
freed under its own thread; the spawner is expected to join.

## Blocking primitives

Pre-registered host imports on every VM:

| Import | Signature | Result |
|---|---|---|
| `__air_futex_wait` | `(u32 *addr, u32 expected)` | 0 woken, 1 value changed |
| `__air_futex_wake` | `(u32 *addr, u32 count)` | woken count |
| `__air_mutex_lock` | `(mtx *, int try)` | 0 acquired, 1 busy |
| `__air_mutex_unlock` | `(mtx *)` | 0 |
| `__air_cond_wait` | `(cond *, mtx *)` | 0 |
| `__air_cond_signal` / `__air_cond_broadcast` | `(cond *)` | 0 |
| `__air_thread_yield` | `()` | 0 |

Objects are host `mtx_t`/`cnd_t` pairs keyed by guest address in a shared
table; entries are individually allocated so waits never see a moved object.
Guest code reaches them through ordinary import stubs
(`air_vm_bind_import` / `air_vm_add_import_function`). Host import callbacks
may run concurrently and must be reentrant; a callback that re-enters the VM
must use its own thread's `AirBcVm`.

## Shared globals across threads

All threads attached to one `AirVmShared` see the same linear memory, so a
guest global at a fixed guest address is shared mutable state. `AirBcVm`
executes profile-2 AIRBC (private guest offsets) in that same space, which
lets independently compiled HCRT functions cooperate through globals:

- `air_bytecode_guest_function()` / `air_bytecode_guest_size()` expose the
  decoded IR and guest size for profile 2 as well (the original
  `air_bytecode_function()` still returns NULL there). `airc vm-run` loads
  such programs into the VM when the VM is large enough.
- The HCRT AIRBC export has an opt-in shared-global projection
  (`AIWN_HCRT_AIRBC_SHARED=1`, an Aiwnios runtime knob read by the Aiwnios
  HCRT build, not by AIR): absolute `DATA_ADDR`/`SHORT_ADDR`/
  `ABS_ADDR32` global accesses become private guest offsets
  `8 + symbol_index * 8 + addend`, identical for every function of one
  image, and the function is encoded as profile 2. Authored host addresses
  never enter the guest.
- Synchronization uses the existing guest atomics and the blocking imports
  (`__air_mutex_*`, `__air_cond_*`, `__air_futex_*`); a plain HCRT global
  read/write is a relaxed atomic word in multi-threaded mode.

The projection handles functions that mix global accesses with ordinary
frame homes (homes become slots, globals become guest offsets) and is
stable across several exported functions from one image:
`test_bc_vm --shared-globals WRITER.airbc READER.airbc [MIXED...]` loads all
of them into one address space. The reader sees zero first, four writer
threads store one value, every mixed image runs once, four reader threads
observe the value, and a fresh serial VM (write, mixed images, read) must
produce the same value. Per-thread VM fuel is printed. This fixture shares
one global, so every pointer slot is initialized to one storage cell; a
multi-global image would need the exporter's symbol mapping.

`test_bc_vm --bench-bc FILE ITERS ARG` times the interpreter against a
native entry compiled through the VM's JIT hook (`air_compile_copy` once,
then repeated native invocations) on the same admitted body and prints the
interpreter/native ratio. HCRT functions exported this way are profile 2,
which the native AIRBC JIT does not admit, so the shared-globals replay
reports `native_path=unsupported_profile2` while the bench uses the VM's
own JIT hook.

## Tiering

JIT tiering is safe with multiple threads:

- `exec_count` is updated with relaxed atomics, so hotness is shared across
  threads without a lock.
- A function is compiled at most once. The first thread past the hot
  threshold takes `AirVmShared.jit_lock`, re-checks the published entry,
  runs `jit_compile`, stores the handle, and publishes `compiled_entry` with
  a release store. Other threads acquire-load the entry and reuse it; they
  never observe a partially published code pointer.
- Published code and its `jit_handle` are owned by the address space and
  released through `AirVmShared.jit_free` when the last reference drops, so
  a thread may exit while another still runs published code.
- Because the compiler runs under `jit_lock`, a `jit_compile` callback must
  not re-enter the same VM's tiering APIs. The compiled entry itself may call
  back into the VM, and must be thread-safe (no shared mutable code buffers
  inside the callback).

## Blocking-object lifetime

Each thread records the blocking objects (futex/mutex/condvar) it has looked
up. On thread exit those references are dropped under the table lock, and an
object with no remaining users is destroyed and removed from the shared
table. A long-running address space therefore does not accumulate objects
from finished threads; only objects still reachable by a live thread (or a
waiter) stay.

## Tests and sanitizers

`test_bc_vm.c::test_threads` runs four threads that execute the same program:

1. an atomic `AIR_ATOMIC_RMW` counter (10000 increments total), then the same
   program replayed serially on the same address space (sequential oracle);
2. a host-mutex critical section around a plain load/add/store, then its
   serial replay.

`test_threads_jit` starts four threads on a hot function with a counting JIT
hook and requires exactly one compile, four compiled-entry calls, and correct
results. `test_sync_prune` checks that a mutex object created by a thread is
removed from the shared table when that thread handle is freed.
`test_thread_stress` runs twelve threads through a host-mutex critical
section that also allocates and frees guest heap blocks each iteration, then
requires the exact counter total, an empty blocking table and a single
attached thread.

A ThreadSanitizer build is available through the regular CMake option:

```sh
cmake -S compiler -B build-tsan -DAIR_BUILD_TESTS=ON \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DAIR_SANITIZE=thread
cmake --build build-tsan --target test_bc_vm -j"$(nproc)"
./build-tsan/test_bc_vm
```

`AIR_SANITIZE` also accepts `address` or `undefined`.

## wasm builds

On wasm (Emscripten/WASI) the VM compiles without a threading layer:

- `air_vm_spawn` returns `AIR_INTERPRET_UNSUPPORTED`;
- the blocking imports (`__air_futex_*`, `__air_mutex_*`, `__air_cond_*`)
  return `AIR_INTERPRET_UNSUPPORTED`;
- `__air_thread_yield` succeeds as a no-op;
- a VM still runs one thread normally, including all memory, call, variadic
  and unwind machinery.

This is intentional: wasm threads need a shared-memory build (`-pthread`,
`--shared-memory`) and atomics support, which is a separate deployment
choice. No AIRBC wire format is involved.

## Limits

- Overlapping *unaligned* explicit atomics share striped locks and are not
  fully independent; naturally aligned atomics are.
- Bulk `memcpy`/`memset`/`memcmp` are not atomic, exactly like C.
- No preemptive scheduling: the guest must block in an import or yield.
- No guest-visible memory protection or cross-thread `longjmp`; unwind state is
  per thread.
- The blocking table keeps objects that a live thread has looked up; it is
  pruned on thread exit, not eagerly during execution.
