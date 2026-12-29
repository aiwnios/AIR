# C23 local-home lookup

The C frontend's CL home stack retains its authoritative linked list,
so binding lifetime and the newest definition of a Var remain unchanged.
A function with fewer than 64 accumulated homes continues to search that
list without allocating an index. The first lookup at or above 64 builds a
contiguous vector of pointer-key/home pairs, newest-first, and stable-sorts
it using AIR_SORT. This changes neither Var identity nor CIR semantics.

Subsequent binds append to an unsorted suffix. The next lookup inserts at
most eight pending entries with lower-bound insertion and memmove; a larger
batch is reversed, stable-sorted and merged into the prefix. Newer equal
keys precede older ones. A lookup uses the integer representation of the
pointer for ordering and verifies exact Var identity. Inline scope rollback
discards unqueried appended entries or removes the matching newest sorted
entry, then restores the authoritative list checkpoint. Captured parent
locals follow the existing miss path. The vector is freed at function end.

The sorted index is the fixed implementation; small contexts still use the
original linear lookup until the activation threshold. No new IR, public ABI, or
backend behavior is introduced. This is a compilation-side index only;
generated output should be identical to the linked-list implementation.

Prior pinned-source measurements showed why batched sorting helps:
Lua lvm had 428 homes collected in one initial sort, 854 comparisons
and no subsequent insertion or rollback; 500,326 original linked-list
visits became 26,585 indexed binary-search comparisons plus 3,762 list
visits before activation. SQLite has more incremental bindings and
scope rollbacks, so vector shifts have a cost. No general wall-time or
runtime speedup is implied by these structural counts.

The air_c23_home_index regression exercises thresholds, growth, batched
mandatory inlining, no-lookup rollback, lexical shadowing, VLA and
captured parent access against GCC at O0/O1/O2/O3, including
-fno-inline. For differential testing pass --reference-fe PATH to
tests/c23/home_index.py with an independent stock frontend.
