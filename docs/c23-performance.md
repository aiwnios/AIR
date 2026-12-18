# AIR C compiler: measured performance

These measurements are separate from [the correctness snapshot](c23-status.md).
A compiler can be quick at building another compiler yet generate a slower
executable. The two timings below deliberately measure different processes.

## AIR compared with TinyCC

Platform: AMD Ryzen 7 7745HX (x86-64 Linux), same logical CPU 14, serial
rotating and reversed rounds. TinyCC 0.9.28rc uses unchanged upstream
`79ba990875c3c316f8cd06672896063e38f40887`, one-source `tcc.c`, the same
generated x86-64 configuration, and `ONE_SOURCE=1`. The input stock TinyCC
driver was built with GCC 16.2.1. The measured AIR driver/frontend were
self-hosted stage 3 of `f6921c17c2634c5e146ec002960c47a6bf60aef6`. These
are not timings of the newer `b17b783` checkpoint.

### Time to compile the TinyCC source to an object

Six paired rounds, stopping before link. TinyCC uses its default compilation
mode, not an equivalent of AIR's `-O2`. AIR used `-std=gnu11 -m64
-fno-pie -fgnuc-version=5.1.0` with its bundled headers and the pinned
configure output.

| Compiler for the original `tcc.c` | Median elapsed | Median child CPU | Peak RSS |
| --- | ---: | ---: | ---: |
| Stock TinyCC | 32.85 ms | 25.22 ms | 10.6 MiB |
| AIR `-O0` | 716.11 ms | 673.65 ms | 149.4 MiB |
| AIR `-O2` | 816.48 ms | 783.08 ms | 148.2 MiB |

This is an end-to-end one-source build measurement on a single machine, not
a claim about every C source or target. The original AIR objects were linked
through an object-only GCC/BFD link; the TinyCC object used TinyCC's linker
with its pinned `libtcc1`. A common BFD link of the original TinyCC object
did not support its runtime references and frame metadata as configured.

### Speed of the resulting TinyCC executables

In this test the generated TinyCC **runs**. The rows are the same workload
executed under each resulting TinyCC, not AIR compiling SQLite directly.
All executables emitted byte-identical TinyCC and SQLite objects for
their respective workload.

| Generated executable | Self object, median child CPU | SQLite object, median child CPU | Executable `.text` |
| --- | ---: | ---: | ---: |
| TinyCC compiled by TinyCC | 43.07 ms | 89.04 ms | 347,256 B |
| TinyCC compiled by AIR `-O0` | 60.92 ms | 128.53 ms | 482,034 B |
| TinyCC compiled by AIR `-O2` | 47.72 ms | 102.33 ms | 445,739 B |

A second 12-round control linked the **same existing AIR `-O2` object**
using the **same TinyCC linker, library path, and runtime archive
availability** as the TinyCC-produced object. Both had matching dynamic
dependencies. The result still took **15% more CPU time** for TinyCC self
compilation (50.37 vs 43.89 ms) and **16% more** for the SQLite amalgamation
(103.11 vs 88.69 ms). The corresponding exact hardware counts were
552.15M vs 412.75M retired user instructions (+34%) and 1,166.19M vs
825.67M (+41%). In the control's same rounds, the original AIR/BFD executable
took 48.62 and 100.90 ms. Linker differences alone do not account for the
gap.

Direct compilation of this SQLite amalgamation by AIR failed at
`__sync_synchronize`; the table does **not** measure AIR-built SQLite or
SQL query speed.

### Why AIR's resulting TinyCC is slower

The first explanation supported by the data is **extra executed instructions
in hot TinyCC routines**. On self and SQLite workloads, the original AIR
`-O2` product dispatched about 26%/30% more stores, but only 2.5%/4.1% more
loads than the TinyCC-built product. It executed more branches without a
consistent increase in branch misses. These are dispatched memory operations,
not cache misses. The measurements do not show that branch prediction or
a memory-cache bottleneck is the primary cause.

User-mode instruction samples inside the two exact executables, supported
by their linked disassembly:

| Hot TinyCC function | Evidence on generated code |
| --- | --- |
| `next_nomacro` | Approx. 52M→72M sampled instructions compiling TinyCC, 120M→171M compiling SQLite. AIR emits larger dispatch/control-flow code (1,734 vs 1,222 static instructions; 264 vs 90 unconditional jumps). |
| `parse_comment` | Approx. 9.6M→15.1M sampled instructions compiling TinyCC, 59M→74M compiling SQLite. The linked AIR function has 23 vs 8 unconditional jumps, jumps between non-fallthrough blocks, and keeps mutable locals behind saved frame-address registers. |
| `tok_str_add2` | Approx. 26M→35M sampled instructions compiling TinyCC. AIR's ordinary entry makes three frame addresses and saves five additional callee-saved registers beyond the frame pointer; TinyCC does not save those five. |

Instruction samples are estimates and can be attributed to nearby
instructions. Static branch totals by themselves say nothing about how many
times a branch executes. In particular, `preprocess_skip` is larger
statically under AIR but has fewer sampled instructions there at `-O2`.
This is evidence for investigation, not a claim that any single optimization
will close the gap.

Prioritize compact switch dispatch and fewer jumps along the *measured hot
paths*, then prove cheaper frame-slot access, scalar local promotion and
smaller prologues. Use fixed-point and mixed-ABI tests alongside timing:
preserve indirect entries, aliasing, volatile/atomic operations, setjmp,
unwind/debug state and section semantics. Compare exact generated objects
and executable behavior; report compiler time, generated code time, and code
size separately. The bounded optional unroller was effective in its
fixed-trip fixture, but that is not evidence of a TinyCC speedup. Enabling
shared SSA and LICM by default also did not give an isolated large TinyCC
speedup; do not attribute the earlier multi-patch improvement to those
switches alone.

## Reproduce the method

1. Build at a frozen AIR revision with
   [the strict self-host gate](../tests/c23/realbuild/SELF_HOST.md). Build
   stock TinyCC from the pinned source and generate its host x86-64
   configuration using [the upstream project gate](../tests/c23/realbuild/README.md).
   Save source commit, configuration and driver/frontend hashes for all arms.
2. Compile the original `tcc.c` to an object with each compiler. Use the
   same TinyCC source directory and generated `config.h`/`tccdefs_.h`,
   `-DTCC_TARGET_X86_64 -DONE_SOURCE=1`, and each compiler's appropriate
   include/runtime directories. Time object compilation separately. For
   the runtime comparison use the stock TinyCC linker on both saved
   objects, for example:

   ```sh
   "$stock_tcc" -B"$tcc_config" tcc-stock.o -lm -ldl -lpthread -o tcc-stock
   "$stock_tcc" -B"$tcc_config" tcc-air-O2.o -lm -ldl -lpthread -o tcc-air-O2
   ```

3. Invoke each resulting executable with the **same** source, flags and a
   scratch output. Include `-B"$tcc_config"` and the same pinned source and
   configure include directories. Counterbalance the execution order over
   several serial runs pinned to the same otherwise idle logical core.
   Capture CPU time and instructions; verify the output SHA-256 across
   arms. On Linux with performance-counter access the basic measurement is:

   ```sh
   taskset -c "$cpu" perf stat -e task-clock,instructions:u,cycles:u,branches:u,branch-misses:u \
     -- "./$resulting_tcc" -B"$tcc_config" -I"$tcc_src/include" \
     -I"$tcc_src" -I"$tcc_config" -DTCC_TARGET_X86_64 -DONE_SOURCE=1 \
     -c "$tcc_src/tcc.c" -o "$scratch/produced.o"
   sha256sum "$scratch/produced.o"
   ```

   On this AMD CPU the separate store/load counters were
   `ls_dispatch.store_dispatch:u` and `ls_dispatch.ld_dispatch:u`.
   Use symbolized `objdump` for the original objects, or recover symbols
   in a stripped output against the linked code using unambiguous matching
   instruction ranges. Do not include sampling overhead in the wall-timing
   series.
