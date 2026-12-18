# C scalar homes and invariant index scaling

At native x86-64 `-O2 --air-c-mem2reg`, an ordinary local integer or pointer
can be represented by an AIR virtual slot if no reference to its address
escapes, all direct accesses have the same ordinary type and full width, and
its value is definitely initialized on every incoming path. Joins and back
edges are accounted for. The opt-in covers at most 64 blocks/locals and 4096
CIR value IDs. It does not change the default compiler options.

A closed, private direct call no longer rules out the entire function. The
existing C address-use checks exclude storage passed to that callee. Virtual
slots have function-local identity, and AIR provides call-preserved homes.
Unknown, indirect, returns-twice, variadic functions, physical frame
introspection, TLS, volatile/atomic operations, assembly, and dynamic stack
operations stay conservative. Unsupported CFG shapes retain ordinary memory.
A private call can still mutate a passed or globally reachable object; such
data is not considered an invariant.

When private homes have been promoted in a function with calls, and shared
LICM is enabled, consider up to four invariant scale computations. Each is
an integer virtual slot (optionally integer-extended) times a literal,
used in a load/store address calculation rather than a stored value. For
each natural loop the slot must be defined on a dominator of the unique
outside entry and not modified inside. The after-call value and any index
truncation are preserved; the cloned expression has no memory or FP access.
An original pointer or array load is never moved to a zero-trip path. The
eligible expressions, bounds and profitability differ from general AIR LICM:
an outer loop can otherwise spend the attempt budget on unrelated arithmetic.
Regular AIR users and targets do not select this mode.

Tests include signed/narrow arithmetic, private calls with genuinely escaped
storage, mutable locals across nested loops and zero-trip null-pointee
controls. Separate controls verify unchanged debug, volatile, atomic,
indirect/external-call and returns-twice cases.
