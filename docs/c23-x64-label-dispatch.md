# Experimental x86-64 indexed label-table dispatch

The default is unchanged. For a separate, controlled x86-64 SysV build, set
CMake's AIR_EXPERIMENTAL_X64_LABEL_DISPATCH=ON. This is a code-size
experiment, not a proven throughput optimization or a replacement for switch
selection. The original measurements were on a different revision; they do not establish an effect on this build.

The C frontend represents address-taken GNU labels as zero-byte ELF fragments.
They are control-flow entries, not inline-assembly register clobbers. Only if
all fragments are such markers, the backend recognizes the final adjacent
full-width shift-left-by-three, add, ordinary eight-byte load and indirect jump
in one block. It uses x86's single indexed memory jump. The same pointer is
read once, at the same program point; the same full target is followed.
The shift, address, and loaded value cannot have other uses, and there is no
look-through past label markers. There is no assumption that the table is
immutable, no copying its values, no CFG rewrite and no new target whitelist.
Nontrivial/raw inline assembly (even an empty explicit barrier), volatile and
atomic loads, multi-use addresses, pinned registers, setjmp, explicit debug
or unwind callbacks, and Win64 do not gain this transformation. Data/control
fault instruction addresses are not promised to match between optimized builds.

### Selection in native C builds

On SysV x86-64, when a selector is built in, AIRcc requests the reviewed
frame-XOR, narrow equality-load, and label-table selectors at `-O3`. Each still
has to match its own legality conditions. Use `--no-air-x64-frame-xor`,
`--no-air-x64-narrow-eq-mem`, or `--no-air-x64-label-dispatch` independently to
exclude a selector. The positive forms request just that selector even at a
lower tier. The last explicit setting for a selector wins. `--air-opt-stats -S`
reports the requested mask per function (bits 1, 2 and 4 respectively), not a
count of successful folds.

Without explicit requests, O2 and cheaper tiers keep all three off. Raw AIR,
JIT, HolyC, non-x64, kernel, custom ABI and MS-ABI entry points do not inherit
the C AOT policy. The three CMake switches govern availability, not implicit
execution. An embedder may set `AirFunction.x64_select` explicitly. Its zero
default leaves all three matchers off, regardless of build configuration.
