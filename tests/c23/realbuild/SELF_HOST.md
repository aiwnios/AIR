# AIR compiler self-hosting gate (Linux x86-64)

```sh
python3 tests/c23/realbuild/self_host_gate.py \
  --repo "$PWD" --rev HEAD --out /tmp/air-self-host -j6
```

Run these commands from the compiler source directory (`cd compiler` in the
Aiwnios checkout). A Git archive of that subtree is exported at the exact
requested commit, outside the original checkout. The output directory must not
already exist. Build prerequisites are Python 3.11+, CMake, GCC, GNU binutils,
strace and a Linux x86-64 C sysroot.

1. A stock host compiler builds production AIR with CMake in **stage 0**. It is
   the only C compiler used before the original AIR compiler runs. Read the
   CMake compile database and link plans for the native frontend, the C driver
   and their complete static `libair` build. The host objects and archive are
   never passed into a stage 1 or 2 link.
2. The stage 0 compiler recompiles every one of those C translation units in
   **stage 1**, then archives and links them into a new compiler. All sources
   must succeed. Each command is traced, pinned to the stage's exact frontend
   hash, and must produce AIR assembly consumed by the assembler, never an
   external C compilation or LLVM job. The audit therefore explicitly selects
   `-fno-integrated-as` for C object generation. This does not change the
   production driver default; the direct integrated-object path is covered
   by the driver/IAS tests, not by this assembly-provenance receipt.
   Hosted object-only linking may use GCC
   to find its CRT, with the actual GNU ld child verified separately. `--cflag`
   adds an identical flag to all candidate C translation units.
3. The compiled stage 1 driver/frontend repeat the same build in **stage 2**,
   then stage 2 does it again in **stage 3**. The production frontend, driver,
   backend objects and archive all belong to this closure. All three native
   compilers run the native source-to-ELF, driver, and preprocessor regressions.
4. **Stage 2 and stage 3** object, archive, and ELF digests must match
   byte-for-byte. Stage 1 versus stage 2 differences are also reported. For
   example, the original host compiler's unspecified argument evaluation order
   can change the order in which stage 0 constructs C IR. This can change
   stage 1's bytes without preventing the two self-built compiler generations
   from converging. The final gate requires an observed fixed point, not just
   a working stage 1 binary.

Results include `report.json`, `stageN/stage.json`, `stageN/logs`, one receipt
per translation and the exec/file-open traces from candidate stages. Leaving the
system linker, assembler and archive tools external does not make their C
compiler a fallback. A Python-era compiler snapshot can be investigated, but
passing a bootstrap without a compiled C driver does not count for this gate.
The TinyCC and Linux runs are separate project tests, not self-hosting evidence.
