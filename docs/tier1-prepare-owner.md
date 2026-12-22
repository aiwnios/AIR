# Tier 1: prepare ordinary bytes, then publish on the owner

AIR's existing synchronous Tier-1 promotion now has a private seam:
`air_tier1_prepare_body` runs the whole-function optimizer, scheduler and
code generator on a mutable, exclusively owned IR clone. It returns owned
ordinary heap bytes, relocation records and pass statistics. It does not
own or access an `AirTierEntry`, invoke any `AirTierHost` callbacks, apply
relocations or allocate executable memory. Its caller owns the IR and
passes a zeroed result. The ordinary clone strips frontend callbacks and
borrowed metadata. A future worker must receive a clean snapshot, not an
IR with a callback or pointer into another thread's state.

The producer of the clone still owns live PGO setup and host inlining.
The existing promotion path invokes prepare **synchronously** and then
finishes publication exactly where it used to: host allocation, internal
relocations, host relocation/veneer retry, cache flush or W^X transition,
atomic target/state publication, and notification. Tier-0 and Tier-2
code, counters, thresholds and teardown policy are unchanged.

`air_tier_prepare` compares a separate thread's prepared body to the one
published by the normal x64 SysV Tier-1 path: all code bytes, internal
RIP relocation diagnostics and patching, and execution across promotion.
A synthetic code-heap allocation failure must leave the baseline
callable and trigger no notification. The test compiles a clone on a
worker; it deliberately does not install the worker's result. It cannot
establish asynchronous promotion or its speed.

## Prerequisites for an asynchronous Aiwnios pilot

Aiwnios's code heap and W^X callbacks use task state and thread-local
protection bookkeeping. Its heap release waits for
`AIR_TIER_STATE_COMPILING_T1`/`T2`; leaving that state set while waiting
for the same task to run a publication safe point can deadlock teardown.
Additionally, the existing countdown helper may run on a task other than
the one that owns the code heap. Neither the helper nor heap destruction
currently supplies owner-affine queue/cancellation semantics.

A later opt-in should keep queue membership separate from the existing
compiling states. Only an owner safe point may install a result using the
original entry and a non-reusable generation. Unload and redefinition
must retire pending work before freeing entry/heap state rather than
waiting for an owner publication that can no longer run. The queue
should admit bounded whole x64 SysV Tier-1 snapshots only, with an
explicit duplicate/full/failure policy and teardown draining of its
ordinary heap results. Test those new transitions before connecting
the countdown. This patch changes none of them and adds no worker,
switch or background behavior to the production runtime.

## Cooperative owner-queue experiment

The private `tools/tier_owner_queue.*` test host prototype does not connect
to the Aiwnios countdown. Its owner bridge is compiled only in the
cooperative test's own Tier-1 translation unit, not in ordinary libair.
A host designates an owner pthread and a real
safe point. Only that owner can bind an entry, take its initial snapshot,
install a result or retire the entry. The host excludes concurrent
legacy promotion during the short snapshot copy, and quiesces callable
code before retirement. Legacy promotion may independently win after
the copy; owner install then discards the obsolete body instead of
writing a second dispatch target. Host callbacks cannot reenter an owner
operation during installation.

* Each bound slot gets a monotonic, non-reusable generation. A worker
  receives only an owned function and ordinal, never an entry, host
  callback, code-heap pointer, guest task or W^X state. The prototype
  admits trusted Linux x86-64 SysV scalar word functions only: no PGO,
  runtime inlining, virtual homes, host relocations, or alternate ABI.
* The bounded FIFO counts queued, running and ready work. Submit
  deduplicates all three states; a full queue does not change the entry.
  Retire promptly discards queued/ready allocations. For a running job,
  it invalidates its generation and immediately frees the entry on the
  owner; the worker's detached IR is returned or discarded separately
  and still occupies its slot until completion. Close cancels all jobs
  and retires all entries; join the worker before destroying the queue.
* The owner takes a ready result at a safe point and rechecks the
  generation. Only synchronous installation claims the existing
  COMPILING state. Allocation/installation failure leaves the original
  Tier-0 target, snapshot and countdown available for retry. The legacy
  countdown and its original failure behavior are unchanged.

`air_tier_owner_queue` tests real preparation and installation with a
native cooperative host, owner-affine code/relocation/cache callbacks,
both ready and running cancellation, queue-full pressure, slot reuse,
wrong owner, legacy supersession, close while a worker is parked, and
byte-for-byte published-body parity with the synchronous path. These
are tests of the new ownership protocol, not a claim that an Aiwnios
task/code-heap safe point has been integrated or that runtime promotion
latency has improved.

For a future approved runtime owner, compile **one** `tier.c` variant with
the private owner bridge enabled and link the existing queue source and
scalar-profile validator (`src/interpret.c` today) into that owner target.
Do not link a second tier implementation or copy the optimizer/publisher.
The current test-only define is not a user-facing switch; runtime adoption
still needs a real owner-affine safe point, heap retirement integration,
and a policy for when to request work.
