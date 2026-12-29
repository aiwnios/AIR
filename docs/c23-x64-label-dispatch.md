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

On SysV x86-64, when the label-table selector is built in, AIRcc requests it at `-O3` subject to its legality checks. Use `--no-air-x64-label-dispatch` to exclude it, or the positive form to request it even at a lower tier. The last explicit setting wins. `--air-opt-stats -S` reports the requested selector mask (bit 4), not a count of successful folds.

Without an explicit request, O2 and cheaper tiers keep it off. Raw AIR,
JIT, HolyC, non-x64, kernel, custom ABI and MS-ABI entry points do not inherit
the C AOT policy. The CMake switch governs availability, not implicit
execution. An embedder may set `AirFunction.x64_select` explicitly. Its zero
default leaves the matcher off, regardless of build configuration.
