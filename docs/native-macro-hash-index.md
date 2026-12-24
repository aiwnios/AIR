# Blocked macro hash index

The standalone C frontend uses the blocked macro index by default.
`AIWN_FE_HASH_INDEX=0` explicitly selects the original 16K-bit filter
and exact string-chain search; unset and 1 select the blocked index.
Other values keep the original policy. The parser's scope and linkage
tables are unchanged.

The old 16,384-bit monotonic one-hash filter avoids the large macro
bucket array on negative lookups. The blocked index uses 32,768
bits (an additional 4 KiB when the blocked policy is enabled), chooses a 64-bit word with
the low hash bits and requires both the low six and high six hash bits
in that word. This is a blocked Bloom filter, not an authority: all
positive hits still reach the original 8,191 chained buckets. A stored
full FNV spelling hash on Macro rejects unequal spellings without a
strcmp, but matching hashes still require exact spelling equality.
The underlying name hash, bucket selection, macro allocation, chain
order, and sorted macro dump are unchanged. The cache is private to the
TU; it is freed after preprocessing. It is not a pointer-identity
cache. Both bits are set before installation, and never cleared during
#undef, poisoning, redefinition, or push/pop_macro restoration. Restore
copies the definition and re-installs it through the same path.

## Why this scope

Measured on official AIR c5a70f44ffef6aabaf628bef3277e3ab2c91b901 using
the pinned bench/projects sources. Counters were compiled into isolated
instrumented pp.c/parser.c objects and linked to the identical other
Release frontend objects, not production timing binaries. Each row is
one O2 syntax-only TU; filter false positives are identifier lookups
that passed the monotonically set filter but did not find a macro.

| TU | identifier lookups | false positives old / new | chain probes old / new | strcmp old / new |
|---|---:|---:|---:|---:|
| SQLite sqlite3.c | 302118 | 43658 / 18301 | 83436 / 69008 | 83436 / 47254 |
| TinyCC tccgen.c | 80897 | 8520 / 1958 | 30633 / 27895 | 30633 / 20133 |
| Lua lvm.c | 54319 | 3591 / 403 | 18609 / 18481 | 18609 / 15239 |
| xxHash xxhash.c (scalar) | 12409 | 622 / 371 | 2932 / 2932 | 2932 / 2736 |

All exact macro hits, hash invocation counts, hashed bytes, and parser
lookup counters matched. A preliminary 16K-bit two-bit filter was less
effective: SQLite false positives rose 43658 to 44074; 32K bits were
selected for the blocked table. A hash lookup still traverses the
name to calculate FNV; no reduction in that work has been established.
The extra bit operations, table storage and different branch layout can
offset probe savings. In 96 balanced four-position A/A/off/on timing
groups on the same four TUs, the experimental on/off median geomeans
were -1.82% preprocessing CPU, -3.11% syntax CPU and +1.58% whole O2
compiler CPU. A/A jitter was considerably larger. There was no
statistically reliable compile-time win on that cloud host. The default
policy was chosen explicitly for lookup-work reduction, not a proven
end-to-end speed improvement; retain the opt-out.

Parser Binding already caches the full hash and preserves a separate
diagnostic-order list. Across these TUs its expanded chains average
0.84–1.17 visited bindings per query (maximum 4–6), with almost all
strcmp calls equal. Small scopes remain on four inline entries. A new
flat index here would add occupancy/rehash and ordering costs for
limited observed savings. This change intentionally leaves Bindings
and fe_name_hash untouched.

## Correctness

The focused hash_index.py regression compares identical tokens, sorted
macro dumps, syntax success and diagnostics on the unset/default and both explicit policies, exercising
an ordinary header with 1200 names, nested restore, absent restore,
undef/redefine, UCN and token-paste expansion. Use the actual AIRcc
driver for the existing native PP suite where the driver interprets
assembler-with-cpp input. The stock/off/on real-project checks compare
the exact same sources and diagnostics and native O2/O3 objects.
These checks establish correctness, not a compile-time speedup.
